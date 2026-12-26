using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

namespace BepInEx.Android.Patcher
{
    /// <summary>
    /// Post-processes the Il2CppInterop.Runtime NuGet assembly for Android arm64:
    ///   1. Replace GameAssembly / UserAssembly native library names with libil2cpp.so.
    ///   2. Replace Enumerable.Single() in InjectorHelpers with First() (libil2cpp.so can be mapped more than once).
    ///   3. Skip the GenericMethod::GetMethod and Class::GetFieldDefaultValue Setup hooks,
    ///      whose x86 pattern scanners cannot work on arm64.
    ///   4. Redirect four FindTargetMethod implementations to BepInEx.AndroidShim.Arm64Hooks.
    /// </summary>
    public static class Program
    {
        private static int Main(string[] args)
        {
            try
            {
                if (args.Length == 0)
                {
                    PrintUsage();
                    return 1;
                }

                if (args[0] == "--dir" && args.Length == 2)
                {
                    var target = Path.Combine(args[1], "Il2CppInterop.Runtime.dll");
                    if (!File.Exists(target))
                    {
                        Console.Error.WriteLine($"Not found: {target}");
                        return 2;
                    }

                    Patch(target, target);
                    return 0;
                }

                var input = args[0];
                var output = args.Length >= 2 ? args[1] : input;
                if (!File.Exists(input))
                {
                    Console.Error.WriteLine($"Not found: {input}");
                    return 2;
                }

                Patch(input, output);
                return 0;
            }
            catch (Exception e)
            {
                Console.Error.WriteLine("FAILED: " + e);
                return 3;
            }
        }

        private static void PrintUsage()
        {
            Console.Error.WriteLine("Usage:");
            Console.Error.WriteLine("  Il2CppInteropPatcher <input.dll> [output.dll]");
            Console.Error.WriteLine("  Il2CppInteropPatcher --dir <folder containing Il2CppInterop.Runtime.dll>");
        }

        private static void Patch(string input, string output)
        {
            var backup = output == input ? input + ".unpatched" : null;
            if (backup != null && !File.Exists(backup))
                File.Copy(input, backup);

            // Read from memory so in-place writes are safe.
            using var inputStream = new MemoryStream(File.ReadAllBytes(input));
            var assembly = AssemblyDefinition.ReadAssembly(inputStream,
                                                           new ReaderParameters { ReadWrite = false });

            var strings = 0;
            var singles = 0;

            foreach (var type in AllTypes(assembly.MainModule))
            {
                foreach (var method in type.Methods)
                {
                    if (!method.HasBody)
                        continue;

                    foreach (var instruction in method.Body.Instructions)
                    {
                        if (instruction.OpCode == OpCodes.Ldstr &&
                            instruction.Operand is string value &&
                            (value == "GameAssembly" ||
                             value == "GameAssembly.dll" ||
                             value == "UserAssembly.dll"))
                        {
                            instruction.Operand = "libil2cpp.so";
                            strings++;
                        }

                        if ((instruction.OpCode == OpCodes.Call || instruction.OpCode == OpCodes.Callvirt) &&
                            instruction.Operand is MethodReference methodReference &&
                            methodReference.Name == "Single" &&
                            methodReference.DeclaringType.FullName == "System.Linq.Enumerable" &&
                            type.FullName == "Il2CppInterop.Runtime.Injection.InjectorHelpers")
                        {
                            var elementMethod = methodReference is GenericInstanceMethod instance
                                                    ? instance.ElementMethod
                                                    : methodReference;
                            var first = MakeFirst(elementMethod);
                            if (methodReference is GenericInstanceMethod genericInstance)
                            {
                                var replacement = new GenericInstanceMethod(first);
                                foreach (var argument in genericInstance.GenericArguments)
                                    replacement.GenericArguments.Add(argument);
                                instruction.Operand = replacement;
                            }
                            else
                            {
                                instruction.Operand = first;
                            }

                            singles++;
                        }
                    }
                }
            }

            var skippedHooks = 0;
            var injectorHelpers = assembly.MainModule.GetType("Il2CppInterop.Runtime.Injection.InjectorHelpers");
            if (injectorHelpers != null)
            {
                foreach (var method in injectorHelpers.Methods.Where(m => m.Name == "Setup"))
                {
                    foreach (var instruction in method.Body.Instructions)
                    {
                        if (instruction.OpCode != OpCodes.Callvirt ||
                            instruction.Operand is not MethodReference referenced)
                            continue;

                        var declaringType = referenced.DeclaringType?.FullName ?? string.Empty;
                        if (declaringType.Contains("GenericMethod_GetMethod") ||
                            declaringType.Contains("Class_GetFieldDefaultValue_Hook"))
                        {
                            instruction.OpCode = OpCodes.Pop;
                            instruction.Operand = null;
                            skippedHooks++;
                        }
                    }
                }
            }

            var existingShimRef = assembly.MainModule.AssemblyReferences
                                           .FirstOrDefault(r => r.Name == "BepInEx.AndroidShim");
            var shimReference = existingShimRef ??
                                new AssemblyNameReference("BepInEx.AndroidShim", new Version(1, 0, 0, 0));
            if (existingShimRef == null)
                assembly.MainModule.AssemblyReferences.Add(shimReference);

            var shimType = new TypeReference("BepInEx.AndroidShim", "Arm64Hooks",
                                             assembly.MainModule, shimReference);

            var redirects = new (string TypeName, string ShimMethod)[]
            {
                ("Il2CppInterop.Runtime.Injection.Hooks.Class_FromIl2CppType_Hook", "FindFromIl2CppType"),
                ("Il2CppInterop.Runtime.Injection.Hooks.Class_FromName_Hook", "FindFromName"),
                ("Il2CppInterop.Runtime.Injection.Hooks.MetadataCache_GetTypeInfoFromTypeDefinitionIndex_Hook", "FindGetTypeInfo"),
                ("Il2CppInterop.Runtime.Injection.Hooks.Class_GetFieldDefaultValue_Hook", "FindGetFieldDefaultValue"),
            };

            var redirectedHooks = 0;
            foreach (var redirect in redirects)
            {
                var hookType = AllTypes(assembly.MainModule)
                                   .FirstOrDefault(t => t.FullName == redirect.TypeName);
                var findTargetMethod = hookType?.Methods.FirstOrDefault(m => m.Name == "FindTargetMethod");
                if (findTargetMethod == null)
                {
                    Console.WriteLine($"  [miss] {redirect.TypeName}");
                    continue;
                }

                var il = findTargetMethod.Body.GetILProcessor();
                findTargetMethod.Body.Instructions.Clear();
                findTargetMethod.Body.ExceptionHandlers.Clear();
                findTargetMethod.Body.Variables.Clear();
                var target = new MethodReference(redirect.ShimMethod,
                                                 assembly.MainModule.TypeSystem.IntPtr,
                                                 shimType) { HasThis = false };
                il.Append(il.Create(OpCodes.Call, target));
                il.Append(il.Create(OpCodes.Ret));
                findTargetMethod.Body.MaxStackSize = 1;
                redirectedHooks++;
                Console.WriteLine($"  [hook] {redirect.TypeName} -> {redirect.ShimMethod}");
            }

            using var outputStream = new MemoryStream();
            assembly.Write(outputStream);
            File.WriteAllBytes(output, outputStream.ToArray());
            Console.WriteLine($"Il2CppInterop.Runtime patched: strings={strings} single->first={singles} skippedHooks={skippedHooks} redirectedHooks={redirectedHooks} -> {output}");
            if (redirectedHooks != 4)
                Console.WriteLine($"WARNING: expected 4 redirected hooks, got {redirectedHooks}. The Il2CppInterop version may have changed.");
        }

        private static MethodReference MakeFirst(MethodReference single)
        {
            var first = new MethodReference("First", single.ReturnType, single.DeclaringType)
            {
                HasThis = false,
                ExplicitThis = false
            };
            var map = new Dictionary<GenericParameter, GenericParameter>();
            foreach (var genericParameter in single.GenericParameters)
            {
                var newParameter = new GenericParameter(genericParameter.Name, first);
                first.GenericParameters.Add(newParameter);
                map[genericParameter] = newParameter;
            }

            first.ReturnType = MapType(single.ReturnType, map);
            foreach (var parameter in single.Parameters)
                first.Parameters.Add(new ParameterDefinition(parameter.Name, parameter.Attributes,
                                                            MapType(parameter.ParameterType, map)));
            return first;
        }

        private static TypeReference MapType(TypeReference type, Dictionary<GenericParameter, GenericParameter> map)
        {
            if (type is GenericParameter genericParameter && map.TryGetValue(genericParameter, out var mapped))
                return mapped;
            if (type is GenericInstanceType genericInstance)
            {
                var result = new GenericInstanceType(MapType(genericInstance.ElementType, map));
                foreach (var argument in genericInstance.GenericArguments)
                    result.GenericArguments.Add(MapType(argument, map));
                return result;
            }

            if (type is ArrayType array)
                return new ArrayType(MapType(array.ElementType, map));
            if (type is ByReferenceType byReference)
                return new ByReferenceType(MapType(byReference.ElementType, map));
            return type;
        }

        private static IEnumerable<TypeDefinition> AllTypes(ModuleDefinition module)
        {
            var stack = new Stack<TypeDefinition>(module.Types);
            while (stack.Count > 0)
            {
                var type = stack.Pop();
                yield return type;
                foreach (var nested in type.NestedTypes)
                    stack.Push(nested);
            }
        }
    }
}
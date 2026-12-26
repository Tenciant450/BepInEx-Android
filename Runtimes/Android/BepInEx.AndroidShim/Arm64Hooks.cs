using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;

namespace BepInEx.AndroidShim
{
    /// <summary>
    /// ARM64 implementations of the Il2CppInterop hook target lookups.
    /// The stock Il2CppInterop runtime uses x86/x64 signature scans and cannot
    /// locate these functions on Android arm64. Il2CppInteropPatcher rewrites
    /// the four FindTargetMethod calls to point at these methods instead.
    /// </summary>
    public static class Arm64Hooks
    {
        private static IntPtr _base;
        private static IntPtr _handle;

        private static IntPtr Base
        {
            get
            {
                if (_base != IntPtr.Zero)
                    return _base;

                try
                {
                    using var process = Process.GetCurrentProcess();
                    foreach (ProcessModule module in process.Modules)
                    {
                        if (module.ModuleName == "libil2cpp.so")
                        {
                            _base = module.BaseAddress;
                            break;
                        }
                    }
                }
                catch (Exception e)
                {
                    AndroidPaths.Log("Arm64Hooks failed to enumerate modules: " + e.Message);
                }

                AndroidPaths.Log($"Arm64Hooks libil2cpp base=0x{_base.ToInt64():X}");
                return _base;
            }
        }

        private static IntPtr Export(string name)
        {
            if (_handle == IntPtr.Zero)
                _handle = NativeLibrary.Load("libil2cpp.so");
            if (!NativeLibrary.TryGetExport(_handle, name, out var pointer))
                throw new EntryPointNotFoundException(name);
            return pointer;
        }

        // Linear ARM64 decode: collect direct B/BL targets from the prologue.
        public static List<IntPtr> JumpTargets(IntPtr code, bool ignoreRetn = false)
        {
            var targets = new List<IntPtr>();
            var firstFlow = true;
            for (var i = 0; i < 256; i++)
            {
                var instruction = Marshal.ReadInt32(code, i * 4);
                if (instruction == 0)
                    break;

                var u = (uint)instruction;

                if ((u & 0xFFFFFC1Fu) == 0xD65F0000u) // RET
                {
                    if (!ignoreRetn)
                        break;
                    firstFlow = false;
                    continue;
                }

                if ((u & 0xFFFFFC1Fu) == 0xD61F0000u || (u & 0xFFFFFC1Fu) == 0xD63F0000u) // BR / BLR
                    break;

                var isCall = (u & 0xFC000000u) == 0x94000000u; // BL
                var isBranch = (u & 0xFC000000u) == 0x14000000u; // B
                if (isCall || isBranch)
                {
                    var imm = (int)(u << 6) >> 6;
                    var target = code.ToInt64() + (long)i * 4 + imm * 4L;
                    targets.Add(new IntPtr(target));
                    if (isBranch && firstFlow)
                        break;
                    firstFlow = false;
                    continue;
                }

                var conditional = (u & 0xFF000010u) == 0x54000000u
                                  || (u & 0x7E000000u) == 0x34000000u
                                  || (u & 0x7E000000u) == 0x36000000u;
                if (conditional)
                    firstFlow = false;
            }

            return targets;
        }

        private static IntPtr FollowThunk(IntPtr pointer)
        {
            for (var i = 0; i < 8 && pointer != IntPtr.Zero; i++)
            {
                var u = (uint)Marshal.ReadInt32(pointer);
                if ((u & 0xFC000000u) != 0x14000000u)
                    break;
                var imm = (int)(u << 6) >> 6;
                pointer = new IntPtr(pointer.ToInt64() + imm * 4L);
            }

            return pointer;
        }

        public static IntPtr FindFromIl2CppType()
        {
            try
            {
                var api = Export("il2cpp_class_from_il2cpp_type");
                var targets = JumpTargets(api);
                return FollowThunk(targets.FirstOrDefault());
            }
            catch (Exception e)
            {
                AndroidPaths.Log("Arm64Hooks FindFromIl2CppType failed: " + e);
                return IntPtr.Zero;
            }
        }

        public static IntPtr FindFromName()
        {
            try
            {
                var api = Export("il2cpp_class_from_name");
                var targets = JumpTargets(api);
                return FollowThunk(targets.FirstOrDefault());
            }
            catch (Exception e)
            {
                AndroidPaths.Log("Arm64Hooks FindFromName failed: " + e);
                return IntPtr.Zero;
            }
        }

        // MetadataCache::GetTypeInfoFromTypeDefinitionIndex prologue on Unity 2022.3 arm64.
        private static readonly byte[] GetTypeInfoSignature =
        {
            0xFE, 0x0F, 0x1D, 0xF8, 0xF6, 0x57, 0x01, 0xA9,
            0xF4, 0x4F, 0x02, 0xA9, 0xC8, 0x72, 0x01, 0xD0,
            0x15, 0xA1, 0x42, 0xF9, 0xB4, 0xDA, 0x60, 0xF8,
        };

        private static bool SignatureMatches(IntPtr pointer)
        {
            for (var i = 0; i < GetTypeInfoSignature.Length; i++)
            {
                if (Marshal.ReadByte(pointer, i) != GetTypeInfoSignature[i])
                    return false;
            }

            return true;
        }

        private static List<long[]> ExecutableRanges()
        {
            var ranges = new List<long[]>();
            try
            {
                foreach (var line in File.ReadAllLines("/proc/self/maps"))
                {
                    if (line.IndexOf("libil2cpp.so", StringComparison.Ordinal) < 0)
                        continue;
                    var space = line.IndexOf(' ');
                    if (space < 0 || line.Length < space + 5)
                        continue;
                    if (!line.Substring(space + 1, 4).StartsWith("r-x"))
                        continue;
                    var parts = line.Substring(0, space).Split('-');
                    ranges.Add(new[]
                    {
                        Convert.ToInt64(parts[0], 16),
                        Convert.ToInt64(parts[1], 16)
                    });
                }
            }
            catch (Exception e)
            {
                AndroidPaths.Log("Arm64Hooks ExecutableRanges failed: " + e.Message);
            }

            return ranges;
        }

        private static IntPtr ScanGetTypeInfo()
        {
            const int chunk = 64 * 1024;
            const int overlap = 64;
            var buffer = new byte[chunk + overlap];
            var signature = new ReadOnlySpan<byte>(GetTypeInfoSignature);
            foreach (var range in ExecutableRanges())
            {
                for (long offset = range[0]; offset < range[1]; offset += chunk)
                {
                    var length = (int)Math.Min(chunk + overlap, range[1] - offset);
                    Marshal.Copy(new IntPtr(offset), buffer, 0, length);
                    var index = new ReadOnlySpan<byte>(buffer, 0, length).IndexOf(signature);
                    if (index >= 0)
                    {
                        var address = new IntPtr(offset + index);
                        AndroidPaths.Log($"Arm64Hooks signature hit 0x{address.ToInt64():X} (delta=0x{address.ToInt64() - Base.ToInt64():X})");
                        return address;
                    }
                }
            }

            AndroidPaths.Log("Arm64Hooks signature scan missed");
            return IntPtr.Zero;
        }

        private static long GetConfiguredTypeInfoOffset()
        {
            var configured = Environment.GetEnvironmentVariable("BEPINEX_ANDROID_GETTYPEINFO_OFFSET");
            if (!string.IsNullOrEmpty(configured) &&
                long.TryParse(configured, NumberStyles.HexNumber, CultureInfo.InvariantCulture, out var parsed))
                return parsed;
            return 0x1EC1D98;
        }

        public static IntPtr FindGetTypeInfo()
        {
            try
            {
                var baseAddress = Base;
                if (baseAddress == IntPtr.Zero)
                    return IntPtr.Zero;

                var known = new IntPtr(baseAddress.ToInt64() + GetConfiguredTypeInfoOffset());
                var forceScan = File.Exists(Path.Combine(AndroidPaths.Root, "force_scan"));
                var valid = !forceScan && SignatureMatches(known);
                if (valid)
                    return known;

                var scanned = ScanGetTypeInfo();
                if (scanned != IntPtr.Zero)
                    return scanned;

                var api = Export("il2cpp_image_get_class");
                var imageGetType = JumpTargets(api).FirstOrDefault();
                if (imageGetType == IntPtr.Zero)
                    return IntPtr.Zero;

                var xrefs = JumpTargets(imageGetType);
                IntPtr result;
                if (xrefs.Count == 0)
                {
                    result = imageGetType;
                }
                else
                {
                    result = xrefs[0];
                    if ((result.ToInt64() & 0xF) != 0)
                        return IntPtr.Zero;

                    if (xrefs.Count > 1)
                    {
                        var getTypeInfoFromHandle = xrefs.Count == 2 ? xrefs.Last() : xrefs.First();
                        var handleXrefs = JumpTargets(getTypeInfoFromHandle);
                        if (handleXrefs.Count != 1)
                        {
                            result = getTypeInfoFromHandle;
                        }
                        else
                        {
                            result = handleXrefs[0];
                            var guard = 0;
                            while (guard++ < 16 && JumpTargets(result).Count == 1)
                                result = JumpTargets(result)[0];
                        }
                    }
                }

                for (var guard = 0; guard < 16 && result != IntPtr.Zero; guard++)
                {
                    var targets = JumpTargets(result);
                    if (targets.Count < 2 || targets.Distinct().Count() != 1)
                        break;
                    result = targets[0];
                }

                result = FollowThunk(result);
                AndroidPaths.Log($"Arm64Hooks GetTypeInfo=0x{result.ToInt64():X}");
                return result;
            }
            catch (Exception e)
            {
                AndroidPaths.Log("Arm64Hooks FindGetTypeInfo failed: " + e);
                return IntPtr.Zero;
            }
        }

        public static IntPtr FindGetFieldDefaultValue()
        {
            try
            {
                var api = Export("il2cpp_field_static_get_value");
                var staticGetValue = JumpTargets(api).FirstOrDefault();
                if (staticGetValue == IntPtr.Zero)
                    return IntPtr.Zero;

                var targets = JumpTargets(staticGetValue);
                if (targets.Count > 4)
                    return targets[targets.Count - 2];

                var internalFunction = targets.LastOrDefault();
                if (internalFunction == IntPtr.Zero)
                    return IntPtr.Zero;

                var inner = JumpTargets(internalFunction);
                if (inner.Count == 0)
                    return IntPtr.Zero;
                return inner.Count == 3 ? inner.Last() : inner.First();
            }
            catch (Exception e)
            {
                AndroidPaths.Log("Arm64Hooks FindGetFieldDefaultValue failed: " + e);
                return IntPtr.Zero;
            }
        }
    }
}
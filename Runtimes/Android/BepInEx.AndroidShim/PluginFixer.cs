using System;
using System.IO;

namespace BepInEx.AndroidShim
{
    /// <summary>
    /// Makes pure-IL desktop plugin assemblies loadable by the Android CoreCLR host.
    /// CoreCLR on Android rejects PE files whose machine header is x86/x64 even
    /// when the assembly contains only IL. Rewriting the machine field to ARM64
    /// is enough for pure-IL plugins.
    /// </summary>
    public static class PluginFixer
    {
        public static void FixAll()
        {
            if (!AndroidPaths.IsAndroid)
                return;

            try
            {
                var root = AndroidPaths.Root;
                var total = 0;
                var patched = 0;
                var arm = 0;
                var native = 0;
                var bad = 0;

                foreach (var folderName in new[] { "plugins", "patchers" })
                {
                    var dir = Path.Combine(root, folderName);
                    if (!Directory.Exists(dir))
                        continue;

                    foreach (var file in Directory.GetFiles(dir, "*.dll", SearchOption.AllDirectories))
                    {
                        total++;
                        switch (FixOne(file))
                        {
                            case Result.Patched:
                                patched++;
                                break;
                            case Result.AlreadyArm:
                                arm++;
                                break;
                            case Result.Native:
                                native++;
                                break;
                            case Result.NotManaged:
                                bad++;
                                break;
                        }
                    }
                }

                AndroidPaths.Log($"PluginFixer scan done: total={total} patched={patched} alreadyArm64={arm} nativeOrMixed={native} notManaged={bad}");
            }
            catch (Exception e)
            {
                AndroidPaths.Log("PluginFixer FixAll failed: " + e.Message);
            }
        }

        private enum Result
        {
            Patched,
            AlreadyArm,
            Native,
            NotManaged,
            Ignored
        }

        private static Result FixOne(string path)
        {
            try
            {
                var bytes = File.ReadAllBytes(path);
                if (bytes.Length < 0x100 || bytes[0] != 'M' || bytes[1] != 'Z')
                    return Result.NotManaged;

                var pe = BitConverter.ToInt32(bytes, 0x3C);
                if (pe <= 0 || pe + 0x60 > bytes.Length)
                    return Result.Ignored;

                var machine = BitConverter.ToUInt16(bytes, pe + 4);
                if (machine == 0xAA64)
                    return Result.AlreadyArm;
                if (machine != 0x8664 && machine != 0x014C)
                    return Result.Ignored;

                if (!IsIlOnly(bytes, pe))
                {
                    AndroidPaths.Log($"PluginFixer skip native/mixed assembly: {Path.GetFileName(path)}");
                    return Result.Native;
                }

                bytes[pe + 4] = 0x64;
                bytes[pe + 5] = 0xAA;
                File.WriteAllBytes(path, bytes);
                AndroidPaths.Log($"PluginFixer patched PE machine 0x{machine:X4}->0xAA64: {Path.GetFileName(path)}");
                return Result.Patched;
            }
            catch (Exception e)
            {
                AndroidPaths.Log($"PluginFixer {Path.GetFileName(path)} failed: {e.Message}");
                return Result.Ignored;
            }
        }

        private static bool IsIlOnly(byte[] bytes, int pe)
        {
            try
            {
                var opt = pe + 24;
                var magic = BitConverter.ToUInt16(bytes, opt);
                var dataDirectories = opt + (magic == 0x20B ? 112 : 96);
                var cor20 = dataDirectories + 14 * 8;
                var rva = BitConverter.ToInt32(bytes, cor20);
                if (rva == 0)
                    return false;

                var offset = RvaToOffset(bytes, pe, rva);
                if (offset <= 0)
                    return false;

                var flags = BitConverter.ToInt32(bytes, offset + 16);
                return (flags & 1) != 0; // COMIMAGE_FLAGS_ILONLY
            }
            catch
            {
                return false;
            }
        }

        private static int RvaToOffset(byte[] bytes, int pe, int rva)
        {
            var sectionCount = BitConverter.ToUInt16(bytes, pe + 6);
            var optionalHeaderSize = BitConverter.ToUInt16(bytes, pe + 20);
            var section = pe + 24 + optionalHeaderSize;
            for (var i = 0; i < sectionCount; i++)
            {
                var header = section + i * 40;
                var virtualAddress = BitConverter.ToInt32(bytes, header + 12);
                var size = BitConverter.ToInt32(bytes, header + 8);
                var raw = BitConverter.ToInt32(bytes, header + 20);
                if (rva >= virtualAddress && rva < virtualAddress + size)
                    return raw + (rva - virtualAddress);
            }

            return rva;
        }
    }
}
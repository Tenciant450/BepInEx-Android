using System;
using System.IO;

namespace BepInEx.AndroidShim
{
    public static class AndroidPaths
    {
        public static bool IsAndroid => Environment.GetEnvironmentVariable("BEPINEX_ANDROID") == "1";

        public static string Root
        {
            get
            {
                var root = Environment.GetEnvironmentVariable("BEPINEX_ROOT");
                if (!string.IsNullOrEmpty(root))
                    return root;
                return "/storage/emulated/0/.BepInEx";
            }
        }

        public static string LogPath => Path.Combine(Root, "android_loader.log");

        internal static void Log(string message)
        {
            try
            {
                Directory.CreateDirectory(Root);
                File.AppendAllText(LogPath, DateTime.Now.ToString("HH:mm:ss.fff ") + message + "\n");
            }
            catch
            {
                // Logging must never take the game down.
            }
        }
    }
}
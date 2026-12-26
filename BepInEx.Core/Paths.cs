using System.IO;
using System.Linq;
using System.Reflection;
using MonoMod.Utils;
using SemanticVersioning;

namespace BepInEx;

/// <summary>
///     Paths used by BepInEx
/// </summary>
public static class Paths
{
    // TODO: Why is this in Paths?
    /// <summary>
    ///    BepInEx version.
    /// </summary>
    public static Version BepInExVersion { get; } =
        Version.Parse(MetadataHelper.GetAttributes<AssemblyInformationalVersionAttribute>(typeof(Paths).Assembly)[0]
                                    .InformationalVersion);

    /// <summary>
    ///    BepInEx version without the build suffix.
    /// </summary>
    public static Version DisplayBepInExVersion { get; } =
        new(BepInExVersion.Major, BepInExVersion.Minor, BepInExVersion.Patch, BepInExVersion.PreRelease);

    /// <summary>
    ///     The path to the Managed folder that contains the main managed assemblies.
    /// </summary>
    public static string ManagedPath { get; private set; }

    /// <summary>
    ///     The path to the game data folder of the currently running Unity game.
    /// </summary>
    public static string GameDataPath { get; private set; }

    /// <summary>
    ///     The directory that the core BepInEx DLLs reside in.
    /// </summary>
    public static string BepInExAssemblyDirectory { get; private set; }

    /// <summary>
    ///     The path to the core BepInEx DLL.
    /// </summary>
    public static string BepInExAssemblyPath { get; private set; }

    /// <summary>
    ///     The path to the main BepInEx folder.
    /// </summary>
    public static string BepInExRootPath { get; private set; }

    /// <summary>
    ///     The path of the currently executing program BepInEx is encapsulated in.
    /// </summary>
    public static string ExecutablePath { get; private set; }

    /// <summary>
    ///     The directory that the currently executing process resides in.
    ///     <para>On OSX however, this is the parent directory of the game.app folder.</para>
    /// </summary>
    public static string GameRootPath { get; private set; }

    /// <summary>
    ///     The path to the config directory.
    /// </summary>
    public static string ConfigPath { get; private set; }

    /// <summary>
    ///     The path to the global BepInEx configuration file.
    /// </summary>
    public static string BepInExConfigPath { get; private set; }

    /// <summary>
    ///     The path to temporary cache files.
    /// </summary>
    public static string CachePath { get; private set; }

    /// <summary>
    ///     The path to the patcher plugin folder which resides in the BepInEx folder.
    /// </summary>
    public static string PatcherPluginPath { get; private set; }

    /// <summary>
    ///     The path to the plugin folder which resides in the BepInEx folder.
    ///     <para>
    ///         This is ONLY guaranteed to be set correctly when Chainloader has been initialized.
    ///     </para>
    /// </summary>
    public static string PluginPath { get; private set; }

    /// <summary>
    ///     The name of the currently executing process.
    /// </summary>
    public static string ProcessName { get; private set; }

    /// <summary>
    ///     List of directories from where Mono will search assemblies before assembly resolving is invoked.
    /// </summary>
    public static string[] DllSearchPaths { get; private set; }

    public static void SetExecutablePath(string executablePath,
                                         string bepinRootPath = null,
                                         string managedPath = null,
                                         bool gameDataRelativeToManaged = false,
                                         string[] dllSearchPath = null)
    {
        var isAndroid = System.Environment.GetEnvironmentVariable("BEPINEX_ANDROID") == "1";
        var androidRoot = System.Environment.GetEnvironmentVariable("BEPINEX_ROOT");
        var fallbackDirectory = Path.GetDirectoryName(typeof(Paths).Assembly.Location);
        if (string.IsNullOrEmpty(fallbackDirectory))
            fallbackDirectory = ".";
        if (isAndroid && string.IsNullOrEmpty(executablePath))
            executablePath = System.Environment.GetEnvironmentVariable("BEPINEX_GAME_ASSEMBLY_PATH") ??
                             Path.Combine(androidRoot ?? fallbackDirectory, "libil2cpp.so");

        ExecutablePath = executablePath;
        ProcessName = Path.GetFileNameWithoutExtension(executablePath);
        if (string.IsNullOrEmpty(ProcessName))
            ProcessName = isAndroid ? "libil2cpp" : "UnityPlayer";

        GameRootPath = PlatformHelper.Is(Platform.MacOS)
                           ? Utility.ParentDirectory(executablePath, 4)
                           : Path.GetDirectoryName(executablePath);
        if (string.IsNullOrEmpty(GameRootPath) && isAndroid)
            GameRootPath = androidRoot ?? fallbackDirectory;

        BepInExRootPath = bepinRootPath ?? androidRoot ?? Path.Combine(GameRootPath, "BepInEx");

        if (managedPath != null && gameDataRelativeToManaged)
        {
            GameDataPath = Path.GetDirectoryName(managedPath);
        }
        else
        {
            // According to some experiments, Unity checks whether globalgamemanagers/data.unity3d exists in the data folder before picking it.
            // 'ProcessName_Data' folder is checked first, then if that fails 'Data' folder is checked. If neither is valid, the player crashes.
            // A simple Directory.Exists check is accurate enough while being less likely to break in case these conditions change.
            var gameDataPath = Path.Combine(GameRootPath, $"{ProcessName}_Data");
            if (!Directory.Exists(gameDataPath))
                gameDataPath = Path.Combine(GameRootPath, "Data");
            GameDataPath = gameDataPath;
        }

        if (isAndroid)
        {
            // Android games keep their Unity data inside the APK, not next to libil2cpp.so.
            // Allow the loader to provide an explicit data directory; otherwise BepInEx's root
            // is used as a harmless placeholder so UnityInfo can still initialise from
            // BEPINEX_UNITY_VERSION.
            var androidDataPath = System.Environment.GetEnvironmentVariable("BEPINEX_GAME_DATA_PATH");
            if (!string.IsNullOrEmpty(androidDataPath) && Directory.Exists(androidDataPath))
                GameDataPath = androidDataPath;
            else if (string.IsNullOrEmpty(GameDataPath) || !Directory.Exists(GameDataPath))
                GameDataPath = BepInExRootPath;
        }

        if (string.IsNullOrEmpty(GameDataPath) || !Directory.Exists(GameDataPath))
            GameDataPath = null;

        ManagedPath = managedPath ?? (GameDataPath != null ? Path.Combine(GameDataPath, "Managed") : null);
        ConfigPath = Path.Combine(BepInExRootPath, "config");
        BepInExConfigPath = Path.Combine(ConfigPath, "BepInEx.cfg");
        PluginPath = Path.Combine(BepInExRootPath, "plugins");
        PatcherPluginPath = Path.Combine(BepInExRootPath, "patchers");
        BepInExAssemblyDirectory = Path.Combine(BepInExRootPath, "core");
        BepInExAssemblyPath = Path.Combine(BepInExAssemblyDirectory,
                                           $"{Assembly.GetExecutingAssembly().GetName().Name}.dll");
        CachePath = Path.Combine(BepInExRootPath, "cache");
        DllSearchPaths = (dllSearchPath ?? new string[0]).Concat(new[] { ManagedPath }).Where(p => p != null).Distinct().ToArray();
    }

    internal static void SetPluginPath(string pluginPath) =>
        PluginPath = Utility.CombinePaths(BepInExRootPath, pluginPath);
}

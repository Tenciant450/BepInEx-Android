# BepInEx Android (arm64 / Unity IL2CPP)

This branch adds a native Android arm64 loader and CoreCLR host to the official
`BepInEx/BepInEx` source tree. It is a standalone Android port, not based on
BepInEx.Android / AmongUs-BepInEx-Android.

## Components

| Path | Purpose |
| --- | --- |
| `Runtimes/Android/Loader` | Native `libmain.so` (arm64-v8a), built with the Android NDK. Hooks `il2cpp_init` through Dobby, resolves the BepInEx root, extracts `assets/bepinex.tar.gz` on first run, hosts `libcoreclr.so` and calls `Doorstop.Entrypoint.Start`. |
| `Runtimes/Android/BepInEx.AndroidShim` | `AndroidPaths`, `PluginFixer` (patches pure-IL plugin PE machines to ARM64) and `Arm64Hooks` (locates Il2CppInterop hook targets on arm64). |
| `Runtimes/Android/Il2CppInteropPatcher` | Post-build Mono.Cecil patcher for `Il2CppInterop.Runtime.dll`: redirects four native hook targets to `Arm64Hooks`, replaces `GameAssembly` with `libil2cpp.so`, and skips hooks that cannot run under Android. |

The managed BepInEx projects have Android branches in:
`BepInEx.Core/Paths.cs`, `BepInEx.Preloader.Core/PlatformUtils.cs`,
`Runtimes/Unity/BepInEx.Unity.Common/UnityInfo.cs`, and
`Runtimes/Unity/BepInEx.Unity.IL2CPP/*`.

## Build

Prerequisites: .NET 8 SDK, Android NDK r26d, Git.

```powershell
dotnet build BepInEx.sln -c Release
dotnet build Runtimes/Android/BepInEx.AndroidShim/BepInEx.AndroidShim.csproj -c Release
dotnet build Runtimes/Android/Il2CppInteropPatcher/Il2CppInteropPatcher.csproj -c Release

$ndk = "$env:ANDROID_NDK_HOME\ndk-build.cmd"   # or path to ndk-build.cmd
Push-Location Runtimes/Android/Loader
& $ndk NDK_PROJECT_PATH=. APP_BUILD_SCRIPT=Android.mk NDK_APPLICATION_MK=Application.mk
Pop-Location
```

Outputs:

- Managed BepInEx core: `bin/Unity.IL2CPP/`
- Patcher: `Runtimes/Android/Il2CppInteropPatcher/bin/Release/net8.0/Il2CppInteropPatcher.exe`
- Native loader: `Runtimes/Android/Loader/libs/arm64-v8a/libmain.so`

Run the patcher on the built managed output (keep the `.unpatched` backup out of
the final zip):

```powershell
Il2CppInteropPatcher.exe --dir <staging>/core
```

## Runtime layout

CoreCLR on Android needs a JIT-capable CoreCLR runtime. Official
`Microsoft.NETCore.App.Runtime.linux-bionic-arm64` **11.0.x** contains
`libcoreclr.so`, `libclrjit.so`, `libmscordaccore.so` and the matching managed
runtime. (The .NET 8 `linux-bionic-arm64` package is Mono-based and has no
`libclrjit.so`.)

Expected `<BepInEx root>` (the loader picks `/storage/emulated/0/.BepInEx`,
`Android/data/<package>/files/.BepInEx` or app-private `files/BepInEx`):

```
core/           BepInEx managed assemblies, including patched Il2CppInterop.Runtime.dll
                and BepInEx.AndroidShim.dll
dotnet/         runtime pack lib/net11.0/*.dll (System.Private.CoreLib.dll included)
clr/            libcoreclr.so, libclrjit.so, libmscordaccore.so, libSystem.*.native .so
                and System.Private.CoreLib.dll (fallback if not present in APK lib/)
interop/        game-specific interop assemblies generated on a PC with Il2CppInterop/Cpp2IL
plugins/        user plugins
patchers/       user patchers
bepinex_env     optional KEY=VALUE overrides (e.g. BEPINEX_UNITY_VERSION=2022.3.62f3)
```

Package `core/`, `dotnet/` and `clr/` into `assets/bepinex.tar.gz` with top-level
`BepInEx/` (the loader strips the prefix while extracting), and put `libmain.so`
plus Dobby's `libdobby.so` in the APK's `lib/arm64-v8a/`. The loader copies
`clr/*.so` into the app-private `files/clr` directory at boot; they can also be
shipped directly in the APK's native library directory.

## Runtime behavior

- Root marker `.bepx_version` forces re-extraction after an APK update. User
  `plugins/` and `config/` files are not deleted. Create `.no_payload_extract`
  in the root to disable extraction for a manual install.
- `BEPINEX_UNITY_VERSION` defaults to `2022.3.62f3`; override through
  `bepinex_env`.
- `DOTNET_EnableWriteXorExecute=0` and `MONOMOD_DMD_TYPE=cecil` are set
  automatically for Android CoreCLR.
- Logs: `<BepInEx root>/boot.log` and logcat tag `BepInExLoader` / `BepInEx`.
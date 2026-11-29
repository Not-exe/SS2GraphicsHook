# SS2GraphicsHook

Direct3D 11 graphics hook (`dxgi.dll`) for **System Shock 2: 25th Anniversary Remaster** . It adds real-time  character and prop shadows, water refraction, lightmap smoothing, and other visual enhancements, with built-in **AMD FSR 3.1** (plus FSR 2.2 fallback) and optional **NVIDIA DLSS** temporal upscaling. Press **F11** in-game to open the live settings menu.  Goal was to get the game to look similar to the opening cutscene the anniversary remaster has.

## Requirements

- The Windows PC version of **System Shock 2: 25th Anniversary Remaster**.
- Windows 10 or 11 (x64) with a Direct3D 11-capable GPU and current drivers.
- [Microsoft Visual C++ v14 Redistributable (x64)](https://aka.ms/vc14/vc_redist.x64.exe).
  Run the installer and select Install (or Repair if needed). Visual Studio and C++ Build Tools are only required if building from source.
- **FSR 3.1** is built into `dxgi.dll` and selected by default—no separate vendor DLL is required.
- Optional **NVIDIA DLSS** requires a compatible NVIDIA RTX GPU and a user-supplied `nvngx_dlss.dll`.

## Install and update

1. Close the game. Back up any existing `dxgi.dll` and `SS2DLSS.ini` from your game folder to a safe location outside that folder.
2. Extract the release package into the folder containing the game executable (typically `Steam\steamapps\common\System Shock 2 Remastered`).
3. Keep the included documentation and license files with the mod.
4. Launch the game and press **F11** to adjust settings.

On an update, back up your existing `SS2DLSS.ini` before replacing it with the release defaults ([SS2GraphicsHook/SS2DLSS.ini](SS2GraphicsHook/SS2DLSS.ini)). If no INI is present at launch, the hook generates a compact fallback INI. It is recommended to delete the SS2ShaderCache folder in your game directory when updating the version.

> **No NVIDIA runtime DLLs are included in this repository or its releases.**
> For optional ordinary DLSS, download `nvngx_dlss.dll` from the [official NVIDIA DLSS SDK](https://github.com/NVIDIA/DLSS/releases) (Windows x64 `rel` runtime) and place it beside `dxgi.dll`, then switch to DLSS in **F11**. If DLSS cannot initialize, the hook automatically falls back to FSR.
> Note: `nvngx_dlss.dll` and the experimental DLSS 5 runtime `nvngx_dlssnr.dll` are separate components.

Other graphics injectors may also use `dxgi.dll`. Automatic chaining with other `dxgi.dll` injectors is not provided.

## Defaults and controls

Defaults use **FSR 3.1 Quality** with automatic negative mip-LOD bias and 16× anisotropic filtering, automatic output-resolution detection, Catmull-Rom lightmap filtering, dynamic light specular & corridor sheen, and no fixed frame cap. DLSS 5, diagnostic logs, water-surface logging, and capture modes default to off.

Water uses shared translucency-layer colour/depth capture (`[Water] SharedCapture=1`) by default, reusing `TranslucentLayer`'s surface colour and depth targets to avoid redundant water draw replays. Levels with no water cells bypass water capture and refraction automatically. Set `SharedCapture=0` to fall back to independent capture if needed.

**F11** changes save immediately to `SS2DLSS.ini`. Most settings—including upscaling `Backend`, `Mode`, `DLSS model`, texture filtering, and corridor specular—apply live without restarting; items marked `*` require a restart. Direct INI edits are best made with the game closed.

| Key | Action |
| --- | --- |
| **Up / Down** | Select a setting |
| **Left / Right** | Change value (hold **Shift** for larger steps) |
| **Enter / Space** | Toggle or cycle a setting |
| **Page Up / Page Down** | Jump between sections |
| **Backspace / Delete** | Restore selected setting's default |
| **F11 / Escape** | Close menu |

`NativeAA` uses full-resolution temporal antialiasing. `Native` bypasses upscaling and DLSS 5 while keeping the hook's lighting and effects active (it does not disable the entire mod).

## Features

| Feature | INI section |
| --- | --- |
| Live-switchable DLSS / FSR 3.1, with FSR 2.2 fallback | `[Upscaling]`, `[DLSS]` |
| Automatic mip-LOD bias and 16× anisotropic filtering | `[Upscaling]` |
| Frame limit, VSync and variable refresh (VRR) | `[Display]` |
| Character, corpse and prop shadows | `[ActorShadows]` |
| Short screen-space item shadows | `[ItemShadows]` |
| Muzzle-flash lighting and shadows | `[MuzzleFlashShadows]` |
| Dynamic light specular and subtle corridor sheen | `[CorridorSpecular]` |
| Baked lightmap smoothing (Catmull-Rom / cubic) | `[Lightmaps]` |
| Organic-level wet surfaces and coloured AO | `[WetSurfaces]`, `[ColouredAO]` |
| Water refraction, reflection and underwater effects | `[Water]` |
| Volumetric smoke | `[Smoke]` |
| Shadows beneath fog and glass | `[Translucency]` |
| Character motion blur and motion vectors | `[MotionBlur]` |
| Debanding | `[Debanding]` |
| Controller-scan stutter workaround | `[Input]` |
| Experimental bounce lighting | `[ScreenSpaceGI]` |
| Experimental volumetric light and world shadows | `[VolumetricLight]` |
| Optional experimental DLSS 5 neural rendering | `[NeuralRendering]` |

Advanced tuning keys remain available in [SS2GraphicsHook/SS2DLSS.ini](SS2GraphicsHook/SS2DLSS.ini) even when omitted from the F11 overlay.

## Optional experimental DLSS 5

DLSS 5 neural rendering is **disabled by default**, and its F11 section stays hidden unless `nvngx_dlssnr.dll` is present beside `dxgi.dll`. Detection refreshes whenever F11 opens; adding the file does not enable the effect automatically.

- Target hardware: **NVIDIA RTX 50 Series** with a compatible user-supplied runtime (such as 310.8.0.0 or NVIDIA-signed 310.9.16.0 from [NVIDIA's official RTX Remix releases](https://github.com/NVIDIAGameWorks/rtx-remix/releases)).
- Runs at output resolution after DLSS/FSR temporal reconstruction and before the weapon layer, KEX post-processing, and HUD. `Native` mode bypasses this stage.
- This is a community integration adapted from [dlssnr-studio](https://github.com/kks3800/dlssnr-studio), not an official public DLSS 5 SDK integration. Initialization or evaluation errors disable it for the session while preserving ordinary upscaling.
- It is very performance heavy, taking a rtx 5070 from 120 fps  down to 40 fps.

## Building from source

### Prerequisites

- **Visual Studio 2022** with the **Desktop development with C++** workload (`v143` x64 toolset, C++17, Windows 10/11 SDK).
- **CMake** on your `PATH` (for building the bundled AMD FSR 2 DX11 static libraries).
- **NVIDIA DLSS SDK 310.9.1** (not committed to this repository; download from [NVIDIA/DLSS releases](https://github.com/NVIDIA/DLSS/releases)).

### Build steps

1. Clone the repository:
   ```powershell
   git clone https://github.com/dupertba/SS2Graphics.git
   cd SS2Graphics
   ```
2. Extract the NVIDIA DLSS **310.9.1** SDK into `SS2GraphicsHook\DLSS-310.9.1\` so that:
   - `SS2GraphicsHook\DLSS-310.9.1\include\nvsdk_ngx.h` exists
   - `SS2GraphicsHook\DLSS-310.9.1\lib\Windows_x86_64\x64\nvsdk_ngx_d.lib` exists
3. Build the FSR 2 DX11 libraries once (dynamic CRT `/MD` is the default and matches the hook):
   ```powershell
   cd SS2GraphicsHook
   .\BuildFSR2.cmd Release
   ```
   *(FSR 3.1 shaders are embedded in `SS2GraphicsHook/third_party/FSR3/ffx_fsr3upscaler_shaders.inl` and need no separate build.)*
4. Open [SS2GraphicsHook.sln](SS2GraphicsHook.sln) in Visual Studio 2022 and build **Release | x64** (or **Debug | x64**), or run MSBuild from a Developer PowerShell:
   ```powershell
   msbuild ..\SS2GraphicsHook.sln /p:Configuration=Release /p:Platform=x64 /m
   ```
5. The built proxy DLL is output to `x64\Release\dxgi.dll`. Copy `dxgi.dll`, `SS2GraphicsHook\SS2DLSS.ini`, and the notice/license files into your game directory.

### Code layout

- `SS2GraphicsHook/ContextHook.cpp` & `SS2GraphicsHook/ContextHook/*.inl` — D3D11 rendering hooks, shadows, water, lightmap/specular shader rebuilds, texture filtering, and post-processing.
- `SS2GraphicsHook/SS2NGXDLSSBridge.cpp` — DLSS / FSR 3.1 / FSR 2.2 upscaler selection and live hot-swapping.
- `SS2GraphicsHook/SS2FSR2Backend.cpp` & `SS2GraphicsHook/SS2FSR3Upscaler.inl` — AMD FSR 2.2 DX11 and FSR 3.1 DX11 backends.
- `SS2GraphicsHook/SS2NeuralRendering.cpp` — Optional D3D11/D3D12 neural rendering bridge (adapted from [dlssnr-studio](https://github.com/kks3800/dlssnr-studio)).
- `SS2GraphicsHook/SettingsOverlay.h` — In-game F11 overlay.
- `SS2GraphicsHook/ActorMeshProfiles.h` — Creature and prop shadow profiles.

## Troubleshooting and known limitations

- **Missing `MSVCP140.dll` / `VCRUNTIME140*.dll`**: install or repair the x64 Visual C++ Redistributable linked above.
- **F11 menu does not appear**: verify `dxgi.dll` is next to the game executable and check for conflicting `dxgi.dll` injectors.
- **FSR 3.1 first launch**: shaders compile and cache into `SS2ShaderCache` on first use, so the initial load can take slightly longer.
- **Diagnostics**: logs are off by default. Set `[Logging] SS2GraphicsHook=1` in `SS2DLSS.ini` to generate `SS2GraphicsHook.log` (`HitchLog=1` → `SS2Hitch.log`, `GpuProfile=1` → `SS2GpuProfile.log`), reproduce the issue, and turn logging back off afterwards.
- **Isolating hook vs base game**: close the game and temporarily move `dxgi.dll` out of the game folder to compare.
- **Shadows disappearing when character is offscreen, I havn't figured out a way to track the character's pose and movement offscreen

## Uninstall

Close the game, delete this mod's `dxgi.dll`, and restore any original `dxgi.dll` you backed up. Remove `SS2DLSS.ini`, generated `.log` / capture files, and `SS2ShaderCache` if no longer needed.

## Contributing

Contributions, bug reports, and new creature/prop shadow profiles are welcome—see [CONTRIBUTING.md](CONTRIBUTING.md) for setup, capture workflows, and PR guidelines.

## License and third-party components

- Original SS2GraphicsHook source code is licensed under the **MIT License** — see [LICENSE.txt](LICENSE.txt).
- Third-party components (AMD FidelityFX FSR 2 & FSR 3.1, NVIDIA NGX SDK integration, and `dlssnr-studio` reference helpers) remain under their respective licenses — see:
  - [SS2GraphicsHook/THIRD_PARTY_NOTICES.txt](SS2GraphicsHook/THIRD_PARTY_NOTICES.txt)
  - [SS2GraphicsHook/NVIDIA_RTX_SDK_LICENSE.txt](SS2GraphicsHook/NVIDIA_RTX_SDK_LICENSE.txt)
  - [SS2GraphicsHook/DLSSNR_REFERENCE_LICENSE.txt](SS2GraphicsHook/DLSSNR_REFERENCE_LICENSE.txt)

This project is not affiliated with or endorsed by Nightdive Studios, the System Shock rights holders, AMD, or NVIDIA.

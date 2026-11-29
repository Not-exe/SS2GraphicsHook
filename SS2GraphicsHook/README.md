# SS2GraphicsHook

Graphics hook for **System Shock 2: 25th Anniversary Remaster** (KEX engine),
Windows x64. It adds lighting, shadows and other effects, with optional DLSS
or built-in FSR temporal upscaling. Press **F11** for the settings menu.

## Requirements

- The Windows PC version of System Shock 2: 25th Anniversary Remaster.
- Windows 10 or 11, x64, with a Direct3D 11-capable GPU and current drivers.
- [Microsoft Visual C++ v14 Redistributable (x64)](https://aka.ms/vc14/vc_redist.x64.exe).
  Run the installer and select Install, or Repair if needed. Restart if prompted.
  Visual Studio and C++ Build Tools are not needed to play.
- FSR 3.1 is built into the hook and selected by default. It does not require
  a separate vendor runtime DLL. DLSS requires a compatible NVIDIA RTX GPU
  and a user-supplied `nvngx_dlss.dll`.

## Install and update

1. Close the game. Back up any existing `dxgi.dll` and `SS2DLSS.ini` in its
   installation folder outside that folder.
2. Extract this release into the folder containing the game's executable,
   normally `Steam\steamapps\common\System Shock 2 Remastered`.
3. Keep the included documentation and license files with the mod.
4. Launch the game yourself and press **F11** to adjust settings.

On an update, keep a copy of your old INI before using the supplied defaults.
The supplied `SS2DLSS.ini` is the complete release configuration; generating
an INI when none exists produces a shorter file with built-in fallbacks.

This package contains **no NVIDIA runtime DLLs**. For optional ordinary DLSS,
obtain `nvngx_dlss.dll` from the [official NVIDIA DLSS SDK](https://github.com/NVIDIA/DLSS/releases)
and place its Windows x64 release runtime beside `dxgi.dll`. Select DLSS in
F11. If DLSS cannot initialize, the hook attempts to use FSR instead.
`nvngx_dlss.dll` and the DLSS 5 file `nvngx_dlssnr.dll` are different components.

Other graphics injectors may also use `dxgi.dll`. Do not overwrite one without
backing it up; automatic chaining with other injectors is not provided.

## Defaults and controls

The release defaults use **FSR 3.1 Quality** with automatic negative mip-LOD
bias and 16× anisotropic filtering, automatic output-resolution selection, and
no fixed frame cap. DLSS 5, diagnostic logs, water-surface logging and capture
modes default to off. See the INI for individual effect settings and
explanations.

Water uses shared translucency-layer colour/depth capture (`[Water] SharedCapture=1`)
by default, reusing `TranslucentLayer`'s surface colour and depth targets to
avoid redundant water draw replays. Levels with no water cells bypass water
capture and refraction automatically. Set `SharedCapture=0` to fall back to
independent water colour/depth capture if needed.

F11 changes save immediately to `SS2DLSS.ini`. Most settings—including
upscaling `Backend`, `Mode`, `DLSS model`, texture filtering, and corridor
specular—apply live without restarting; items marked `*` require a restart.
Direct INI edits are best made with the game closed.

- **Up/Down:** select a setting.
- **Left/Right:** change it; hold Shift for larger steps.
- **Enter/Space:** toggle or cycle a setting.
- **Page Up/Page Down:** jump between sections.
- **Backspace/Delete:** restore the selected setting's default.
- **F11/Escape:** close the menu.

`NativeAA` uses full-resolution temporal antialiasing. `Native` bypasses
upscaling and DLSS 5 while keeping the hook's lighting/effects active; it
is not a way to disable the entire mod.

## Features

| Feature | INI section |
| --- | --- |
| Live-switchable DLSS / FSR 3.1, with FSR 2.2 fallback | `[Upscaling]`, `[DLSS]` |
| Automatic mip-LOD bias and 16× anisotropic filtering | `[Upscaling]` |
| Frame limit, VSync and variable refresh | `[Display]` |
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

Advanced settings remain available in the INI even when omitted from F11.

## Optional experimental DLSS 5

DLSS 5 is **disabled by default**. Its entire F11 section is hidden unless
`nvngx_dlssnr.dll` exists beside the hook. Detection refreshes whenever the
menu opens; adding the file does not automatically enable the effect.

Supply your own compatible NVIDIA runtime. The RTX 50 Series is the target
hardware for this integration. The original 310.8.0.0 runtime and the newer
NVIDIA-signed 310.9.16.0 runtime use the interface expected by the bridge;
results and compatibility still depend on the runtime and driver combination.
This release includes neither file and does not fetch one automatically.
NVIDIA's [official RTX Remix releases](https://github.com/NVIDIAGameWorks/rtx-remix/releases)
are a source of NVIDIA-distributed neural-rendering runtimes.

Enable DLSS 5 in F11 and adjust Intensity from 0 to 1 in steps of 0.05. Changes
save immediately and reset neural history on the next world frame. Set
Enabled to Off to disable it. It operates after either DLSS or FSR temporal
reconstruction, before the weapon layer, KEX post-processing and HUD. Neural
output uses a separate presentation texture to preserve the upscaler output.
Native mode bypasses this stage.

This is a community integration rather than a public DLSS 5 SDK integration.
It processes at output resolution and can have a substantial performance
cost, especially at 4K. Intensity controls appearance, not processing
resolution. Initialization or evaluation errors disable it for that session
and preserve ordinary upscaling; restart after correcting the cause. A fault
inside the vendor runtime may still crash the game.

## Troubleshooting and known limitations

- If the hook fails to load or Windows reports missing `MSVCP140.dll` or
  `VCRUNTIME140*.dll`, install/repair the x64 Visual C++ Redistributable above.
- If the menu is missing, confirm `dxgi.dll` is beside the actual game
  executable and check for another injector using the same filename.
- Experimental lighting and DLSS 5 can cause artifacts or reduce performance.
  Disable the relevant feature before reporting a problem.
- Alien-growth edges can flicker in some scenes. This has also been reproduced
  with the hook completely disabled; not every occurrence originates in the mod.
- To distinguish a base-game issue from a hook issue, close the game and
  temporarily move the mod's `dxgi.dll` out of the game folder before testing.

Logs are off by default. To diagnose a problem, set
`[Logging] SS2GraphicsHook=1` in the INI, reproduce it and include
`SS2GraphicsHook.log`, your INI, GPU/driver details and reproduction steps.
`HitchLog=1` records stutters in `SS2Hitch.log`; `GpuProfile=1` writes stage
GPU timings to `SS2GpuProfile.log`. `[Water] LogSurfaces=1` adds water-detection
surface diagnostics only when the main hook log is enabled. Turn diagnostic
options off after testing.

FSR 3.1 compiles and caches shaders on first use in `SS2ShaderCache`; initial
use can take longer than subsequent launches. Resizing, fullscreen changes,
save/load and interactions with other mods should be tested on your setup.

## Uninstall

Close the game, remove this mod's `dxgi.dll`, and restore any original DLL you
backed up before installation. Remove `SS2DLSS.ini` and the included documents
if no longer needed. Generated hook logs, captures and `SS2ShaderCache` may
also be removed. Do not remove files belonging to the base game or other mods.
User-supplied NVIDIA runtimes are separate from this package.

## Building from source

Use Visual Studio 2022, the v143 x64 toolset, C++17 and the Windows SDK selected
by the project (`Debug|x64` or `Release|x64`). The project uses relative
`$(ProjectDir)` paths and expects the NVIDIA DLSS 310.9.1 SDK (downloaded from
https://github.com/NVIDIA/DLSS/releases) extracted into `DLSS-310.9.1\` beside
`SS2GraphicsHook.vcxproj`, plus the FSR 2 DX11 library.

Build FSR 2 first with `BuildFSR2.cmd Release`; append `MT` only if selecting
the static CRT. The current hook uses the dynamic CRT (/MD). FSR 3.1 shaders
are embedded in `third_party/FSR3/ffx_fsr3upscaler_shaders.inl` and need no
separate library build. The packaged Release x64 DLL has linker debug symbols
disabled; symbols and development artifacts are not part of this package.

`ContextHook.cpp` and `ContextHook/*.inl` own the rendering hooks and effects.
`SS2NGXDLSSBridge.cpp` selects DLSS/FSR; `SS2NeuralRendering.cpp` implements the
optional D3D11/D3D12 neural bridge; `SettingsOverlay.h` implements F11.
The bridge's runtime interface and import helper are adapted from
[dlssnr-studio](https://github.com/kks3800/dlssnr-studio).

## Adding a creature to the character shadows

1. Set `[CreatureCapture] Enabled=1` in `SS2DLSS.ini` (it is not in the F11
   menu). Meshes without a shadow yet are coloured.
2. With only the new creature in view, step through the candidates with
   F6 / Shift+F6 (Ctrl+F6 for all) until the creature turns magenta.
3. `SS2CreatureCapture.txt` beside the INI now has that creature's draws and
   a profile block. Add it to `ActorMeshProfiles.h` and rebuild.

To catalogue world props (beds, crates, chairs) for `PropCasters=1`, where
only catalogued props cast, use "Prop catalogue capture" in the F11 menu:
turn on Prop capture mode, aim at the object and press F8 (F6 steps through
the others), then F7. Each capture is written to its own
`SS2PropCapture_NNN.txt` beside the INI, with `p.prop = true;`; paste the
block under "Props" in `ActorMeshProfiles.h`.
Catalogue only complete, free-standing objects; pieces of larger fixtures
(wall pipes, junction boxes, frames) are better left without a shadow.


## Third-party components

See `THIRD_PARTY_NOTICES.txt`, `NVIDIA_RTX_SDK_LICENSE.txt` and
`DLSSNR_REFERENCE_LICENSE.txt`. NVIDIA runtime DLLs are not included.
This mod is not affiliated with or endorsed by Nightdive Studios, the System
Shock rights holders, AMD or NVIDIA.


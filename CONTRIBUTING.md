# Contributing to SS2GraphicsHook

Thanks for your interest in contributing to **SS2GraphicsHook**!

## Development setup

1. Install **Visual Studio 2022** with the **Desktop development with C++** workload (`v143` x64 toolset, Windows 10/11 SDK) and **CMake**.
2. Download the **NVIDIA DLSS 310.9.1 SDK** from [NVIDIA/DLSS releases](https://github.com/NVIDIA/DLSS/releases) and extract it to:
   ```
   SS2GraphicsHook/DLSS-310.9.1/
   ```
   So that `include/nvsdk_ngx.h` and `lib/Windows_x86_64/x64/nvsdk_ngx_d.lib` exist at those paths.
   *(Do not commit any files from `DLSS-310.9.1/` or NVIDIA runtime DLLs; they are gitignored.)*
3. Build the FSR 2 DX11 static libraries once:
   ```powershell
   cd SS2GraphicsHook
   .\BuildFSR2.cmd Release
   ```
   Use `.\BuildFSR2.cmd Debug` as well if you plan to build the `Debug|x64` configuration.
4. Build `SS2GraphicsHook.sln` for **Release | x64** (or **Debug | x64**).

## Adding creature and prop shadow profiles

### Creatures
1. Set `[CreatureCapture] Enabled=1` in `SS2DLSS.ini` (not exposed in F11). Candidate meshes without a shadow profile yet are tinted.
2. With only the target creature in view, cycle candidates with **F6** / **Shift+F6** (**Ctrl+F6** for all) until the creature turns magenta.
3. `SS2CreatureCapture.txt` beside `SS2DLSS.ini` will contain its draws and a profile block. Add that profile to `SS2GraphicsHook/ActorMeshProfiles.h` and rebuild.

### World props (`PropCasters=1`)
1. Enable **Prop catalogue capture** in F11 (or `[PropCapture] Enabled=1`).
2. Aim at a complete, free-standing prop (bed, crate, chair, desk, etc.) and press **F8** (**F6** cycles other candidates), then press **F7** to save.
3. Each capture writes `SS2PropCapture_NNN.txt` beside `SS2DLSS.ini` with `p.prop = true;`. Paste the block under the Props section of `SS2GraphicsHook/ActorMeshProfiles.h` (or add the model name to `[PropModels]` in `SS2DLSS.ini`).
4. Avoid cataloguing small partial wall fixtures (pipes, conduits, junction boxes, decals).

## Pull request guidelines

- Keep PRs focused and verify that **Release | x64** builds cleanly with zero errors.
- If you modify HLSL shaders embedded in `.h` or `.inl` files, verify them with `fxc.exe /Ges` as well as in-game.
- If you add or change any INI keys or defaults, keep `SS2GraphicsHook/SS2DLSS.ini`, `SS2GraphicsHook/SS2NGXDLSSBridge.cpp` (`kDefaultIni`), `SS2GraphicsHook/SettingsOverlay.h`, and both `README.md` files in sync.
- Never include proprietary vendor DLLs (`nvngx_dlss*.dll`), NVIDIA SDK files, build outputs (`x64/`, `build-ss2/`), or game assets in commits.
- By submitting a pull request, you agree that your original contributions are licensed under the project's [MIT License](LICENSE.txt).

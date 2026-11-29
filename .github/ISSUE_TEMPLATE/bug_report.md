---
name: Bug report
about: Report a visual glitch, crash, or performance issue
title: "[Bug]: "
labels: bug
---

## Summary
A clear description of the problem.

## Environment
- **GPU & Driver version:** (e.g. RTX 4080, Driver 572.xx / RX 7900 XTX, Adrenalin 25.x)
- **OS:** (e.g. Windows 11 24H2)
- **Resolution & Display mode:** (e.g. 2560x1440 Borderless, VRR on/off)
- **Upscaler Backend & Mode:** (e.g. FSR3 Quality, DLSS Balanced, Native)
- **Other mods / injectors installed:** (e.g. SCP, texture packs, ReShade, Special K)

## Reproduction steps
1. Load level / save:
2. Settings enabled:
3. Steps to see the issue:

## Verification
- [ ] Tested with experimental features (`ScreenSpaceGI`, `VolumetricLight`, `NeuralRendering`) turned off.
- [ ] Confirmed issue does not happen when `dxgi.dll` is temporarily removed from the game folder.

## Logs & Config
Please attach (drag & drop):
- Your `SS2DLSS.ini`
- `SS2GraphicsHook.log` (set `[Logging] SS2GraphicsHook=1`, reproduce once, then turn back off)
- Screenshots or short clip if visual

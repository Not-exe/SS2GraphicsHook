#pragma once
#include <Windows.h>
#include <commctrl.h>
#include <d3d11.h>
#include <dxgi.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")

// In-game settings menu (F11). Drawn over the finished frame at Present.
// Every change is written to SS2DLSS.ini at once and the hook's feature
// settings are reloaded, so most changes show on the next frame; the few
// that are only read at startup are marked with * and apply after restart.
//
// Keys while open: Up/Down select, Left/Right change (Shift = 10x),
// Enter/Space toggle, PageUp/PageDown jump between sections,
// Backspace/Delete restore the default, F11/Escape close.
// Keyboard input to the game is held back while the menu is open.
namespace SettingsOverlay
{
using CompileFn = bool (*)(ID3D11Device*, const char*, const char*,
    const char*, const char*, const D3D_SHADER_MACRO*, ID3DBlob**);
using ExecuteFn = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*,
    ID3D11CommandList*, BOOL);
using ReloadFn = void (*)();

enum class Kind { Header, Bool, BoolText, Int, Float, Choice };
struct Item
{
    Kind kind;
    const wchar_t* section;
    const wchar_t* key;
    const char* label;
    float lo, hi, step, def;
    const char* const* names;      // Choice: shown
    const wchar_t* const* values;  // Choice: written to the INI
    int count;
    bool restart;
    const char* help;
};

static const char* const kModeNames[] = { "DLAA (native AA)", "Quality",
    "Balanced", "Performance", "Ultra Performance", "Off (native)" };
static const wchar_t* const kModeValues[] = { L"NativeAA", L"Quality",
    L"Balanced", L"Performance", L"UltraPerformance", L"Native" };
static const char* const kBackendNames[] = { "DLSS", "FSR 3.1", "FSR 2.2" };
static const char* const kVSyncNames[] = { "Auto", "On", "Off" };
static const wchar_t* const kVSyncValues[] = { L"0", L"1", L"2" };
static const char* const kAnisoNames[] = { "Game", "2x", "4x", "8x", "16x" };
static const wchar_t* const kAnisoValues[] = { L"0", L"2", L"4", L"8", L"16" };
static const wchar_t* const kBackendValues[] = { L"DLSS", L"FSR3", L"FSR2" };
static const char* const kPresetNames[] = { "Default", "F (CNN, fastest)",
    "J", "K", "L", "M" };
static const char* const kGIQualityNames[] = { "Custom", "High",
    "Performance" };
static const wchar_t* const kGIQualityValues[] = { L"Custom", L"High",
    L"Performance" };
static const wchar_t* const kPresetValues[] = { L"Default", L"F", L"J", L"K",
    L"L", L"M" };
static const char* const kMapNames[] = { "256", "512", "1024", "2048" };
static const wchar_t* const kMapValues[] = { L"256", L"512", L"1024", L"2048" };
static const char* const kRoomNames[] = { "256", "512", "1024" };
static const wchar_t* const kRoomValues[] = { L"256", L"512", L"1024" };
static const char* const kOcclusionNames[] = { "Screen-space", "Light-space" };
static const char* const kPropModeNames[] = { "Off", "Catalogued", "All props" };
static const wchar_t* const kPropModeValues[] = { L"0", L"1", L"2" };
static const wchar_t* const kOcclusionValues[] = { L"0", L"1" };
static const char* const kShadowDebugNames[] = { "Off", "Character IDs",
    "Shadows only", "Depth edges", "Floor test", "Wall test (red)",
    "Smooth normals" };
static const wchar_t* const kShadowDebugValues[] = { L"0", L"1", L"2", L"3",
    L"4", L"5", L"6" };

#define SO_HEADER(label) { Kind::Header, nullptr, nullptr, label, 0, 0, 0, 0, \
    nullptr, nullptr, 0, false, nullptr }
#define SO_BOOL(sec, key, label, def, restart, help) { Kind::Bool, sec, key, \
    label, 0, 1, 1, def, nullptr, nullptr, 0, restart, help }
#define SO_BOOLTEXT(sec, key, label, def, restart, help) { Kind::BoolText, sec, \
    key, label, 0, 1, 1, def, nullptr, nullptr, 0, restart, help }
#define SO_INT(sec, key, label, lo, hi, step, def, restart, help) { Kind::Int, \
    sec, key, label, lo, hi, step, def, nullptr, nullptr, 0, restart, help }
#define SO_FLOAT(sec, key, label, lo, hi, step, def, help) { Kind::Float, sec, \
    key, label, lo, hi, step, def, nullptr, nullptr, 0, false, help }
#define SO_CHOICE(sec, key, label, names, values, def, restart, help) { \
    Kind::Choice, sec, key, label, 0, 0, 0, def, names, values, \
    int(sizeof(names) / sizeof(names[0])), restart, help }

// Advanced options omitted here remain configurable in SS2DLSS.ini;
// menu visibility does not change feature defaults or config loading.
static const Item kItems[] = {
    SO_HEADER("Upscaling"),
    SO_CHOICE(L"Upscaling", L"Backend", "Upscaler", kBackendNames,
        kBackendValues, 1, false, "DLSS needs an RTX card; FSR runs on any DX11 GPU."),
    SO_CHOICE(L"Upscaling", L"Mode", "Mode", kModeNames, kModeValues, 1, false,
        "Lower modes render fewer pixels: faster, softer. Applies live."),
    SO_CHOICE(L"DLSS", L"RenderPreset", "DLSS model", kPresetNames,
        kPresetValues, 0, false, "F is the cheapest model; K the cheapest transformer."),
    SO_BOOL(L"DLSS.Features", L"NativeDepthReconstruct",
        "Depth reconstruction (faster)", 0, true,
        "Skips drawing the world twice for the game's SSAO."),
    SO_BOOL(L"Upscaling", L"AutoMipBias", "Auto texture mip bias", 1, false,
        "Shifts mip-LOD bias for DLSS/FSR render scale so textures stay crisp."),
    SO_FLOAT(L"Upscaling", L"MipBiasOffset", "Mip bias tweak", -1.5f, 1.0f,
        0.1f, 0.0f, "Extra mip-LOD bias on top of auto (negative = sharper)."),
    SO_CHOICE(L"Upscaling", L"AnisotropicFiltering", "Anisotropic filtering",
        kAnisoNames, kAnisoValues, 4, false,
        "Forces anisotropic filtering on world textures (16x recommended)."),
    SO_INT(L"Display", L"FrameLimit", "Frame limit (fps, 0 = auto/off)", 0, 360,
        1, 0, false, "0 with VRR: a little under the refresh rate. Else fixed fps."),
    SO_BOOL(L"Display", L"VRR", "G-Sync / FreeSync (VRR)", 0, true,
        "Flip-model swap chain so variable refresh works in a window."),
    SO_CHOICE(L"Display", L"VSync", "V-sync", kVSyncNames, kVSyncValues, 0,
        false, "Auto: on with VRR (no tearing), the game's choice without."),

    SO_HEADER("DLSS 5"),
    SO_BOOL(L"NeuralRendering", L"Enabled", "Enabled", 0, false,
        "Neural rendering for the world. Requires the DLSS 5 DLL; unavailable in Native mode."),
    SO_FLOAT(L"NeuralRendering", L"Intensity", "Intensity", 0, 1, 0.05f, 0.5f,
        "Enhancement strength. Applies immediately; 0 is minimum, 1 is maximum."),
    SO_HEADER("Character shadows"),
    SO_BOOL(L"ActorShadows", L"Enabled", "Enabled", 1, false,
        "Real shadow maps for characters, corpses and props."),
    SO_FLOAT(L"ActorShadows", L"Strength", "Strength", 0, 1, 0.02f, 0.82f,
        "How dark character shadows are."),
    SO_FLOAT(L"ActorShadows", L"MaxDistance", "Cast distance", 4, 120, 4, 48,
        "How far a shadow may reach from its caster (world units)."),
    SO_FLOAT(L"ActorShadows", L"LightSize", "Softness (light size)", 0, 2,
        0.1f, 0.6f, "Wider lights give softer edges further from the caster."),
    SO_FLOAT(L"ActorShadows", L"FillLight", "Fill light in shadows", 0.01f, 1,
        0.01f, 0.05f, "Lower = darker shadows where one light lights a room."),
    SO_BOOL(L"ActorShadows", L"SelfShadows", "Character self-shadowing", 1, false,
        "Characters are darkened by their own and others' shadows."),
    SO_BOOL(L"ActorShadows", L"SmoothNormals", "Smooth self-shadow shading", 1, false,
        "Uses the model's smooth normals so low-poly bodies don't shade in flat panels."),
    SO_CHOICE(L"ActorShadows", L"ShadowMapResolution", "Shadow map size",
        kMapNames, kMapValues, 2, false, "Sharper shadows cost more memory and time."),
    SO_CHOICE(L"ActorShadows", L"Occlusion", "Wall test", kOcclusionNames,
        kOcclusionValues, 1, false,
        "Light-space keeps shadows out of rooms the light cannot reach."),
    SO_CHOICE(L"ActorShadows", L"RoomMapResolution", "Room map size",
        kRoomNames, kRoomValues, 1, false, "Detail of the light-space wall test."),
    SO_FLOAT(L"ActorShadows", L"RoomBias", "Wall test tolerance", 0.05f, 2,
        0.05f, 0.3f, "Raise if shadows get cut on open floor; lower if they leak."),
    SO_INT(L"ActorShadows", L"OffscreenHoldFrames", "Off-screen memory", 0,
        600, 30, 180, false, "Frames a character keeps casting after leaving view."),
    SO_CHOICE(L"ActorShadows", L"DebugMask", "Debug view", kShadowDebugNames,
        kShadowDebugValues, 0, false,
        "Shadows only: white = hook shadow. Wall test: red = shadow removed."),

    SO_HEADER("Item shadows"),
    SO_BOOL(L"ItemShadows", L"Enabled", "Item shadows", 1, false,
        "Short screen-space shadows from items and props."),
    SO_FLOAT(L"ItemShadows", L"Strength", "Item shadow strength", 0, 1,
        0.05f, 0.55f, "How dark item shadows are."),
    SO_FLOAT(L"ItemShadows", L"Reach", "Item shadow reach", 0.5f, 16, 0.5f, 4,
        "How far past an item its shadow extends."),
    SO_BOOL(L"ItemShadows", L"HalfResolution", "Half resolution", 1, false,
        "A quarter of the cost, slightly softer."),

    SO_HEADER("Muzzle flash"),
    SO_BOOL(L"MuzzleFlashShadows", L"Enabled", "Muzzle flash light", 0, false,
        "Weapon fire lights the room and casts shadows."),
    SO_FLOAT(L"MuzzleFlashShadows", L"Intensity", "Intensity", 0, 4, 0.1f,
        1.5f, "Brightness of the flash."),
    SO_FLOAT(L"MuzzleFlashShadows", L"Radius", "Radius", 2, 32, 1, 16,
        "How far the flash lights."),

    SO_HEADER("Water"),
    SO_BOOL(L"Water", L"Enabled", "Water refraction", 1, false,
        "Bending, caustics and reflection on water."),
    SO_BOOL(L"Water", L"LevelData", "Find water from level data", 1, false,
        "Exact water from the level's water cells; off = guess on screen."),
    SO_BOOL(L"Water", L"Underwater", "Under-water effects", 1, false,
        "Caustics and a gentle wobble of the view while submerged."),
    SO_FLOAT(L"Water", L"UnderwaterDistortion", "Under-water wobble", 0, 10,
        0.5f, 3.0f, "Size of the wobble in pixels at 1080p; 0 = off."),
    SO_FLOAT(L"Water", L"Strength", "Wave strength", 0, 0.5f, 0.01f, 0.12f,
        "Steepness of the waves."),
    SO_FLOAT(L"Water", L"Caustics", "Caustics", 0, 2, 0.1f, 0.6f,
        "Light patterns on the floor under water."),
    SO_FLOAT(L"Water", L"Reflection", "Reflection", 0, 2, 0.1f, 0.5f,
        "Reflection of the room on the surface."),
    SO_FLOAT(L"Water", L"Dispersion", "Colour split", 0, 0.02f, 0.001f,
        0.005f, "Rainbow fringe on bent light."),
    SO_FLOAT(L"Water", L"MaxOpacity", "Max opacity", 0.05f, 1.01f, 0.05f,
        0.85f, "Surfaces more opaque than this are not water."),
    SO_INT(L"Water", L"DebugView", "Debug view", 0, 6, 1, 0, false,
        "1 = detection (blue = water; purple = level water not drawn see-through)."),

    SO_HEADER("Organic levels (Body of the Many)"),
    SO_BOOL(L"WetSurfaces", L"Enabled", "Wet, fleshy surfaces", 1, false,
        "Organic levels: relief, glossy wet highlights, darker crevices."),
    SO_FLOAT(L"WetSurfaces", L"Relief", "Relief", 0, 8, 0.25f, 2.0f,
        "How bumpy the tissue looks, from its texture's detail."),
    SO_FLOAT(L"WetSurfaces", L"Sheen", "Wet sheen", 0, 4, 0.1f, 0.6f,
        "Glossy highlights from the lamps and dynamic lights."),
    SO_FLOAT(L"WetSurfaces", L"Pulse", "Breathing", 0, 1, 0.05f, 0.15f,
        "Slow swell of the relief, as if the tissue were alive."),
    SO_FLOAT(L"WetSurfaces", L"Cavity", "Crevice darkening", 0, 2, 0.1f, 0.5f,
        "Darkens the folds and pits of the texture."),
    SO_BOOL(L"ColouredAO", L"Enabled", "Coloured occlusion", 1, false,
        "The game's SSAO darkens toward the tissue's own colour, not grey."),
    SO_FLOAT(L"ColouredAO", L"Amount", "Occlusion colour", 0, 1, 0.1f, 1.0f,
        "0 = the game's grey occlusion, 1 = fully coloured."),
    SO_FLOAT(L"ColouredAO", L"Strength", "Occlusion strength", 0.25f, 4, 0.1f, 1.2f,
        "Above 1 deepens the folds and corners."),

    SO_HEADER("Lighting and post"),
    SO_INT(L"Lightmaps", L"Filter", "Baked light smoothing", 0, 3, 1, 3, true,
        "0 game, 1 bilinear, 2 soft cubic, 3 sharp cubic (Catmull-Rom)."),
    SO_BOOL(L"CorridorSpecular", L"Enabled", "Dynamic specular & corridor sheen", 1,
        false, "Metallic highlights from dynamic lights and subtle corridor sheen."),
    SO_FLOAT(L"CorridorSpecular", L"DynamicSpecular", "Dynamic light specular",
        0, 3, 0.05f, 0.85f, "Specular highlights from lasers, explosions, sparks and psi."),
    SO_FLOAT(L"CorridorSpecular", L"CorridorSheen", "Subtle corridor sheen",
        0, 2, 0.05f, 0.35f, "Grazing-angle sheen on metal corridors from overhead lamps."),
    SO_FLOAT(L"CorridorSpecular", L"Shininess", "Specular tightness",
        8, 128, 4, 32, "Higher = tighter, sharper metallic highlights."),
    SO_BOOL(L"ScreenSpaceGI", L"Enabled", "Bounce lighting / GI (experimental)",
        0, false, "Experimental. Light bouncing off nearby surfaces."),
    SO_FLOAT(L"ScreenSpaceGI", L"Strength", "GI strength", 0, 1, 0.05f, 0.35f,
        "How strong the bounced light is."),
    SO_INT(L"ScreenSpaceGI", L"Bounces", "GI bounces", 1, 3, 1, 2, false,
        "More bounces spread light further."),
    SO_CHOICE(L"ScreenSpaceGI", L"Quality", "GI quality", kGIQualityNames,
        kGIQualityValues, 0, false,
        "Performance: 1 ray, 24 steps (about half the GI cost). "
        "High: 2 rays, 32 steps. Custom: the two settings below."),
    SO_INT(L"ScreenSpaceGI", L"Rays", "GI rays per pixel", 1, 8, 1, 2, false,
        "Screen rays each frame. Biggest GI cost; 2-4 is plenty."),
    SO_INT(L"ScreenSpaceGI", L"Steps", "GI ray steps", 8, 64, 4, 32, false,
        "Samples along each screen ray. Fewer is faster."),
    SO_BOOL(L"ScreenSpaceGI", L"HalfDepthTrace", "GI half-res ray march", 1,
        false, "Rays read a half-resolution depth copy. Faster."),
    SO_BOOL(L"ScreenSpaceGI", L"LevelTrace", "GI traces the level", 1, false,
        "Rays follow the level's real rooms and light maps off screen."),
    SO_FLOAT(L"ScreenSpaceGI", L"LevelAlbedo", "Level bounce brightness", 0, 4,
        0.1f, 0.5f, "Light from walls found off screen."),
    SO_FLOAT(L"ScreenSpaceGI", L"LevelReach", "Level ray reach", 2, 128, 2.0f,
        32.0f, "How far level rays travel."),
    SO_INT(L"ScreenSpaceGI", L"LevelRays", "Level rays per pixel", 0, 8, 1, 1,
        false, "Rays followed through the level each frame. Main cost."),
    SO_INT(L"ScreenSpaceGI", L"LevelMaxCells", "Level ray rooms", 4, 64, 4, 16,
        false, "Most rooms a ray passes through. Lower is faster."),
    SO_INT(L"ScreenSpaceGI", L"DebugView", "GI debug view", 0, 7, 1, 0, false,
        "1 = bounce only, 5 = occlusion, 7 = level-traced light only."),

    SO_HEADER("Input"),
    SO_BOOL(L"Input", L"DirectInputControllers", "DirectInput controllers", 0,
        true, "Off avoids stutters on device changes; Xbox/PS pads still work."),

    SO_HEADER("Prop catalogue capture"),
    SO_BOOL(L"PropCapture", L"Enabled", "Prop capture mode", 0, false,
        "Tints placed objects with no catalogue entry. F8: pick at crosshair."),
    SO_INT(L"PropCapture", L"Selected", "Selected object (F8 / F6)", 0, 999, 1,
        0, false, "0 = tint all; the selected object turns magenta."),
    SO_BOOL(L"PropCapture", L"Save", "Save selected (F7)", 0, false,
        "Each press writes a new SS2PropCapture_NNN.txt beside the INI."),
    SO_BOOL(L"PropCapture", L"ShowCatalogued", "Show catalogued objects", 0, false,
        "Catalogued objects show black/white stripes; saving one names its profile."),

    SO_HEADER("Diagnostics"),
    SO_BOOL(L"Logging", L"GpuProfile", "GPU timing log", 0, true,
        "Writes SS2GpuProfile.log with per-stage timings."),
    SO_BOOL(L"Logging", L"SS2GraphicsHook", "Hook log", 0, true,
        "Writes the detailed hook log."),
    SO_BOOL(L"Logging", L"DumpLightShaders", "Dump game lighting shaders", 0,
        true, "Writes the game's light shaders to SS2ShaderDump (for decoding)."),

    SO_HEADER("Volumetric light (experimental)"),
    SO_BOOL(L"VolumetricLight", L"Enabled", "Volumetric lighting", 0, false,
        "Light beams through the game's heavy smoke, haze and fog."),
    SO_INT(L"VolumetricLight", L"Mode", "Where (1 = heavy fog only)", 0, 1, 1, 1, false,
        "1: beams only in the game's own heavy haze/fog. 0: thin haze everywhere (experimental)."),
    SO_FLOAT(L"VolumetricLight", L"HeavyFog", "Heavy fog threshold", 0, 0.95f, 0.05f, 0.35f,
        "How thick the game's haze must be before beams appear (lower = more places)."),
    SO_FLOAT(L"VolumetricLight", L"Density", "Haze density", 0, 0.1f, 0.001f,
        0.01f, "How thick the air is."),
    SO_FLOAT(L"VolumetricLight", L"Intensity", "Brightness", 0, 5, 0.1f, 3.0f,
        "How bright the lit haze is."),
    SO_FLOAT(L"VolumetricLight", L"Forward", "Glow toward lights", 0, 0.9f,
        0.05f, 0.5f, "Higher: brighter looking into a light, darker away."),
    SO_FLOAT(L"VolumetricLight", L"Noise", "Unevenness", 0, 1, 0.05f, 0.55f,
        "Drifting variation in the haze."),
    SO_FLOAT(L"VolumetricLight", L"Extinction", "Dimming by haze", 0, 4, 0.1f,
        1.0f, "How much the haze darkens what is behind it."),
    SO_FLOAT(L"VolumetricLight", L"Falloff", "Light falloff", 0.25f, 8, 0.25f,
        6.0f, "Distance at which a light's glow halves: lower = tighter."),
    SO_INT(L"VolumetricLight", L"MaxLights", "Lights", 1, 8, 1, 8, false,
        "How many nearby lights shine through the haze."),
    SO_INT(L"VolumetricLight", L"Steps", "Quality (steps)", 8, 64, 4, 32, false,
        "Samples along each ray: more is smoother and slower."),
    SO_BOOL(L"VolumetricLight", L"HalfResolution", "Half resolution", 1, false,
        "Sharper shafts; off = quarter resolution, faster."),
    SO_INT(L"VolumetricLight", L"DebugView", "Debug view", 0, 2, 1, 0, false,
        "1 = scattered light, 2 = lights reaching."),
};
static constexpr int kItemCount = int(sizeof(kItems) / sizeof(kItems[0]));

// Compact the table before navigation/layout so a hidden section leaves no
// blank rows, selectable controls or PageUp/PageDown destinations.
inline std::vector<Item> VisibleItems(bool hasNeuralRuntime)
{
    std::vector<Item> result;
    bool hidden = false;
    for (const Item& item : kItems)
    {
        if (item.kind == Kind::Header)
            hidden = !hasNeuralRuntime && std::strcmp(item.label, "DLSS 5") == 0;
        if (!hidden) result.push_back(item);
    }
    return result;
}
inline bool NeuralRuntimePresent(const std::wstring& iniPath)
{
    const size_t slash = iniPath.find_last_of(L"\\/");
    const std::wstring file = (slash == std::wstring::npos ? L"" : iniPath.substr(0, slash + 1)) + L"nvngx_dlssnr.dll";
    const DWORD attributes = GetFileAttributesW(file.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

#undef SO_HEADER
#undef SO_BOOL
#undef SO_BOOLTEXT
#undef SO_INT
#undef SO_FLOAT
#undef SO_CHOICE

// ---------------------------------------------------------------------------
// Input: polled at Present; the game is kept from seeing keyboard input
// while the menu is open by a ComCtl window subclass (safe alongside Steam
// Overlay and when KEX destroys/recreates its window on video changes).
static std::atomic<bool> g_open{ false };
static HWND g_window = nullptr;
static constexpr UINT_PTR kSubclassId = 0x53533247u;

static LRESULT CALLBACK FilterSubclassProc(HWND window, UINT message,
    WPARAM w, LPARAM l, UINT_PTR uIdSubclass, DWORD_PTR /*dwRefData*/)
{
    if (message == WM_NCDESTROY)
    {
        RemoveWindowSubclass(window, &FilterSubclassProc, uIdSubclass);
        if (g_window == window) g_window = nullptr;
        return DefSubclassProc(window, message, w, l);
    }
    const bool open = g_open.load(std::memory_order_relaxed);
    switch (message)
    {
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        if (w == VK_F11 || open) return 0;
        break;
    case WM_CHAR:
    case WM_SYSCHAR:
        if (open) return 0;
        break;
    case WM_INPUT:
        if (open)
        {
            RAWINPUT input{};
            UINT size = sizeof(input);
            if (GetRawInputData(reinterpret_cast<HRAWINPUT>(l), RID_INPUT,
                    &input, &size, sizeof(RAWINPUTHEADER)) != UINT(-1) &&
                input.header.dwType == RIM_TYPEKEYBOARD &&
                !(input.data.keyboard.Flags & RI_KEY_BREAK))
                return DefWindowProcW(window, message, w, l);
        }
        break;
    default:
        break;
    }
    return DefSubclassProc(window, message, w, l);
}

static void UnhookWindow()
{
    if (!g_window) return;
    if (IsWindow(g_window))
    {
        const DWORD ownerTid = GetWindowThreadProcessId(g_window, nullptr);
        if (ownerTid == GetCurrentThreadId())
        {
            RemoveWindowSubclass(g_window, &FilterSubclassProc, kSubclassId);
        }
        // ComCtl32 subclass list is not thread-safe across threads; if on a
        // different thread, WM_NCDESTROY on the owning thread cleans it up.
    }
    g_window = nullptr;
}

static void HookWindow(HWND window)
{
    if (!window || !IsWindow(window)) return;
    if (g_window == window) return;
    const DWORD ownerTid = GetWindowThreadProcessId(window, nullptr);
    if (ownerTid != GetCurrentThreadId())
        return;
    UnhookWindow();
    if (SetWindowSubclass(window, &FilterSubclassProc, kSubclassId, 0))
        g_window = window;
}

struct KeyRepeat
{
    bool down = false;
    ULONGLONG next = 0;
};
// True on the press and then repeatedly while held.
static bool Pressed(int vk, KeyRepeat& state, bool repeat = true)
{
    const bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
    const ULONGLONG now = GetTickCount64();
    bool fire = false;
    if (down && !state.down) { fire = true; state.next = now + 320; }
    else if (down && repeat && now >= state.next) { fire = true; state.next = now + 55; }
    state.down = down;
    return fire;
}

// ---------------------------------------------------------------------------
class Menu
{
public:
    ~Menu()
    {
        if (SS2IsProcessTerminating()) return;
        FlushPending(true);
        UnhookWindow();
        Release();
    }

    // Called once per Present, before the frame is shown.
    void Present(IDXGISwapChain* chain, const std::wstring& iniPath,
        CompileFn compile, ExecuteFn execute, ReloadFn reload)
    {
        if (!chain) return;
        DXGI_SWAP_CHAIN_DESC desc{};
        if (FAILED(chain->GetDesc(&desc))) return;
        HookWindow(desc.OutputWindow);
        path_ = iniPath;
        reload_ = reload;
        if (items_.empty()) RefreshItems();
        const bool focused = GetForegroundWindow() == desc.OutputWindow;
        if (focused) Input();
        else FlushPending(true);
        if (!g_open.load(std::memory_order_relaxed))
        {
            FlushPending(true);
            return;
        }
        FlushPending(false);
        ID3D11Texture2D* target = nullptr;
        if (FAILED(chain->GetBuffer(0, __uuidof(ID3D11Texture2D),
            reinterpret_cast<void**>(&target))) || !target) return;
        Draw(target, compile, execute);
        target->Release();
    }
    bool IsOpen() const { return g_open.load(std::memory_order_relaxed); }
    void Shutdown() { FlushPending(true); Release(); failed_ = false; }
    // A line shown under the title: what is still loading. busy = amber,
    // otherwise green.
    void SetStatus(const std::string& text, bool busy)
    { status_ = text; statusBusy_ = busy; }

private:
    static constexpr ULONGLONG kWriteDebounceMs = 150;
    int ItemCount() const { return static_cast<int>(items_.size()); }
    void RefreshItems()
    {
        FlushPending(true);
        // Keep the selected control when a runtime is added/removed between opens.
        const Item* previous = items_.empty() ? nullptr : &items_[selected_];
        const wchar_t* section = previous ? previous->section : nullptr;
        const wchar_t* key = previous ? previous->key : nullptr;
        items_ = VisibleItems(NeuralRuntimePresent(path_));
        values_.assign(items_.size(), L"");
        dirty_.assign(items_.size(), 0);
        anyDirty_ = false;
        for (size_t i = 0; i < items_.size(); ++i)
        {
            if (items_[i].kind == Kind::Header) continue;
            wchar_t text[64]{};
            GetPrivateProfileStringW(items_[i].section, items_[i].key, L"", text,
                _countof(text), path_.c_str());
            values_[i] = text;
        }
        selected_ = 1;
        for (int i = 0; i < ItemCount(); ++i)
            if (section && key && items_[i].section && items_[i].key &&
                std::wcscmp(section, items_[i].section) == 0 && std::wcscmp(key, items_[i].key) == 0)
                { selected_ = i; break; }
        scroll_ = 0;
    }
    void FlushPending(bool force)
    {
        if (!anyDirty_) return;
        if (!force && GetTickCount64() - lastEditMs_ < kWriteDebounceMs) return;
        for (size_t i = 0; i < items_.size(); ++i)
        {
            if (!dirty_[i] || items_[i].kind == Kind::Header) continue;
            WritePrivateProfileStringW(items_[i].section, items_[i].key,
                values_[i].c_str(), path_.c_str());
            dirty_[i] = 0;
        }
        anyDirty_ = false;
        if (reload_) reload_();
    }
    // ---- Settings values (cached while open, flushed to INI with debounce) ----
    float Number(int index) const
    {
        const Item& item = items_[index];
        const std::wstring& text = values_[index];
        if (text.empty()) return item.def;
        if (item.kind == Kind::BoolText || item.kind == Kind::Bool)
        {
            if (!_wcsicmp(text.c_str(), L"true") || !_wcsicmp(text.c_str(), L"on") ||
                !_wcsicmp(text.c_str(), L"yes")) return 1.0f;
            if (!_wcsicmp(text.c_str(), L"false") || !_wcsicmp(text.c_str(), L"off") ||
                !_wcsicmp(text.c_str(), L"no")) return 0.0f;
        }
        wchar_t* end = nullptr;
        const double value = std::wcstod(text.c_str(), &end);
        return end != text.c_str() && std::isfinite(value) ? float(value) : item.def;
    }
    int ChoiceIndex(int index) const
    {
        const Item& item = items_[index];
        const std::wstring& text = values_[index];
        if (text.empty()) return int(item.def);
        for (int i = 0; i < item.count; ++i)
            if (!_wcsicmp(text.c_str(), item.values[i])) return i;
        return -1;
    }
    void Write(int index, const wchar_t* value, bool immediate)
    {
        values_[index] = value ? value : L"";
        dirty_[index] = 1;
        anyDirty_ = true;
        lastEditMs_ = GetTickCount64();
        if (immediate) FlushPending(true);
    }
    void WriteNumber(int index, float value, bool immediate)
    {
        const Item& item = items_[index];
        wchar_t text[64]{};
        switch (item.kind)
        {
        case Kind::BoolText:
            Write(index, value >= 0.5f ? L"true" : L"false", immediate);
            return;
        case Kind::Bool:
        case Kind::Int:
            swprintf_s(text, L"%d", int(std::lround(value)));
            break;
        default:
            swprintf_s(text, L"%.4g", double(value));
            break;
        }
        Write(index, text, immediate);
    }
    std::string Shown(int index) const
    {
        const Item& item = items_[index];
        char text[96]{};
        switch (item.kind)
        {
        case Kind::Bool:
        case Kind::BoolText:
            return Number(index) >= 0.5f ? "On" : "Off";
        case Kind::Int:
            snprintf(text, sizeof(text), "%d", int(std::lround(Number(index))));
            return text;
        case Kind::Float:
        {
            const float step = item.step;
            const int digits = step >= 1.0f ? 0 : step >= 0.1f ? 1 :
                step >= 0.01f ? 2 : 3;
            snprintf(text, sizeof(text), "%.*f", digits, double(Number(index)));
            return text;
        }
        case Kind::Choice:
        {
            const int choice = ChoiceIndex(index);
            if (choice >= 0) return item.names[choice];
            const std::wstring& raw = values_[index];
            for (size_t i = 0; i < raw.size() && i < 60; ++i) text[i] = char(raw[i] & 0x7f);
            return text;
        }
        default:
            return "";
        }
    }
    void Change(int index, int direction, bool coarse, bool immediate)
    {
        const Item& item = items_[index];
        switch (item.kind)
        {
        case Kind::Bool:
        case Kind::BoolText:
            WriteNumber(index, Number(index) >= 0.5f ? 0.0f : 1.0f, true);
            break;
        case Kind::Int:
        case Kind::Float:
        {
            const float step = item.step * (coarse ? 10.0f : 1.0f);
            float value = Number(index) + step * float(direction);
            // Land on the step grid.
            value = item.lo + std::round((value - item.lo) / item.step) * item.step;
            value = (std::max)(item.lo, (std::min)(item.hi, value));
            WriteNumber(index, value, immediate);
            break;
        }
        case Kind::Choice:
        {
            int choice = ChoiceIndex(index);
            if (choice < 0) choice = int(item.def);
            choice = (choice + direction + item.count) % item.count;
            Write(index, item.values[choice], true);
            break;
        }
        default:
            break;
        }
    }
    void Reset(int index)
    {
        const Item& item = items_[index];
        if (item.kind == Kind::Header) return;
        if (item.kind == Kind::Choice)
            Write(index, item.values[int(item.def)], true);
        else WriteNumber(index, item.def, true);
    }

    // ---- Keyboard ----
    void Input()
    {
        if (Pressed(VK_F11, f11_, false))
        {
            const bool nextOpen = !g_open.load(std::memory_order_relaxed);
            g_open.store(nextOpen, std::memory_order_relaxed);
            if (nextOpen)
            {
                RefreshItems();
                if (items_[selected_].kind == Kind::Header) Move(1);
            }
            else FlushPending(true);
        }
        if (!g_open.load(std::memory_order_relaxed)) return;
        if (Pressed(VK_ESCAPE, escape_, false))
        { FlushPending(true); g_open.store(false, std::memory_order_relaxed); return; }
        const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
        if (Pressed(VK_UP, up_)) Move(-1);
        if (Pressed(VK_DOWN, down_)) Move(1);
        if (Pressed(VK_PRIOR, pageUp_)) Section(-1);
        if (Pressed(VK_NEXT, pageDown_)) Section(1);
        const Item& item = items_[selected_];
        if (Pressed(VK_LEFT, left_)) Change(selected_, -1, shift, false);
        if (Pressed(VK_RIGHT, right_)) Change(selected_, 1, shift, false);
        if (Pressed(VK_RETURN, enter_, false) || Pressed(VK_SPACE, space_, false))
            if (item.kind == Kind::Bool || item.kind == Kind::BoolText ||
                item.kind == Kind::Choice) Change(selected_, 1, false, true);
        if (Pressed(VK_BACK, back_, false) || Pressed(VK_DELETE, delete_, false))
            Reset(selected_);
    }
    void Move(int direction)
    {
        int index = selected_;
        for (int n = 0; n < ItemCount(); ++n)
        {
            index = (index + direction + ItemCount()) % ItemCount();
            if (items_[index].kind != Kind::Header) { selected_ = index; return; }
        }
    }
    void Section(int direction)
    {
        int index = selected_;
        // Find the header of the current section, then the next/previous.
        while (index > 0 && items_[index].kind != Kind::Header) --index;
        for (int n = 0; n < ItemCount(); ++n)
        {
            index = (index + direction + ItemCount()) % ItemCount();
            if (items_[index].kind == Kind::Header) break;
        }
        selected_ = index;
        Move(1);
    }

    // ---- Rendering ----
    struct Vertex { float x, y, u, v; uint32_t color; };
    struct Glyph { float u0, v0, u1, v1; int width, advance; };
    template<class T> static void Drop(T*& p) { if (p) { p->Release(); p = nullptr; } }
    void Release()
    {
        Drop(atlasSRV_); Drop(atlas_); Drop(vb_); Drop(cb_); Drop(vs_); Drop(ps_);
        Drop(layout_); Drop(blend_); Drop(raster_); Drop(depth_); Drop(sampler_);
        Drop(deferred_); Drop(device_);
        fontHeight_ = 0;
    }
    bool Prepare(ID3D11Device* device, CompileFn compile, UINT height)
    {
        if (device != device_)
        {
            Release();
            device_ = device; device_->AddRef();
            if (FAILED(device_->CreateDeferredContext(0, &deferred_))) return false;
            static const char* source = R"OVL(
cbuffer Screen : register(b0) { float2 ScreenSize; float2 ScreenPad; };
Texture2D<float4> Atlas : register(t0);
SamplerState Point : register(s0);
struct In { float2 pos : POSITION; float2 uv : TEXCOORD0; float4 color : COLOR0; };
struct Out { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 color : COLOR0; };
Out VS(In v)
{
    Out o;
    o.pos = float4(v.pos.x / ScreenSize.x * 2.0 - 1.0,
        1.0 - v.pos.y / ScreenSize.y * 2.0, 0.0, 1.0);
    o.uv = v.uv;
    o.color = v.color;
    return o;
}
float4 PS(Out p) : SV_Target
{
    return float4(p.color.rgb, p.color.a * Atlas.Sample(Point, p.uv).a);
}
)OVL";
            ID3DBlob* vsCode = nullptr;
            ID3DBlob* psCode = nullptr;
            bool ok = compile(device_, source, "SettingsOverlay", "VS", "vs_5_0",
                    nullptr, &vsCode) && vsCode &&
                compile(device_, source, "SettingsOverlay", "PS", "ps_5_0",
                    nullptr, &psCode) && psCode;
            if (ok) ok = SUCCEEDED(device_->CreateVertexShader(
                vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs_));
            if (ok) ok = SUCCEEDED(device_->CreatePixelShader(
                psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps_));
            if (ok)
            {
                const D3D11_INPUT_ELEMENT_DESC elements[] = {
                    { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0,
                        D3D11_INPUT_PER_VERTEX_DATA, 0 },
                    { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8,
                        D3D11_INPUT_PER_VERTEX_DATA, 0 },
                    { "COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 16,
                        D3D11_INPUT_PER_VERTEX_DATA, 0 } };
                ok = SUCCEEDED(device_->CreateInputLayout(elements, 3,
                    vsCode->GetBufferPointer(), vsCode->GetBufferSize(), &layout_));
            }
            Drop(vsCode); Drop(psCode);
            if (ok)
            {
                D3D11_BUFFER_DESC b{};
                b.ByteWidth = kMaxVertices * sizeof(Vertex);
                b.Usage = D3D11_USAGE_DYNAMIC;
                b.BindFlags = D3D11_BIND_VERTEX_BUFFER;
                b.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                ok = SUCCEEDED(device_->CreateBuffer(&b, nullptr, &vb_));
                b.ByteWidth = 16;
                b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
                if (ok) ok = SUCCEEDED(device_->CreateBuffer(&b, nullptr, &cb_));
            }
            if (ok)
            {
                D3D11_BLEND_DESC bd{};
                auto& rt = bd.RenderTarget[0];
                rt.BlendEnable = TRUE;
                rt.SrcBlend = D3D11_BLEND_SRC_ALPHA;
                rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
                rt.BlendOp = D3D11_BLEND_OP_ADD;
                rt.SrcBlendAlpha = D3D11_BLEND_ZERO;
                rt.DestBlendAlpha = D3D11_BLEND_ONE;
                rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
                rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
                ok = SUCCEEDED(device_->CreateBlendState(&bd, &blend_));
                D3D11_RASTERIZER_DESC rd{};
                rd.FillMode = D3D11_FILL_SOLID;
                rd.CullMode = D3D11_CULL_NONE;
                rd.DepthClipEnable = TRUE;
                if (ok) ok = SUCCEEDED(device_->CreateRasterizerState(&rd, &raster_));
                D3D11_DEPTH_STENCIL_DESC dd{};
                if (ok) ok = SUCCEEDED(device_->CreateDepthStencilState(&dd, &depth_));
                D3D11_SAMPLER_DESC sd{};
                sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
                sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
                sd.MaxLOD = D3D11_FLOAT32_MAX;
                if (ok) ok = SUCCEEDED(device_->CreateSamplerState(&sd, &sampler_));
            }
            if (!ok) { failed_ = true; return false; }
        }
        // The font follows the screen height: 18 px at 1080p.
        const int pixels = (std::max)(12, int(std::lround(height / 60.0)));
        if (pixels != fontHeight_ && !BuildFont(pixels)) { failed_ = true; return false; }
        return true;
    }
    // Draws ASCII 32..126 with GDI into an atlas texture (alpha = coverage).
    bool BuildFont(int pixels)
    {
        Drop(atlasSRV_); Drop(atlas_);
        HDC dc = CreateCompatibleDC(nullptr);
        if (!dc) return false;
        HFONT font = CreateFontW(-pixels, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE,
            FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        HGDIOBJ oldFont = SelectObject(dc, font);
        TEXTMETRICW metrics{};
        GetTextMetricsW(dc, &metrics);
        lineHeight_ = metrics.tmHeight;
        const int pad = 2;
        const int cellHeight = lineHeight_ + pad * 2;
        const int width = 1024;
        int x = pad, rows = 1;
        int advances[95]{};
        for (int c = 32; c < 127; ++c)
        {
            const wchar_t ch = wchar_t(c);
            SIZE size{};
            GetTextExtentPoint32W(dc, &ch, 1, &size);
            advances[c - 32] = size.cx;
            if (x + size.cx + pad * 3 >= width) { x = pad; ++rows; }
            x += size.cx + pad * 3;
        }
        int height = 64;
        while (height < rows * cellHeight + 8) height *= 2;
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(info.bmiHeader);
        info.bmiHeader.biWidth = width;
        info.bmiHeader.biHeight = -height;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits,
            nullptr, 0);
        bool ok = bitmap && bits;
        if (ok)
        {
            HGDIOBJ oldBitmap = SelectObject(dc, bitmap);
            std::memset(bits, 0, size_t(width) * height * 4);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(255, 255, 255));
            x = pad;
            int y = pad;
            for (int c = 32; c < 127; ++c)
            {
                const int advance = advances[c - 32];
                if (x + advance + pad * 3 >= width) { x = pad; y += cellHeight; }
                const wchar_t ch = wchar_t(c);
                TextOutW(dc, x + pad, y + pad, &ch, 1);
                Glyph& g = glyphs_[c - 32];
                g.width = advance + pad * 2;
                g.advance = advance;
                g.u0 = float(x) / width;
                g.v0 = float(y) / height;
                g.u1 = float(x + g.width) / width;
                g.v1 = float(y + cellHeight) / height;
                x += advance + pad * 3;
            }
            GdiFlush();
            std::vector<uint32_t> rgba(size_t(width) * height);
            const auto* source = static_cast<const uint8_t*>(bits);
            for (size_t i = 0; i < rgba.size(); ++i)
            {
                const uint8_t a = (std::max)(source[i * 4], (std::max)(
                    source[i * 4 + 1], source[i * 4 + 2]));
                rgba[i] = 0x00ffffffu | (uint32_t(a) << 24);
            }
            // A solid block for panels and highlights.
            for (int yy = height - 4; yy < height; ++yy)
                for (int xx = width - 4; xx < width; ++xx)
                    rgba[size_t(yy) * width + xx] = 0xffffffffu;
            solidU_ = (width - 2.0f) / width;
            solidV_ = (height - 2.0f) / height;
            cellHeight_ = cellHeight;
            pad_ = pad;
            SelectObject(dc, oldBitmap);
            D3D11_TEXTURE2D_DESC td{};
            td.Width = width; td.Height = height;
            td.MipLevels = td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_IMMUTABLE;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA data{ rgba.data(), UINT(width * 4), 0 };
            ok = SUCCEEDED(device_->CreateTexture2D(&td, &data, &atlas_)) &&
                SUCCEEDED(device_->CreateShaderResourceView(atlas_, nullptr,
                    &atlasSRV_));
        }
        if (bitmap) DeleteObject(bitmap);
        SelectObject(dc, oldFont);
        DeleteObject(font);
        DeleteDC(dc);
        if (ok) fontHeight_ = pixels;
        return ok;
    }
    void Rect(float x, float y, float w, float h, uint32_t color)
    {
        if (vertices_.size() + 6 > kMaxVertices) return;
        const Vertex a{ x, y, solidU_, solidV_, color }, b{ x + w, y, solidU_, solidV_, color },
            c{ x, y + h, solidU_, solidV_, color }, d{ x + w, y + h, solidU_, solidV_, color };
        vertices_.insert(vertices_.end(), { a, b, c, b, d, c });
    }
    float TextWidth(const std::string& text) const
    {
        float w = 0;
        for (char ch : text)
            if (ch >= 32 && ch < 127) w += float(glyphs_[ch - 32].advance);
        return w;
    }
    void Text(float x, float y, const std::string& text, uint32_t color)
    {
        for (char ch : text)
        {
            if (ch < 32 || ch >= 127) continue;
            const Glyph& g = glyphs_[ch - 32];
            if (vertices_.size() + 6 > kMaxVertices) return;
            const float x0 = x - float(pad_), y0 = y - float(pad_);
            const float x1 = x0 + float(g.width), y1 = y0 + float(cellHeight_);
            const Vertex a{ x0, y0, g.u0, g.v0, color }, b{ x1, y0, g.u1, g.v0, color },
                c{ x0, y1, g.u0, g.v1, color }, d{ x1, y1, g.u1, g.v1, color };
            vertices_.insert(vertices_.end(), { a, b, c, b, d, c });
            x += float(g.advance);
        }
    }
    static uint32_t Color(int r, int g, int b, int a)
    { return uint32_t(r) | (uint32_t(g) << 8) | (uint32_t(b) << 16) | (uint32_t(a) << 24); }

    void Layout(float screenW, float screenH)
    {
        vertices_.clear();
        const float s = screenH / 1080.0f;
        const float line = float(lineHeight_);
        const float row = std::round(line * 1.35f);
        const float x = std::round(48 * s), y = std::round(48 * s);
        const float w = std::round((std::min)(screenW - 96 * s, 760 * s));
        const float inner = std::round(18 * s);
        const float top = y + inner + row * 2.2f;
        const float footerHeight = row * 3.2f;
        const float listHeight = (std::max)(row * 4, screenH - y * 2 - (top - y) -
            footerHeight - inner);
        const int visible = (std::max)(4, int(listHeight / row));
        // Keep the selection in view.
        if (selected_ < scroll_ + 1) scroll_ = (std::max)(0, selected_ - 1);
        if (selected_ >= scroll_ + visible - 1) scroll_ = selected_ - visible + 2;
        scroll_ = (std::max)(0, (std::min)(scroll_, (std::max)(0, ItemCount() - visible)));
        const float panelH = (top - y) + visible * row + footerHeight + inner;
        Rect(x, y, w, panelH, Color(8, 12, 16, 228));
        Rect(x, y, w, std::round(3 * s), Color(64, 200, 210, 255));
        Text(x + inner, y + inner, "SS2 Graphics Hook - Settings", Color(120, 225, 235, 255));
        Text(x + inner, y + inner + row,
            "Changes save to SS2DLSS.ini immediately.   F11 / Esc to close",
            Color(150, 160, 165, 255));
        if (!status_.empty())
            Text(x + w - inner - TextWidth(status_), y + inner, status_,
                statusBusy_ ? Color(235, 180, 70, 255) : Color(110, 215, 130, 255));
        const float valueRight = x + w - inner;
        for (int n = 0; n < visible && scroll_ + n < ItemCount(); ++n)
        {
            const int index = scroll_ + n;
            const Item& item = items_[index];
            const float ry = top + n * row;
            if (item.kind == Kind::Header)
            {
                Text(x + inner, ry + row * 0.18f, item.label, Color(235, 180, 70, 255));
                Rect(x + inner, ry + row - std::round(4 * s), w - inner * 2,
                    (std::max)(1.0f, std::round(s)), Color(235, 180, 70, 90));
                continue;
            }
            const bool chosen = index == selected_;
            if (chosen)
                Rect(x + inner * 0.5f, ry, w - inner, row, Color(40, 120, 130, 170));
            std::string label = std::string("  ") + item.label + (item.restart ? " *" : "");
            Text(x + inner, ry + row * 0.18f, label,
                chosen ? Color(255, 255, 255, 255) : Color(200, 205, 208, 255));
            std::string value = Shown(index);
            if (chosen) value = "<  " + value + "  >";
            Text(valueRight - TextWidth(value), ry + row * 0.18f, value,
                chosen ? Color(255, 255, 255, 255) : Color(130, 220, 230, 255));
        }
        if (scroll_ > 0)
            Text(valueRight - TextWidth("more ^"), top - row * 0.9f, "more ^",
                Color(150, 160, 165, 200));
        if (scroll_ + visible < ItemCount())
            Text(valueRight - TextWidth("more v"), top + visible * row, "more v",
                Color(150, 160, 165, 200));
        const float fy = top + visible * row + row * 0.6f;
        const Item& item = items_[selected_];
        if (item.help) Text(x + inner, fy, item.help, Color(225, 230, 232, 255));
        Text(x + inner, fy + row,
            "Up/Down select  Left/Right change (Shift x10)  PgUp/PgDn section  Del default",
            Color(150, 160, 165, 255));
        Text(x + inner, fy + row * 2, "* takes effect after restarting the game",
            Color(150, 160, 165, 255));
    }

    static DXGI_FORMAT ViewFormat(DXGI_FORMAT format)
    {
        switch (format)
        {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default: return format;
        }
    }
    void Draw(ID3D11Texture2D* target, CompileFn compile, ExecuteFn execute)
    {
        if (failed_) return;
        ID3D11Device* device = nullptr;
        target->GetDevice(&device);
        if (!device) return;
        D3D11_TEXTURE2D_DESC td{};
        target->GetDesc(&td);
        const bool ready = Prepare(device, compile, td.Height);
        device->Release();
        if (!ready) return;
        Layout(float(td.Width), float(td.Height));
        if (vertices_.empty()) return;
        D3D11_RENDER_TARGET_VIEW_DESC rd{};
        rd.Format = ViewFormat(td.Format);
        rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        ID3D11RenderTargetView* rtv = nullptr;
        if (FAILED(device_->CreateRenderTargetView(target, &rd, &rtv)) || !rtv) return;
        ID3D11DeviceContext* dc = deferred_;
        dc->ClearState();
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(dc->Map(vb_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) && mapped.pData)
        {
            std::memcpy(mapped.pData, vertices_.data(), vertices_.size() * sizeof(Vertex));
            dc->Unmap(vb_, 0);
        }
        if (SUCCEEDED(dc->Map(cb_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) && mapped.pData)
        {
            const float screen[4] = { float(td.Width), float(td.Height), 0, 0 };
            std::memcpy(mapped.pData, screen, sizeof(screen));
            dc->Unmap(cb_, 0);
        }
        D3D11_VIEWPORT viewport{ 0, 0, float(td.Width), float(td.Height), 0, 1 };
        dc->RSSetViewports(1, &viewport);
        dc->RSSetState(raster_);
        dc->OMSetRenderTargets(1, &rtv, nullptr);
        dc->OMSetBlendState(blend_, nullptr, 0xffffffffu);
        dc->OMSetDepthStencilState(depth_, 0);
        dc->IASetInputLayout(layout_);
        dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const UINT stride = sizeof(Vertex), offset = 0;
        dc->IASetVertexBuffers(0, 1, &vb_, &stride, &offset);
        dc->VSSetShader(vs_, nullptr, 0);
        dc->VSSetConstantBuffers(0, 1, &cb_);
        dc->PSSetShader(ps_, nullptr, 0);
        dc->PSSetShaderResources(0, 1, &atlasSRV_);
        dc->PSSetSamplers(0, 1, &sampler_);
        dc->Draw(UINT(vertices_.size()), 0);
        ID3D11CommandList* list = nullptr;
        if (SUCCEEDED(dc->FinishCommandList(FALSE, &list)) && list)
        {
            ID3D11DeviceContext* immediate = nullptr;
            device_->GetImmediateContext(&immediate);
            if (immediate)
            {
                if (execute) execute(immediate, list, TRUE);
                else immediate->ExecuteCommandList(list, TRUE);
                immediate->Release();
            }
            list->Release();
        }
        rtv->Release();
    }

    static constexpr UINT kMaxVertices = 24000;
    std::wstring path_;
    std::vector<Item> items_;
    std::vector<std::wstring> values_;
    std::vector<uint8_t> dirty_;
    bool anyDirty_ = false;
    ULONGLONG lastEditMs_ = 0;
    ReloadFn reload_ = nullptr;
    int selected_ = 1, scroll_ = 0;
    std::string status_;
    bool statusBusy_ = false;
    KeyRepeat f11_, escape_, up_, down_, left_, right_, pageUp_, pageDown_,
        enter_, space_, back_, delete_;
    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* deferred_ = nullptr;
    ID3D11VertexShader* vs_ = nullptr;
    ID3D11PixelShader* ps_ = nullptr;
    ID3D11InputLayout* layout_ = nullptr;
    ID3D11Buffer* vb_ = nullptr;
    ID3D11Buffer* cb_ = nullptr;
    ID3D11BlendState* blend_ = nullptr;
    ID3D11RasterizerState* raster_ = nullptr;
    ID3D11DepthStencilState* depth_ = nullptr;
    ID3D11SamplerState* sampler_ = nullptr;
    ID3D11Texture2D* atlas_ = nullptr;
    ID3D11ShaderResourceView* atlasSRV_ = nullptr;
    Glyph glyphs_[95]{};
    int fontHeight_ = 0, lineHeight_ = 0, cellHeight_ = 0, pad_ = 2;
    float solidU_ = 0, solidV_ = 0;
    bool failed_ = false;
    std::vector<Vertex> vertices_;
};
} // namespace SettingsOverlay



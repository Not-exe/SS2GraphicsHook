// ContextHook/Water.inl
// Water refraction ([Water]; see WaterRefraction.h): settings, surface
// capture and the pass.
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

// Water refraction ([Water] in SS2DLSS.ini). See WaterRefraction.h.
#include "../WaterRefraction.h"
static WaterRefraction g_water;
static WaterRefractionConfig g_waterConfig;
static void WaterLoadConfig()
{
    static unsigned loadedGeneration = 0;
    if (loadedGeneration == g_configGeneration) return;
    const std::wstring& path = HookIniPath();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    loadedGeneration = g_configGeneration;
    const wchar_t* section = L"Water";
    auto number = [&](const wchar_t* key, float fallback, float lo, float hi) {
        wchar_t defaultText[64]{};
        swprintf_s(defaultText, _countof(defaultText), L"%.8g",
            static_cast<double>(fallback));
        wchar_t text[128]{};
        GetPrivateProfileStringW(section, key, defaultText, text,
            static_cast<DWORD>(_countof(text)), path.c_str());
        wchar_t* end = nullptr;
        const double value = std::wcstod(text, &end);
        const float result = end != text && std::isfinite(value) ?
            static_cast<float>(value) : fallback;
        return (std::max)(lo, (std::min)(hi, result));
    };
    auto& cfg = g_waterConfig;
    cfg.enabled = GetPrivateProfileIntW(section, L"Enabled", 1, path.c_str()) != 0;
    cfg.strength = number(L"Strength", cfg.strength, 0.0f, 2.0f);
    cfg.waveScale = number(L"WaveScale", cfg.waveScale, 0.05f, 20.0f);
    cfg.speed = number(L"Speed", cfg.speed, 0.0f, 10.0f);
    cfg.ior = number(L"IOR", cfg.ior, 1.0f, 2.5f);
    cfg.dispersion = number(L"Dispersion", cfg.dispersion, 0.0f, 0.1f);
    cfg.caustics = number(L"Caustics", cfg.caustics, 0.0f, 2.0f);
    cfg.causticFocus = number(L"CausticFocus", cfg.causticFocus, 0.0f, 50.0f);
    cfg.causticFade = number(L"CausticFade", cfg.causticFade, 0.1f, 200.0f);
    cfg.reflection = number(L"Reflection", cfg.reflection, 0.0f, 4.0f);
    cfg.reflectDistance = number(L"ReflectDistance", cfg.reflectDistance, 1.0f, 500.0f);
    cfg.reflectSteps = (std::max)(8u, (std::min)(64u, static_cast<UINT>(
        GetPrivateProfileIntW(section, L"ReflectSteps", 24, path.c_str()))));
    cfg.edgeSoftness = number(L"EdgeSoftness", cfg.edgeSoftness, 0.0f, 20.0f);
    cfg.edgeClear = number(L"EdgeClear", cfg.edgeClear, 0.0f, 1.0f);
    cfg.absorb = number(L"Absorb", cfg.absorb, 0.0f, 5.0f);
    cfg.absorbColor[0] = number(L"AbsorbRed", cfg.absorbColor[0], 0.0f, 4.0f);
    cfg.absorbColor[1] = number(L"AbsorbGreen", cfg.absorbColor[1], 0.0f, 4.0f);
    cfg.absorbColor[2] = number(L"AbsorbBlue", cfg.absorbColor[2], 0.0f, 4.0f);
    cfg.horizontal = number(L"Level", cfg.horizontal, 0.0f, 1.0f);
    cfg.upAxis = (std::min)(2u, static_cast<UINT>(
        GetPrivateProfileIntW(section, L"UpAxis", 2, path.c_str())));
    cfg.debugView = (std::min)(6u, static_cast<UINT>(
        GetPrivateProfileIntW(section, L"DebugView", 0, path.c_str())));
    cfg.logSurfaces = GetPrivateProfileIntW(section, L"LogSurfaces", 0,
        path.c_str()) != 0;
    cfg.maxCutout = number(L"MaxCutout", cfg.maxCutout, 0.0f, 1.0f);
    cfg.maxOpacity = number(L"MaxOpacity", cfg.maxOpacity, 0.05f, 1.01f);
    cfg.skipObjects = GetPrivateProfileIntW(section, L"SkipObjects", 1,
        path.c_str()) != 0;
    cfg.sharedCapture = GetPrivateProfileIntW(section, L"SharedCapture", 1,
        path.c_str()) != 0;
    cfg.underwater = GetPrivateProfileIntW(section, L"Underwater", 1,
        path.c_str()) != 0;
    cfg.underwaterCaustics = number(L"UnderwaterCaustics",
        cfg.underwaterCaustics, 0.0f, 2.0f);
    cfg.underwaterDistortion = number(L"UnderwaterDistortion",
        cfg.underwaterDistortion, 0.0f, 20.0f);
    cfg.levelData = GetPrivateProfileIntW(section, L"LevelData", 1,
        path.c_str()) != 0;
    ContextLog("[WATER] CONFIG Enabled=" + std::to_string(cfg.enabled ? 1 : 0) +
        " Strength=" + std::to_string(cfg.strength) +
        " WaveScale=" + std::to_string(cfg.waveScale) +
        " IOR=" + std::to_string(cfg.ior) +
        " Caustics=" + std::to_string(cfg.caustics) +
        " Level=" + std::to_string(cfg.horizontal) +
        " UpAxis=" + std::to_string(cfg.upAxis) +
        " DebugView=" + std::to_string(cfg.debugView) +
        " SharedCapture=" + std::to_string(cfg.sharedCapture ? 1 : 0) +
        " LevelData=" + std::to_string(cfg.levelData ? 1 : 0));
}

// The level's water, from the mission file (DarkMission cells: medium 2 is
// water). Its surfaces are the portals from a water cell to an air cell
// above it; each water cell also gets the height of the surface over it
// (its own, or the nearest one through other water cells), for telling the
// camera is under water and how deep.
struct LevelWaterState
{
    int mission = -2, transform = -1;
    bool known = false;
    UINT waterCells = 0;
    std::vector<float> triangles;     // engine space, xyz per corner
    std::vector<float> cellSurface;   // per cell; NaN: dry, or no surface found
    uint64_t key = 0;
};
static LevelWaterState g_levelWater;

static const LevelWaterState* LevelWaterForFrame()
{
    auto& w = g_levelWater;
    const auto& s = g_missionLights;
    if (!g_waterConfig.levelData || s.current < 0 ||
        !s.loaded.load(std::memory_order_acquire))
    { w.known = false; return nullptr; }
    const DarkMission::Mission& m = s.missions[static_cast<size_t>(s.current)];
    if (!m.geometry) { w.known = false; return nullptr; }
    if (w.mission == s.current && w.transform == s.transform)
        return w.known ? &w : nullptr;
    w = LevelWaterState{};
    w.mission = s.current;
    w.transform = s.transform;
    const UINT up = g_waterConfig.upAxis < 3u ? g_waterConfig.upAxis : 2u;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    w.cellSurface.assign(m.cells.size(), nan);
    std::vector<int> queue;
    UINT surfaces = 0, waterCells = 0;
    for (size_t ci = 0; ci < m.cells.size(); ++ci)
    {
        const auto& cell = m.cells[ci];
        if (cell.medium != 2) continue;
        ++waterCells;
        for (uint32_t k = 0; k < cell.polyCount; ++k)
        {
            const auto& q = m.polys[cell.polyStart + k];
            if (q.target < 0 || static_cast<size_t>(q.target) >= m.cells.size() ||
                m.cells[q.target].medium != 1 || q.vertexCount < 3) continue;
            // Level, with the air above: the cell's inside is below the
            // plane (its normal, turned to point inside, points down).
            const float* plane = &m.planes[q.plane * 4u];
            float normal[3], inside[3] = { plane[0] * m.insideSign,
                plane[1] * m.insideSign, plane[2] * m.insideSign };
            EngineFromMission(s.transform, inside, normal);
            if (normal[up] > -0.9f) continue;
            float corners[64][3];
            const UINT n = (std::min<UINT>)(q.vertexCount, 64u);
            for (UINT v = 0; v < n; ++v)
                EngineFromMission(s.transform, &m.polyVertices[(q.vertexStart + v) * 3u],
                    corners[v]);
            for (UINT v = 1; v + 1 < n; ++v)
                for (const UINT c : { 0u, v, v + 1u })
                    w.triangles.insert(w.triangles.end(), corners[c], corners[c] + 3);
            float height = 0.0f;
            for (UINT v = 0; v < n; ++v) height += corners[v][up];
            height /= static_cast<float>(n);
            if (!(w.cellSurface[ci] == w.cellSurface[ci]) || height > w.cellSurface[ci])
                w.cellSurface[ci] = height;
            ++surfaces;
        }
        if (w.cellSurface[ci] == w.cellSurface[ci]) queue.push_back(static_cast<int>(ci));
    }
    // Water cells without a surface of their own take the nearest one
    // through the water.
    for (size_t head = 0; head < queue.size(); ++head)
    {
        const auto& cell = m.cells[queue[head]];
        for (uint32_t k = 0; k < cell.polyCount; ++k)
        {
            const int next = m.polys[cell.polyStart + k].target;
            if (next < 0 || static_cast<size_t>(next) >= m.cells.size() ||
                m.cells[next].medium != 2 ||
                w.cellSurface[next] == w.cellSurface[next]) continue;
            w.cellSurface[next] = w.cellSurface[queue[head]];
            queue.push_back(next);
        }
    }
    w.known = true;
    w.waterCells = waterCells;
    w.key = (static_cast<uint64_t>(s.current + 1) << 8) | static_cast<uint64_t>(s.transform + 1) |
        (static_cast<uint64_t>(m.cells.size()) << 32);
    ContextLog("[WATER] LEVEL " + m.name + " WaterCells=" + std::to_string(waterCells) +
        " Surfaces=" + std::to_string(surfaces) +
        " Triangles=" + std::to_string(w.triangles.size() / 9));
    return &w;
}

// Known mission with no water surface portals: skip surface capture and the
// refraction compute pass unless diagnostics are explicitly requested.
static bool LevelWaterIsDry()
{
    const LevelWaterState* w = LevelWaterForFrame();
    return w && w->triangles.empty() &&
        !g_waterConfig.logSurfaces && g_waterConfig.debugView == 0;
}

// With level data: whether the camera's cell is water, and the height of
// the surface above it. False with *known = false when no level matched.
static bool LevelCameraUnderwater(const float camera[3], float* plane, bool* known)
{
    *known = false;
    const LevelWaterState* w = LevelWaterForFrame();
    if (!w) return false;
    *known = true;
    if (w->waterCells == 0) return false;
    const auto& s = g_missionLights;
    const DarkMission::Mission& m = s.missions[static_cast<size_t>(s.current)];
    float at[3];
    MissionFromEngine(s.transform, camera, at);
    const int cell = m.FindCell(at);
    if (cell < 0 || m.cells[cell].medium != 2) return false;
    const UINT up = g_waterConfig.upAxis < 3u ? g_waterConfig.upAxis : 2u;
    const float height = w->cellSurface[cell];
    // A pocket with no surface found: as if a few units overhead.
    *plane = height == height ? height : camera[up] + 4.0f;
    return true;
}

// Whether the bound pixel-shader texture is a cut-out decal (see
// WaterRefractionConfig::maxCutout). Unknown counts as a decal until read.
static bool WaterTextureIsCutout(ID3D11DeviceContext* context, float maxHoles)
{
    if (maxHoles <= 0.0f || maxHoles >= 1.0f) return false;
    ID3D11ShaderResourceView* t0 = nullptr;
    context->PSGetShaderResources(0, 1, &t0);
    if (!t0) return false;
    ID3D11Resource* r = nullptr;
    t0->GetResource(&r);
    t0->Release();
    if (!r) return false;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    r->GetType(&dim);
    int cutout = 0;
    if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        cutout = SmokeTextures::Cutout(context, static_cast<ID3D11Texture2D*>(r),
            g_frame.load(std::memory_order_relaxed), maxHoles);
    r->Release();
    return cutout != 0;
}

// Called right after each world draw, while its targets are still bound.
template<class DrawFn>
static void WaterObserveDraw(ID3D11DeviceContext* context,
    const V19ViewmodelDrawScope& scope, DrawFn draw)
{
    SmokeLoadConfig();
    WaterLoadConfig();
    TranslucencyLoadConfig();
    // Cheap global gates first: most draws (HUD, post-process, hook passes)
    // leave here before any pipeline-state query is made.
    const bool common = context && !g_insideHookPass &&
        !IsDLSSPostProcessFrame() && g_dlssWorldColorTexture &&
        g_originalOMSetRenderTargetsAndUAVs;
    const bool smokeViable = common && g_smokeConfig.enabled;
    // When SharedCapture is on with TranslucentLayer active, TranslucentLayer
    // already records SurfaceLayer + SurfaceDepth for every alpha-over surface;
    // skip water's redundant replay capture completely. Also skip on dry levels.
    const bool waterShared = g_waterConfig.sharedCapture &&
        g_translucentConfig.enabled && !g_waterConfig.logSurfaces;
    const bool waterViable = common && g_waterConfig.enabled &&
        !waterShared && !LevelWaterIsDry() &&
        !scope.viewmodel && !g_v19Viewmodel.isolateDepthWritingGeometry;
    if (!smokeViable && !waterViable) return;
    // Both smoke and water are alpha-blended: skip every opaque draw before
    // querying vertex buffers, textures or placement records.
    const DrawBlendInfo& blendInfo = DrawStateBlend(context);
    if (!blendInfo.blendEnable) return;
    // Particle sprites are never water: a sprite turned toward a camera
    // looking down lies level and was taken for water.
    const bool particle = SmokeIsParticle(context, false);
    if (particle && smokeViable && SmokeIsParticle(context, true) &&
        SmokeBlendMatches(context))
    {
        // Diagnostic: smoke draws seen and captured, per frame, logged when
        // the counts change (to find frames where smoke is missed).
        static uint64_t countFrame = UINT64_MAX;
        static UINT seen = 0, captured = 0, onWeapon = 0;
        static UINT lastSeen = UINT_MAX, lastCaptured = UINT_MAX, lastWeapon = UINT_MAX;
        static UINT changeLogs = 0;
        const uint64_t now = g_frame.load(std::memory_order_relaxed);
        if (countFrame != now)
        {
            if (countFrame != UINT64_MAX &&
                (seen != lastSeen || captured != lastCaptured || onWeapon != lastWeapon) &&
                (++changeLogs <= 60 || changeLogs % 200 == 0))
                ContextLog("[SMOKE] COUNTS Frame=" + std::to_string(countFrame) +
                    " Seen=" + std::to_string(seen) +
                    " Captured=" + std::to_string(captured) +
                    " SentToWeaponLayer=" + std::to_string(onWeapon));
            lastSeen = seen; lastCaptured = captured; lastWeapon = onWeapon;
            seen = captured = onWeapon = 0;
            countFrame = now;
        }
        ++seen;
        if (scope.viewmodel) ++onWeapon;
        else if (g_smoke.ObserveDraw(context, now, g_dlssWorldColorTexture,
                &CompileHookShader, g_originalOMSetRenderTargetsAndUAVs, draw))
            ++captured;
    }
    if (particle || !waterViable) return;
    if (blendInfo.blendOp != D3D11_BLEND_OP_ADD ||
        blendInfo.destBlend != D3D11_BLEND_INV_SRC_ALPHA ||
        (blendInfo.srcBlend != D3D11_BLEND_SRC_ALPHA && blendInfo.srcBlend != D3D11_BLEND_ONE))
        return;
    if (WaterTextureIsCutout(context, g_waterConfig.maxCutout)) return;
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    // A placed object (a window pane, a decal) carries a per-draw model
    // transform; the level's own water surfaces do not.
    const bool placedObject = DrawStatePlacement(context, frame).hasMatrix;
    if (placedObject && g_waterConfig.skipObjects)
    {
        static UINT skippedLogs = 0;
        if (g_waterConfig.logSurfaces && ++skippedLogs <= 20)
            ContextLog("[WATER] SKIPPED placed object Frame=" + std::to_string(frame));
        return;
    }
    WaterRefraction::Surface surface{};
    // Reached only when SharedCapture=0, Translucency is disabled, or
    // LogSurfaces=1 (diagnostic mode): run water's own full capture.
    if (!g_water.ObserveDraw(context, frame, g_dlssWorldColorTexture,
            &CompileHookShader, g_originalOMSetRenderTargetsAndUAVs, draw,
            g_waterConfig.logSurfaces ? &surface : nullptr, false))
        return;
    if (!g_waterConfig.logSurfaces) return;
    // Each kind of see-through surface once, to tell water from the rest.
    struct Seen { const void* ps; UINT bytes, stride, w, h; };
    static Seen seen[96];
    static UINT seenCount = 0;
    for (UINT i = 0; i < seenCount; ++i)
        if (seen[i].ps == surface.ps && seen[i].bytes == surface.vertexBytes &&
            seen[i].stride == surface.stride && seen[i].w == surface.textureWidth &&
            seen[i].h == surface.textureHeight)
            return;
    if (seenCount >= 96) return;
    seen[seenCount++] = { surface.ps, surface.vertexBytes, surface.stride,
        surface.textureWidth, surface.textureHeight };
    std::ostringstream line;
    line << "[WATER] SURFACE #" << seenCount << " Frame=" << frame
         << " Route=" << (scope.active ? "late" : "direct")
         << " VS=" << surface.vs << " PS=" << surface.ps
         << " VB=" << surface.vertexBytes << "/" << surface.stride
         << " Texture0=" << surface.textureWidth << "x" << surface.textureHeight
         << " Format=" << surface.textureFormat
         << " SrcBlend=" << surface.srcBlend
         << " DepthFunc=" << surface.depthFunc;
    ContextLog(line.str());
}

// Under water: the camera below a remembered pool surface. Caustics on the
// render-size world image here; the view's wobble is applied after
// upscaling, in the weapon composite (g_underwaterDistortion).
static void RunUnderwaterPass(ID3D11DeviceContext* context, uint64_t frame)
{
    static float amount = 0.0f;
    static bool wasUnder = false;
    float projection[16]{}, view[16]{}, camera[3]{};
    bool under = false;
    float plane = 0.0f;
    const LevelWaterState* level = LevelWaterForFrame();
    if (g_waterConfig.enabled && g_waterConfig.underwater &&
        !(level && level->waterCells == 0) &&
        GetCurrentWorldCameraState(projection, view, camera, nullptr))
    {
        g_water.Poll(context, frame);
        // The level says which cells are water; otherwise the pools seen
        // from above are remembered and the camera tested against them.
        bool known = false;
        under = LevelCameraUnderwater(camera, &plane, &known);
        if (!known)
            under = g_water.CameraUnderwater(camera, g_waterConfig.upAxis, &plane);
    }
    // Eases in and out over about a sixth of a second.
    amount = (std::max)(0.0f, (std::min)(1.0f, amount + (under ? 0.1f : -0.1f)));
    g_underwaterDistortion = amount * g_waterConfig.underwaterDistortion *
        float(DLSSOutputHeight()) / 1080.0f;
    if (under != wasUnder)
    {
        ContextLog(std::string("[WATER] ") + (under ? "Under water" : "Out of the water") +
            " Frame=" + std::to_string(frame) + (under ? " Surface=" +
                std::to_string(plane) : std::string()));
        wasUnder = under;
    }
    if (!under || g_waterConfig.underwaterCaustics <= 0.0f ||
        !g_dlssWorldColorTexture || !g_dlssWorldColorSRV || !g_dlssWorldDepthSRV)
        return;
    if (g_water.ExecuteUnderwater(context, &CompileHookShader,
            g_dlssWorldColorTexture, g_dlssWorldColorSRV, g_dlssWorldDepthSRV,
            g_v19Viewmodel.privateDepthCleared ? g_viewmodelDepthSRV : nullptr,
            projection, view, plane, g_water.ReversedDepth(), g_waterConfig,
            g_originalExecuteCommandList))
        context->CopyResource(g_dlssWorldColorTexture, g_water.Output());
}

static void RunWaterPass(ID3D11DeviceContext* context, uint64_t frame)
{
    GpuProfiler::Mark(context, "Water");
    // Water refraction, from the see-through surfaces captured
    // during the world draws.
    WaterLoadConfig();
    TranslucencyLoadConfig();
    const LevelWaterState* level = LevelWaterForFrame();
    g_water.SetLevelWater(level ? &level->triangles : nullptr,
        level ? level->key : 0, level != nullptr);
    const bool hasIndependent = g_water.DrawsForFrame(frame) > 0;
    const bool useShared = !hasIndependent && g_waterConfig.sharedCapture &&
        g_translucentConfig.enabled && !g_waterConfig.logSurfaces;
    ID3D11ShaderResourceView* sharedSurface = useShared ?
        g_translucent.SurfaceLayerSRV(frame) : nullptr;
    ID3D11ShaderResourceView* sharedDepth = useShared ?
        g_translucent.SurfaceDepthSRV(frame) : nullptr;
    const bool hasSurfaces = hasIndependent || (sharedSurface && sharedDepth);
    if (g_waterConfig.enabled && !LevelWaterIsDry() &&
        g_dlssWorldColorTexture && g_dlssWorldColorSRV &&
        g_dlssWorldDepthSRV && hasSurfaces)
    {
        float waterProjection[16]{}, waterView[16]{}, waterCamera[3]{};
        bool refracted = false;
        if (GetCurrentWorldCameraState(waterProjection, waterView,
                waterCamera, nullptr))
        {
            refracted = g_water.Execute(context, frame,
                g_dlssWorldColorTexture,
                g_dlssWorldColorSRV, g_dlssWorldDepthSRV,
                g_v19Viewmodel.privateDepthCleared
                    ? g_viewmodelDepthSRV : nullptr,
                waterProjection, waterView, g_waterConfig,
                &CompileHookShader, g_originalExecuteCommandList,
                sharedSurface, sharedDepth);
            if (refracted)
                context->CopyResource(g_dlssWorldColorTexture,
                    g_water.Output());
        }
        static uint64_t waterLogs = 0, waterFailures = 0;
        if (++waterLogs <= 8 || waterLogs % 600 == 0 ||
            (!refracted && ++waterFailures <= 8))
            ContextLog("[WATER] Frame=" + std::to_string(frame) +
                " Surfaces=" + std::to_string(useShared ?
                    g_translucent.SurfaceDrawsForFrame(frame) :
                    g_water.DrawsForFrame(frame)) +
                " Shared=" + std::to_string(useShared ? 1 : 0) +
                " DepthOnly=" + std::to_string(g_water.DepthOnlyForFrame(frame)) +
                " Applied=" + std::to_string(refracted ? 1 : 0) +
                " LevelWater=" + std::to_string(g_water.LevelWaterActive() ? 1 : 0) +
                " LevelTriangles=" + std::to_string(g_water.LevelWaterTriangles()) +
                " WeaponDrawn=" + std::to_string(
                    g_v19Viewmodel.privateDepthCleared ? 1 : 0) +
                " WeaponOnOwnLayer=" + std::to_string(
                    g_vmLayerFrame == frame ? 1 : 0) +
                " Error=" + g_water.Error());
    }
    RunUnderwaterPass(context, frame);
}

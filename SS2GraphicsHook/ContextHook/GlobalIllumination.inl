// ContextHook/GlobalIllumination.inl
// EXPERIMENTAL. Screen-space bounce lighting ([ScreenSpaceGI]; see
// ScreenSpaceGI.h): settings and the pass.
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

#include "../ScreenSpaceGI.h"

static ScreenSpaceGI g_screenSpaceGI;
static ScreenSpaceGIConfig g_screenSpaceGIConfig{};
static bool g_screenSpaceGIConfigLoaded = false;

static float ScreenSpaceGIReadFloat(const wchar_t* key, float fallback)
{
    wchar_t defaultText[64]{};
    swprintf_s(defaultText, _countof(defaultText), L"%.8g",
        static_cast<double>(fallback));
    wchar_t valueText[128]{};
    GetPrivateProfileStringW(L"ScreenSpaceGI", key, defaultText,
        valueText, static_cast<DWORD>(_countof(valueText)),
        HookIniPath().c_str());
    wchar_t* end = nullptr;
    const double value = std::wcstod(valueText, &end);
    return end != valueText && std::isfinite(value) ?
        static_cast<float>(value) : fallback;
}

static void ScreenSpaceGILoadConfig()
{
    if (g_screenSpaceGIConfigLoaded) return;
    const std::wstring path = HookIniPath();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    g_screenSpaceGIConfigLoaded = true;
    auto giInt = [&](const wchar_t* key, UINT fallback) -> UINT {
        return GetPrivateProfileIntW(L"ScreenSpaceGI", key, fallback, path.c_str());
    };
    auto bounded = [&](const wchar_t* key, float fallback, float lo, float hi) {
        return (std::max)(lo, (std::min)(hi, ScreenSpaceGIReadFloat(key, fallback)));
    };
    auto boundedInt = [&](const wchar_t* key, UINT fallback, UINT lo, UINT hi) -> UINT {
        const UINT value = giInt(key, fallback);
        return value < lo ? lo : (value > hi ? hi : value);
    };
    g_screenSpaceGIConfig.enabled = giInt(L"Enabled", 0u) != 0u;
    g_screenSpaceGIConfig.strength = bounded(L"Strength", 0.35f, 0.0f, 8.0f);
    g_screenSpaceGIConfig.maxDistance = bounded(L"MaxDistance", 16.0f, 0.25f, 96.0f);
    g_screenSpaceGIConfig.thickness = bounded(L"Thickness", 0.18f, 0.01f, 1.0f);
    g_screenSpaceGIConfig.normalBias = bounded(L"NormalBias", 0.08f, 0.001f, 0.4f);
    g_screenSpaceGIConfig.maxRadiance = bounded(L"MaxRadiance", 8.0f, 0.05f, 64.0f);
    g_screenSpaceGIConfig.rays = boundedInt(L"Rays", 2u, 1u, 16u);
    g_screenSpaceGIConfig.steps = boundedInt(L"Steps", 32u, 4u, 128u);
    // [ScreenSpaceGI] Quality: a one-switch trace preset. High is the
    // default trace (2 rays, 32 steps); Performance roughly halves the GI
    // cost (1 ray, 24 steps). Custom (the default) keeps Rays/Steps above.
    {
        wchar_t qualityText[32]{};
        GetPrivateProfileStringW(L"ScreenSpaceGI", L"Quality", L"Custom",
            qualityText, static_cast<DWORD>(_countof(qualityText)), path.c_str());
        if (_wcsicmp(qualityText, L"High") == 0)
        { g_screenSpaceGIConfig.rays = 2u; g_screenSpaceGIConfig.steps = 32u; }
        else if (_wcsicmp(qualityText, L"Performance") == 0)
        { g_screenSpaceGIConfig.rays = 1u; g_screenSpaceGIConfig.steps = 24u; }
    }
    g_screenSpaceGIConfig.bounces = boundedInt(L"Bounces", 2u, 1u, 8u);
    g_screenSpaceGIConfig.maxHistory = boundedInt(L"HistoryFrames", 32u, 1u, 128u);
    g_screenSpaceGIConfig.denoisePasses = boundedInt(L"DenoisePasses", 3u, 0u, 5u);
    g_screenSpaceGIConfig.albedoTint = bounded(L"AlbedoTint", 0.5f, 0.0f, 1.0f);
    g_screenSpaceGIConfig.occlusion = bounded(L"Occlusion", 1.5f, 0.0f, 6.0f);
    g_screenSpaceGIConfig.sourceBoost = bounded(L"SourceBoost", 6.0f, 0.0f, 32.0f);
    g_screenSpaceGIConfig.occlusionRadius =
        bounded(L"OcclusionRadius", 3.0f, 0.25f, 16.0f);
    g_screenSpaceGIConfig.bounceThreshold =
        bounded(L"BounceThreshold", 0.2f, 0.0f, 0.9f);
    g_screenSpaceGIConfig.bounceDecay = bounded(L"BounceDecay", 0.5f, 0.0f, 0.95f);
    g_screenSpaceGIConfig.debugView = boundedInt(L"DebugView", 0u, 0u, 7u);
    g_screenSpaceGIConfig.levelTrace = giInt(L"LevelTrace", 1u) != 0u;
    g_screenSpaceGIConfig.levelAlbedo = bounded(L"LevelAlbedo", 0.5f, 0.0f, 4.0f);
    g_screenSpaceGIConfig.levelReach = bounded(L"LevelReach", 32.0f, 2.0f, 128.0f);
    g_screenSpaceGIConfig.levelMaxCells = boundedInt(L"LevelMaxCells", 16u, 4u, 128u);
    g_screenSpaceGIConfig.levelRays = boundedInt(L"LevelRays", 1u, 0u, 16u);
    g_screenSpaceGIConfig.halfDepthTrace = giInt(L"HalfDepthTrace", 1u) != 0u;
    g_screenSpaceGIConfig.offscreen = giInt(L"Offscreen", 1u) != 0u;
    g_screenSpaceGIConfig.offscreenStrength =
        bounded(L"OffscreenStrength", 1.0f, 0.0f, 8.0f);
    g_screenSpaceGIConfig.offscreenRange =
        bounded(L"OffscreenRange", 24.0f, 2.0f, 96.0f);
    g_screenSpaceGIConfig.engineLights =
        bounded(L"EngineLights", 0.5f, 0.0f, 8.0f);
    if (g_screenSpaceGIConfig.enabled)
        ContextLog("[SSGI] Screen-space ray tracing enabled Rays=" +
            std::to_string(g_screenSpaceGIConfig.rays) + " Steps=" +
            std::to_string(g_screenSpaceGIConfig.steps) + " Strength=" +
            std::to_string(g_screenSpaceGIConfig.strength) + " Bounces=" +
            std::to_string(g_screenSpaceGIConfig.bounces) + " BounceDecay=" +
            std::to_string(g_screenSpaceGIConfig.bounceDecay));
}

// The recognised level on the GPU, for tracing GI rays through its walls
// (ScreenSpaceGI.h, Level*): built once per level from the decoded mission.
struct LevelGeometryGPU
{
    ID3D11Device* device = nullptr;
    int mission = -1;
    int transform = 0;
    static constexpr int kViews = ScreenSpaceGI::kLevelViews;
    ID3D11Buffer* buffers[kViews]{};
    ID3D11ShaderResourceView* views[kViews]{};
    bool ready = false;
    bool failed = false;
};
static LevelGeometryGPU g_levelGeometry;
static void LevelGeometryRelease()
{
    auto& g = g_levelGeometry;
    for (int i = 0; i < LevelGeometryGPU::kViews; ++i)
    {
        if (g.views[i]) { g.views[i]->Release(); g.views[i] = nullptr; }
        if (g.buffers[i]) { g.buffers[i]->Release(); g.buffers[i] = nullptr; }
    }
    g.ready = false;
    g.mission = -1;
}
static void LevelGeometryResetDevice()
{
    LevelGeometryRelease();
    auto& g = g_levelGeometry;
    if (g.device) { g.device->Release(); g.device = nullptr; }
    g.failed = false;
}
template<class T>
static bool LevelGeometryBuffer(ID3D11Device* device, const std::vector<T>& data,
    ID3D11Buffer** buffer, ID3D11ShaderResourceView** view)
{
    if (data.empty()) return false;
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = static_cast<UINT>(data.size() * sizeof(T));
    bd.Usage = D3D11_USAGE_IMMUTABLE;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = sizeof(T);
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = data.data();
    D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
    vd.Format = DXGI_FORMAT_UNKNOWN;
    vd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    vd.Buffer.NumElements = static_cast<UINT>(data.size());
    return SUCCEEDED(device->CreateBuffer(&bd, &init, buffer)) &&
        SUCCEEDED(device->CreateShaderResourceView(*buffer, &vd, view));
}
// This frame's level views and the camera's cell, or false.
static bool LevelGeometryForFrame(ID3D11DeviceContext* context, const float camera[3],
    ID3D11ShaderResourceView* views[LevelGeometryGPU::kViews], int* cameraCell)
{
    auto& g = g_levelGeometry;
    const auto& s = g_missionLights;
    if (!g_screenSpaceGIConfig.levelTrace || s.current < 0 ||
        !s.loaded.load(std::memory_order_acquire)) return false;
    const DarkMission::Mission& m = s.missions[static_cast<size_t>(s.current)];
    if (!m.geometry) return false;
    ID3D11Device* device = nullptr;
    context->GetDevice(&device);
    if (!device) return false;
    if (device != g.device)
    {
        LevelGeometryRelease();
        if (g.device) g.device->Release();
        g.device = device;
        g.failed = false;
    }
    else device->Release();
    if (!g.ready || g.mission != s.current || g.transform != s.transform)
    {
        if (g.failed && g.mission == s.current) return false;
        LevelGeometryRelease();
        g.mission = s.current;
        g.transform = s.transform;
        const UINT64 start = GetTickCount64();
        // In the engine's axes; planes turned so that inside is positive.
        struct U4 { uint32_t x, y, z, w; };
        struct F4 { float x, y, z, w; };
        std::vector<U4> cells(m.cells.size());
        for (size_t i = 0; i < m.cells.size(); ++i)
            cells[i] = { m.cells[i].planeStart, m.cells[i].planeCount,
                m.cells[i].polyStart, m.cells[i].polyCount };
        std::vector<F4> planes(m.planes.size() / 4);
        for (size_t i = 0; i < planes.size(); ++i)
        {
            float n[3];
            EngineFromMission(s.transform, &m.planes[i * 4], n);
            planes[i] = { n[0] * m.insideSign, n[1] * m.insideSign,
                n[2] * m.insideSign, m.planes[i * 4 + 3] * m.insideSign };
        }
        // Polygons sorted by plane within each cell, so the shader finds
        // the ones on a plane as one run (planePolys: first, count).
        struct U2 { uint32_t x, y; };
        std::vector<U4> polys(m.polys.size());
        std::vector<F4> light(m.polys.size());
        std::vector<U2> planePolys(planes.size(), U2{ 0u, 0u });
        std::vector<F4> mapAxes(m.polys.size() * 2, F4{ 0, 0, 0, 0 });
        std::vector<U4> mapInfo(m.polys.size(), U4{ 0, 0, 0, 0 });
        std::vector<uint32_t> order;
        for (const auto& c : m.cells)
        {
            order.resize(c.polyCount);
            for (uint32_t k = 0; k < c.polyCount; ++k) order[k] = c.polyStart + k;
            std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b)
                { return m.polys[a].plane < m.polys[b].plane; });
            for (uint32_t k = 0; k < c.polyCount; ++k)
            {
                const uint32_t at = c.polyStart + k;
                const auto& q = m.polys[order[k]];
                const bool portal = q.target >= 0 &&
                    static_cast<size_t>(q.target) < m.cells.size();
                polys[at] = { q.vertexStart, q.vertexCount, q.plane,
                    portal ? static_cast<uint32_t>(q.target) : 0xffffffffu };
                light[at] = { q.light[0], q.light[1], q.light[2], q.render ? 1.0f : 0.0f };
                if (q.mapped && q.mapW && q.mapH)
                {
                    // Axes turn with the space; the offsets do not change.
                    float axis[3];
                    EngineFromMission(s.transform, q.mapU, axis);
                    mapAxes[at * 2] = { axis[0], axis[1], axis[2], q.mapU[3] };
                    EngineFromMission(s.transform, q.mapV, axis);
                    mapAxes[at * 2 + 1] = { axis[0], axis[1], axis[2], q.mapV[3] };
                    mapInfo[at] = { q.mapStart, q.mapW, q.mapH, 1u };
                }
                if (q.plane < planePolys.size())
                {
                    U2& run = planePolys[q.plane];
                    if (run.y == 0) run.x = at;
                    ++run.y;
                }
            }
        }
        std::vector<F4> verts(m.polyVertices.size() / 3);
        for (size_t i = 0; i < verts.size(); ++i)
        {
            float v[3];
            EngineFromMission(s.transform, &m.polyVertices[i * 3], v);
            verts[i] = { v[0], v[1], v[2], 1.0f };
        }
        const bool ok =
            LevelGeometryBuffer(g.device, cells, &g.buffers[0], &g.views[0]) &&
            LevelGeometryBuffer(g.device, planes, &g.buffers[1], &g.views[1]) &&
            LevelGeometryBuffer(g.device, polys, &g.buffers[2], &g.views[2]) &&
            LevelGeometryBuffer(g.device, light, &g.buffers[3], &g.views[3]) &&
            LevelGeometryBuffer(g.device, verts, &g.buffers[4], &g.views[4]) &&
            LevelGeometryBuffer(g.device, planePolys, &g.buffers[5], &g.views[5]) &&
            LevelGeometryBuffer(g.device, mapAxes, &g.buffers[6], &g.views[6]) &&
            LevelGeometryBuffer(g.device, mapInfo, &g.buffers[7], &g.views[7]) &&
            LevelGeometryBuffer(g.device, m.lightTexels.empty() ?
                std::vector<uint32_t>(1, 0u) : m.lightTexels, &g.buffers[8], &g.views[8]);
        if (!ok) { LevelGeometryRelease(); g.mission = s.current; g.failed = true; }
        g.ready = ok;
        ContextLog("[SSGI] LEVEL " + m.source + ":" + m.name +
            " Cells=" + std::to_string(cells.size()) +
            " Polygons=" + std::to_string(polys.size()) +
            " Corners=" + std::to_string(verts.size()) +
            " LightMapTexel=" + std::to_string(m.texelBytes) +
            " MappedPolygons=" + std::to_string(m.mappedPolys) + "/" +
            std::to_string(m.mappedPolys + m.unmappedPolys) +
            " Texels=" + std::to_string(m.lightTexels.size()) +
            " BuildMs=" + std::to_string(GetTickCount64() - start) +
            " Uploaded=" + std::to_string(ok ? 1 : 0));
        if (!ok) return false;
    }
    float at[3];
    MissionFromEngine(s.transform, camera, at);
    const int cell = m.FindCell(at);
    if (cell < 0) return false;
    for (int i = 0; i < LevelGeometryGPU::kViews; ++i) views[i] = g.views[i];
    *cameraCell = cell;
    return true;
}

static void RunGlobalIlluminationPass(ID3D11DeviceContext* context, uint64_t frame)
{
    // Add configurable diffuse screen-space bounces to the world before
    // the NGX/native handoff. The current depth and color are sampled;
    // the separate result is copied back only after the command list
    // has finished, so its inputs never alias its output UAV.
    ScreenSpaceGILoadConfig();
    if (g_screenSpaceGIConfig.enabled)
    {
        HitchProbe::Timer hitchGI(HitchProbe::GlobalIllumination);
        GpuProfiler::Mark(context, "GI");
        g_screenSpaceGI.SetMarker(GpuProfiler::Enabled() ? &GpuProfiler::Mark : nullptr);
        float giProjection[16]{}, giView[16]{}, giCamera[3]{};
        float giInverseProjection[16]{}, giInverseView[16]{};
        uint64_t giCameraFrame = UINT64_MAX;
        const bool resourcesReady =
            !g_actorShadowConfig.debugMask && g_dlssWorldColorTexture &&
            g_dlssWorldColorSRV && g_dlssWorldDepthSRV;
        const bool cameraReady = resourcesReady &&
            GetCurrentWorldCameraState(
                giProjection, giView, giCamera, &giCameraFrame) &&
            InvertMatrix4x4(giProjection, giInverseProjection) &&
            InvertMatrix4x4(giView, giInverseView);
        // Motion vectors made for the upscaler this frame (camera
        // plus actor motion). Not generated in native mode.
        ID3D11ShaderResourceView* giMotion = nullptr;
        if (ss2ngx::GetDLSSMode() != ss2ngx::DLSSMode::Native &&
            g_cameraMotionTexture && g_cameraMotionSRV &&
            g_dlssWorldColorTexture)
        {
            D3D11_TEXTURE2D_DESC motionDesc{}, colorDesc{};
            g_cameraMotionTexture->GetDesc(&motionDesc);
            g_dlssWorldColorTexture->GetDesc(&colorDesc);
            if (motionDesc.Width == colorDesc.Width &&
                motionDesc.Height == colorDesc.Height)
                giMotion = g_cameraMotionSRV;
        }
        float giJitterX=0.0f, giJitterY=0.0f;
        GetDLSSViewportJitterForFrame(frame,&giJitterX,&giJitterY);
        // The engine lights met on this frame's object draws.
        if (g_giEngineLights.frame == frame)
            g_screenSpaceGI.SetEngineLights(frame,
                g_giEngineLights.position, g_giEngineLights.color,
                g_giEngineLights.count);
        else
            g_screenSpaceGI.SetEngineLights(frame, nullptr, nullptr, 0);
        // The level's own walls, for rays the depth buffer cannot answer.
        {
            ID3D11ShaderResourceView* levelViews[LevelGeometryGPU::kViews]{};
            int cameraCell = -1;
            const bool level = cameraReady &&
                LevelGeometryForFrame(context, giCamera, levelViews, &cameraCell);
            g_screenSpaceGI.SetLevel(frame, level ? levelViews : nullptr,
                level ? cameraCell : -1);
            static uint64_t levelLogs = 0;
            static bool lastLevel = false;
            if (level != lastLevel || (++levelLogs % 1800) == 0)
            {
                ContextLog("[SSGI] LevelTrace=" + std::to_string(level ? 1 : 0) +
                    " CameraCell=" + std::to_string(cameraCell) +
                    " Frame=" + std::to_string(frame));
                lastLevel = level;
            }
        }
        const bool giSucceeded = cameraReady &&
            g_screenSpaceGI.Execute(context, frame,
                g_dlssWorldColorTexture,
                g_dlssWorldColorSRV, g_dlssWorldDepthSRV,
                giProjection, giInverseProjection,
                giView, giInverseView,
                g_screenSpaceGIConfig, &CompileHookShader,
                g_originalExecuteCommandList, giJitterX, giJitterY,
                giMotion);
        if (giSucceeded)
            context->CopyResource(g_dlssWorldColorTexture,
                g_screenSpaceGI.Output());
        else if (g_screenSpaceGIConfig.debugView &&
            g_dlssWorldColorRTV)
        {
            // A solid red world identifies a pass/setup failure;
            // shader debug modes use green/magenta/red per pixel.
            const float failedColor[4] = { 0.75f, 0.0f, 0.0f, 1.0f };
            context->ClearRenderTargetView(g_dlssWorldColorRTV,
                failedColor);
        }
        static uint64_t giFrames = 0;
        if (++giFrames <= 8 || giFrames % 600 == 0)
        {
            // Sizes of the buffers the effects read, to confirm
            // colour, depth and viewport all agree.
            D3D11_TEXTURE2D_DESC giColorDesc{}, giDepthDesc{};
            if (g_dlssWorldColorTexture)
                g_dlssWorldColorTexture->GetDesc(&giColorDesc);
            if (g_dlssWorldDepthTexture)
                g_dlssWorldDepthTexture->GetDesc(&giDepthDesc);
            ContextLog("[SSGI] SIZES Color=" +
                std::to_string(giColorDesc.Width) + "x" +
                std::to_string(giColorDesc.Height) + " Depth=" +
                std::to_string(giDepthDesc.Width) + "x" +
                std::to_string(giDepthDesc.Height) + " Render=" +
                std::to_string(DLSSRenderWidth()) + "x" +
                std::to_string(DLSSRenderHeight()));
        }
        if (giFrames <= 8 || giFrames % 600 == 0)
            ContextLog("[SSGI] Frame=" + std::to_string(frame) +
                " Success=" + std::to_string(giSucceeded) +
                " Resources=" + std::to_string(resourcesReady) +
                " Camera=" + std::to_string(cameraReady) +
                " DebugView=" +
                std::to_string(g_screenSpaceGIConfig.debugView) +
                " Remembered=" + std::to_string(
                    g_screenSpaceGI.RememberedLights()) +
                " EngineLights=" + std::to_string(
                    g_screenSpaceGI.EngineLights()) +
                " OutsideLightsUsed=" + std::to_string(
                    g_screenSpaceGI.ActiveLights()));
    }
}

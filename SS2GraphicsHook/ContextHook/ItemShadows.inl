// ContextHook/ItemShadows.inl
// Short screen-space shadows from items and props ([ItemShadows]; see
// ItemScreenShadows.h): settings, item capture and the pass.
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

#include "../ItemScreenShadows.h"
#include "../ObjectBounds.h"

static ItemScreenShadowConfig g_itemShadowConfig;
static ItemScreenShadows g_itemShadows;
static bool g_itemShadowConfigLoaded = false;
static void ItemShadowLoadConfig()
{
    if (g_itemShadowConfigLoaded) return;
    // Called per draw: while the INI is missing, look for it once a frame.
    static uint64_t s_triedFrame = UINT64_MAX;
    const uint64_t tryFrame = g_frame.load(std::memory_order_relaxed);
    if (s_triedFrame == tryFrame) return;
    s_triedFrame = tryFrame;
    const std::wstring& path = HookIniPath();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    g_itemShadowConfigLoaded = true;
    const wchar_t* section = L"ItemShadows";
    auto integer = [&](const wchar_t* key, UINT fallback, UINT lo, UINT hi) -> UINT {
        const UINT value = GetPrivateProfileIntW(section, key, fallback, path.c_str());
        return value < lo ? lo : (value > hi ? hi : value);
    };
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
    auto& cfg = g_itemShadowConfig;
    cfg.enabled = integer(L"Enabled", 0u, 0u, 1u) != 0u;
    cfg.strength = number(L"Strength", 0.55f, 0.0f, 1.0f);
    cfg.itemRadius = number(L"ItemRadius", 2.0f, 0.25f, 8.0f);
    cfg.reach = number(L"Reach", 4.0f, 0.5f, 16.0f);
    cfg.thickness = number(L"Thickness", 0.75f, 0.05f, 8.0f);
    cfg.bias = number(L"Bias", 0.03f, 0.001f, 0.5f);
    cfg.maxDistance = number(L"MaxDistance", 40.0f, 4.0f, 200.0f);
    cfg.steps = integer(L"Steps", 20u, 4u, 48u);
    cfg.softness = integer(L"Softness", 2u, 0u, 4u);
    cfg.debugView = integer(L"DebugView", 0u, 0u, 2u);
    cfg.halfResolution = integer(L"HalfResolution", 1u, 0u, 1u) != 0u;
    ContextLog("[ITEM] CONFIG Enabled=" + std::to_string(cfg.enabled ? 1 : 0) +
        " HalfResolution=" + std::to_string(cfg.halfResolution ? 1 : 0) +
        " Strength=" + std::to_string(cfg.strength) +
        " ItemRadius=" + std::to_string(cfg.itemRadius) +
        " Reach=" + std::to_string(cfg.reach) +
        " Steps=" + std::to_string(cfg.steps));
}

// Records one world object draw (not an actor, not the first-person weapon)
// as a shadow caster: its origin, its measured size once known, and the
// room lights the engine gave it.
// Defined with the level data (MissionLights.inl): catalogued by model name
// or mesh profile.
static bool PropCataloged(ID3D11DeviceContext* context, UINT indexCount,
    UINT startIndex, INT baseVertex);

static void ItemShadowObserveDraw(ID3D11DeviceContext* context,
    UINT indexCount, UINT startIndex, INT baseVertex)
{
    // A catalogued prop casts from the shadow maps already. Its screen-space
    // shadow on top only added pops: it ends at a fixed distance from the
    // camera, holds only the nearest 32 entries (a room of chairs went over
    // and they took turns), and vanishes as the prop leaves the screen.
    if (g_actorShadowConfig.enabled && g_actorShadowConfig.propCasters &&
        g_actorShadowConfig.propMode == 1 &&
        PropCataloged(context, indexCount, startIndex, baseVertex)) return;
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    const DrawPlacementInfo& placement = DrawStatePlacement(context, frame);
    if (placement.status != KexActorDrawIndex::BoundStatus::Ready ||
        !placement.hasMatrix) return;
    const uint32_t drawIndex = placement.drawIndex;
    float matrix[16]{};
    std::memcpy(matrix, placement.matrix, sizeof(matrix));
    float center[3] = { matrix[12], matrix[13], matrix[14] };
    // This part's bounds in world space (row-vector transform), once read.
    float sphere[3]{};
    float sphereRadius = 0.0f;
    float boxLo[3]{}, boxHi[3]{};
    {
        float local[3]{};
        float localRadius = 0.0f;
        if (ObjectBounds::Get(context, frame, indexCount, startIndex,
                baseVertex, local, &localRadius, boxLo, boxHi))
        {
            float scale = 0.0f;
            for (int row = 0; row < 3; ++row)
                scale = (std::max)(scale, std::sqrt(
                    matrix[row * 4] * matrix[row * 4] +
                    matrix[row * 4 + 1] * matrix[row * 4 + 1] +
                    matrix[row * 4 + 2] * matrix[row * 4 + 2]));
            for (int axis = 0; axis < 3; ++axis)
                sphere[axis] = local[0] * matrix[axis] +
                    local[1] * matrix[4 + axis] +
                    local[2] * matrix[8 + axis] + matrix[12 + axis];
            sphereRadius = localRadius * (scale > 0.0f ? scale : 1.0f);
            if (!std::isfinite(sphereRadius) || sphereRadius > 200.0f)
                sphereRadius = 0.0f;
        }
    }
    // Consecutive material ranges of one object share a draw index: the
    // first records the object, the others only add their part's size.
    static uint64_t s_lastFrame = UINT64_MAX;
    static uint32_t s_lastIndex = UINT32_MAX;
    if ((s_lastFrame == frame && s_lastIndex == drawIndex) ||
        g_itemShadows.Known(frame, center))
    {
        g_itemShadows.GrowItem(frame, center, sphere, sphereRadius,
            matrix, boxLo, boxHi);
        s_lastFrame = frame; s_lastIndex = drawIndex;
        return;
    }
    s_lastFrame = frame; s_lastIndex = drawIndex;
    if (g_itemShadows.Full(frame)) return;
    float camera[3]{};
    if (!GetCurrentWorldCameraState(nullptr, nullptr, camera, nullptr)) return;
    KexMutantDrawLights::PointLight sources[2]{};
    UINT sourceCount = 0;
    float otherBrightness = 0.0f;
    if (KexMutantDrawLights::GetBoundLightsStatus(context, frame, drawIndex,
            sources, &sourceCount, nullptr, nullptr, &otherBrightness,
            center) != KexMutantDrawLights::LightStatus::Point) return;
    float total = otherBrightness;
    for (UINT i = 0; i < sourceCount; ++i) total += sources[i].brightness;
    if (total <= 0.001f) return;
    float lights[2][3]{};
    float weights[2]{};
    UINT count = 0;
    const float tooClose = g_itemShadowConfig.itemRadius * 0.5f;
    // An object with a light inside its own extent is a light fixture. It
    // casts nothing: not from its own lamp, and not onto the wall it lights.
    for (UINT i = 0; i < sourceCount && i < 2; ++i)
    {
        const float dx = sources[i].position[0] - center[0];
        const float dy = sources[i].position[1] - center[1];
        const float dz = sources[i].position[2] - center[2];
        const float fixture = g_itemShadowConfig.itemRadius * 1.25f;
        if (dx*dx + dy*dy + dz*dz < fixture * fixture) return;
    }
    for (UINT i = 0; i < sourceCount && i < 2; ++i)
    {
        // A light inside the object is the object's own lamp.
        const float dx = sources[i].position[0] - center[0];
        const float dy = sources[i].position[1] - center[1];
        const float dz = sources[i].position[2] - center[2];
        if (dx*dx + dy*dy + dz*dz < tooClose * tooClose) continue;
        // Likewise inside its measured bounds (a vending machine's screen).
        if (sphereRadius > 0.0f)
        {
            const float sx = sources[i].position[0] - sphere[0];
            const float sy = sources[i].position[1] - sphere[1];
            const float sz = sources[i].position[2] - sphere[2];
            if (sx*sx + sy*sy + sz*sz < sphereRadius * sphereRadius) continue;
        }
        // A light on the object's own vertical axis is its lamp head (a
        // standing light pole), or sits straight overhead where the shadow
        // would be hidden under the object anyway.
        {
            const float offset[3] = { dx, dy, dz };
            const UINT up = g_actorShadowConfig.floorUpAxis < 3u ?
                g_actorShadowConfig.floorUpAxis : 2u;
            float horizontal2 = 0.0f;
            for (UINT axis = 0; axis < 3; ++axis)
                if (axis != up) horizontal2 += offset[axis] * offset[axis];
            if (horizontal2 < 0.6f * 0.6f &&
                std::fabs(offset[up]) < 6.0f) continue;
            // A light below the object's base would throw its shadow up the
            // walls; the lightmaps never show that, so neither do we.
            if (offset[up] < -0.5f) continue;
        }
        // Brightness is already weighted by distance to the object, so the
        // share is this light's part of what actually reaches it.
        const float weight = sources[i].brightness / total;
        if (weight < 0.25f) continue;
        std::memcpy(lights[count], sources[i].position, sizeof(lights[count]));
        weights[count++] = weight;
    }
    // The strongest light casts at full strength; a second one only in
    // proportion, so two comparable lights do not make two equal shadows.
    if (count)
    {
        const float top = (std::max)(weights[0], count > 1 ? weights[1] : 0.0f);
        for (UINT i = 0; i < count; ++i)
            weights[i] = weights[i] / top * (std::min)(1.0f, top * 2.0f);
    }
    if (count)
        g_itemShadows.AddItem(frame, center, camera, lights, weights, count,
            sphereRadius > 0.0f ? sphere : nullptr, sphereRadius,
            matrix, boxLo, boxHi);
}

static void RunItemShadowPass(ID3D11DeviceContext* context, uint64_t frame)
{
    // Item shadows: short screen-space shadows cast by world
    // props away from their room lights.
    ItemShadowLoadConfig();
    if (g_itemShadowConfig.enabled && g_dlssWorldColorTexture &&
        g_dlssWorldColorSRV && g_dlssWorldDepthSRV &&
        !g_actorShadowConfig.debugMask)
    {
        HitchProbe::Timer hitchItems(HitchProbe::ItemShadows);
        GpuProfiler::Mark(context, "ItemShadows");
        const bool itemReady = g_itemShadows.Prepare(
            context, g_dlssWorldColorTexture, &CompileHookShader);
        float itemProjection[16]{}, itemView[16]{}, itemCamera[3]{};
        float itemInverseProjection[16]{};
        bool itemApplied = false;
        if (itemReady && g_itemShadows.ItemCount(frame) &&
            GetCurrentWorldCameraState(itemProjection, itemView,
                itemCamera, nullptr) &&
            InvertMatrix4x4(itemProjection, itemInverseProjection))
        {
            float itemJitter[2]{};
            GetDLSSViewportJitterForFrame(frame,
                &itemJitter[0], &itemJitter[1]);
            // With props casting from shadow maps, the screen-space
            // pass only needs to supply the contact shadow.
            ItemScreenShadowConfig itemSettings = g_itemShadowConfig;
            if (g_actorShadowConfig.enabled &&
                g_actorShadowConfig.propCasters)
                itemSettings.reach = (std::min)(itemSettings.reach,
                    g_actorShadowConfig.propItemReach);
            itemApplied = g_itemShadows.Execute(context, frame,
                g_dlssWorldColorSRV, ShadowReceiverDepthSRV(frame),
                g_v19Viewmodel.privateDepthCleared
                    ? g_viewmodelDepthSRV : nullptr,
                itemProjection, itemInverseProjection, itemView,
                itemJitter, itemSettings,
                g_originalExecuteCommandList);
            if (itemApplied)
                context->CopyResource(g_dlssWorldColorTexture,
                    g_itemShadows.Output());
        }
        static uint64_t itemLogs = 0;
        if (++itemLogs <= 12 || itemLogs % 600 == 0)
            ContextLog("[ITEM] Frame=" + std::to_string(frame) +
                " Items=" + std::to_string(
                    g_itemShadows.ItemCount(frame)) +
                " Entries=" + std::to_string(
                    g_itemShadows.LastEntries()) +
                " Applied=" + std::to_string(itemApplied ? 1 : 0) +
                " SeeThroughSkipped=" + std::to_string(g_itemSeeThroughSkipped) +
                " Error=" + g_itemShadows.Error());
    }
}

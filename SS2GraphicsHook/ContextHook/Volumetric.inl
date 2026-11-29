// ContextHook/Volumetric.inl
// EXPERIMENTAL. Volumetric light: haze, light shafts and world shadows
// ([VolumetricLight]; see VolumetricLight.h): settings, light selection and
// the pass.
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

// Volumetric light ([VolumetricLight] in SS2DLSS.ini). See VolumetricLight.h.
#include "../VolumetricLight.h"
static VolumetricLight g_volumetric;
static VolumetricLightConfig g_volumetricConfig;
static void VolumetricLoadConfig()
{
    static unsigned loadedGeneration = 0;
    if (loadedGeneration == g_configGeneration) return;
    const std::wstring& path = HookIniPath();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    loadedGeneration = g_configGeneration;
    const wchar_t* section = L"VolumetricLight";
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
    auto integer = [&](const wchar_t* key, UINT fallback, UINT lo, UINT hi) {
        const UINT value = GetPrivateProfileIntW(section, key, fallback, path.c_str());
        return (std::max)(lo, (std::min)(hi, value));
    };
    auto& cfg = g_volumetricConfig;
    cfg.enabled = integer(L"Enabled", 0u, 0u, 1u) != 0u;
    cfg.density = number(L"Density", 0.01f, 0.0f, 0.5f);
    cfg.intensity = number(L"Intensity", 3.0f, 0.0f, 10.0f);
    cfg.forward = number(L"Forward", 0.5f, -0.9f, 0.9f);
    cfg.maxDistance = number(L"MaxDistance", 40.0f, 4.0f, 128.0f);
    cfg.falloff = number(L"Falloff", 6.0f, 0.25f, 64.0f);
    cfg.range = number(L"Range", 24.0f, 1.0f, 120.0f);
    cfg.noise = number(L"Noise", 0.55f, 0.0f, 1.0f);
    cfg.bias = number(L"Bias", 0.15f, 0.0f, 2.0f);
    cfg.extinction = number(L"Extinction", 1.0f, 0.0f, 4.0f);
    cfg.steps = integer(L"Steps", 32u, 4u, 96u);
    cfg.maxLights = integer(L"MaxLights", 8u, 1u, 8u);
    cfg.roomMapResolution = integer(L"RoomMapResolution", 256u, 256u, 1024u);
    cfg.halfResolution = integer(L"HalfResolution", 1u, 0u, 1u) != 0u;
    cfg.debugView = integer(L"DebugView", 0u, 0u, 2u);
    // The world-shadow experiment is retired: the haze only.
    cfg.haze = true;
    cfg.worldShadows = 0.0f;
    cfg.surfaceFalloff = number(L"SurfaceFalloff", 4.0f, 0.25f, 64.0f);
    cfg.worldSoftness = number(L"WorldSoftness", 1.0f, 0.0f, 4.0f);
    cfg.worldBias = number(L"WorldBias", 0.05f, 0.0f, 1.0f);
    cfg.mode = integer(L"Mode", 1u, 0u, 1u);
    cfg.heavyFog = number(L"HeavyFog", 0.35f, 0.0f, 0.95f);
    cfg.hazeThickness = number(L"HazeThickness", 8.0f, 0.5f, 64.0f);
    cfg.fogHeavyEnd = number(L"FogHeavyEnd", 80.0f, 0.0f, 1000.0f);
    ContextLog("[VOLUME] CONFIG Enabled=" + std::to_string(cfg.enabled ? 1 : 0) +
        " Mode=" + std::to_string(cfg.mode) +
        " HeavyFog=" + std::to_string(cfg.heavyFog) +
        " Haze=" + std::to_string(cfg.haze ? 1 : 0) +
        " WorldShadows=" + std::to_string(cfg.worldShadows) +
        " Density=" + std::to_string(cfg.density) +
        " Intensity=" + std::to_string(cfg.intensity) +
        " Lights=" + std::to_string(cfg.maxLights) +
        " Steps=" + std::to_string(cfg.steps) +
        " HalfResolution=" + std::to_string(cfg.halfResolution ? 1 : 0));
}

static bool VolumetricWantsLights()
{
    VolumetricLoadConfig();
    return g_volumetricConfig.enabled;
}

static void RunVolumetricPass(ID3D11DeviceContext* context, uint64_t frame)
{
    // Volumetric light: the engine's lights through a thin haze,
    // blocked by the room (light-space room cubes) and by characters
    // and props (their shadow maps), so beams and shafts agree with
    // the surface shadows.
    GpuProfiler::Mark(context, "Volumetric");
    VolumetricLoadConfig();
    if (g_volumetricConfig.enabled && g_dlssWorldColorTexture &&
        g_dlssWorldColorSRV && g_dlssWorldDepthSRV)
    {
        float volumeProjection[16]{}, volumeView[16]{}, volumeCamera[3]{};
        bool applied = false;
        // Mode 1: heavy distance fog (the game's own, when it ends close)
        // lights up too: a density that leaves about 5% at its end.
        float fogDensity = 0.0f;
        {
            KexActorDrawIndex::Fog fog;
            ID3D11ShaderResourceView* zones = nullptr;
            if (g_volumetricConfig.mode == 1u &&
                KexActorDrawIndex::FogForFrame(frame, &fog, &zones) &&
                fog.end > 0.5f && fog.end <= g_volumetricConfig.fogHeavyEnd)
                fogDensity = 3.0f / fog.end;
        }
        // Mode 1 lights only the game's own smoke, haze and fog: with none
        // this frame (and no world shadows wanted) there is nothing to do.
        const bool idle = g_volumetricConfig.mode == 1u &&
            g_volumetricConfig.worldShadows <= 0.0f &&
            !g_translucent.HazeForFrame(frame) && fogDensity <= 0.0f;
        if (!idle && GetCurrentWorldCameraState(volumeProjection, volumeView,
                volumeCamera, nullptr))
        {
            // Engine lights met on object draws, with their colour,
            // remembered for five seconds so shafts do not blink as
            // objects leave the view.
            // A light must be seen over a quarter second before it
            // lights the haze: a muzzle flash or spark is gone by
            // then, and does not linger as a remembered light.
            struct KnownLight { float p[3]; float c[3]; uint64_t seen, first; UINT sightings; };
            static KnownLight known[48];
            static UINT knownCount = 0;
            if (g_giEngineLights.frame == frame)
                for (UINT i = 0; i < g_giEngineLights.count && i < 32u; ++i)
                {
                    const float* at = g_giEngineLights.position[i];
                    const float* c = g_giEngineLights.color[i];
                    if (!(c[0] + c[1] + c[2] > 0.0f)) continue;
                    UINT slot = knownCount;
                    for (UINT k = 0; k < knownCount; ++k)
                    {
                        const float dx = known[k].p[0] - at[0];
                        const float dy = known[k].p[1] - at[1];
                        const float dz = known[k].p[2] - at[2];
                        if (dx * dx + dy * dy + dz * dz < 2.25f) { slot = k; break; }
                    }
                    if (slot == knownCount)
                    {
                        if (knownCount < 48u) ++knownCount;
                        else
                        {
                            slot = 0;
                            for (UINT k = 1; k < knownCount; ++k)
                                if (known[k].seen < known[slot].seen) slot = k;
                        }
                        known[slot].first = frame;
                        known[slot].sightings = 0;
                    }
                    // Only the colour's hue is kept: the engine's value
                    // also carries how strongly it lights whichever
                    // object reported it, so the same kind of fixture
                    // came out at different strengths. Every light now
                    // shines at the same level, set by Brightness.
                    const float peak = (std::max)(c[0], (std::max)(c[1], c[2]));
                    std::memcpy(known[slot].p, at, sizeof(float) * 3);
                    for (int ch = 0; ch < 3; ++ch)
                        known[slot].c[ch] = c[ch] / peak;
                    if (known[slot].seen != frame) ++known[slot].sightings;
                    known[slot].seen = frame;
                }
            for (UINT k = 0; k < knownCount;)
            {
                if (frame > known[k].seen + 300) known[k] = known[--knownCount];
                else ++k;
            }
            struct Candidate { float p[3]; float c[3]; int slot; float score;
                float dir[3]; float inner, outer; };
            Candidate candidates[64]{};
            UINT candidateCount = 0;
            // Mode 1 with the level recognised: its own lamps, with their
            // spotlight cones and live brightness, for strong beams.
            const bool levelLamps = g_volumetricConfig.mode == 1u &&
                g_missionLights.current >= 0;
            if (levelLamps)
            {
                VolumeLamp lamps[64];
                const UINT n = MissionVolumeLamps(frame, volumeCamera,
                    g_volumetricConfig.range + g_volumetricConfig.maxDistance,
                    lamps, 64u);
                for (UINT i = 0; i < n; ++i)
                {
                    Candidate& c = candidates[candidateCount++];
                    std::memcpy(c.p, lamps[i].p, sizeof(c.p));
                    std::memcpy(c.c, lamps[i].c, sizeof(c.c));
                    std::memcpy(c.dir, lamps[i].dir, sizeof(c.dir));
                    c.inner = lamps[i].inner;
                    c.outer = lamps[i].outer;
                    c.score = lamps[i].score;
                    c.slot = -1;
                }
            }
            for (UINT k = 0; !levelLamps && k < knownCount && candidateCount < 64u; ++k)
            {
                // Not yet established (a flash), or at the player:
                // the muzzle flash and the player's own lights.
                if (frame - known[k].first < 15 || known[k].sightings < 8)
                    continue;
                const float cx = known[k].p[0] - volumeCamera[0];
                const float cy = known[k].p[1] - volumeCamera[1];
                const float cz = known[k].p[2] - volumeCamera[2];
                if (cx * cx + cy * cy + cz * cz < 2.0f * 2.0f) continue;
                Candidate& c = candidates[candidateCount++];
                std::memcpy(c.p, known[k].p, sizeof(c.p));
                std::memcpy(c.c, known[k].c, sizeof(c.c));
                c.slot = -1;
                c.inner = -1.0f; c.outer = 0.0f;
            }
            // A character/prop shadow map's light is the same engine
            // light: snap to it exactly so its map can be used too.
            if (g_actorShadows.ActorMapsForFrame(frame))
                for (UINT slot = 0; slot < g_actorShadows.ActorMapCount(); ++slot)
                {
                    float at[3]{};
                    if (!g_actorShadows.ActorMapLight(slot, at)) continue;
                    int match = -1;
                    float best = 1.5f * 1.5f;
                    for (UINT i = 0; i < candidateCount; ++i)
                    {
                        const float dx = candidates[i].p[0] - at[0];
                        const float dy = candidates[i].p[1] - at[1];
                        const float dz = candidates[i].p[2] - at[2];
                        const float d2 = dx * dx + dy * dy + dz * dz;
                        if (d2 < best && candidates[i].slot < 0)
                        { best = d2; match = int(i); }
                    }
                    if (match < 0) continue;
                    std::memcpy(candidates[match].p, at, sizeof(float) * 3);
                    candidates[match].slot = int(slot);
                }
            const float reach = g_volumetricConfig.range +
                g_volumetricConfig.maxDistance;
            for (UINT i = 0; i < candidateCount; ++i)
            {
                Candidate& c = candidates[i];
                const float dx = c.p[0] - volumeCamera[0];
                const float dy = c.p[1] - volumeCamera[1];
                const float dz = c.p[2] - volumeCamera[2];
                const float d2 = dx * dx + dy * dy + dz * dz;
                const float strength = 0.2126f * c.c[0] + 0.7152f * c.c[1] +
                    0.0722f * c.c[2];
                if (d2 > reach * reach) c.score = -1.0f;
                else if (!levelLamps) c.score = strength / (1.0f + d2 / 100.0f);
            }
            std::sort(candidates, candidates + candidateCount,
                [](const Candidate& a, const Candidate& b)
                { return a.score > b.score; });
            // Keep each light in the same slot from frame to frame, so
            // its room cube is drawn once rather than every frame.
            static VolumetricLight::Light slots[VolumetricLight::kLights];
            bool used[VolumetricLight::kLights]{};
            int place[VolumetricLight::kLights];
            const UINT wanted = (std::min)(g_volumetricConfig.maxLights,
                VolumetricLight::kLights);
            UINT chosen = 0;
            for (UINT i = 0; i < candidateCount && chosen < wanted; ++i)
                if (candidates[i].score > 0.0f) place[chosen++] = int(i);
            int assigned[VolumetricLight::kLights];
            bool kept[VolumetricLight::kLights]{};
            for (UINT n = 0; n < chosen; ++n)
            {
                assigned[n] = -1;
                const Candidate& c = candidates[place[n]];
                for (UINT s2 = 0; s2 < VolumetricLight::kLights; ++s2)
                {
                    if (used[s2] || !slots[s2].active) continue;
                    const float dx = slots[s2].position[0] - c.p[0];
                    const float dy = slots[s2].position[1] - c.p[1];
                    const float dz = slots[s2].position[2] - c.p[2];
                    if (dx * dx + dy * dy + dz * dz < 0.25f)
                    {
                        assigned[n] = int(s2); used[s2] = true;
                        kept[n] = true; break;
                    }
                }
            }
            for (UINT n = 0; n < chosen; ++n)
            {
                if (assigned[n] >= 0) continue;
                for (UINT s2 = 0; s2 < VolumetricLight::kLights; ++s2)
                    if (!used[s2] && !slots[s2].active)
                    { assigned[n] = int(s2); used[s2] = true; break; }
                if (assigned[n] >= 0) continue;
                for (UINT s2 = 0; s2 < VolumetricLight::kLights; ++s2)
                    if (!used[s2]) { assigned[n] = int(s2); used[s2] = true; break; }
            }
            // Lights fade in over a fifth of a second and fade out the
            // same way while their slot is free, so a light joining or
            // leaving the chosen set does not pop shadows or shafts.
            constexpr float kFadeStep = 1.0f / 12.0f;
            for (UINT s2 = 0; s2 < VolumetricLight::kLights; ++s2)
            {
                if (used[s2] || !slots[s2].active) continue;
                slots[s2].fade -= kFadeStep;
                if (slots[s2].fade <= 0.0f) slots[s2].active = false;
            }
            for (UINT n = 0; n < chosen; ++n)
            {
                if (assigned[n] < 0) continue;
                const Candidate& c = candidates[place[n]];
                auto& slot = slots[assigned[n]];
                std::memcpy(slot.position, c.p, sizeof(slot.position));
                std::memcpy(slot.color, c.c, sizeof(slot.color));
                std::memcpy(slot.direction, c.dir, sizeof(slot.direction));
                slot.coneInner = c.inner;
                slot.coneOuter = c.outer;
                slot.actorSlot = c.slot;
                slot.fade = kept[n] ? (std::min)(1.0f, slot.fade + kFadeStep) :
                    kFadeStep;
                slot.active = true;
            }
            UINT activeLights = 0;
            for (UINT s2 = 0; s2 < VolumetricLight::kLights; ++s2)
                if (slots[s2].active) ++activeLights;
            float positions[VolumetricLight::kLights][4]{};
            static float faceVP[VolumetricLight::kLights * 6][16];
            for (UINT s2 = 0; s2 < VolumetricLight::kLights; ++s2)
            {
                std::memcpy(positions[s2], slots[s2].position, sizeof(float) * 3);
                positions[s2][3] = slots[s2].active ? 1.0f : 0.0f;
                for (UINT face = 0; face < 6; ++face)
                    MutantScreenShadows::FaceMatrix(slots[s2].position, face,
                        faceVP[s2 * 6 + face]);
            }
            const bool roomMaps = g_actorShadows.HasRoomGeometry() &&
                g_actorShadows.RenderVolumeRoomMaps(context, positions,
                    VolumetricLight::kLights,
                    g_volumetricConfig.roomMapResolution,
                    g_volumetricConfig.range + 2.0f,
                    g_originalExecuteCommandList);
            ID3D11ShaderResourceView* actorMaps =
                g_actorShadows.ActorMapsForFrame(frame) ?
                g_actorShadows.ActorMapSRV() : nullptr;
            // A light whose room cube is still waiting its turn (a
            // few are drawn per frame) holds back until it is ready,
            // rather than shining through walls for a frame.
            VolumetricLight::Light shown[VolumetricLight::kLights];
            const UINT readyMask = roomMaps ?
                g_actorShadows.VolumeRoomReadyMask() : ~0u;
            for (UINT s2 = 0; s2 < VolumetricLight::kLights; ++s2)
            {
                shown[s2] = slots[s2];
                if (!((readyMask >> s2) & 1u)) shown[s2].fade = 0.0f;
            }
            float volumeJitter[2]{};
            GetDLSSViewportJitterForFrame(frame, &volumeJitter[0],
                &volumeJitter[1]);
            if (activeLights && g_volumetric.Prepare(context,
                    g_dlssWorldColorTexture, &CompileHookShader))
                applied = g_volumetric.Execute(context, frame,
                    g_dlssWorldColorSRV, g_dlssWorldDepthSRV,
                    GetGeneratedCameraMotionSRV(),
                    g_v19Viewmodel.privateDepthCleared ?
                        g_viewmodelDepthSRV : nullptr,
                    g_translucent.LiftedSRV(frame),
                    volumeProjection, volumeView, volumeJitter,
                    shown, faceVP,
                    roomMaps ? g_actorShadows.VolumeRoomSRV() : nullptr,
                    g_actorShadows.VolumeRoomResolution(),
                    actorMaps, g_actorShadows.ActorMapResolution(),
                    g_volumetricConfig, g_originalExecuteCommandList,
                    g_translucent.LayerSRV(frame), g_translucent.HazeDepthSRV(frame),
                    fogDensity);
            if (applied)
                context->CopyResource(g_dlssWorldColorTexture,
                    g_volumetric.Output());
            static uint64_t volumeLogs = 0;
            if (++volumeLogs <= 12 || volumeLogs % 600 == 0)
                ContextLog("[VOLUME] Frame=" + std::to_string(frame) +
                    " Lights=" + std::to_string(chosen) +
                    " Active=" + std::to_string(activeLights) +
                    " Known=" + std::to_string(knownCount) +
                    " LevelLamps=" + std::to_string(levelLamps ? 1 : 0) +
                    " HazeSprites=" + std::to_string(g_translucent.HazeForFrame(frame)) +
                    " FogDensity=" + std::to_string(fogDensity) +
                    " RoomCubes=" + std::to_string(roomMaps ? 1 : 0) +
                    " CubesRedrawn=" + std::to_string(
                        g_actorShadows.VolumeMapsRendered()) +
                    " CharacterMaps=" + std::to_string(actorMaps ? 1 : 0) +
                    " Applied=" + std::to_string(applied ? 1 : 0) +
                    " Error=" + g_volumetric.Error());
        }
    }
}

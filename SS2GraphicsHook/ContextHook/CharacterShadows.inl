// ContextHook/CharacterShadows.inl
// Character, corpse and prop shadow maps ([ActorShadows]; see
// MutantScreenShadows.h): settings and the pass at the world handoff.
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

static MutantScreenShadows g_actorShadows{};

struct ActorShadowConfig
{
    bool enabled = false;
    bool loaded = false;
    UINT debugMask = 0;
    UINT shadowMapResolution = 512;
    float distance = 64.0f;
    float primaryMaxDistance = 64.0f;
    float secondaryMaxDistance = 12.0f;
    float thickness = 0.045f;
    float strength = 0.82f;
    float stepLength = 0.040f;
    float softRadius = 1.0f;
    float casterExpandRadius = 0.60f;
    float gapFillRadius = 1.0f;
    float gapFillStrength = 0.45f;
    float depthSigma = 0.0010f;
    float endFade = 0.20f;

    // Post-filter controls for the geometry shadow map.
    float shadowGamma = 0.68f;
    float filterRadius = 2.0f;
    float artifactReject = 0.07f;
    UINT lightRiseFrames = 3;
    UINT lightFadeFrames = 8;
    float lightBrightnessReference = 4.0f;
    float secondaryMinLightRatio = 0.55f;
    UINT missingLightHoldFrames = 2;
    bool floorSeparation = true;
    // Shadows go under the game's distance fog instead of darkening it.
    bool fogAware = true;
    UINT floorBlockerSteps = 12, floorUpAxis = 2;
    float floorSeparationBias = 0.12f;
    UINT occluderSteps = 0;
    float occluderRadius = 0.38f;
    float receiverLightRelief = 0.65f;
    UINT sourceIsolation = 0;
    UINT offscreenHoldFrames = 180;
    // World props as shadow-map casters, remembered while off screen.
    // propMode: 0 = off, 1 = catalogued props only (ActorMeshProfiles,
    // p.prop), 2 = every placed object (the older behaviour).
    bool propCasters = false;
    UINT propMode = 1;
    UINT propMaxIndices = 30000;
    float propItemReach = 1.0f;
    // 1 = the room is captured into each light's own depth cube, so a
    // shadow never passes through a wall (light-space). 0 = the older
    // screen-space test.
    UINT occlusion = 1;

    // Compatibility values for the unchanged Composite signature; the
    // geometry map does not trace screen-space rays or use a fixed direction.
    float screenStepPixels = 0.75f;
    UINT maxSteps = 512;
    float direction[3] = { -0.35f, -0.25f, -0.90f };
};
static ActorShadowConfig g_actorShadowConfig{};

static void ActorShadowLoadConfig()
{
    if (g_actorShadowConfig.loaded) return;
    const std::wstring path = HookIniPath();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    g_actorShadowConfig.loaded = true;
    const wchar_t* section = L"ActorShadows";
    g_actorShadowConfig.enabled = GetPrivateProfileIntW(
        section, L"Enabled", 1, path.c_str()) != 0;
    const UINT requestedShadowMapResolution = GetPrivateProfileIntW(
        section, L"ShadowMapResolution", 512u, path.c_str());
    g_actorShadows.ConfigureShadowMapResolution(requestedShadowMapResolution);
    g_actorShadowConfig.shadowMapResolution = g_actorShadows.ShadowMapResolution();
    if (requestedShadowMapResolution != g_actorShadowConfig.shadowMapResolution)
        ContextLog("[ACTOR] Invalid ShadowMapResolution=" +
            std::to_string(requestedShadowMapResolution) +
            "; using 512. Valid: 256, 512, 1024, 2048.");
    g_actorShadowConfig.debugMask = (std::min)(6u,
        GetPrivateProfileIntW(section, L"DebugMask", 0, path.c_str()));
    auto number = [&](const wchar_t* key, float fallback)
    {
        wchar_t defaultText[32]{};
        swprintf_s(defaultText, _countof(defaultText), L"%.6g",
            static_cast<double>(fallback));
        wchar_t value[64]{};
        GetPrivateProfileStringW(section, key, defaultText, value,
            static_cast<DWORD>(_countof(value)), path.c_str());
        wchar_t* end = nullptr;
        const float result = std::wcstof(value, &end);
        return end && end != value && std::isfinite(result) ? result : fallback;
    };
    g_actorShadowConfig.distance = (std::max)(0.25f,
        (std::min)(120.0f, number(L"MaxDistance", 48.0f)));
    g_actorShadowConfig.primaryMaxDistance = (std::max)(0.25f,
        (std::min)(120.0f, number(L"PrimaryMaxDistance",
            g_actorShadowConfig.distance)));
    g_actorShadowConfig.secondaryMaxDistance = (std::max)(0.25f,
        (std::min)(120.0f, number(L"SecondaryMaxDistance",
            (std::min)(g_actorShadowConfig.distance, 32.0f))));
    g_actorShadowConfig.strength = (std::max)(0.0f,
        (std::min)(1.0f, number(L"Strength", 0.82f)));
    g_actorShadowConfig.softRadius = (std::max)(0.0f,
        (std::min)(4.0f, number(L"SoftRadiusPixels", 1.0f)));
    g_actorShadowConfig.gapFillRadius = (std::max)(0.0f,
        (std::min)(2.0f, number(L"GapFillRadiusPixels", 1.0f)));
    g_actorShadowConfig.gapFillStrength = (std::max)(0.0f,
        (std::min)(1.0f, number(L"GapFillStrength", 0.45f)));
    g_actorShadowConfig.depthSigma = (std::max)(0.00002f,
        (std::min)(0.02f, number(L"DepthSigma", 0.0010f)));
    g_actorShadowConfig.shadowGamma = (std::max)(0.35f,
        (std::min)(1.5f, number(L"ShadowGamma", 0.68f)));
    g_actorShadowConfig.filterRadius = (std::max)(0.5f,
        (std::min)(2.0f, number(L"FilterRadiusPixels", 2.0f)));
    g_actorShadowConfig.artifactReject = (std::max)(0.0f,
        (std::min)(0.45f, number(L"ArtifactReject", 0.07f)));
    g_actorShadowConfig.lightRiseFrames =
        (std::max)(1u, (std::min)(30u, GetPrivateProfileIntW(section,
            L"LightRiseFrames", GetPrivateProfileIntW(section,
                L"LightSwitchConfirmFrames", 2u, path.c_str()),
            path.c_str())));
    g_actorShadowConfig.lightFadeFrames =
        (std::max)(1u, (std::min)(60u, GetPrivateProfileIntW(section,
            L"LightFadeFrames", GetPrivateProfileIntW(section,
                L"LightTransitionFrames", 2u, path.c_str()),
            path.c_str())));
    g_actorShadowConfig.lightBrightnessReference =
        (std::max)(0.1f, (std::min)(32.0f,
            number(L"LightBrightnessReference", 4.0f)));
    g_actorShadowConfig.secondaryMinLightRatio =
        (std::max)(0.0f, (std::min)(0.95f,
            number(L"SecondaryMinLightRatio", 0.90f)));
    g_actorShadowConfig.missingLightHoldFrames =
        (std::min)(4u, GetPrivateProfileIntW(section,
            L"MissingLightHoldFrames", 0u, path.c_str()));
    g_actorShadowConfig.occluderSteps =
        (std::min)(20u, GetPrivateProfileIntW(section,
            L"OccluderSteps", 0u, path.c_str()));
    g_actorShadowConfig.occluderRadius = (std::max)(0.08f,
        (std::min)(0.8f, number(L"OccluderRadius", 0.30f)));
    g_actorShadowConfig.receiverLightRelief = (std::max)(0.0f,
        (std::min)(1.0f, number(L"ReceiverLightRelief", 0.65f)));
    const UINT rawSourceIsolation = GetPrivateProfileIntW(section,
        L"SourceIsolation", 0u, path.c_str());
    g_actorShadowConfig.sourceIsolation =
        rawSourceIsolation <= 2u ? rawSourceIsolation : 0u;
    g_actorShadowConfig.offscreenHoldFrames = (std::min)(600u,
        GetPrivateProfileIntW(section, L"OffscreenHoldFrames", 0u,
            path.c_str()));
    g_actorShadows.ConfigureOffscreenHold(
        g_actorShadowConfig.offscreenHoldFrames);
    g_actorShadowConfig.propMode = (std::min)(2u, GetPrivateProfileIntW(
        section, L"PropCasters", 1u, path.c_str()));
    g_actorShadowConfig.propCasters = g_actorShadowConfig.propMode != 0;
    g_actorShadowConfig.propMaxIndices = (std::max)(300u, (std::min)(300000u,
        GetPrivateProfileIntW(section, L"PropMaxIndices", 30000u,
            path.c_str())));
    g_actorShadowConfig.propItemReach = (std::max)(0.0f,
        (std::min)(16.0f, number(L"PropItemReach", 1.0f)));
    g_actorShadows.ConfigureProps(g_actorShadowConfig.propCasters,
        GetPrivateProfileIntW(section, L"PropHoldFrames", 3600u, path.c_str()),
        GetPrivateProfileIntW(section, L"PropRefreshFrames", 30u, path.c_str()),
        GetPrivateProfileIntW(section, L"PropLightSlots", 16u, path.c_str()),
        number(L"PropStrength", 0.8f), number(L"PropMinGap", 0.25f),
        GetPrivateProfileIntW(section, L"PropCapturesPerFrame", 12u,
            path.c_str()), number(L"PropMaxDistance", 16.0f));
    ContextLog("[PROP] CONFIG PropCasters=" +
        std::to_string(g_actorShadowConfig.propMode) +
        (g_actorShadowConfig.propMode == 1 ? " (catalogued only, " +
            std::to_string(ActorMeshProfiles::PropCount()) + " profiles)" :
         g_actorShadowConfig.propMode == 2 ? " (all props)" : " (off)") +
        " MaxIndices=" + std::to_string(g_actorShadowConfig.propMaxIndices));
    g_actorShadowConfig.floorSeparation = GetPrivateProfileIntW(section,
        L"FloorSeparation", 1u, path.c_str()) != 0;
    g_actorShadowConfig.floorBlockerSteps = (std::max)(4u, (std::min)(20u,
        GetPrivateProfileIntW(section,L"FloorBlockerSteps",12u,path.c_str())));
    g_actorShadowConfig.floorUpAxis = (std::min)(2u,
        GetPrivateProfileIntW(section,L"FloorUpAxis",2u,path.c_str()));
    g_actorShadowConfig.floorSeparationBias = (std::max)(0.03f,
        (std::min)(0.5f,number(L"FloorSeparationBias",0.12f)));
    g_actorShadowConfig.occlusion = (std::min)(1u, GetPrivateProfileIntW(
        section, L"Occlusion", 1u, path.c_str()));
    g_actorShadows.ConfigureRoomOcclusion(g_actorShadowConfig.occlusion == 1u,
        GetPrivateProfileIntW(section, L"RoomMapResolution", 512u, path.c_str()),
        number(L"RoomBias", 0.3f),
        GetPrivateProfileIntW(section, L"RoomCapturesPerFrame", 32u,
            path.c_str()));
    ContextLog("[ROOM] CONFIG Occlusion=" +
        std::to_string(g_actorShadowConfig.occlusion) +
        (g_actorShadowConfig.occlusion ? " (light-space room maps)" :
            " (screen-space)"));
    g_actorShadows.ConfigureFloorSeparation(g_actorShadowConfig.floorSeparation,
        g_actorShadowConfig.floorBlockerSteps,g_actorShadowConfig.floorSeparationBias,
        g_actorShadowConfig.floorUpAxis);
    g_actorShadows.ConfigureReceiverOcclusion(
        g_actorShadowConfig.occluderSteps,
        g_actorShadowConfig.occluderRadius,
        g_actorShadowConfig.receiverLightRelief);
    // Smallest surface (half-extent, world units) the room occluder treats
    // as a barrier. Pipes and rails below this size no longer cut the cast.
    ActorRoomLightAdapter::rankByDistance = GetPrivateProfileIntW(
        L"ActorShadows", L"LightRanking", 1, HookIniPath().c_str()) != 0;
    g_actorShadows.ConfigureOccluderBarrier(
        number(L"OccluderBarrierSize", 1.0f));
    g_actorShadows.ConfigureSourceIsolation(
        g_actorShadowConfig.sourceIsolation);
    g_actorShadows.ConfigureSourceDistances(
        g_actorShadowConfig.primaryMaxDistance,
        g_actorShadowConfig.secondaryMaxDistance);
    g_actorShadows.ConfigureSecondaryLightRatio(
        g_actorShadowConfig.secondaryMinLightRatio);
    // Penumbra: emitter diameter in world units and the largest filter
    // footprint in shadow-map texels. LightSize=0 keeps a fixed tight edge.
    g_actorShadows.ConfigureSoftShadows(
        number(L"LightSize", 0.6f),
        number(L"MaxPenumbraTexels", 10.0f));
    // Darkness: 1 = a shadow removes its light's share of the light on the
    // receiver (dark all the way out when one light lights the room);
    // 0 = the older fade with distance. FillLight = light no shadow removes.
    g_actorShadows.ConfigureShadowDarkness(
        GetPrivateProfileIntW(section, L"ShadowModel", 1u, path.c_str()),
        number(L"FillLight", 0.05f));
    // Characters and props receive shadows, their own included. SelfShadowGap:
    // how far a caster must be from the surface it darkens (world units).
    // Catalogued props are complete objects: their shadows land on walls
    // too. With every prop casting, walls only with PropWallShadows=1 (a
    // prop is often one piece of a fixture, and its partial shadow on a
    // wall looked broken).
    g_actorShadows.ConfigurePropWallShadows(g_actorShadowConfig.propMode == 1 ||
        GetPrivateProfileIntW(section, L"PropWallShadows", 0u, path.c_str()) != 0);
    // Props (furniture, crates) receiving shadows, their own included.
    g_actorShadows.ConfigurePropSelfShadows(GetPrivateProfileIntW(section,
        L"PropSelfShadows", 1u, path.c_str()) != 0);
    g_actorShadows.ConfigureActorSelfShadows(
        GetPrivateProfileIntW(section, L"SelfShadows", 1u, path.c_str()) != 0,
        number(L"SelfShadowGap", 0.35f));
    // Self-shadowing follows the model's smooth normals rather than the
    // flat per-triangle ones rebuilt from depth.
    g_actorShadows.ConfigureSmoothNormals(GetPrivateProfileIntW(section,
        L"SmoothNormals", 1u, path.c_str()) != 0);
    // Frames a secondary source keeps casting after it stops being
    // comparably strong to the primary (explosions, flashes). 0 = off.
    g_actorShadows.ConfigureSecondaryHold(GetPrivateProfileIntW(section,
        L"SecondaryHoldFrames", 45u, path.c_str()));
    // Glowing surfaces (unlit or self-illuminated models) receive no shadow.
    g_actorShadows.ConfigureGlow(GetPrivateProfileIntW(section,
        L"ShadowGlowMask", 1u, path.c_str()) != 0,
        number(L"GlowIllumination", 0.5f));
    // Trace shadows at half resolution (one pixel per 2x2 block) and spread
    // the result back out, edge-aware. 0 = full resolution.
    g_actorShadows.ConfigureHalfResTrace(GetPrivateProfileIntW(section,
        L"HalfResShadowTrace", 1u, path.c_str()) != 0);
    g_actorShadowConfig.fogAware = GetPrivateProfileIntW(section,
        L"ShadowsUnderFog", 1u, path.c_str()) != 0;
    g_actorShadows.ConfigureLightTransitions(
        g_actorShadowConfig.lightRiseFrames,
        g_actorShadowConfig.lightFadeFrames,
        g_actorShadowConfig.missingLightHoldFrames,
        g_actorShadowConfig.lightBrightnessReference);
    ContextLog("[ACTOR] Room-light geometry shadows " +
        std::string(g_actorShadowConfig.enabled ? "enabled" : "disabled") +
        " ShadowMapResolution=" + std::to_string(g_actorShadowConfig.shadowMapResolution) +
        " MaxDistance=" + std::to_string(g_actorShadowConfig.distance) +
        " PrimaryMaxDistance=" + std::to_string(g_actorShadowConfig.primaryMaxDistance) +
        " SecondaryMaxDistance=" + std::to_string(g_actorShadowConfig.secondaryMaxDistance) +
        " Strength=" + std::to_string(g_actorShadowConfig.strength) +
        " Gamma=" + std::to_string(g_actorShadowConfig.shadowGamma) +
        " FilterRadius=" + std::to_string(g_actorShadowConfig.filterRadius) +
        " FloorSeparation=" + std::to_string(g_actorShadowConfig.floorSeparation) +
        " FloorBlockerSteps=" + std::to_string(g_actorShadowConfig.floorBlockerSteps) +
        " FloorUpAxis=" + std::to_string(g_actorShadowConfig.floorUpAxis) +
        " FloorSeparationBias=" + std::to_string(g_actorShadowConfig.floorSeparationBias) +
        " OccluderSteps=" + std::to_string(g_actorShadowConfig.occluderSteps) +
        " OccluderRadius=" + std::to_string(g_actorShadowConfig.occluderRadius) +
        " ReceiverLightRelief=" + std::to_string(g_actorShadowConfig.receiverLightRelief) +
        " DebugMask=" + std::to_string(g_actorShadowConfig.debugMask) +
        " SourceIsolation=" + std::to_string(g_actorShadowConfig.sourceIsolation) +
        " OffscreenHoldFrames=" + std::to_string(g_actorShadowConfig.offscreenHoldFrames) +
        " Rise=" + std::to_string(g_actorShadowConfig.lightRiseFrames) +
        " Fade=" + std::to_string(g_actorShadowConfig.lightFadeFrames) +
        " BrightnessReference=" + std::to_string(g_actorShadowConfig.lightBrightnessReference) +
        " SecondaryMinLightRatio=" + std::to_string(g_actorShadowConfig.secondaryMinLightRatio) +
        " MissingHold=" + std::to_string(g_actorShadowConfig.missingLightHoldFrames));
}

static void RunCharacterShadowPass(ID3D11DeviceContext* context, uint64_t frame)
{
    // Characters that were drawn earlier but are off screen now keep
    // casting from their remembered pose.
    if (g_actorShadowConfig.enabled && g_dlssWorldColorTexture)
        g_actorShadows.RestoreOffscreenCasters(context, frame,
            g_dlssWorldColorTexture);
    GpuProfiler::Mark(context, "ActorShadows");
    // The room captured this frame gets this frame's camera, and
    // confirmed captures join the light-space room geometry.
    if (g_actorShadowConfig.enabled && g_actorShadowConfig.occlusion)
    {
        float roomProjection[16]{}, roomView[16]{}, roomCamera[3]{};
        if (GetCurrentWorldCameraState(roomProjection, roomView,
                roomCamera, nullptr))
            g_actorShadows.FinishRoomFrame(context, frame, roomView,
                roomProjection);
        static uint64_t roomLogs = 0;
        if (++roomLogs <= 12 || roomLogs % 600 == 0)
            ContextLog("[ROOM] Frame=" + std::to_string(frame) +
                " Batches=" + std::to_string(
                    g_actorShadows.RoomBatchCount()) +
                " Vertices=" + std::to_string(
                    g_actorShadows.RoomVertexCount()) +
                " Failed=" + std::to_string(
                    g_actorShadows.RoomFailedCount()) +
                " Full=" + std::to_string(
                    g_actorShadows.RoomFullCount()) +
                " MapsRedrawn=" + std::to_string(
                    g_actorShadows.RoomSlotsRendered()) +
                " ReadyMask=" + std::to_string(
                    g_actorShadows.RoomReadyMask()));
    }
    // Rasterize the posed actor triangles from their assigned KEX
    // point lights into actor-specific depth maps before DLSS.
    if (g_actorShadowConfig.enabled &&
        g_actorShadows.HasActors(frame))
    {
        HitchProbe::Timer hitchComposite(HitchProbe::ActorComposite);
        const UINT64 actorCompositeStart = GetTickCount64();
        float projection[16]{}, view[16]{}, camera[3]{};
        {
            // Shadows go under the game's fog, not over it.
            KexActorDrawIndex::Fog fog;
            ID3D11ShaderResourceView* zones = nullptr;
            const bool fogged = g_actorShadowConfig.fogAware &&
                KexActorDrawIndex::FogForFrame(frame, &fog, &zones);
            g_actorShadows.SetFog(fogged, fog.start, fog.end,
                fog.zonePlusOne, zones);
            static UINT fogLogs = 0;
            static int lastZone = -2;
            const int zone = fogged ? fog.zonePlusOne : 0;
            if (zone != lastZone && fogLogs < 64 && SS2HookLoggingEnabled())
            {
                ++fogLogs;
                lastZone = zone;
                char line[160];
                sprintf_s(line, "[FOG] Frame=%llu Zone=%d Start=%.2f End=%.2f",
                    static_cast<unsigned long long>(frame), zone - 1,
                    fog.start, fog.end);
                ContextLog(line);
            }
        }
        if (GetCurrentWorldCameraState(projection, view, camera,
                nullptr) &&
            g_actorShadows.Composite(context, frame,
                g_dlssWorldColorTexture, g_dlssWorldColorSRV,
                ShadowReceiverDepthSRV(frame),
                g_v19Viewmodel.privateDepthCleared
                    ? g_viewmodelDepthSRV : nullptr,
                view, projection, g_actorShadowConfig.direction,
                g_currentWorldJitter.valid
                    ? g_currentWorldJitter.renderPixelsX : 0.0f,
                g_currentWorldJitter.valid
                    ? g_currentWorldJitter.renderPixelsY : 0.0f,
                g_actorShadowConfig.distance,
                g_actorShadowConfig.thickness,
                g_actorShadowConfig.strength,
                g_actorShadowConfig.stepLength,
                g_actorShadowConfig.softRadius,
                g_actorShadowConfig.casterExpandRadius,
                g_actorShadowConfig.gapFillRadius,
                g_actorShadowConfig.gapFillStrength,
                g_actorShadowConfig.depthSigma,
                g_actorShadowConfig.endFade,
                g_actorShadowConfig.shadowGamma,
                g_actorShadowConfig.filterRadius,
                g_actorShadowConfig.artifactReject,
                g_actorShadowConfig.screenStepPixels,
                g_actorShadowConfig.maxSteps,
                g_actorShadowConfig.debugMask,
                g_originalExecuteCommandList))
        {
            context->CopyResource(g_dlssWorldColorTexture,
                g_actorShadows.Output());
            static uint64_t propLogs = 0;
            if (g_actorShadowConfig.propCasters &&
                (++propLogs <= 8 || propLogs % 600 == 0))
                ContextLog("[PROP] Frame=" + std::to_string(frame) +
                    " CapturedNow=" + std::to_string(
                        g_actorShadows.PropBatchCount()) +
                    " DrawnFromMemory=" + std::to_string(
                        g_actorShadows.ActivePropCount()) +
                    " Remembered=" + std::to_string(
                        g_actorShadows.CachedPropCount()) +
                    " LightMaps=" + std::to_string(
                        g_actorShadows.PropLightSlots()));
            static uint64_t frames = 0;
            static UINT lastVerifiedLights = UINT_MAX;
            static bool lastOffscreenCast = false;
            const UINT verifiedLights =
                g_actorShadows.VerifiedLightCount();
            const UINT heldLights = g_actorShadows.HeldLightCount();
            const bool offscreenCast =
                g_actorShadows.CachedBatchCount() != 0;
            const auto& lookup = ActorRoomLightAdapter::StatsFor(frame);
            if (++frames <= 8 || frames % 600 == 0 ||
                verifiedLights != lastVerifiedLights ||
                offscreenCast != lastOffscreenCast)
                ContextLog("[ACTOR] SHADOW COMPOSITED Frame=" +
                    std::to_string(frame) + " Draws=" +
                    std::to_string(g_actorShadows.CaptureCount()) +
                    " CachedBatches=" + std::to_string(
                        g_actorShadows.CachedBatchCount()) +
                    " CompositeCPUms=" + std::to_string(
                        GetTickCount64() - actorCompositeStart) +
                    " PipelineCompileMs=" + std::to_string(
                        g_actorShadows.PipelineInitMs()) +
                    " PipelineDeviceInitMs=" + std::to_string(
                        g_actorShadows.PipelineDeviceInitMs()) +
                    " ScreenResourcesInitMs=" + std::to_string(
                        g_actorShadows.ScreenResourcesInitMs()) +
                    " LightMapInitMs=" + std::to_string(
                        g_actorShadows.LightMapInitMs()) +
                    " LightMapCapacity=" + std::to_string(
                        g_actorShadows.LightMapCapacity()) +
                    " ShadowMapResolution=" + std::to_string(
                        g_actorShadows.ShadowMapResolution()) +
                    " ActorSlots=" +
                    std::to_string(g_actorShadows.ActorCount()) +
                    " MappedActors=" + std::to_string(
                        g_actorShadows.MappedActorCount()) +
                    "/" + std::to_string(
                        g_actorShadows.MaxMappedActorCount()) +
                    " VerifiedLights=" +
                    std::to_string(verifiedLights) +
                    " HeldLights=" + std::to_string(heldLights) +
                    " SecondaryLights=" + std::to_string(
                        g_actorShadows.SecondaryLightCount()) +
                    " ZeroLights=" + std::to_string(
                        g_actorShadows.ZeroLightCount()) +
                    " UnavailableLights=" + std::to_string(
                        g_actorShadows.UnavailableLightCount()) +
                    " IndexUnbound=" + std::to_string(
                        lookup.drawIndex[1]) +
                    " IndexCacheMiss=" + std::to_string(
                        lookup.drawIndex[2]) +
                    " IndexInvalid=" + std::to_string(
                        lookup.drawIndex[3] + lookup.drawIndex[4]) +
                    " LightViewMiss=" + std::to_string(
                        lookup.light[1]) +
                    " LightBufferMismatch=" + std::to_string(
                        lookup.light[2]) +
                    " LightCacheMiss=" + std::to_string(
                        lookup.light[3]) +
                    " LightDataInvalid=" + std::to_string(
                        lookup.light[4] + lookup.light[5] +
                        lookup.light[6]) +
                    " VS_T0Bytes=" + std::to_string(
                        lookup.firstMismatch.lightBytes) +
                    " VS_T1Bytes=" + std::to_string(
                        lookup.firstMismatch.commandBytes) +
                    " VS_T0Candidate=" + std::to_string(
                        lookup.firstMismatch.lightCandidate) +
                    " VS_T1Candidate=" + std::to_string(
                        lookup.firstMismatch.commandCandidate) +
                    " IndexCache=" + std::to_string(
                        KexActorDrawIndex::CacheEntries()) +
                    " LightCache=" + std::to_string(
                        KexMutantDrawLights::CacheEntries()) +
                    " CacheEvictions=" + std::to_string(
                        KexActorDrawIndex::CacheEvictions()) + "/" +
                        std::to_string(
                            KexMutantDrawLights::CacheEvictions()));
            lastVerifiedLights = verifiedLights;
            lastOffscreenCast = offscreenCast;
        }
        else
        {
            static uint64_t failures = 0;
            if (++failures <= 8 || failures % 600 == 0)
                ContextLog("[ACTOR] Composite failed: " +
                    g_actorShadows.Error());
        }
    }
}

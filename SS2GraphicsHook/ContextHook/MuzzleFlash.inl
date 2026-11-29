// ContextHook/MuzzleFlash.inl
// Muzzle-flash light with shadows ([MuzzleFlashShadows]; see
// MuzzleFlashShadows.h): flash detection, weapon tracking and the pass.
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

// ---------------------------------------------------------
// Muzzle flash light with screen-space shadows.
// ---------------------------------------------------------
#include "../MuzzleFlashPulse.h"
#include "../MuzzleFlashShadows.h"
static MuzzleFlashShadowConfig g_muzzleFlashConfig{};
static bool g_muzzleFlashConfigLoaded = false;
static MuzzleFlashShadows g_muzzleFlash;
static MuzzleFlashPulse g_muzzleFlashPulse;
// Detected flash draws (TriggerMode=3).
static uint64_t g_muzzleEventMs = 0;
static uint64_t g_muzzleRunStartMs = 0;
static uint64_t g_muzzleLastSeenFrame = UINT64_MAX;
static uint64_t g_muzzleCheckedFrame = UINT64_MAX;

static void MuzzleFlashLoadConfig()
{
    if (g_muzzleFlashConfigLoaded) return;
    const std::wstring& path = HookIniPath();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    g_muzzleFlashConfigLoaded = true;
    const wchar_t* section = L"MuzzleFlashShadows";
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
    auto& cfg = g_muzzleFlashConfig;
    cfg.enabled = integer(L"Enabled", 0u, 0u, 1u) != 0u;
    cfg.triggerMode = integer(L"TriggerMode", 3u, 1u, 3u);
    cfg.fireKey = integer(L"FireKey", 1u, 1u, 254u);
    cfg.durationMs = integer(L"DurationMs", 90u, 10u, 1000u);
    cfg.repeatMs = integer(L"RepeatMs", 120u, 0u, 2000u);
    cfg.sustainMs = integer(L"SustainMs", 250u, 30u, 5000u);
    cfg.kickThreshold = number(L"KickThreshold", 0.008f, 0.001f, 0.5f);
    cfg.requireWeapon = integer(L"RequireWeapon", 1u, 0u, 1u) != 0u;
    cfg.right = number(L"OffsetRight", 0.20f, -4.0f, 4.0f);
    cfg.up = number(L"OffsetUp", -0.12f, -4.0f, 4.0f);
    cfg.forward = number(L"OffsetForward", 0.60f, 0.0f, 8.0f);
    cfg.radius = number(L"Radius", 16.0f, 1.0f, 96.0f);
    cfg.intensity = number(L"Intensity", 1.5f, 0.0f, 8.0f);
    cfg.color[0] = number(L"ColorR", 1.0f, 0.0f, 4.0f);
    cfg.color[1] = number(L"ColorG", 0.72f, 0.0f, 4.0f);
    cfg.color[2] = number(L"ColorB", 0.38f, 0.0f, 4.0f);
    cfg.albedoFloor = number(L"AlbedoFloor", 0.05f, 0.0f, 0.5f);
    cfg.strength = number(L"Strength", 0.0f, 0.0f, 1.0f);
    cfg.thickness = number(L"Thickness", 0.0f, 0.0f, 64.0f);
    cfg.normalBias = number(L"NormalBias", 0.02f, 0.001f, 0.5f);
    cfg.steps = integer(L"Steps", 32u, 4u, 128u);
    cfg.debugView = integer(L"DebugView", 0u, 0u, 2u);
    if (cfg.enabled)
        ContextLog("[MUZZLE] Flash light enabled TriggerMode=" +
            std::to_string(cfg.triggerMode) + " DurationMs=" +
            std::to_string(cfg.durationMs) + " Radius=" +
            std::to_string(cfg.radius) + " Intensity=" +
            std::to_string(cfg.intensity) + " Steps=" +
            std::to_string(cfg.steps));
}

// TriggerMode=3. A shot is recognised from what the game draws, not from the
// mouse: an additive, non-depth-writing draw made while the first-person
// weapon's projection is bound is the weapon's flash sprite. A click on the
// inventory or a use action draws nothing of the kind.
static void MuzzleFlashObserveDraw(ID3D11DeviceContext* context)
{
    // HUD and post-process draws come after the weapon and are often
    // additive; only the world phase can contain the weapon's flash.
    if (!g_viewmodelProjection || !context ||
        IsDLSSPostProcessFrame()) return;
    MuzzleFlashLoadConfig();
    if (!g_muzzleFlashConfig.enabled || g_muzzleFlashConfig.triggerMode != 3)
        return;
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    if (g_viewmodelProjectionFrame != frame ||
        g_muzzleCheckedFrame == frame) return;

    ID3D11BlendState* blend = nullptr;
    FLOAT factor[4]{};
    UINT sampleMask = 0;
    context->OMGetBlendState(&blend, factor, &sampleMask);
    D3D11_BLEND_DESC blendDesc{};
    if (blend) { blend->GetDesc(&blendDesc); blend->Release(); }
    const auto& target = blendDesc.RenderTarget[0];
    const bool additive = blend && target.BlendEnable &&
        target.DestBlend == D3D11_BLEND_ONE &&
        (target.SrcBlend == D3D11_BLEND_ONE ||
         target.SrcBlend == D3D11_BLEND_SRC_ALPHA);

    bool writesDepth = true;
    if (additive)
    {
        ID3D11DepthStencilState* depthState = nullptr;
        UINT stencilRef = 0;
        context->OMGetDepthStencilState(&depthState, &stencilRef);
        if (depthState)
        {
            D3D11_DEPTH_STENCIL_DESC depthDesc{};
            depthState->GetDesc(&depthDesc);
            writesDepth = depthDesc.DepthEnable &&
                depthDesc.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL;
            depthState->Release();
        }
    }
    const bool flash = additive && !writesDepth;

    // With logging on, describe the blended viewmodel draws so a weapon
    // whose flash uses a different blend can be identified.
    static unsigned s_drawLogs = 0;
    if (blend && target.BlendEnable && s_drawLogs < 4)
    {
        ++s_drawLogs;
        ContextLog("[MUZZLE] VIEWMODEL BLENDED DRAW Frame=" +
            std::to_string(frame) + " Src=" +
            std::to_string(static_cast<int>(target.SrcBlend)) + " Dest=" +
            std::to_string(static_cast<int>(target.DestBlend)) + " Op=" +
            std::to_string(static_cast<int>(target.BlendOp)) +
            " WritesDepth=" + std::to_string(writesDepth ? 1 : 0) +
            " Flash=" + std::to_string(flash ? 1 : 0));
    }
    if (!flash) return;

    g_muzzleCheckedFrame = frame; // One detection per frame is enough.
    const uint64_t now = GetTickCount64();
    if (g_muzzleLastSeenFrame == UINT64_MAX ||
        frame < g_muzzleLastSeenFrame || frame - g_muzzleLastSeenFrame > 2)
        g_muzzleRunStartMs = now; // The sprite has just appeared.
    g_muzzleLastSeenFrame = frame;
    if (now - g_muzzleRunStartMs <= g_muzzleFlashConfig.sustainMs)
        g_muzzleEventMs = now;
}

// TriggerMode=3, second signal. The engine fires a gun from the weapon model
// (PlayerGunModelFire -> EnactFire) and recoil is applied to that model: the
// "Kickback" gun property pushes it back toward the player on each shot and
// lets it return gradually. Nothing else moves the model that way: walking
// bob is a slow drift, and swing and raise/lower rotate the model and its
// offset together around the camera. So the camera's position expressed in
// the weapon's own frame is constant except for recoil, and a sudden drop in
// the camera-to-weapon distance is a shot. A click that does not fire leaves
// the model where it is.
static uint64_t g_muzzleWeaponFrame = UINT64_MAX;
// Frame of the last shot the recoil tracker accepted (diagnostics).
static uint64_t g_muzzleFireFrame = UINT64_MAX;
static UINT g_muzzleWeaponKey = 0;
static float g_muzzleWeaponDistance = 0.0f;
static float g_muzzleWeaponLocal[3]{};

static void MuzzleFlashObserveWeaponDraw(ID3D11DeviceContext* context,
    UINT indexCount)
{
    if (!context) return;
    MuzzleFlashLoadConfig();
    if (!g_muzzleFlashConfig.enabled || g_muzzleFlashConfig.triggerMode != 3)
        return;
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    // Every weapon part is sampled every frame, so each has an unbroken
    // track; the tail of this function ignores repeats within a frame.

    static unsigned s_logs = 0;
    uint32_t drawIndex = UINT32_MAX;
    const auto indexStatus =
        KexActorDrawIndex::GetBoundStatus(context, frame, &drawIndex);
    float projection[16]{}, view[16]{}, camera[3]{};
    if (indexStatus != KexActorDrawIndex::BoundStatus::Ready ||
        !GetCurrentWorldCameraState(projection, view, camera, nullptr))
        return;

    // Once a way of reaching the weapon's matrix has worked, keep using only
    // that one so another object's matrix can never be picked up instead.
    static KexMutantDrawLights::MatrixHit s_locked{};
    static unsigned s_lockMisses = 0;
    // One diagnostic line per frame at most: the first frames, then one in
    // sixty. Every weapon material draw reaches this point.
    static uint64_t s_missFrame = UINT64_MAX;
    static unsigned s_missLogs = 0;
    const bool logMiss = SS2HookLoggingEnabled() && s_missFrame != frame &&
        s_missLogs < 40 && (s_missLogs < 6 || frame % 60 == 0);
    // Periodic raw listing of the command and every matrix translation, so
    // the weapon's record can be identified whether or not the search hit.
    static uint64_t s_dataFrame = UINT64_MAX;
    static unsigned s_dataLogs = 0;
    if (SS2HookLoggingEnabled() && s_dataFrame != frame && s_dataLogs < 12 &&
        (s_dataLogs < 3 || frame % 90 == 0))
    {
        s_dataFrame = frame;
        ++s_dataLogs;
        ContextLog("[MUZZLE] WEAPON DATA Frame=" + std::to_string(frame) +
            " Indices=" + std::to_string(indexCount) + " DrawIndex=" +
            std::to_string(drawIndex) + " Camera={" +
            std::to_string(camera[0]) + "," + std::to_string(camera[1]) +
            "," + std::to_string(camera[2]) + "}" +
            KexMutantDrawLights::DescribeWeaponData(context, drawIndex));
    }
    std::string dump;
    const KexMutantDrawLights::MatrixHit hit =
        KexMutantDrawLights::FindWeaponMatrix(context, frame, drawIndex,
            camera, s_locked.found ? &s_locked : nullptr,
            logMiss ? &dump : nullptr);
    if (!hit.found)
    {
        if (s_locked.found && ++s_lockMisses > 240)
        { s_locked = KexMutantDrawLights::MatrixHit{}; s_lockMisses = 0; }
        if (logMiss)
        {
            s_missFrame = frame;
            ++s_missLogs;
            ContextLog("[MUZZLE] WEAPON TRANSFORM not found Frame=" +
                std::to_string(frame) + " Indices=" +
                std::to_string(indexCount) + " DrawIndex=" +
                std::to_string(drawIndex) + " Camera={" +
                std::to_string(camera[0]) + "," + std::to_string(camera[1]) +
                "," + std::to_string(camera[2]) + "} VS:" +
                KexMutantDrawLights::DescribeVertexBindings(context) + dump);
        }
        return;
    }
    s_lockMisses = 0;
    if (!s_locked.found)
    {
        s_locked = hit;
        ContextLog("[MUZZLE] WEAPON TRANSFORM located Slot=t" +
            std::to_string(hit.slot) + " CommandField=" +
            std::to_string(hit.field) + " Index=" +
            std::to_string(hit.index) + " Layout=" +
            std::to_string(hit.layout) + " CameraRelative=" +
            std::to_string(hit.relative));
    }
    const float* m = hit.m;
    const int layout = static_cast<int>(hit.layout);
    float local[3]{};
    float distance = 0.0f;
    {
        const float position[3] = {
            layout == 0 ? m[12] : m[3],
            layout == 0 ? m[13] : m[7],
            layout == 0 ? m[14] : m[11] };
        const float offset[3] = {
            (hit.relative ? 0.0f : camera[0]) - position[0],
            (hit.relative ? 0.0f : camera[1]) - position[1],
            (hit.relative ? 0.0f : camera[2]) - position[2] };
        distance = std::sqrt(offset[0] * offset[0] +
            offset[1] * offset[1] + offset[2] * offset[2]);
        for (int axis = 0; axis < 3; ++axis)
        {
            // Row-vector layout: rows are the model axes. Column-vector
            // layout: columns are.
            const float ax = layout == 0 ? m[axis * 4 + 0] : m[0 + axis];
            const float ay = layout == 0 ? m[axis * 4 + 1] : m[4 + axis];
            const float az = layout == 0 ? m[axis * 4 + 2] : m[8 + axis];
            local[axis] = ax * offset[0] + ay * offset[1] + az * offset[2];
        }
    }

    // The weapon is several parts, each with its own record, and the record
    // reached from the first weapon draw is not the same part every frame.
    // Comparing one part's distance with another's reads as a large jump.
    // Keep a short track per part, recognised by where the camera sits in
    // that part's own frame, and compare each sample only with its own
    // track. Recoil shifts that position by a fraction of a unit; a
    // different part differs by a unit or more.
    struct WeaponTrack
    {
        bool used = false;
        uint64_t frame = 0;
        UINT key = 0;
        float distance = 0.0f;
        float local[3]{};
        float lastStep[3]{};   // Previous frame's movement, per frame.
        unsigned age = 0;      // Consecutive frames tracked.
        unsigned still = 0;    // Consecutive frames at rest.
    };
    // Every material range of the weapon usually shares one transform
    // record. Sample each distinct record once a frame; the mesh being
    // drawn does not matter, only where the record puts it.
    {
        static uint64_t s_seenFrame = UINT64_MAX;
        static UINT s_seen[8]{};
        static unsigned s_seenCount = 0;
        if (s_seenFrame != frame) { s_seenFrame = frame; s_seenCount = 0; }
        for (unsigned i = 0; i < s_seenCount; ++i)
            if (s_seen[i] == hit.index) return;
        if (s_seenCount < 8) s_seen[s_seenCount++] = hit.index;
    }
    static WeaponTrack s_tracks[8];
    WeaponTrack* track = nullptr;
    // Largest pose change still "same weapon", squared. Shotgun kicks of
    // 0.97 units have been logged, so allow 1.5.
    float trackError = 2.25f;
    for (auto& candidate : s_tracks)
    {
        if (!candidate.used) continue;
        const float dx = candidate.local[0] - local[0];
        const float dy = candidate.local[1] - local[1];
        const float dz = candidate.local[2] - local[2];
        const float error = dx * dx + dy * dy + dz * dz;
        if (error < trackError) { trackError = error; track = &candidate; }
    }
    // Another material range of a part already sampled this frame.
    if (track && track->frame == frame) return;

    const uint64_t nowMs = GetTickCount64();
    static uint64_t s_suppressUntilMs = 0, s_lastFireMs = 0;
    static uint64_t s_lastFireFrame = 0;
    static float s_fireDirection[3]{};
    // A weapon coming up is not a shot. Weapon draws resuming after a gap
    // is one being raised: ignore movement until it has settled. (A raise
    // that follows straight on is rejected below as continuing movement.)
    if (g_muzzleWeaponFrame != UINT64_MAX && frame > g_muzzleWeaponFrame + 3u)
        s_suppressUntilMs = (std::max)(s_suppressUntilMs, nowMs + 500u);

    const bool continuous = track && frame > track->frame &&
        frame - track->frame <= 3;
    const float frames = continuous ?
        static_cast<float>(frame - track->frame) : 1.0f;
    const float delta = continuous ?
        (distance - track->distance) / frames : 0.0f;
    float step[3]{};
    float stepLength = 0.0f, lastLength = 0.0f, along = 0.0f, alongFire = 0.0f;
    if (continuous)
    {
        for (int axis = 0; axis < 3; ++axis)
        {
            step[axis] = (local[axis] - track->local[axis]) / frames;
            stepLength += step[axis] * step[axis];
            lastLength += track->lastStep[axis] * track->lastStep[axis];
            along += step[axis] * track->lastStep[axis];
            alongFire += step[axis] * s_fireDirection[axis];
        }
        stepLength = std::sqrt(stepLength);
        lastLength = std::sqrt(lastLength);
    }
    const float threshold = g_muzzleFlashConfig.kickThreshold;
    // Recoil is a sudden jump from rest. Along the line to the camera it
    // only has to pass the threshold, in either direction (some weapons
    // kick away or rotate upward); sideways movement, which weapon sway
    // also produces, has to be three times larger.
    const bool impulse = continuous &&
        (std::fabs(delta) > threshold || stepLength > threshold * 3.0f);
    // The same movement carrying on from the previous frame (a raise,
    // lower or reload animation, or the second frame of one kick).
    const bool continuing = lastLength > threshold * 0.5f && along > 0.0f;
    const bool recentFire = nowMs - s_lastFireMs < 500u;
    const bool fromRest = continuous && track->still >= 3u;
    // Rapid fire: the weapon is still returning from the last kick, so it
    // is not at rest. Accept another jump in the kick's own direction.
    const bool repeat = recentFire && alongFire > 0.0f;
    const bool candidate = impulse && !continuing && (fromRest || repeat) &&
        track->age >= 6u && nowMs >= s_suppressUntilMs &&
        frame - s_lastFireFrame >= 4u;
    // A large jump is unmistakable and fires at once. A small one from rest
    // could equally be the first frame of a lower, reload or holster
    // animation, so it waits one frame and fires only if the movement has
    // stopped by then.
    static uint64_t s_pendingFrame = UINT64_MAX;
    static float s_pendingStep[3]{}, s_pendingLength = 0.0f;
    bool fired = false;
    float fireStep[3]{};
    if (s_pendingFrame != UINT64_MAX && continuous)
    {
        float alongPending = 0.0f;
        for (int axis = 0; axis < 3; ++axis)
            alongPending += step[axis] * s_pendingStep[axis];
        // Recoil is one jump followed by a slow return. An animation keeps
        // moving the same way at a similar or greater speed.
        const bool accelerating = alongPending > 0.0f &&
            stepLength >= s_pendingLength * 0.5f;
        if (!accelerating && frame - s_pendingFrame <= 3u &&
            nowMs >= s_suppressUntilMs)
        {
            fired = true;
            std::memcpy(fireStep, s_pendingStep, sizeof(fireStep));
        }
        s_pendingFrame = UINT64_MAX;
    }
    const bool strong = stepLength > 0.3f || std::fabs(delta) > 0.15f;
    if (!fired && candidate)
    {
        if (strong)
        {
            fired = true;
            std::memcpy(fireStep, step, sizeof(fireStep));
        }
        else
        {
            s_pendingFrame = frame;
            s_pendingLength = stepLength;
            std::memcpy(s_pendingStep, step, sizeof(step));
        }
    }
    if (fired)
    {
        g_muzzleEventMs = nowMs;
        s_lastFireMs = nowMs;
        s_lastFireFrame = frame;
        g_muzzleFireFrame = frame;
        std::memcpy(s_fireDirection, fireStep, sizeof(fireStep));
    }
    // Log the first frames, every shot, and any sudden movement that was
    // not accepted, with the reason, so a weapon that is missed or a
    // false flash can be diagnosed from the log.
    if (s_logs < 24 || fired || impulse)
    {
        static unsigned s_moveLogs = 0;
        if (s_logs < 24 || s_moveLogs < 400)
        {
            if (s_logs < 24) ++s_logs;
            if (fired || impulse) ++s_moveLogs;
            ContextLog("[MUZZLE] WEAPON TRANSFORM Frame=" +
                std::to_string(frame) + " Indices=" +
                std::to_string(indexCount) + " Index=" +
                std::to_string(hit.index) + " Track=" +
                std::to_string(track ? static_cast<int>(track - s_tracks) : -1) +
                " Distance=" + std::to_string(distance) + " Delta=" +
                std::to_string(delta) + " Step=" +
                std::to_string(stepLength) + " Age=" +
                std::to_string(track ? track->age : 0u) + " Still=" +
                std::to_string(track ? track->still : 0u) +
                " Continuing=" + std::to_string(continuing ? 1 : 0) +
                " Repeat=" + std::to_string(repeat ? 1 : 0) +
                " Pending=" + std::to_string(
                    s_pendingFrame == frame ? 1 : 0) +
                " Suppressed=" + std::to_string(
                    nowMs < s_suppressUntilMs ? 1 : 0) +
                " Fired=" + std::to_string(fired ? 1 : 0));
        }
    }
    if (!track)
    {
        // New part or new weapon: take a free slot, else the stalest one.
        track = &s_tracks[0];
        for (auto& candidate : s_tracks)
        {
            if (!candidate.used) { track = &candidate; break; }
            if (candidate.frame < track->frame) track = &candidate;
        }
        *track = WeaponTrack{};
    }
    const bool atRest = continuous &&
        std::fabs(delta) < threshold * 0.5f && stepLength < threshold * 1.5f;
    track->age = continuous ? track->age + 1u : 0u;
    track->still = atRest ? track->still + 1u : 0u;
    std::memcpy(track->lastStep, step, sizeof(step));
    track->used = true;
    track->frame = frame;
    track->key = indexCount;
    track->distance = distance;
    std::memcpy(track->local, local, sizeof(local));
    g_muzzleWeaponFrame = frame;
    g_muzzleWeaponKey = indexCount;
    g_muzzleWeaponDistance = distance;
    std::memcpy(g_muzzleWeaponLocal, local, sizeof(local));
}

static void RunMuzzleFlashPass(ID3D11DeviceContext* context, uint64_t frame)
{
    GpuProfiler::Mark(context, "MuzzleFlash");
    // Muzzle flash: an added point light at the weapon with
    // screen-space shadows, applied to the world before upscaling.
    MuzzleFlashLoadConfig();
    if (g_muzzleFlashConfig.enabled && g_dlssWorldColorTexture &&
        g_dlssWorldColorSRV && g_dlssWorldDepthSRV &&
        !g_actorShadowConfig.debugMask)
    {
        const auto& flashConfig = g_muzzleFlashConfig;
        // Prepare every frame so the first shot never compiles.
        const bool flashReady = g_muzzleFlash.Prepare(
            context, g_dlssWorldColorTexture, &CompileHookShader);
        const uint64_t nowMs = GetTickCount64();
        DWORD foregroundProcess = 0;
        GetWindowThreadProcessId(GetForegroundWindow(),
            &foregroundProcess);
        const bool focused =
            foregroundProcess == GetCurrentProcessId();
        const bool weaponDrawn =
            g_viewmodelPrivateDepthFrame == frame;
        const bool keyDown = flashConfig.triggerMode == 1 &&
            (weaponDrawn || !flashConfig.requireWeapon) &&
            (GetAsyncKeyState(static_cast<int>(
                flashConfig.fireKey)) & 0x8000) != 0;
        const float pulse = g_muzzleFlashPulse.Sample(nowMs, focused,
            keyDown,
            flashConfig.triggerMode == 3 ? 0u : flashConfig.triggerMode,
            flashConfig.durationMs, flashConfig.repeatMs,
            flashConfig.triggerMode == 3 ? g_muzzleEventMs : 0);
        float flashProjection[16]{}, flashView[16]{}, flashCamera[3]{};
        float flashInverseProjection[16]{};
        if (flashReady && pulse > 0.0f &&
            GetCurrentWorldCameraState(flashProjection, flashView,
                flashCamera, nullptr) &&
            InvertMatrix4x4(flashProjection, flashInverseProjection))
        {
            float flashJitter[2]{};
            GetDLSSViewportJitterForFrame(frame,
                &flashJitter[0], &flashJitter[1]);
            const bool flashed = g_muzzleFlash.Execute(context,
                g_dlssWorldColorSRV, g_dlssWorldDepthSRV,
                g_v19Viewmodel.privateDepthCleared
                    ? g_viewmodelDepthSRV : nullptr,
                flashProjection, flashInverseProjection, flashJitter,
                flashConfig, pulse, g_originalExecuteCommandList);
            if (flashed)
                context->CopyResource(g_dlssWorldColorTexture,
                    g_muzzleFlash.Output());
            static uint64_t flashLogs = 0;
            if (++flashLogs <= 16 || flashLogs % 600 == 0)
                ContextLog("[MUZZLE] FLASH Frame=" +
                    std::to_string(frame) + " Pulse=" +
                    std::to_string(pulse) + " Applied=" +
                    std::to_string(flashed ? 1 : 0) + " Error=" +
                    g_muzzleFlash.Error());
        }
        else if (!flashReady)
        {
            static uint64_t flashFailures = 0;
            if (++flashFailures <= 4)
                ContextLog(std::string("[MUZZLE] Not ready: ") +
                    g_muzzleFlash.Error());
        }
    }
}

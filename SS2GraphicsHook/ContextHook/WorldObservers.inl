// ContextHook/WorldObservers.inl
// Watches object and room draws: the engine lights they carry (used by GI,
// smoke and volumetric light), prop casters and room geometry for shadows.
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

// The engine's point lights met on this frame's object draws, for the GI's
// light from outside the view.
struct GIEngineLightList
{
    uint64_t frame = UINT64_MAX;
    UINT count = 0;
    float position[32][3]{};
    float color[32][3]{};
};
static GIEngineLightList g_giEngineLights;
static void GIEngineLightAdd(uint64_t frame,
    const KexMutantDrawLights::PointLight& light)
{
    auto& list = g_giEngineLights;
    if (list.frame != frame) { list.frame = frame; list.count = 0; }
    for (UINT i = 0; i < list.count; ++i)
    {
        const float dx = list.position[i][0] - light.position[0];
        const float dy = list.position[i][1] - light.position[1];
        const float dz = list.position[i][2] - light.position[2];
        if (dx*dx + dy*dy + dz*dz < 2.25f) return;
    }
    if (list.count >= 32u) return;
    std::memcpy(list.position[list.count], light.position,
        sizeof(list.position[0]));
    std::memcpy(list.color[list.count], light.color, sizeof(list.color[0]));
    ++list.count;
}

// Why object draws were not offered to the prop shadow maps, for the log:
// no draw record, no matrix, untransformed, no point light, light fixture,
// no casting light, unusable/disabled, index count, not solid, offered,
// not in the prop catalogue (PropCasters=1).
static UINT g_propSkip[12]{};
static const char* const kPropSkipNames[12] = { "NoRecord", "NoMatrix",
    "Untransformed", "NoPointLight", "Fixture", "NoCastingLight", "Unusable",
    "IndexCount", "NotSolid", "Offered", "NotCatalogued", "BorrowedLight" };

// Every engine point light met on any object this level, kept beyond the
// frame it was seen in. The engine gives many props no light of their own
// (chairs around a table, a desk by the wall), and borrowing only worked
// while a lit neighbour happened to be drawn: walking a few steps changed
// what was on screen, and the shadow came and went. Such a prop now takes
// the strongest light near it from everything seen so far.
struct WorldLightRegistry
{
    // seen: on how many separate frames the light was met. A moving light
    // (a psi orb in flight) leaves a trail of positions each met once.
    struct Entry { float position[3]; float brightness; uint64_t lastSeen; uint32_t seen; };
    static constexpr UINT kEntries = 256;
    // Lights not met for this long belong to an area left behind.
    static constexpr uint64_t kForgetFrames = 60u * 120u;
    Entry entries[kEntries]{};
    UINT count = 0;
};
static WorldLightRegistry g_worldLights;
static void WorldLightNote(uint64_t frame, const float position[3],
    float brightness)
{
    // Records within half a unit of the origin are not placed lights (most
    // of the records the game uploads sit there); keep them out.
    if (std::fabs(position[0]) + std::fabs(position[1]) +
        std::fabs(position[2]) < 0.5f) return;
    auto& r = g_worldLights;
    UINT oldest = 0;
    for (UINT i = 0; i < r.count; ++i)
    {
        auto& e = r.entries[i];
        float d2 = 0.0f;
        for (int a = 0; a < 3; ++a)
        { const float d = e.position[a] - position[a]; d2 += d * d; }
        if (d2 < 0.01f)
        {
            if (e.lastSeen != frame) ++e.seen;
            e.lastSeen = frame;
            e.brightness = (std::max)(e.brightness, brightness);
            return;
        }
        if (e.lastSeen < r.entries[oldest].lastSeen) oldest = i;
    }
    const UINT slot = r.count < WorldLightRegistry::kEntries ? r.count++ : oldest;
    auto& e = r.entries[slot];
    std::memcpy(e.position, position, sizeof(e.position));
    e.brightness = brightness;
    e.lastSeen = frame;
    e.seen = 1;
}
// [LIGHTREC] in the log, once per light: its full 32-byte record. A record
// holds position (bytes 0-11) and colour (16-27); bytes 12-15 and 28-31 are
// not yet decoded, and one of them is most likely the light's radius. Each
// unknown field is logged as a float and as raw hex so it can be matched
// against lamps of known reach in the game.
static void LightRecordLog(uint64_t frame, const float position[3],
    const unsigned char* record)
{
    if (!SS2HookLoggingEnabled() || !record) return;
    static float logged[512][3];
    static UINT loggedCount = 0;
    for (UINT i = 0; i < loggedCount; ++i)
        if (std::fabs(logged[i][0] - position[0]) +
            std::fabs(logged[i][1] - position[1]) +
            std::fabs(logged[i][2] - position[2]) < 0.01f) return;
    if (loggedCount >= 512) return;
    std::memcpy(logged[loggedCount++], position, sizeof(float) * 3);
    float f12 = 0.0f, f28 = 0.0f, color[3]{};
    uint32_t u12 = 0, u28 = 0;
    std::memcpy(&f12, record + 12, 4); std::memcpy(&u12, record + 12, 4);
    std::memcpy(&f28, record + 28, 4); std::memcpy(&u28, record + 28, 4);
    std::memcpy(color, record + 16, 12);
    char line[320];
    sprintf_s(line, "[LIGHTREC] Frame=%llu Position=%.2f,%.2f,%.2f"
        " Color=%.3f,%.3f,%.3f Field12=%g (0x%08X) Field28=%g (0x%08X)",
        static_cast<unsigned long long>(frame), position[0], position[1],
        position[2], color[0], color[1], color[2], f12, u12, f28, u28);
    ContextLog(line);
}

// Once every few frames: all point lights the frame's draw commands use,
// so the list is complete for the area in view from the first frames there
// (a prop's choice no longer changes as nearer lights are met one by one).
// [DIRLIGHT] in the log: the game's directional lights (the second loop of
// the model shader), to see whether a long-range shadow map has anything to
// cast from. Each distinct entry once, and a summary every 30 seconds.
static void DirectionalLightLog(ID3D11DeviceContext* context, uint64_t frame)
{
    if (!SS2HookLoggingEnabled()) return;
    static uint64_t scanned = UINT64_MAX, reported = 0;
    if (scanned != UINT64_MAX && frame >= scanned && frame - scanned < 30) return;
    scanned = frame;
    static float logged[200][6];
    static UINT loggedCount = 0, summaries = 0;
    static uint64_t framesWith = 0, framesRead = 0, maxCommands = 0, entriesSeen = 0;
    UINT entries = 0;
    const int commands = KexMutantDrawLights::ForEachFrameDirectionalLight(
        context, frame, [&](const float direction[3], const float color[3],
            uint32_t users)
        {
            ++entries;
            float key[6] = { direction[0], direction[1], direction[2],
                color[0], color[1], color[2] };
            for (UINT i = 0; i < loggedCount; ++i)
            {
                float d = 0.0f;
                for (int k = 0; k < 6; ++k) d += std::fabs(logged[i][k] - key[k]);
                if (d < 0.01f) return;
            }
            if (loggedCount >= 200) return;
            std::memcpy(logged[loggedCount++], key, sizeof(key));
            const float length = std::sqrt(direction[0] * direction[0] +
                direction[1] * direction[1] + direction[2] * direction[2]);
            char line[256];
            sprintf_s(line, "[DIRLIGHT] Frame=%llu Direction=%.3f,%.3f,%.3f Length=%.3f"
                " Color=%.3f,%.3f,%.3f Draws=%u", static_cast<unsigned long long>(frame),
                direction[0], direction[1], direction[2], length, color[0], color[1],
                color[2], users);
            ContextLog(line);
        });
    if (commands < 0) return;
    ++framesRead;
    if (commands > 0) ++framesWith;
    maxCommands = (std::max)(maxCommands, static_cast<uint64_t>(commands));
    entriesSeen += entries;
    if (frame >= reported + 1800 && summaries < 60)
    {
        reported = frame;
        ++summaries;
        char line[200];
        sprintf_s(line, "[DIRLIGHT] Summary Frame=%llu FramesRead=%llu FramesWithDirectional=%llu"
            " MostDrawsInAFrame=%llu DistinctLogged=%u", static_cast<unsigned long long>(frame),
            static_cast<unsigned long long>(framesRead),
            static_cast<unsigned long long>(framesWith),
            static_cast<unsigned long long>(maxCommands), loggedCount);
        ContextLog(line);
    }
}

static void WorldLightScan(ID3D11DeviceContext* context, uint64_t frame)
{
    DirectionalLightLog(context, frame);
    static uint64_t scanned = UINT64_MAX;
    if (scanned != UINT64_MAX && frame >= scanned && frame - scanned < 10) return;
    if (KexMutantDrawLights::ForEachFramePointLight(context, frame,
            [&](const float position[3], float brightness,
                const unsigned char* record)
            {
                WorldLightNote(frame, position, brightness);
                LightRecordLog(frame, position, record);
            }))
        scanned = frame;
}
#include "MissionLights.inl"

// Every light the engine has ever listed for a prop (by position). The
// engine's per-object list reflects what really reaches the object (it
// knows each light's radius), but which of them it lists in a given frame
// depends on the camera. The union over time does not: a prop casts from
// the best light in it, so its choice settles on the right lamp and stays.
struct PropOwnLights
{
    struct Light { float position[3]; float brightness; };
    struct Entry
    {
        float center[3];
        Light lights[6];
        UINT count;
        uint64_t lastSeen;
        bool used;
    };
    static constexpr UINT kEntries = 256;
    Entry entries[kEntries]{};
};
static PropOwnLights g_propOwnLights;
static float PropLightScore(const float light[3], const float center[3],
    float brightness)
{
    float d2 = 0.0f;
    for (int a = 0; a < 3; ++a)
    { const float d = light[a] - center[a]; d2 += d * d; }
    // The game's model shader: colour x cos / distance, no radius.
    return brightness / std::sqrt((std::max)(d2, 1.0f));
}
// Adds this frame's own lights and returns the best ever listed (false if
// the prop has never had one). up: index of the vertical axis.
static bool PropOwnLightBest(uint64_t frame, const float center[3],
    const KexMutantDrawLights::PointLight* own, UINT ownCount, UINT up,
    float fixtureRadius, KexMutantDrawLights::PointLight* out)
{
    auto& t = g_propOwnLights;
    PropOwnLights::Entry* entry = nullptr;
    PropOwnLights::Entry* oldest = &t.entries[0];
    for (auto& e : t.entries)
    {
        if (e.used && std::fabs(e.center[0] - center[0]) +
            std::fabs(e.center[1] - center[1]) +
            std::fabs(e.center[2] - center[2]) < 0.01f) { entry = &e; break; }
        if (!e.used || (oldest->used && e.lastSeen < oldest->lastSeen))
            oldest = &e;
    }
    if (!entry)
    {
        if (!ownCount) return false;
        entry = oldest;
        *entry = PropOwnLights::Entry{};
        entry->used = true;
        std::memcpy(entry->center, center, sizeof(entry->center));
    }
    entry->lastSeen = frame;
    for (UINT i = 0; i < ownCount; ++i)
    {
        // A light that is not one of the level's placed lamps (a psi orb,
        // a muzzle flash) moves or goes out: never remember it.
        if (MissionLightInTable(own[i].position) == 0) continue;
        const float brightness = own[i].raw > 0.0f ? own[i].raw : own[i].brightness;
        UINT k = 0;
        for (; k < entry->count; ++k)
        {
            float d2 = 0.0f;
            for (int a = 0; a < 3; ++a)
            {
                const float d = entry->lights[k].position[a] - own[i].position[a];
                d2 += d * d;
            }
            if (d2 < 0.01f) break;
        }
        if (k == entry->count)
        {
            if (entry->count < 6) ++entry->count;
            else
            {
                // Full: replace the weakest.
                k = 0;
                for (UINT j = 1; j < 6; ++j)
                    if (PropLightScore(entry->lights[j].position, center,
                            entry->lights[j].brightness) <
                        PropLightScore(entry->lights[k].position, center,
                            entry->lights[k].brightness)) k = j;
            }
            std::memcpy(entry->lights[k].position, own[i].position,
                sizeof(entry->lights[k].position));
            entry->lights[k].brightness = brightness;
        }
        else entry->lights[k].brightness =
            (std::max)(entry->lights[k].brightness, brightness);
    }
    float best = 0.0f;
    const PropOwnLights::Light* chosen = nullptr;
    for (UINT k = 0; k < entry->count; ++k)
    {
        const auto& l = entry->lights[k];
        float d2 = 0.0f, horizontal2 = 0.0f;
        for (UINT a = 0; a < 3; ++a)
        {
            const float d = l.position[a] - center[a];
            d2 += d * d;
            if (a != up) horizontal2 += d * d;
        }
        const float rise = l.position[up] - center[up];
        if (rise < -0.5f) continue;
        if (horizontal2 < 0.36f && std::fabs(rise) < 6.0f) continue;
        if (d2 < fixtureRadius * fixtureRadius * 1.5625f) continue;
        // Remembered before the level was known, and not a placed lamp.
        if (MissionLightInTable(l.position) == 0) continue;
        // The level's light baker found a wall between them.
        if (MissionLightReach(frame, center, l.position) == 0) continue;
        const float score = PropLightScore(l.position, center, l.brightness);
        if (score > best) { best = score; chosen = &l; }
    }
    if (!chosen) return false;
    *out = KexMutantDrawLights::PointLight{};
    std::memcpy(out->position, chosen->position, sizeof(out->position));
    out->brightness = out->raw = chosen->brightness;
    return true;
}

// Within kReach units, above the prop's base and not inside it: the light
// that would lay the most light on it (brightness over distance, as the
// game's model shader lights it).
static bool WorldLightNearest(uint64_t frame, const float center[3],
    UINT up, float fixtureRadius, KexMutantDrawLights::PointLight* out)
{
    static constexpr float kReach = 24.0f;
    const auto& r = g_worldLights;
    float best = 0.0f;
    const WorldLightRegistry::Entry* chosen = nullptr;
    for (UINT i = 0; i < r.count; ++i)
    {
        const auto& e = r.entries[i];
        if (frame > e.lastSeen + WorldLightRegistry::kForgetFrames) continue;
        float d2 = 0.0f;
        for (int a = 0; a < 3; ++a)
        { const float d = e.position[a] - center[a]; d2 += d * d; }
        if (d2 > kReach * kReach ||
            d2 < fixtureRadius * fixtureRadius * 1.5625f) continue;
        if (e.position[up] - center[up] < -0.5f) continue;
        // Its own lamp head (straight above, close): not a casting light.
        const float horizontal2 = d2 - (e.position[up] - center[up]) *
            (e.position[up] - center[up]);
        if (horizontal2 < 0.36f && std::fabs(e.position[up] - center[up]) < 6.0f)
            continue;
        if (MissionLightInTable(e.position) == 0) continue;
        if (MissionLightReach(frame, center, e.position) == 0) continue;
        const float score = e.brightness / std::sqrt((std::max)(d2, 1.0f));
        if (score > best) { best = score; chosen = &e; }
    }
    if (!chosen) return false;
    *out = KexMutantDrawLights::PointLight{};
    std::memcpy(out->position, chosen->position, sizeof(out->position));
    out->brightness = out->raw = chosen->brightness;
    return true;
}

// The lights the engine gave placed objects over this and the previous
// frame, with where each object stood. The engine's per-object light list
// can leave a prop with no point light although its neighbour has one (a
// stack of crates where only one is lit by the lamp); such a catalogued
// prop borrows the light of the nearest object that has one.
struct PropLightMemory
{
    struct Entry { float center[3], light[3], brightness, other; };
    uint64_t frame = UINT64_MAX;
    UINT count = 0, previousCount = 0;
    Entry current[64]{}, previous[64]{};
};
static PropLightMemory g_propLights;
static void PropLightRemember(uint64_t frame, const float center[3],
    const KexMutantDrawLights::PointLight& light, float other)
{
    auto& m = g_propLights;
    if (m.frame != frame)
    {
        if (m.frame + 1 == frame)
        {
            std::memcpy(m.previous, m.current, sizeof(m.current));
            m.previousCount = m.count;
        }
        else m.previousCount = 0;
        m.frame = frame;
        m.count = 0;
    }
    WorldLightNote(frame, light.position,
        light.raw > 0.0f ? light.raw : light.brightness);
    if (m.count >= 64u) return;
    auto& e = m.current[m.count++];
    std::memcpy(e.center, center, sizeof(e.center));
    std::memcpy(e.light, light.position, sizeof(e.light));
    e.brightness = light.raw > 0.0f ? light.raw : light.brightness;
    e.other = other;
}
// Within this many world units of a lit neighbour, a prop shares its light.
static constexpr float kPropLightShareRadius = 6.0f;
static bool PropLightBorrow(uint64_t frame, const float center[3],
    KexMutantDrawLights::PointLight* out, float* other)
{
    const auto& m = g_propLights;
    if (m.frame != frame && m.frame + 1 != frame) return false;
    float best = kPropLightShareRadius * kPropLightShareRadius;
    const PropLightMemory::Entry* chosen = nullptr;
    const auto scan = [&](const PropLightMemory::Entry* list, UINT count) {
        for (UINT i = 0; i < count; ++i)
        {
            float d2 = 0.0f;
            for (int a = 0; a < 3; ++a)
            {
                const float d = list[i].center[a] - center[a];
                d2 += d * d;
            }
            if (d2 > 0.01f && d2 < best) { best = d2; chosen = &list[i]; }
        }
    };
    scan(m.current, m.frame == frame ? m.count : 0);
    scan(m.frame == frame ? m.previous : m.current,
        m.frame == frame ? m.previousCount : m.count);
    if (!chosen) return false;
    *out = KexMutantDrawLights::PointLight{};
    std::memcpy(out->position, chosen->light, sizeof(out->position));
    out->brightness = out->raw = chosen->brightness;
    *other = chosen->other;
    return true;
}

// The light each prop casts from, held steady. The engine's per-object light
// list changes from frame to frame (two lamps of similar strength trade
// places, a flickering lamp drops out, a grate section has no light for a
// frame and borrows a neighbour's). Each change moved the prop to another
// light's shadow map, and its shadow flashed between the two. A prop now
// keeps its light until another one has been its choice for kSwitchFrames
// frames in a row, and keeps it through frames with no light at all.
struct PropLightHold
{
    struct Entry
    {
        float center[3], light[3], brightness;
        float candidate[3], candidateBrightness;
        UINT candidateFrames;
        uint64_t lastFresh;
        bool used;
    };
    static constexpr UINT kEntries = 256;
    static constexpr UINT kSwitchFrames = 20;
    static constexpr uint64_t kKeepFrames = 300;
    Entry entries[kEntries]{};
};
static PropLightHold g_propLightHold;
static bool PropLightStick(uint64_t frame, const float center[3],
    const float* fresh, float freshBrightness, float outLight[3],
    float* outBrightness)
{
    auto near2 = [](const float* a, const float* b, float limit) {
        float d2 = 0.0f;
        for (int i = 0; i < 3; ++i) { const float d = a[i] - b[i]; d2 += d * d; }
        return d2 < limit;
    };
    auto& hold = g_propLightHold;
    PropLightHold::Entry* entry = nullptr;
    PropLightHold::Entry* oldest = &hold.entries[0];
    for (auto& e : hold.entries)
    {
        if (e.used && near2(e.center, center, 1.0e-4f)) { entry = &e; break; }
        if (!e.used || (oldest->used && e.lastFresh < oldest->lastFresh))
            oldest = &e;
    }
    const bool stale = entry && (frame < entry->lastFresh ||
        frame - entry->lastFresh > PropLightHold::kKeepFrames);
    if (!entry || stale)
    {
        if (!fresh) return false;
        if (!entry) entry = oldest;
        *entry = PropLightHold::Entry{};
        entry->used = true;
        std::memcpy(entry->center, center, sizeof(entry->center));
        std::memcpy(entry->light, fresh, sizeof(entry->light));
        entry->brightness = freshBrightness;
        entry->lastFresh = frame;
    }
    else if (fresh)
    {
        entry->lastFresh = frame;
        if (near2(fresh, entry->light, 0.01f))
        {
            entry->brightness = freshBrightness;
            entry->candidateFrames = 0;
        }
        else if (entry->candidateFrames &&
            near2(fresh, entry->candidate, 0.01f))
        {
            entry->candidateBrightness = freshBrightness;
            if (++entry->candidateFrames >= PropLightHold::kSwitchFrames)
            {
                std::memcpy(entry->light, fresh, sizeof(entry->light));
                entry->brightness = freshBrightness;
                entry->candidateFrames = 0;
            }
        }
        else
        {
            std::memcpy(entry->candidate, fresh, sizeof(entry->candidate));
            entry->candidateBrightness = freshBrightness;
            entry->candidateFrames = 1;
        }
    }
    std::memcpy(outLight, entry->light, sizeof(entry->light));
    *outBrightness = entry->brightness;
    return true;
}

// [PROPTRACE] in the log: each catalogued prop's state whenever it changes
// (which light it casts from and where that came from, whether it was
// taken into a shadow map), with the camera distance, so a shadow that
// comes and goes as the player moves can be traced to its cause.
struct PropTraceEntry
{
    float center[3]{}, light[3]{};
    const char* state = nullptr;
    int capture = -1;
    uint64_t lastFrame = 0;
    bool used = false;
};
static PropTraceEntry g_propTrace[128];
static UINT g_propTraceLines = 0;
static void PropTrace(uint64_t frame, const float center[3], const char* state,
    const float* light, int capture)
{
    if (!SS2HookLoggingEnabled() || g_propTraceLines >= 3000) return;
    // Captured now or drawn from memory: both are in a map; one state.
    if (capture == 2) capture = 1;
    PropTraceEntry* entry = nullptr;
    PropTraceEntry* oldest = &g_propTrace[0];
    for (auto& e : g_propTrace)
    {
        if (e.used && std::fabs(e.center[0] - center[0]) + std::fabs(
                e.center[1] - center[1]) + std::fabs(e.center[2] - center[2]) <
                0.01f) { entry = &e; break; }
        if (!e.used || (oldest->used && e.lastFrame < oldest->lastFrame))
            oldest = &e;
    }
    const bool fresh = !entry;
    if (!entry) { entry = oldest; *entry = PropTraceEntry{}; entry->used = true;
        std::memcpy(entry->center, center, sizeof(entry->center)); }
    const bool absent = !fresh && frame > entry->lastFrame + 2;
    float lit[3]{};
    if (light) std::memcpy(lit, light, sizeof(lit));
    const bool same = !fresh && !absent && entry->state == state &&
        entry->capture == capture &&
        std::fabs(entry->light[0] - lit[0]) + std::fabs(entry->light[1] -
            lit[1]) + std::fabs(entry->light[2] - lit[2]) < 0.01f;
    entry->lastFrame = frame;
    if (same) return;
    entry->state = state; entry->capture = capture;
    std::memcpy(entry->light, lit, sizeof(lit));
    float projection[16]{}, view[16]{}, camera[3]{};
    float distance = -1.0f;
    if (GetCurrentWorldCameraState(projection, view, camera, nullptr))
        distance = std::sqrt((center[0] - camera[0]) * (center[0] - camera[0]) +
            (center[1] - camera[1]) * (center[1] - camera[1]) +
            (center[2] - camera[2]) * (center[2] - camera[2]));
    char line[320];
    static const char* const kCapture[4] = { "-", "NotTaken", "InMap", "InMap" };
    sprintf_s(line, "[PROPTRACE] Frame=%llu Prop=%.2f,%.2f,%.2f CameraDistance=%.1f"
        " State=%s Light=%.2f,%.2f,%.2f Map=%s%s",
        static_cast<unsigned long long>(frame), center[0], center[1], center[2],
        distance, state, lit[0], lit[1], lit[2], kCapture[capture + 1],
        absent ? " (back after not being drawn)" : "");
    ContextLog(line);
    ++g_propTraceLines;
}

// Logs and clears the counts above and CaptureProp's outcomes.
static void LogPropDiagnostics(uint64_t frame, const char* reason)
{
    UINT outcome[8]{};
    g_actorShadows.TakePropOutcomes(outcome);
    static const char* const kOutcomeNames[8] = { "PrepareFailed",
        "SeenFull", "NoLightSlot", "NoId", "Reused", "BudgetSpent",
        "CaptureFailed", "Captured" };
    std::string line = "[PROP] DIAG Frame=" + std::to_string(frame) +
        " Reason=" + reason + " Config=" +
        std::to_string(g_actorShadowConfig.enabled ? 1 : 0) +
        std::to_string(g_actorShadowConfig.propCasters ? 1 : 0) + " Skips:";
    for (UINT i = 0; i < 12; ++i)
        line += std::string(" ") + kPropSkipNames[i] + "=" +
            std::to_string(g_propSkip[i]);
    line += " Outcomes:";
    for (UINT i = 0; i < 8; ++i)
        line += std::string(" ") + kOutcomeNames[i] + "=" +
            std::to_string(outcome[i]);
    ContextLog(line);
    std::memset(g_propSkip, 0, sizeof(g_propSkip));
}

// One world object draw (not a character, not the first-person weapon).
// Notes the engine lights it is lit by and, with PropCasters on, hands its
// triangles to the shadow maps so it casts a real shadow, on screen or off.
static void WorldPropObserveDraw(ID3D11DeviceContext* context,
    UINT indexCount, UINT startIndex, INT baseVertex)
{
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    const DrawPlacementInfo& placement = DrawStatePlacement(context, frame);
    if (placement.status != KexActorDrawIndex::BoundStatus::Ready)
    { ++g_propSkip[0]; return; }
    const uint32_t drawIndex = placement.drawIndex;
    // Material ranges of one object share a draw index: look it up once.
    struct Object
    {
        uint64_t frame = UINT64_MAX;
        uint32_t drawIndex = UINT32_MAX;
        bool usable = false;
        float center[3]{}, light[3]{};
        float brightness = 0.0f, other = 0.0f;
        uint32_t propHash = 0, lightHash = 0;
        // For the [PROPTRACE] log: a catalogued prop, and where its light
        // came from this frame.
        bool cataloged = false, traced = false;
        // A catalogued prop (PropCasters=1), whether or not the log is on.
        bool catalogue = false;
        const char* lightFrom = "None";
        uint64_t poseHash = 0;
        // The object's other light, when it also lights it well.
        bool second = false;
        float light2[3]{};
        float brightness2 = 0.0f;
        uint32_t propHash2 = 0, lightHash2 = 0;
    };
    static Object s;
    if (s.frame != frame || s.drawIndex != drawIndex)
    {
        s = Object{};
        s.frame = frame; s.drawIndex = drawIndex;
        if (!placement.hasMatrix) { ++g_propSkip[1]; return; }
        std::memcpy(s.center, placement.matrix + 12, sizeof(s.center));
        // An untransformed record: the mesh is placed some other way.
        if (std::fabs(s.center[0]) + std::fabs(s.center[1]) +
            std::fabs(s.center[2]) < 0.001f) { ++g_propSkip[2]; return; }
        s.catalogue = g_actorShadowConfig.propMode == 1 &&
            PropCataloged(context, indexCount,
                startIndex, baseVertex);
        s.cataloged = SS2HookLoggingEnabled() && s.catalogue;
        MissionObjectLog(frame, s.center, indexCount, startIndex, baseVertex,
            s.catalogue);
        if (g_actorShadowConfig.propMode == 1)
        {
            WorldLightScan(context, frame);
            MissionLightsUpdate(frame);
            if (g_missionLights.propLampsReset)
            {
                // Another level (or another version of this one) is now in
                // use: forget every lamp props were given from the old one.
                g_missionLights.propLampsReset = false;
                for (auto& e : g_propOwnLights.entries) e.used = false;
                for (auto& e : g_propLightHold.entries) e.used = false;
            }
            MissionLampsUpdate(context, frame);
            MissionLampsReport(frame);
        }
        KexMutantDrawLights::PointLight sources[2]{};
        UINT sourceCount = 0;
        if (KexMutantDrawLights::GetBoundLightsStatus(context, frame,
                drawIndex, sources, &sourceCount, nullptr, nullptr, &s.other,
                s.center) != KexMutantDrawLights::LightStatus::Point ||
            !sourceCount)
        {
            // No light of its own: a catalogued prop takes its lit
            // neighbour's (see PropLightMemory).
            sourceCount = 0;
            if (g_actorShadowConfig.propMode == 1 &&
                PropCataloged(context, indexCount,
                    startIndex, baseVertex) &&
                PropLightBorrow(frame, s.center, &sources[0], &s.other))
            { sourceCount = 1; ++g_propSkip[11]; s.lightFrom = "Borrowed"; }
            else if (g_actorShadowConfig.propMode == 1 &&
                PropCataloged(context, indexCount,
                    startIndex, baseVertex) &&
                WorldLightNearest(frame, s.center,
                    g_actorShadowConfig.floorUpAxis < 3u ?
                        g_actorShadowConfig.floorUpAxis : 2u,
                    g_itemShadowConfig.itemRadius, &sources[0]))
            { sourceCount = 1; ++g_propSkip[11]; s.lightFrom = "Nearby"; }
            // No light this frame: a catalogued prop keeps the one it had
            // (PropLightStick below), anything else stops here.
            else if (g_actorShadowConfig.propMode == 1 &&
                PropCataloged(context, indexCount,
                    startIndex, baseVertex))
            { sourceCount = 0; ++g_propSkip[3]; }
            else { ++g_propSkip[3]; return; }
        }
        else
        {
            s.lightFrom = "Own";
            for (UINT i = 0; i < sourceCount && i < 2; ++i)
                PropLightRemember(frame, s.center, sources[i], s.other);
        }
        for (UINT i = 0; i < sourceCount && i < 2; ++i)
            GIEngineLightAdd(frame, sources[i]);
        const float radius = g_itemShadowConfig.itemRadius;
        const UINT up = g_actorShadowConfig.floorUpAxis < 3u ?
            g_actorShadowConfig.floorUpAxis : 2u;
        // An object with a light inside its own extent is a light fixture.
        for (UINT i = 0; i < sourceCount && i < 2; ++i)
        {
            float d2 = 0.0f;
            for (UINT axis = 0; axis < 3; ++axis)
            {
                const float d = sources[i].position[axis] - s.center[axis];
                d2 += d * d;
            }
            if (d2 < radius * radius * 1.5625f)
            {
                ++g_propSkip[4];
                if (s.cataloged)
                    PropTrace(frame, s.center, "Fixture", sources[i].position, -1);
                return;
            }
        }
        // A catalogued prop casts from the light the level-wide list picks
        // for its position, not from this frame's per-object list. The
        // engine's list changes with the camera (a chair got the table's
        // overhead lamp from across the room and the desk's low lamp up
        // close, and its shadow swung or vanished as the player moved).
        // The list holds every light the frame's draws use, so the pick
        // only depends on where the prop is.
        // Lights the engine itself has listed for this prop come first (it
        // knows how far each reaches: picking from the whole level's list
        // turned a bed's shadow toward its floor lamp, cast by a weaker
        // lamp out of range); a prop it has never given a light takes the
        // strongest one near it.
        if (s.catalogue)
        {
            const bool own = std::strcmp(s.lightFrom, "Own") == 0;
            KexMutantDrawLights::PointLight pick{};
            if (PropOwnLightBest(frame, s.center, sources,
                    own ? (std::min)(sourceCount, 2u) : 0u, up, radius, &pick))
            {
                sources[0] = pick;
                sourceCount = 1;
                s.lightFrom = own ? "Own" : "Remembered";
            }
            // No lamp of its own: the best lamp the level lists for the
            // prop's room (spotlight cones counted), then the nearest seen.
            else if (MissionPickLight(frame, s.center, up, radius, &pick))
            {
                sources[0] = pick;
                sourceCount = 1;
                s.lightFrom = "Level";
            }
            else if (WorldLightNearest(frame, s.center, up, radius, &pick))
            {
                sources[0] = pick;
                sourceCount = 1;
                s.lightFrom = "Nearby";
            }
        }
        // The stronger light casts, unless it is the object's own lamp
        // head (on its vertical axis) or sits below it.
        // Both of the object's lights may cast: each object picks its
        // stronger light, so neighbouring pieces of one long object (a pipe
        // made of segments) picked different lights, and only some of them
        // threw a shadow from the light that lit them all.
        const UINT first = sourceCount > 1 &&
            sources[1].brightness > sources[0].brightness ? 1u : 0u;
        int chosen = -1, also = -1;
        for (UINT n = 0; n < sourceCount && n < 2 && also < 0; ++n)
        {
            const UINT i = n == 0 ? first : 1u - first;
            if (sources[i].brightness <= 0.001f) continue;
            float offset[3]{};
            float horizontal2 = 0.0f;
            for (UINT axis = 0; axis < 3; ++axis)
            {
                offset[axis] = sources[i].position[axis] - s.center[axis];
                if (axis != up) horizontal2 += offset[axis] * offset[axis];
            }
            if (horizontal2 < 0.36f && std::fabs(offset[up]) < 6.0f) continue;
            if (offset[up] < -0.5f) continue;
            if (chosen < 0) chosen = static_cast<int>(i);
            else if (sources[i].brightness >=
                    0.25f * sources[chosen].brightness)
                also = static_cast<int>(i);
            else break;
        }
        if (chosen < 0 && sourceCount) ++g_propSkip[5];
        if (!PropLightStick(frame, s.center,
                chosen >= 0 ? sources[chosen].position : nullptr,
                chosen >= 0 ? sources[chosen].raw : 0.0f,
                s.light, &s.brightness))
        {
            if (s.cataloged)
                PropTrace(frame, s.center, chosen < 0 && sourceCount ?
                    "NoCastingLight" : "NoLight", nullptr, -1);
            return;
        }
        if (chosen < 0 || std::memcmp(s.light, sources[chosen].position,
                sizeof(s.light)) != 0)
            s.lightFrom = chosen < 0 ? "HeldNoLight" : "HeldOther";
        // The held light is not this frame's choice: no second light then.
        if (chosen < 0 || std::memcmp(s.light, sources[chosen].position,
                sizeof(s.light)) != 0) also = -1;
        const auto hash = [](const void* data, size_t bytes) -> uint64_t {
            uint64_t value = 1469598103934665603ull;
            const auto* p = static_cast<const unsigned char*>(data);
            for (size_t i = 0; i < bytes; ++i)
            { value ^= p[i]; value *= 1099511628211ull; }
            return value;
        };
        const uint64_t propHash = hash(s.center, sizeof(s.center));
        const uint64_t lightHash = hash(s.light, sizeof(s.light));
        s.propHash = static_cast<uint32_t>(propHash ^ (propHash >> 32));
        s.lightHash = static_cast<uint32_t>(lightHash ^ (lightHash >> 32));
        s.poseHash = hash(placement.matrix, sizeof(placement.matrix));
        if (also >= 0)
        {
            std::memcpy(s.light2, sources[also].position, sizeof(s.light2));
            s.brightness2 = sources[also].raw;
            const uint64_t lightHash2 = hash(s.light2, sizeof(s.light2));
            s.lightHash2 = static_cast<uint32_t>(lightHash2 ^ (lightHash2 >> 32));
            // Its own copy of the object, kept apart from the first light's.
            const uint64_t propHash2 = propHash ^ (lightHash2 * 0x9E3779B97F4A7C15ull);
            s.propHash2 = static_cast<uint32_t>(propHash2 ^ (propHash2 >> 32));
            s.second = s.lightHash2 != s.lightHash && s.propHash2 != s.propHash;
        }
        s.usable = true;
    }
    if (!s.usable || !g_actorShadowConfig.enabled ||
        !g_actorShadowConfig.propCasters || !g_dlssWorldColorTexture ||
        !g_originalDrawIndexed) { ++g_propSkip[6]; return; }
    if (indexCount < 12u || indexCount % 3u ||
        indexCount > g_actorShadowConfig.propMaxIndices)
    { ++g_propSkip[7]; return; }
    // Catalogued only: complete objects someone has checked. Wall pipes,
    // junction boxes and other partial fixtures cast nothing.
    if (g_actorShadowConfig.propMode == 1 &&
        !PropCataloged(context, indexCount, startIndex,
            baseVertex)) { ++g_propSkip[10]; return; }
    // Solid geometry only: glass, decals, sprites and particles cast nothing.
    if (!DrawStateIsSolid(context)) { ++g_propSkip[8]; return; }
    ++g_propSkip[9];
    HitchProbe::Timer hitchCapture(HitchProbe::ActorCapture);
    const UINT taken = g_actorShadows.CaptureProp(context, frame,
        g_dlssWorldColorTexture, s.lightHash, s.propHash, s.poseHash, s.center,
        indexCount, startIndex, baseVertex, g_originalDrawIndexed);
    if (s.cataloged && !s.traced)
    {
        s.traced = true;
        PropTrace(frame, s.center, s.lightFrom, s.light, static_cast<int>(taken));
    }
    // Reported even when this draw was not taken, so the group's light does
    // not fade while its props are still waiting their turn to be captured.
    // The lamp's brightness this frame, so the shadow follows its flicker.
    s.brightness = MissionLiveLampLuminance(s.light, s.brightness, frame);
    g_actorShadows.AssignPropLight(frame, s.lightHash, s.light,
        s.brightness, s.other);
    if (s.second)
    {
        g_actorShadows.CaptureProp(context, frame, g_dlssWorldColorTexture,
            s.lightHash2, s.propHash2, s.poseHash, s.center,
            indexCount, startIndex, baseVertex, g_originalDrawIndexed);
        // The first light also lights what this shadow falls on.
        s.brightness2 = MissionLiveLampLuminance(s.light2, s.brightness2, frame);
        g_actorShadows.AssignPropLight(frame, s.lightHash2, s.light2,
            s.brightness2, s.other + s.brightness);
    }
}

// The room's own geometry for the light-space occlusion: solid world draws
// that are not placed objects (those carry their own model transform).
static void RoomObserveDraw(ID3D11DeviceContext* context,
    UINT indexCount, UINT startIndex, INT baseVertex)
{
    if (!context || !g_actorShadowConfig.enabled ||
        !g_actorShadows.RoomOcclusionEnabled() || !g_dlssWorldColorTexture ||
        !g_originalDrawIndexed || indexCount < 3u || indexCount % 3u) return;
    // Catalogued props never belong to the room, even on a frame where
    // their placement record was not readable (then the test below lets
    // them through, and a desk captured into the room map hid its own
    // shadow for as long as the room map was kept).
    if (PropCataloged(context, indexCount, startIndex,
            baseVertex)) return;
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    {
        const DrawPlacementInfo& placement = DrawStatePlacement(context, frame);
        if (placement.hasMatrix &&
            std::fabs(placement.matrix[12]) +
            std::fabs(placement.matrix[13]) +
            std::fabs(placement.matrix[14]) > 0.001f) return;
    }
    if (!DrawStateIsSolid(context)) return;
    // The draw's identity: its buffers, range and vertex shader.
    const DrawVB0Info& vb0 = DrawStateVB0(context);
    if (!vb0.ptr) return;
    ID3D11Buffer* ib = nullptr;
    DXGI_FORMAT ibFormat = DXGI_FORMAT_UNKNOWN;
    UINT ibOffset = 0;
    context->IAGetIndexBuffer(&ib, &ibFormat, &ibOffset);
    ID3D11VertexShader* vs = nullptr;
    context->VSGetShader(&vs, nullptr, nullptr);
    const uint64_t parts[] = {
        vb0.ptr, vb0.stride, vb0.offset,
        reinterpret_cast<uintptr_t>(ib), static_cast<uint64_t>(ibFormat),
        ibOffset, reinterpret_cast<uintptr_t>(vs), indexCount, startIndex,
        static_cast<uint64_t>(static_cast<int64_t>(baseVertex)) };
    if (ib) ib->Release();
    if (vs) vs->Release();
    if (!ib || !vs) return;
    uint64_t key = 1469598103934665603ull;
    for (uint64_t part : parts)
        for (int b = 0; b < 8; ++b)
        { key ^= (part >> (b * 8)) & 0xffu; key *= 1099511628211ull; }
    g_actorShadows.CaptureRoom(context, frame, g_dlssWorldColorTexture, key,
        indexCount, startIndex, baseVertex, g_originalDrawIndexed);
}

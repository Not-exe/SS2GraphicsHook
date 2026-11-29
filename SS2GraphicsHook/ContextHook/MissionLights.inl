// ContextHook/MissionLights.inl
// The level's own light table and per-room-cell light lists, read from the
// mission files in the game's .kpf archives (DarkMissionLights.h). A prop
// may only take its shadow from a lamp the game's light baker found
// reaching the room cell the prop stands in, so a lamp behind a wall can no
// longer be chosen however close or bright it is.
//
// The missions are decoded once on a background thread. Which one is
// loaded is found by matching the engine's live light positions against
// each mission's light table, so the hook never needs the level name.
//
// [ActorShadows] MissionLights=1 (default) turns this on; 0 turns it off.
// [MISSION] lines in the log report each file decoded and the match;
// [MISSIONLIGHT] lines count the light decisions it made.
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

// Archive names are ASCII; a wide name is shown with '?' for anything else.
static std::string NarrowPath(const std::wstring& w)
{
    std::string out;
    for (wchar_t c : w) out += (c > 0 && c < 128) ? static_cast<char>(c) : '?';
    return out;
}

struct MissionLightState
{
    std::mutex mutex;              // guards missions until loaded is set
    std::vector<DarkMission::Mission> missions;
    std::atomic<bool> loaded{ false };
    std::atomic<int> filesRead{ 0 };   // mission files decoded so far
    bool started = false;
    int current = -1;              // index into missions, or -1
    int transform = 0;             // engine -> mission axis mapping
    uint64_t checked = 0;
    UINT missedChecks = 0;           // checks in a row with none of its lamps
    bool lampsReset = false;         // level changed: live lamp data is stale
    bool propLampsReset = false;     // level changed: props' held lamps are stale
    // Caches for the current mission, cleared when it changes.
    std::unordered_map<uint64_t, int> cellOf, lightOf, objectOf;
    uint64_t yes = 0, no = 0, unknown = 0, reported = 0;
};
static MissionLightState g_missionLights;

static bool MissionLightsEnabled()
{
    static const bool enabled = GetPrivateProfileIntW(L"ActorShadows",
        L"MissionLights", 1, HookIniPath().c_str()) != 0;
    return enabled;
}

// The engine and the mission files may not share axes; the match tries
// each of these and keeps the one that fits.
static void MissionFromEngine(int transform, const float in[3], float out[3])
{
    switch (transform)
    {
    default: out[0] = in[0]; out[1] = in[1]; out[2] = in[2]; break;
    case 1: out[0] = in[0]; out[1] = in[2]; out[2] = in[1]; break;
    case 2: out[0] = in[0]; out[1] = -in[2]; out[2] = in[1]; break;
    case 3: out[0] = in[0]; out[1] = in[2]; out[2] = -in[1]; break;
    }
}

static void MissionLightsLoad()
{
    using namespace DarkMission;
    // The archives sit beside the game executable, and in mods\.
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir = exe;
    const size_t slash = dir.find_last_of(L"\\/");
    dir.resize(slash == std::wstring::npos ? 0 : slash + 1);
    std::vector<std::wstring> archives;
    for (const wchar_t* sub : { L"", L"mods\\" })
    {
        WIN32_FIND_DATAW fd{};
        const std::wstring pattern = dir + sub + L"*.kpf";
        HANDLE find = FindFirstFileW(pattern.c_str(), &fd);
        if (find == INVALID_HANDLE_VALUE) continue;
        do archives.push_back(dir + sub + fd.cFileName);
        while (FindNextFileW(find, &fd));
        FindClose(find);
    }
    std::vector<Mission> missions;
    // Game systems (.gam) by lower-case name: the last archive wins (mods\
    // is read after the game's own archives).
    struct GamSource { std::string name; std::wstring archive; ZipEntry entry; };
    std::vector<GamSource> gams;
    auto lower = [](std::string text) {
        for (char& ch : text) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        const size_t slash = text.find_last_of("/\\");
        return slash == std::string::npos ? text : text.substr(slash + 1);
    };
    for (const std::wstring& archive : archives)
    {
        const std::string archiveName = NarrowPath(archive.substr(dir.size()));
        std::vector<ZipEntry> entries;
        std::string error;
        if (!ZipList(archive, entries, error))
        {
            ContextLog("[MISSION] Archive=" + archiveName + " Skipped=" + error);
            continue;
        }
        for (const ZipEntry& entry : entries)
        {
            if (EndsWithNoCase(entry.name, ".gam"))
            {
                const std::string key = lower(entry.name);
                auto it = std::find_if(gams.begin(), gams.end(),
                    [&](const GamSource& g) { return g.name == key; });
                if (it == gams.end()) gams.push_back({ key, archive, entry });
                else { it->archive = archive; it->entry = entry; }
                continue;
            }
            if (!EndsWithNoCase(entry.name, ".mis")) continue;
            g_missionLights.filesRead.fetch_add(1, std::memory_order_relaxed);
            std::vector<uint8_t> file;
            Mission m;
            m.name = entry.name;
            m.source = archiveName;
            if (!ZipRead(archive, entry, file, error))
            {
                ContextLog("[MISSION] File=" + archiveName + ":" + entry.name +
                    " ReadFailed=" + error);
                continue;
            }
            error.clear();
            const bool ok = ParseMission(file, m, error);
            char line[512];
            sprintf_s(line, "[MISSION] File=%s:%s Bytes=%zu Chunk=%s Cells=%zu"
                " CellLights=%zu Lights=%zu Layout=[%s]%s%s",
                archiveName.c_str(), entry.name.c_str(), file.size(),
                m.chunk.empty() ? "-" : m.chunk.c_str(), m.cells.size(),
                m.lightIndex.size(), m.lights.size(), m.layout.c_str(),
                error.empty() ? "" : " Note=", error.c_str());
            ContextLog(line);
            // The first three lights in full, to confirm the record layout
            // (expected: position, direction, brightness, cone, radius).
            for (size_t i = 0; i < m.lights.size() && i < 3; ++i)
            {
                std::string raw;
                char v[24];
                for (uint32_t k = 0; k < m.lights[i].floats && k < 16; ++k)
                { sprintf_s(v, "%s%g", k ? "," : "", m.lights[i].raw[k]); raw += v; }
                ContextLog("[MISSION]   Light" + std::to_string(i) + "=" + raw);
            }
            if (ok && !m.cells.empty() && !m.lights.empty())
                missions.push_back(std::move(m));
        }
    }
    // Each mission's objects get their models from its game system.
    std::vector<std::pair<std::string, GameSystem>> systems;
    for (Mission& m : missions)
    {
        const std::string want = lower(m.gamFile);
        const GameSystem* system = nullptr;
        for (const auto& loaded : systems)
            if (loaded.first == want) system = &loaded.second;
        if (!system && !want.empty())
        {
            auto source = std::find_if(gams.begin(), gams.end(),
                [&](const GamSource& g) { return g.name == want; });
            GameSystem g;
            std::vector<uint8_t> file;
            std::string error;
            if (source == gams.end()) error = "not in any archive";
            else if (ZipRead(source->archive, source->entry, file, error))
                ParseGameSystem(file, g, error);
            ContextLog("[MISSION] GameSystem=" + want + " Models=" +
                std::to_string(g.models.size()) + " Links=" +
                std::to_string(g.metaProps.size()) +
                (error.empty() ? "" : " Note=" + error));
            systems.emplace_back(want, std::move(g));
            system = &systems.back().second;
        }
        ResolveObjects(m, system);
        size_t withModel = 0;
        for (const auto& o : m.objects) withModel += o.model >= 0;
        ContextLog("[MISSION] Objects " + m.source + ":" + m.name + " Placed=" +
            std::to_string(m.objects.size()) + " WithModel=" +
            std::to_string(withModel) + " Models=" + std::to_string(m.models.size()) +
            " GameSystem=" + (m.gamFile.empty() ? "-" : m.gamFile));
    }
    {
        std::lock_guard<std::mutex> lock(g_missionLights.mutex);
        g_missionLights.missions.swap(missions);
    }
    ContextLog("[MISSION] Decoded=" +
        std::to_string(g_missionLights.missions.size()) + " missions from " +
        std::to_string(archives.size()) + " archives");
    g_missionLights.loaded.store(true, std::memory_order_release);
}

// How many of the engine's recently seen lights sit on a light of mission
// m (mapped with transform t).
// exact: how many of those sit on a lamp to within 0.02. The engine places
// its lamps exactly where the level's table says, so this tells two
// versions of one level apart (the game's own and a mod's), whose lamps are
// mostly the same within 0.5 but not exactly.
static UINT MissionMatchCount(const DarkMission::Mission& m, int t,
    uint64_t frame, UINT* considered, UINT* exact = nullptr)
{
    UINT hits = 0, total = 0, exactHits = 0;
    for (UINT i = 0; i < g_worldLights.count; ++i)
    {
        const auto& e = g_worldLights.entries[i];
        if (frame > e.lastSeen + 600 || e.seen < 4) continue;
        ++total;
        float p[3];
        MissionFromEngine(t, e.position, p);
        const int light = m.FindLight(p, 0.5f);
        if (light < 0) continue;
        ++hits;
        float d2 = 0.0f;
        for (int a = 0; a < 3; ++a)
        { const float d = m.lights[light].position[a] - p[a]; d2 += d * d; }
        if (d2 <= 0.02f * 0.02f) ++exactHits;
    }
    if (considered) *considered = total;
    if (exact) *exact = exactHits;
    return hits;
}

// Two missions are the same level in different archives (the game's own
// data\command2.mis and a mod's command2.mis).
static bool MissionSameLevel(const DarkMission::Mission& a,
    const DarkMission::Mission& b)
{
    auto base = [](const std::string& name) {
        const size_t slash = name.find_last_of("/\\");
        std::string text = slash == std::string::npos ? name : name.substr(slash + 1);
        for (char& ch : text) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return text;
    };
    return base(a.name) == base(b.name);
}

// Once every 300 frames: start the loader, and confirm or find the mission
// in play.
static void MissionLightsUpdate(uint64_t frame)
{
    auto& s = g_missionLights;
    if (!MissionLightsEnabled()) return;
    if (!s.started)
    {
        s.started = true;
        std::thread(MissionLightsLoad).detach();
        return;
    }
    if (!s.loaded.load(std::memory_order_acquire)) return;
    // Every second until the level is recognised, then every 5 seconds.
    if (frame < s.checked + (s.current < 0 ? 60u : 300u)) return;
    s.checked = frame;
    // A level is recognised by how many of the recent lights sit on its
    // lamps (hits), never by how many do not: projectiles, explosions and
    // psi orbs add lights no level lists, and must not make the hook forget
    // where it is.
    UINT total = 0, currentHits = 0, currentExact = 0;
    const int previous = s.current;
    int best = -1, bestT = 0;
    UINT bestHits = 0, bestExact = 0;
    bool searched = false;
    if (s.current >= 0)
    {
        currentHits = MissionMatchCount(s.missions[s.current], s.transform,
            frame, &total, &currentExact);
        if (currentHits > 0) s.missedChecks = 0;
        // Still explains most of what is lit: only check whether another
        // version of the same level (the mod's, or the game's own) has
        // its lamps exactly where the engine has them.
        if (currentHits >= 4 && currentHits * 2 >= total)
        {
            for (size_t i = 0; i < s.missions.size(); ++i)
            {
                if (static_cast<int>(i) == s.current ||
                    !MissionSameLevel(s.missions[i], s.missions[s.current]))
                    continue;
                UINT exact = 0;
                MissionMatchCount(s.missions[i], s.transform, frame, nullptr, &exact);
                if (exact > currentExact && exact > bestExact)
                { best = static_cast<int>(i); bestT = s.transform; bestExact = exact; }
            }
            if (best < 0) return;
            bestHits = MissionMatchCount(s.missions[best], bestT, frame, &total);
            s.current = best;
            s.transform = bestT;
            searched = true;
        }
    }
    // The level whose lamps sit exactly where the engine's are wins; then
    // the one with most lamps within 0.5; then the later archive (mods\ is
    // read last and overrides the game's own files).
    if (!searched)
        for (size_t i = 0; i < s.missions.size(); ++i)
            for (int t = 0; t < 4; ++t)
            {
                UINT exact = 0;
                const UINT hits = MissionMatchCount(s.missions[i], t, frame, &total, &exact);
                if (exact > bestExact || (exact == bestExact && hits >= bestHits && hits > 0))
                { bestHits = hits; bestExact = exact; best = static_cast<int>(i); bestT = t; }
            }
    if (!searched)
    {
        if (s.current < 0)
        {
            // First recognition: most of the lights are this level's, or
            // enough of its lamps that stray lights cannot explain it.
            if (bestHits >= 4 && (bestHits * 2 >= total || bestHits >= 8))
            { s.current = best; s.transform = bestT; }
        }
        else if (best >= 0 && best != s.current && bestHits >= 4 &&
            (bestHits >= currentHits * 2 + 2 ||
             (MissionSameLevel(s.missions[best], s.missions[s.current]) &&
              bestExact > currentExact)))
        {
            // Another level explains clearly more lamps: a level change.
            s.current = best;
            s.transform = bestT;
            s.missedChecks = 0;
        }
        else if (currentHits == 0)
        {
            // None of its lamps seen for three checks (about 15 seconds): a
            // level the hook could not read.
            if (++s.missedChecks >= 3) { s.current = -1; s.missedChecks = 0; }
        }
    }
    if (s.current != previous)
    {
        s.cellOf.clear();
        s.lightOf.clear();
        s.objectOf.clear();
        s.lampsReset = true;
        s.propLampsReset = true;   // lamps props chose from the old data
    }
    static UINT unmatchedReports = 0;
    if (s.current == previous && (s.current >= 0 || unmatchedReports >= 20)) return;
    if (s.current < 0) ++unmatchedReports;
    char line[320];
    if (s.current >= 0)
    {
        sprintf_s(line, "[MISSION] Frame=%llu Matched=%s:%s Lights=%u/%u Exact=%u Axes=%d",
            static_cast<unsigned long long>(frame),
            s.missions[s.current].source.c_str(),
            s.missions[s.current].name.c_str(), bestHits, total, bestExact,
            s.transform);
        ContextLog(line);
        return;
    }
    sprintf_s(line, "[MISSION] Frame=%llu NoMatch Best=%s Hits=%u/%u",
        static_cast<unsigned long long>(frame),
        best >= 0 ? s.missions[best].name.c_str() : "-", bestHits, total);
    ContextLog(line);
    // Why not: the mission and axes whose lights come closest to a few of
    // the engine's, and how close.
    float bestSum = 1e30f;
    int nearM = -1, nearT = 0;
    for (size_t i = 0; i < s.missions.size(); ++i)
        for (int t = 0; t < 4; ++t)
        {
            float sum = 0.0f;
            UINT used = 0;
            for (UINT k = 0; k < g_worldLights.count && used < 8; ++k)
            {
                const auto& e = g_worldLights.entries[k];
                if (frame > e.lastSeen + 600 || e.seen < 4) continue;
                float p[3];
                MissionFromEngine(t, e.position, p);
                float nearest = 1e30f;
                for (const auto& l : s.missions[i].lights)
                {
                    float d2 = 0.0f;
                    for (int a = 0; a < 3; ++a)
                    { const float d = l.position[a] - p[a]; d2 += d * d; }
                    nearest = (std::min)(nearest, d2);
                }
                sum += std::sqrt(nearest);
                ++used;
            }
            if (used && sum < bestSum) { bestSum = sum; nearM = static_cast<int>(i); nearT = t; }
        }
    if (nearM < 0) return;
    UINT shown = 0;
    for (UINT k = 0; k < g_worldLights.count && shown < 4; ++k)
    {
        const auto& e = g_worldLights.entries[k];
        if (frame > e.lastSeen + 600 || e.seen < 4) continue;
        float p[3];
        MissionFromEngine(nearT, e.position, p);
        const auto& lights = s.missions[nearM].lights;
        size_t nearest = 0;
        float nd2 = 1e30f;
        for (size_t j = 0; j < lights.size(); ++j)
        {
            float d2 = 0.0f;
            for (int a = 0; a < 3; ++a)
            { const float d = lights[j].position[a] - p[a]; d2 += d * d; }
            if (d2 < nd2) { nd2 = d2; nearest = j; }
        }
        sprintf_s(line, "[MISSION]   Closest=%s:%s Axes=%d Engine=%.2f,%.2f,%.2f"
            " Table=%.2f,%.2f,%.2f Distance=%.2f",
            s.missions[nearM].source.c_str(), s.missions[nearM].name.c_str(), nearT,
            e.position[0], e.position[1], e.position[2],
            lights[nearest].position[0], lights[nearest].position[1],
            lights[nearest].position[2], std::sqrt(nd2));
        ContextLog(line);
        ++shown;
    }
}

static uint64_t MissionKey(const float p[3])
{
    uint64_t key = 0;
    for (int a = 0; a < 3; ++a)
        key = key * 0x100000u + static_cast<uint64_t>(
            static_cast<int64_t>(std::floor(p[a] * 8.0f)) & 0xFFFFF);
    return key;
}

// 1: the level's light baker found this light reaching the cell the point
// is in. 0: it did not (a wall or floor is between them). -1: not known
// (no mission matched, the point is outside every cell, or the light is a
// dynamic one not in the table).
static int MissionLightReach(uint64_t frame, const float point[3],
    const float light[3])
{
    auto& s = g_missionLights;
    if (s.current < 0) return -1;
    const auto& m = s.missions[s.current];
    float p[3], l[3];
    MissionFromEngine(s.transform, point, p);
    MissionFromEngine(s.transform, light, l);
    if (s.cellOf.size() > 4096) s.cellOf.clear();
    if (s.lightOf.size() > 4096) s.lightOf.clear();
    auto c = s.cellOf.find(MissionKey(p));
    if (c == s.cellOf.end()) c = s.cellOf.emplace(MissionKey(p), m.FindCell(p)).first;
    auto i = s.lightOf.find(MissionKey(l));
    if (i == s.lightOf.end()) i = s.lightOf.emplace(MissionKey(l), m.FindLight(l)).first;
    int result = -1;
    if (c->second >= 0 && i->second >= 0)
        result = m.CellHasLight(c->second, i->second) ? 1 : 0;
    (result > 0 ? s.yes : result == 0 ? s.no : s.unknown)++;
    if (SS2HookLoggingEnabled() && frame >= s.reported + 600)
    {
        s.reported = frame;
        char line[160];
        sprintf_s(line, "[MISSIONLIGHT] Frame=%llu Reaches=%llu Blocked=%llu Unknown=%llu",
            static_cast<unsigned long long>(frame),
            static_cast<unsigned long long>(s.yes),
            static_cast<unsigned long long>(s.no),
            static_cast<unsigned long long>(s.unknown));
        ContextLog(line);
    }
    return result;
}

static void EngineFromMission(int transform, const float in[3], float out[3])
{
    switch (transform)
    {
    default: out[0] = in[0]; out[1] = in[1]; out[2] = in[2]; break;
    case 1: out[0] = in[0]; out[1] = in[2]; out[2] = in[1]; break;
    case 2: out[0] = in[0]; out[1] = in[2]; out[2] = -in[1]; break;
    case 3: out[0] = in[0]; out[1] = -in[2]; out[2] = in[1]; break;
    }
}

// 1: the light is one of the level's placed lamps. 0: it is not (a psi orb,
// a muzzle flash, anything that moves or goes out). -1: no level matched.
static int MissionLightInTable(const float light[3])
{
    auto& s = g_missionLights;
    if (s.current < 0) return -1;
    float l[3];
    MissionFromEngine(s.transform, light, l);
    if (s.lightOf.size() > 4096) s.lightOf.clear();
    auto i = s.lightOf.find(MissionKey(l));
    if (i == s.lightOf.end())
        i = s.lightOf.emplace(MissionKey(l), s.missions[s.current].FindLight(l)).first;
    return i->second >= 0 ? 1 : 0;
}

// A lamp's live brightness for choosing it (below; -1 = unknown).
static float MissionLampChoiceBrightness(int lamp, uint64_t frame);

// The lamp that lights a point most among those the level lists for its
// room: brightness over distance (as the game's model shader), times how
// far inside a spotlight's cone the point is. A spotlight whose cone misses
// the point still spills a little, so it is not ruled out entirely.
static bool MissionPickLight(uint64_t frame, const float center[3], UINT up,
    float fixtureRadius, KexMutantDrawLights::PointLight* out)
{
    auto& s = g_missionLights;
    if (s.current < 0) return false;
    const auto& m = s.missions[s.current];
    float p[3];
    MissionFromEngine(s.transform, center, p);
    if (s.cellOf.size() > 4096) s.cellOf.clear();
    auto c = s.cellOf.find(MissionKey(p));
    if (c == s.cellOf.end()) c = s.cellOf.emplace(MissionKey(p), m.FindCell(p)).first;
    if (c->second < 0) return false;
    const auto& cell = m.cells[static_cast<size_t>(c->second)];
    float best = 0.0f;
    int chosen = -1;
    for (uint32_t k = 0; k < cell.lightCount; ++k)
    {
        const int index = m.lightIndex[cell.lightStart + k];
        if (index < 0 || static_cast<size_t>(index) >= m.lights.size()) continue;
        const auto& l = m.lights[static_cast<size_t>(index)];
        float e[3];
        EngineFromMission(s.transform, l.position, e);
        float toPoint[3], d2 = 0.0f, horizontal2 = 0.0f;
        for (UINT a = 0; a < 3; ++a)
        {
            toPoint[a] = center[a] - e[a];
            d2 += toPoint[a] * toPoint[a];
            if (a != up) horizontal2 += toPoint[a] * toPoint[a];
        }
        const float rise = e[up] - center[up];
        if (rise < -0.5f) continue;                              // below it
        if (horizontal2 < 0.36f && std::fabs(rise) < 6.0f) continue; // own lamp head
        if (d2 < fixtureRadius * fixtureRadius * 1.5625f) continue;  // inside it
        float brightness = l.raw[6] * 0.2126f + l.raw[7] * 0.7152f +
            l.raw[8] * 0.0722f;
        // As the game has it now: switched off, dimmed, or flickering (a
        // flickering lamp counts at its peak, so the choice holds still).
        const float live = MissionLampChoiceBrightness(index, frame);
        if (live >= 0.0f) brightness *= live;
        if (brightness <= 0.001f) continue;
        // Record: position, direction, colour, inner cone cosine (-1 when
        // the lamp has no cone of its own), outer cone cosine (0 = omni).
        float cone = 1.0f;
        const float inner = l.raw[9], outer = l.raw[10];
        if (outer != 0.0f && inner > outer)
        {
            float dir[3], dirLen = 0.0f, toMission[3], toLen = 0.0f;
            MissionFromEngine(s.transform, toPoint, toMission);
            for (int a = 0; a < 3; ++a)
            {
                dir[a] = l.raw[3 + a];
                dirLen += dir[a] * dir[a];
                toLen += toMission[a] * toMission[a];
            }
            if (dirLen > 0.0f && toLen > 0.0f)
            {
                float cosine = 0.0f;
                for (int a = 0; a < 3; ++a) cosine += dir[a] * toMission[a];
                cosine /= std::sqrt(dirLen * toLen);
                cone = (std::min)(1.0f, (std::max)(0.0f,
                    (cosine - outer) / (inner - outer)));
                cone = (std::max)(cone, 0.1f);
            }
        }
        const float score = brightness * cone / std::sqrt((std::max)(d2, 1.0f));
        if (score > best) { best = score; chosen = index; }
    }
    if (chosen < 0) return false;
    const auto& l = m.lights[static_cast<size_t>(chosen)];
    *out = KexMutantDrawLights::PointLight{};
    EngineFromMission(s.transform, l.position, out->position);
    std::memcpy(out->color, l.raw + 6, sizeof(out->color));
    out->brightness = out->raw = l.raw[6] * 0.2126f + l.raw[7] * 0.7152f +
        l.raw[8] * 0.0722f;
    return true;
}

// One line for the settings menu: are the level lights ready?
// ready: the hook is using them (or they are switched off).
static std::string MissionLightsStatus(bool* ready)
{
    auto& s = g_missionLights;
    *ready = true;
    if (!MissionLightsEnabled()) return "Level lights: off";
    if (g_actorShadowConfig.propMode != 1) return "Level lights: off (PropCasters)";
    *ready = false;
    if (!s.started) return "Level lights: waiting for the level";
    if (!s.loaded.load(std::memory_order_acquire))
        return "Level lights: reading level files (" +
            std::to_string(s.filesRead.load(std::memory_order_relaxed)) + ")";
    if (s.current < 0) return "Level lights: recognising level...";
    *ready = true;
    std::string name = s.missions[s.current].name;
    const size_t slash = name.find_last_of("/\\");
    if (slash != std::string::npos) name = name.substr(slash + 1);
    const bool mod = s.missions[s.current].source.find("mods") != std::string::npos;
    return "Level lights: " + name + (mod ? " (mod)" : "");
}

// The level object a draw at this position is: its number and model name.
// False when no level is matched or nothing with a model was placed there.
static bool MissionObjectAt(const float center[3], int32_t* id, const char** model,
    float* offset)
{
    auto& s = g_missionLights;
    if (s.current < 0) return false;
    const auto& m = s.missions[s.current];
    float p[3];
    MissionFromEngine(s.transform, center, p);
    if (s.objectOf.size() > 4096) s.objectOf.clear();
    auto it = s.objectOf.find(MissionKey(p));
    if (it == s.objectOf.end()) it = s.objectOf.emplace(MissionKey(p), m.FindObject(p)).first;
    if (it->second < 0) return false;
    const auto& o = m.objects[static_cast<size_t>(it->second)];
    *id = o.id;
    *model = m.models[static_cast<size_t>(o.model)].c_str();
    float d2 = 0.0f;
    for (int a = 0; a < 3; ++a) d2 += (o.position[a] - p[a]) * (o.position[a] - p[a]);
    *offset = std::sqrt(d2);
    return true;
}

// [OBJECT] in the log, once per level object (and once per unmatched
// position): which object a prop draw is, with its mesh signature, so the
// catalogue can move from mesh sizes to model names.
static void MissionObjectLog(uint64_t frame, const float center[3],
    UINT indexCount, UINT startIndex, INT baseVertex, bool catalogued)
{
    if (!SS2HookLoggingEnabled() || g_missionLights.current < 0) return;
    static std::unordered_set<int64_t> logged;
    static int lastMission = -1;
    static UINT unmatched = 0;
    if (lastMission != g_missionLights.current)
    { logged.clear(); unmatched = 0; lastMission = g_missionLights.current; }
    int32_t id = 0;
    const char* model = nullptr;
    float offset = 0.0f;
    const bool found = MissionObjectAt(center, &id, &model, &offset);
    // Key: the object, or the mesh of an unmatched draw (something that
    // moves, an enemy or a carried item, would otherwise be logged again at
    // every new position).
    const int64_t key = found ? id : -static_cast<int64_t>(
        ((static_cast<uint64_t>(indexCount) << 32) ^
         (static_cast<uint64_t>(startIndex) << 8) ^
         static_cast<uint32_t>(baseVertex)) & 0x7FFFFFFFFFFFFFFFull) - 1;
    if (!logged.insert(key).second) return;
    if (!found && ++unmatched > 200) return;
    char line[320];
    if (found)
        sprintf_s(line, "[OBJECT] Frame=%llu Object=%d Model=%s At=%.2f,%.2f,%.2f"
            " Offset=%.2f Mesh=%u@%u%+d Catalogued=%d",
            static_cast<unsigned long long>(frame), id, model, center[0],
            center[1], center[2], offset, indexCount, startIndex, baseVertex,
            catalogued ? 1 : 0);
    else
        sprintf_s(line, "[OBJECT] Frame=%llu NoObject (moving or unplaced) At=%.2f,%.2f,%.2f"
            " Mesh=%u@%u%+d Catalogued=%d", static_cast<unsigned long long>(frame),
            center[0], center[1], center[2], indexCount, startIndex, baseVertex,
            catalogued ? 1 : 0);
    ContextLog(line);
}

// ---------------------------------------------------------------------------
// The prop catalogue by model name ([PropModels] in SS2DLSS.ini).
// Cast=   models whose every copy casts a prop shadow, in every level.
// NoCast= models that never do (pipe pieces, decals, light fixtures).
// Names are case-insensitive, comma-separated; a trailing * matches any
// ending (crate* = crate01, crate02...). A model on neither list, a draw
// that matches no level object (something that moved) and every draw before
// the level is recognised fall back to the mesh profiles in
// ActorMeshProfiles.h.
// ---------------------------------------------------------------------------
struct PropModelLists
{
    unsigned generation = 0;
    std::vector<std::string> cast, noCast, alphaCut;
};
static PropModelLists g_propModels;

// Used when the INI has no [PropModels] entry: the props catalogued so far
// (taken from the prop captures), and what never casts.
static const wchar_t* const kPropModelsCast =
    L"bed, bed02, bench, camgrn, chair01, chair02, chair02b, chair03, clbox1, "
    L"compad, crate01, crate02, crate03, crate04, desk05, desk_sd, eggcl, gurney, "
    L"hackcrat, micro, plant1, plant4, plantw, rgrate01, ricklad4, ricklad6, "
    L"tabledi, tabledi2, tbl_sci, rickladd, trash";
// Models whose shadows get their texture's holes (alpha-tested casters).
// The game alpha-tests every model, so only these are cut.
static const wchar_t* const kPropModelsAlphaCut = L"rgrate*";
static const wchar_t* const kPropModelsNoCast =
    L"pipe*, conduit, coldpipe, flange, ductcon, grstain*, grscuff*, grdrust, "
    L"blood*, goo*, light*, lite_*";

static void PropModelListRead(const wchar_t* key, const wchar_t* fallback,
    std::vector<std::string>& out)
{
    out.clear();
    std::vector<wchar_t> text(16384);
    GetPrivateProfileStringW(L"PropModels", key, fallback, text.data(),
        static_cast<DWORD>(text.size()), HookIniPath().c_str());
    std::string item;
    for (const wchar_t* c = text.data(); ; ++c)
    {
        if (*c == L',' || *c == L';' || *c == 0)
        {
            while (!item.empty() && item.back() == ' ') item.pop_back();
            if (!item.empty()) out.push_back(item);
            item.clear();
            if (*c != L',') break;  // end, or a comment
            continue;
        }
        if (*c == L' ' && item.empty()) continue;
        if (*c > 0 && *c < 128)
            item += static_cast<char>(std::tolower(static_cast<int>(*c)));
    }
}

static bool PropModelListed(const std::vector<std::string>& list, const char* model)
{
    std::string name(model);
    for (char& ch : name) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    for (const std::string& pattern : list)
    {
        if (!pattern.empty() && pattern.back() == '*')
        {
            if (name.compare(0, pattern.size() - 1, pattern, 0, pattern.size() - 1) == 0)
                return true;
        }
        else if (name == pattern) return true;
    }
    return false;
}

// The model of the level object the bound draw is (false: no level, no
// placement record, or nothing placed there). Also refreshes the lists.
static bool PropModelAtDraw(ID3D11DeviceContext* context, const char** model)
{
    if (g_missionLights.current < 0) return false;
    if (g_propModels.generation != g_configGeneration)
    {
        g_propModels.generation = g_configGeneration;
        PropModelListRead(L"Cast", kPropModelsCast, g_propModels.cast);
        PropModelListRead(L"NoCast", kPropModelsNoCast, g_propModels.noCast);
        PropModelListRead(L"AlphaCut", kPropModelsAlphaCut, g_propModels.alphaCut);
    }
    // Once per game draw: the catalogue and alpha checks ask several times.
    static uint64_t cachedSerial = UINT64_MAX;
    static bool cachedFound = false;
    static const char* cachedModel = nullptr;
    if (cachedSerial == g_drawSerial)
    {
        *model = cachedModel;
        return cachedFound;
    }
    cachedSerial = g_drawSerial;
    cachedFound = false;
    cachedModel = nullptr;
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    const DrawPlacementInfo& placement = DrawStatePlacement(context, frame);
    if (!placement.hasMatrix) return false;
    const float center[3] = { placement.matrix[12], placement.matrix[13], placement.matrix[14] };
    int32_t id = 0;
    float offset = 0.0f;
    cachedFound = MissionObjectAt(center, &id, &cachedModel, &offset);
    *model = cachedModel;
    return cachedFound;
}

// 1: the model casts. 0: it never does. -1: not decided by name (no level,
// no object here, or the model is on neither list).
static int PropModelVerdict(ID3D11DeviceContext* context, const char** modelOut)
{
    if (modelOut) *modelOut = nullptr;
    const char* model = nullptr;
    if (!PropModelAtDraw(context, &model)) return -1;
    if (modelOut) *modelOut = model;
    if (PropModelListed(g_propModels.noCast, model)) return 0;
    if (PropModelListed(g_propModels.cast, model)) return 1;
    return -1;
}

// Whether the bound draw's shadow should get its texture's holes: only
// models on the AlphaCut list (the game alpha-tests every model, and
// cutting all of them cost time and risked holes from other alpha uses).
static bool PropModelAlphaCut(ID3D11DeviceContext* context, const char** modelOut)
{
    const char* model = nullptr;
    if (!PropModelAtDraw(context, &model)) return false;
    if (modelOut) *modelOut = model;
    return PropModelListed(g_propModels.alphaCut, model);
}

// Whether the bound draw belongs to a catalogued prop: by its model name
// when the level object is known and listed, otherwise by mesh profile.
static bool PropCataloged(ID3D11DeviceContext* context, UINT indexCount,
    UINT startIndex, INT baseVertex)
{
    if (!context) return false;
    // Asked up to six times per game draw; answered once.
    static uint64_t cachedSerial = UINT64_MAX;
    static bool cachedAnswer = false;
    if (cachedSerial == g_drawSerial) return cachedAnswer;
    cachedSerial = g_drawSerial;
    const int verdict = PropModelVerdict(context, nullptr);
    cachedAnswer = verdict >= 0 ? verdict == 1 :
        ActorMeshProfiles::IsCatalogedProp(context, indexCount, startIndex,
            baseVertex);
    return cachedAnswer;
}

// ---------------------------------------------------------------------------
// [ANIMLIGHT] in the log: the game's animated-light brightness list
// (KexAnimLights.h), how it is written, which entries flicker, and, with the
// level recognised, whether entry i is light-table lamp i.
// ---------------------------------------------------------------------------
static void AnimLightsReport(uint64_t frame)
{
    if (!SS2HookLoggingEnabled()) return;
    static uint64_t lastReport = 0, foundFrame = UINT64_MAX;
    static UINT lines = 0;
    static std::vector<float> previous, lowest, highest;
    static std::vector<uint32_t> changes;
    auto& a = KexAnimLights::Get();
    char line[640];
    {
        std::lock_guard<std::mutex> lock(a.mutex);
        if (a.fresh)
        {
            a.fresh = false;
            foundFrame = frame;
            previous.clear();
            lowest.clear();
            highest.clear();
            changes.clear();
            if (lines < 400)
            {
                ++lines;
                sprintf_s(line, "[ANIMLIGHT] Frame=%llu Found Bytes=%u Entries=%u"
                    " Usage=%d CpuAccess=0x%X", static_cast<unsigned long long>(frame),
                    a.bytes, a.bytes / 4u, static_cast<int>(a.usage), a.cpuAccess);
                ContextLog(line);
            }
        }
    }
    if (foundFrame == UINT64_MAX) return;
    std::vector<float> values;
    uint64_t written = 0;
    const bool have = KexAnimLights::Values(values, &written);
    // Track every frame (flicker can be fast); report now and then.
    if (have)
    {
        if (previous.size() != values.size())
        {
            previous = values;
            lowest = values;
            highest = values;
            changes.assign(values.size(), 0u);
        }
        for (size_t i = 0; i < values.size(); ++i)
        {
            if (values[i] != previous[i]) ++changes[i];
            lowest[i] = (std::min)(lowest[i], values[i]);
            highest[i] = (std::max)(highest[i], values[i]);
        }
        previous = values;
    }
    const uint64_t interval = frame - foundFrame < 1800 ? 300 : 1800;
    if (frame < lastReport + interval || lines >= 400) return;
    lastReport = frame;
    ++lines;
    {
        std::lock_guard<std::mutex> lock(a.mutex);
        sprintf_s(line, "[ANIMLIGHT] Frame=%llu Entries=%u Writes=%llu Maps=%llu"
            " Updates=%llu Partial=%llu GpuCopies=%llu LastWrite=%lld",
            static_cast<unsigned long long>(frame), a.bytes / 4u,
            static_cast<unsigned long long>(a.writes),
            static_cast<unsigned long long>(a.maps),
            static_cast<unsigned long long>(a.updates),
            static_cast<unsigned long long>(a.partialUpdates),
            static_cast<unsigned long long>(a.copies),
            a.writtenFrame == UINT64_MAX ? -1ll : static_cast<long long>(a.writtenFrame));
    }
    ContextLog(line);
    if (!have) return;
    // The level's animated lamps, to test "entry i = light-table lamp i".
    const DarkMission::Mission* m = g_missionLights.current >= 0 ?
        &g_missionLights.missions[g_missionLights.current] : nullptr;
    std::vector<bool> animated;
    if (m)
    {
        animated.assign(m->lights.size(), false);
        for (uint16_t i : m->animIndex) if (i < animated.size()) animated[i] = true;
        size_t perCell = 0, perPoly = 0, distinct = 0;
        for (const auto& c : m->cells) { perCell += c.animCount; perPoly += c.animPolyUses; }
        for (bool b : animated) distinct += b;
        sprintf_s(line, "[ANIMLIGHT]   Level=%s LightTable=%zu AnimatedLamps=%zu"
            " PerCellTotal=%zu PerPolygonTotal=%zu", m->name.c_str(),
            m->lights.size(), distinct, perCell, perPoly);
        ContextLog(line);
    }
    // Entries that changed, with their range: the flickering lamps.
    std::string varying, values8;
    UINT shown = 0, nonZero = 0, flicker = 0, flickerAnimated = 0;
    for (size_t i = 0; i < values.size(); ++i)
    {
        if (values[i] != 0.0f) ++nonZero;
        if (!changes[i]) continue;
        ++flicker;
        const bool isAnimated = i < animated.size() && animated[i];
        flickerAnimated += isAnimated;
        if (shown < 24)
        {
            char item[96];
            sprintf_s(item, " %zu[%.2f..%.2f x%u%s]", i, lowest[i], highest[i],
                changes[i], m ? (isAnimated ? " anim" : " NOTanim") : "");
            varying += item;
            ++shown;
        }
    }
    for (size_t i = 0; i < values.size() && i < 16; ++i)
    {
        char item[24];
        sprintf_s(item, "%s%.2f", i ? "," : "", values[i]);
        values8 += item;
    }
    sprintf_s(line, "[ANIMLIGHT]   NonZero=%u Changing=%u ChangingAreAnimatedLamps=%u First16=%s",
        nonZero, flicker, flickerAnimated, values8.c_str());
    ContextLog(line);
    if (!varying.empty()) ContextLog("[ANIMLIGHT]   Varying:" + varying);
}

// ---------------------------------------------------------------------------
// Live lamp brightness. The game passes each lamp to the model shader with
// its colour scaled by its current brightness (flicker, dimmers, switched
// off), so engine colour / level-table colour is that lamp's brightness
// right now, already tied to the right lamp. Only lamps some drawn object
// uses appear there, so the animated-light list the world shader reads
// (KexAnimLights.h) is also matched to lamps: an entry that keeps holding
// the same value as one lamp is learned as that lamp.
// ---------------------------------------------------------------------------
struct LampLive
{
    float ratio = 1.0f, lowest = 1.0f, highest = 1.0f;
    uint64_t frame = UINT64_MAX;     // last seen in the model light list
    uint32_t changes = 0;
    int slot = -1;                   // learned animated-light entry
    // How much its brightness has been changing from frame to frame lately
    // (largest recent step, fading): flicker and switching, for the
    // upscaler's reactive mask (UpscalerGuides.inl).
    float activity = 0.0f;
};
struct LampLiveState
{
    std::vector<LampLive> lamps;
    std::vector<int> slotLamp;       // animated-light entry -> lamp, or -1
    struct Vote { uint32_t agree = 0, disagree = 0; };
    std::unordered_map<uint64_t, Vote> votes;   // (entry << 32) | lamp
    uint64_t updated = UINT64_MAX, reported = 0;
    std::vector<float> slots;
    uint32_t learned = 0;
    uint64_t decayed = UINT64_MAX;   // frame the activity last faded
};
static LampLiveState g_lampLive;

static void MissionLampsUpdate(ID3D11DeviceContext* context, uint64_t frame)
{
    auto& s = g_missionLights;
    auto& L = g_lampLive;
    if (s.current < 0 || L.updated == frame) return;
    L.updated = frame;
    const auto& m = s.missions[s.current];
    if (s.lampsReset || L.lamps.size() != m.lights.size())
    {
        s.lampsReset = false;
        L.lamps.assign(m.lights.size(), LampLive{});
        L.slotLamp.clear();
        L.votes.clear();
        L.learned = 0;
    }
    // Recent change fades by about a sixth each frame (gone in ~half a
    // second at 60 frames a second).
    if (L.decayed != UINT64_MAX && frame > L.decayed)
    {
        const float fade = std::pow(0.85f, static_cast<float>(
            (std::min)(frame - L.decayed, uint64_t(60))));
        for (auto& lamp : L.lamps)
            lamp.activity = lamp.activity * fade < 0.002f ? 0.0f : lamp.activity * fade;
    }
    L.decayed = frame;
    // This frame's lamps from the model light list.
    std::vector<int> fresh;
    KexMutantDrawLights::ForEachFramePointLight(context, frame,
        [&](const float position[3], float, const unsigned char* record)
        {
            float p[3], color[3];
            MissionFromEngine(s.transform, position, p);
            std::memcpy(color, record + 16, sizeof(color));
            if (s.lightOf.size() > 4096) s.lightOf.clear();
            auto it = s.lightOf.find(MissionKey(p));
            if (it == s.lightOf.end()) it = s.lightOf.emplace(MissionKey(p), m.FindLight(p)).first;
            if (it->second < 0) return;
            const auto& l = m.lights[static_cast<size_t>(it->second)];
            const float base = l.raw[6] * 0.2126f + l.raw[7] * 0.7152f + l.raw[8] * 0.0722f;
            if (base <= 0.001f) return;
            const float now = (color[0] * 0.2126f + color[1] * 0.7152f +
                color[2] * 0.0722f) / base;
            auto& lamp = L.lamps[static_cast<size_t>(it->second)];
            if (lamp.frame == UINT64_MAX) { lamp.lowest = lamp.highest = now; }
            else if (std::fabs(now - lamp.ratio) > 0.002f) ++lamp.changes;
            // A step from the frame before (or the one before that).
            if (lamp.frame != UINT64_MAX && lamp.frame != frame && frame - lamp.frame <= 2)
                lamp.activity = (std::max)(lamp.activity, std::fabs(now - lamp.ratio));
            lamp.ratio = now;
            lamp.lowest = (std::min)(lamp.lowest, now);
            lamp.highest = (std::max)(lamp.highest, now);
            lamp.frame = frame;
            fresh.push_back(it->second);
        });
    // Learn which animated-light entry follows which lamp: an entry and a
    // lamp that agree whenever the lamp is seen mid-flicker (not simply full
    // on or off, where many agree by chance).
    uint64_t written = 0;
    if (!KexAnimLights::Values(L.slots, &written) || written + 1 < frame) return;
    if (L.slotLamp.size() != L.slots.size()) L.slotLamp.assign(L.slots.size(), -1);
    if (L.votes.size() > 50000) L.votes.clear();
    for (int index : fresh)
    {
        const float r = L.lamps[static_cast<size_t>(index)].ratio;
        if (r < 0.02f || r > 0.98f) continue;
        for (size_t e = 0; e < L.slots.size(); ++e)
        {
            const uint64_t key = (static_cast<uint64_t>(e) << 32) | static_cast<uint32_t>(index);
            const bool same = std::fabs(L.slots[e] - r) < 0.003f;
            if (same) ++L.votes[key].agree;
            else
            {
                auto v = L.votes.find(key);
                if (v != L.votes.end()) ++v->second.disagree;
            }
        }
    }
    for (auto& kv : L.votes)
    {
        const size_t e = static_cast<size_t>(kv.first >> 32);
        const int index = static_cast<int>(kv.first & 0xFFFFFFFFu);
        if (e >= L.slotLamp.size() || L.slotLamp[e] >= 0) continue;
        if (kv.second.agree >= 12 && kv.second.disagree * 10 <= kv.second.agree)
        {
            L.slotLamp[e] = index;
            if (L.lamps[static_cast<size_t>(index)].slot < 0)
                L.lamps[static_cast<size_t>(index)].slot = static_cast<int>(e);
            ++L.learned;
        }
    }
}

// A lamp's brightness now (1 = as placed in the level, 0 = off), from the
// model light list or its learned animated-light entry; -1 when unknown.
static float MissionLampBrightness(int lamp, uint64_t frame)
{
    auto& L = g_lampLive;
    if (lamp < 0 || static_cast<size_t>(lamp) >= L.lamps.size()) return -1.0f;
    const auto& l = L.lamps[static_cast<size_t>(lamp)];
    if (l.frame != UINT64_MAX && l.frame + 2 >= frame) return l.ratio;
    if (l.slot >= 0 && static_cast<size_t>(l.slot) < L.slots.size())
        return L.slots[static_cast<size_t>(l.slot)];
    return -1.0f;
}

// The lamps whose brightness has been changing lately, for the upscaler's
// reactive mask: engine position and recent change (w), and the lamp's
// luminance (light[i][0]). The ones that matter most to the camera first
// (change x luminance / distance). Returns how many were written.
static UINT MissionFlickerLamps(const float camera[3], float lamps[][4],
    float light[][4], UINT max)
{
    const auto& s = g_missionLights;
    const auto& L = g_lampLive;
    if (s.current < 0 || !max) return 0;
    const auto& m = s.missions[s.current];
    struct Pick { float score; size_t index; };
    std::vector<Pick> picks;
    for (size_t i = 0; i < L.lamps.size() && i < m.lights.size(); ++i)
    {
        const float a = L.lamps[i].activity;
        if (a < 0.01f) continue;
        const auto& l = m.lights[i];
        const float lum = l.raw[6] * 0.2126f + l.raw[7] * 0.7152f + l.raw[8] * 0.0722f;
        float p[3];
        EngineFromMission(s.transform, l.position, p);
        float d2 = 0.0f;
        for (int k = 0; k < 3; ++k) { const float d = p[k] - camera[k]; d2 += d * d; }
        picks.push_back({ a * lum / (std::max)(std::sqrt(d2), 1.0f), i });
    }
    std::sort(picks.begin(), picks.end(),
        [](const Pick& x, const Pick& y) { return x.score > y.score; });
    UINT n = 0;
    for (const Pick& pick : picks)
    {
        if (n >= max) break;
        const auto& l = m.lights[pick.index];
        float p[3];
        EngineFromMission(s.transform, l.position, p);
        lamps[n][0] = p[0]; lamps[n][1] = p[1]; lamps[n][2] = p[2];
        lamps[n][3] = L.lamps[pick.index].activity;
        light[n][0] = l.raw[6] * 0.2126f + l.raw[7] * 0.7152f + l.raw[8] * 0.0722f;
        light[n][1] = light[n][2] = light[n][3] = 0.0f;
        ++n;
    }
    return n;
}

// The level's lamps for the volumetric beams (Volumetric.inl): engine
// position, colour (hue times strength, with its live brightness),
// spotlight axis and cone. Lamps listed for the camera's room first, then
// by strength over distance; at most max, within reach of the camera.
struct VolumeLamp { float p[3], c[3], dir[3]; float inner, outer, score; };
static UINT MissionVolumeLamps(uint64_t frame, const float camera[3], float reach,
    VolumeLamp* out, UINT max)
{
    const auto& s = g_missionLights;
    if (s.current < 0 || !max) return 0;
    const auto& m = s.missions[s.current];
    float at[3];
    MissionFromEngine(s.transform, camera, at);
    const int cell = m.FindCell(at);
    std::vector<VolumeLamp> found;
    for (size_t i = 0; i < m.lights.size(); ++i)
    {
        const auto& l = m.lights[i];
        VolumeLamp v{};
        EngineFromMission(s.transform, l.position, v.p);
        float d2 = 0.0f;
        for (int k = 0; k < 3; ++k) { const float d = v.p[k] - camera[k]; d2 += d * d; }
        if (d2 > reach * reach) continue;
        float live = MissionLampBrightness(static_cast<int>(i), frame);
        if (live < 0.0f) live = 1.0f;          // not seen: as placed
        if (live < 0.02f) continue;            // switched off
        const float peak = (std::max)(l.raw[6], (std::max)(l.raw[7], l.raw[8]));
        if (peak <= 0.001f) continue;
        const float lum = l.raw[6] * 0.2126f + l.raw[7] * 0.7152f + l.raw[8] * 0.0722f;
        const float strength = (std::max)(0.25f, (std::min)(lum * live / 3.0f, 2.0f));
        for (int k = 0; k < 3; ++k) v.c[k] = l.raw[6 + k] / peak * strength;
        float dir[3] = { l.raw[3], l.raw[4], l.raw[5] };
        EngineFromMission(s.transform, dir, v.dir);
        const float len = std::sqrt(v.dir[0] * v.dir[0] + v.dir[1] * v.dir[1] +
            v.dir[2] * v.dir[2]);
        v.inner = l.raw[9];
        v.outer = l.raw[10];
        if (len < 0.5f || !(v.inner > v.outer)) { v.inner = -1.0f; v.outer = 0.0f; }
        else for (float& d : v.dir) d /= len;
        v.score = strength / (1.0f + d2 / 100.0f);
        if (cell >= 0 && !m.CellHasLight(cell, static_cast<int>(i))) v.score *= 0.3f;
        found.push_back(v);
    }
    std::sort(found.begin(), found.end(),
        [](const VolumeLamp& a, const VolumeLamp& b) { return a.score > b.score; });
    const UINT n = (std::min)(max, static_cast<UINT>(found.size()));
    for (UINT i = 0; i < n; ++i) out[i] = found[i];
    return n;
}

// [LAMPLIVE] in the log every 10 seconds: lamps whose brightness the game
// changed, and what was learned about the animated-light list.
static void MissionLampsReport(uint64_t frame)
{
    auto& L = g_lampLive;
    if (!SS2HookLoggingEnabled() || g_missionLights.current < 0 || L.lamps.empty() ||
        frame < L.reported + 600) return;
    static UINT lines = 0;
    if (lines >= 120) return;
    ++lines;
    L.reported = frame;
    const auto& m = g_missionLights.missions[g_missionLights.current];
    std::vector<bool> animated(m.lights.size(), false);
    for (uint16_t i : m.animIndex) if (i < animated.size()) animated[i] = true;
    UINT seen = 0, dimmed = 0, flickering = 0, shown = 0;
    std::string list;
    for (size_t i = 0; i < L.lamps.size(); ++i)
    {
        const auto& l = L.lamps[i];
        if (l.frame == UINT64_MAX) continue;
        ++seen;
        if (l.lowest < 0.995f) ++dimmed;
        if (l.changes) ++flickering;
        if ((l.changes || l.lowest < 0.995f) && shown < 20)
        {
            char item[128];
            sprintf_s(item, " #%zu(%.1f,%.1f,%.1f)[%.2f..%.2f now %.2f x%u%s%s]", i,
                m.lights[i].position[0], m.lights[i].position[1], m.lights[i].position[2],
                l.lowest, l.highest, l.ratio, l.changes, animated[i] ? " cellAnim" : "",
                l.slot >= 0 ? (" entry" + std::to_string(l.slot)).c_str() : "");
            list += item;
            ++shown;
        }
    }
    char line[256];
    sprintf_s(line, "[LAMPLIVE] Frame=%llu LampsSeen=%u Dimmed=%u Flickering=%u"
        " EntriesLearned=%u", static_cast<unsigned long long>(frame), seen, dimmed,
        flickering, L.learned);
    ContextLog(line);
    if (!list.empty()) ContextLog("[LAMPLIVE]  " + list);
}

static float MissionLampChoiceBrightness(int lamp, uint64_t frame)
{
    auto& L = g_lampLive;
    if (lamp < 0 || static_cast<size_t>(lamp) >= L.lamps.size()) return -1.0f;
    const auto& l = L.lamps[static_cast<size_t>(lamp)];
    if (l.changes) return l.highest;          // flickering: its peak
    return MissionLampBrightness(lamp, frame);
}

// A prop shadow's lamp brightness as the game has it this frame: the
// lamp's level colour times its live brightness (flicker, dimmer, switched
// off), so the shadow fades and flickers with it. Returns fallback for a
// light that is not one of the level's lamps, or with
// [ActorShadows] ShadowsFollowLampBrightness=0.
static float MissionLiveLampLuminance(const float light[3], float fallback,
    uint64_t frame)
{
    static unsigned generation = 0;
    static bool enabled = true;
    if (generation != g_configGeneration)
    {
        generation = g_configGeneration;
        enabled = GetPrivateProfileIntW(L"ActorShadows",
            L"ShadowsFollowLampBrightness", 1, HookIniPath().c_str()) != 0;
    }
    auto& s = g_missionLights;
    if (!enabled || !light || s.current < 0) return fallback;
    const auto& m = s.missions[s.current];
    float p[3];
    MissionFromEngine(s.transform, light, p);
    if (s.lightOf.size() > 4096) s.lightOf.clear();
    auto it = s.lightOf.find(MissionKey(p));
    if (it == s.lightOf.end()) it = s.lightOf.emplace(MissionKey(p), m.FindLight(p)).first;
    if (it->second < 0) return fallback;
    const auto& l = m.lights[static_cast<size_t>(it->second)];
    const float base = l.raw[6] * 0.2126f + l.raw[7] * 0.7152f + l.raw[8] * 0.0722f;
    float live = MissionLampBrightness(it->second, frame);
    if (live < 0.0f)
    {
        // Not seen this frame and no learned entry: a steady lamp keeps its
        // last value (a switched-off lamp stays off), a flickering one
        // takes the middle of its range; never seen: as placed.
        const auto& L = g_lampLive;
        if (static_cast<size_t>(it->second) < L.lamps.size() &&
            L.lamps[static_cast<size_t>(it->second)].frame != UINT64_MAX)
        {
            const auto& lamp = L.lamps[static_cast<size_t>(it->second)];
            live = lamp.changes ? 0.5f * (lamp.lowest + lamp.highest) : lamp.ratio;
        }
        else return fallback;
    }
    return base * (std::max)(0.0f, live);
}

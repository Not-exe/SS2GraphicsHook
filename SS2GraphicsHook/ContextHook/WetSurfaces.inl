// ContextHook/WetSurfaces.inl
// Wet, fleshy surfaces on the organic levels ([WetSurfaces]).
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.
//
// The rebuilt level shader (LightmapFilter.inl) has a wet material that is
// off unless constant buffer slot b7 holds its settings. On the levels named
// in [WetSurfaces] Levels (the Body of the Many by
// default: living tissue) the hook binds that buffer for the level's draws.
// The game's pixel shaders use only slots b0-b2, so b7 is the hook's own.
// The shader applies the material only to strongly coloured texels (flesh,
// biomass), leaving grey metal plates and fittings as they are.

struct WetSurfacesConfig
{
    bool enabled = true;
    std::wstring levels = L"many";
    float strength = 1.0f;   // overall amount (0 = off)
    float relief = 2.0f;     // bumpiness from the texture's detail
    float sheen = 0.6f;      // glossy wet highlight
    float pulse = 0.15f;     // slow swell of the relief (0 = still)
    float cavity = 0.5f;     // darkening of crevices
    float colourFrom = 0.12f, colourFull = 0.30f;  // texture colourfulness range
};
static WetSurfacesConfig g_wetConfig;

struct CorridorSpecularConfig
{
    bool enabled = true;
    float dynamicSpecular = 0.85f; // Specular highlights from dynamic lights (lasers, explosions, psi)
    float corridorSheen = 0.35f;   // Subtle grazing-angle metallic sheen from baked/animated corridor lights
    float shininess = 32.0f;       // Highlight tightness (higher = crisper)
};
static CorridorSpecularConfig g_corridorSpecConfig;

struct WetSurfacesState
{
    ID3D11Device* device = nullptr;
    ID3D11Buffer* buffer = nullptr;
    uint64_t updatedFrame = UINT64_MAX;
    int mission = -2;
    bool levelWet = false;
    bool zeroed = false;
    bool failed = false;
};
static WetSurfacesState g_wet;

static void WetSurfacesRelease()
{
    if (g_wet.buffer) { g_wet.buffer->Release(); g_wet.buffer = nullptr; }
    g_wet = WetSurfacesState{};
}

static void WetSurfacesLoadConfig()
{
    static unsigned loadedGeneration = 0;
    if (loadedGeneration == g_configGeneration) return;
    const std::wstring& path = HookIniPath();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    loadedGeneration = g_configGeneration;
    const wchar_t* section = L"WetSurfaces";
    auto number = [&](const wchar_t* key, float fallback, float lo, float hi) {
        wchar_t defaultText[64]{};
        swprintf_s(defaultText, _countof(defaultText), L"%.8g", static_cast<double>(fallback));
        wchar_t text[128]{};
        GetPrivateProfileStringW(section, key, defaultText, text,
            static_cast<DWORD>(_countof(text)), path.c_str());
        wchar_t* end = nullptr;
        const double value = std::wcstod(text, &end);
        const float result = end != text && std::isfinite(value) ? static_cast<float>(value) : fallback;
        return (std::max)(lo, (std::min)(hi, result));
    };
    auto& cfg = g_wetConfig;
    cfg.enabled = GetPrivateProfileIntW(section, L"Enabled", 1, path.c_str()) != 0;
    wchar_t levels[256]{};
    GetPrivateProfileStringW(section, L"Levels", L"many", levels,
        static_cast<DWORD>(_countof(levels)), path.c_str());
    cfg.levels = levels;
    cfg.strength = number(L"Strength", 1.0f, 0.0f, 1.0f);
    cfg.relief = number(L"Relief", 2.0f, 0.0f, 8.0f);
    cfg.sheen = number(L"Sheen", 0.6f, 0.0f, 4.0f);
    cfg.pulse = number(L"Pulse", 0.15f, 0.0f, 1.0f);
    cfg.cavity = number(L"Cavity", 0.5f, 0.0f, 2.0f);
    cfg.colourFrom = number(L"ColourFrom", 0.12f, 0.0f, 1.0f);
    cfg.colourFull = number(L"ColourFull", 0.30f, 0.0f, 1.0f);
    g_wet.mission = -2;   // re-test the level against the list
    g_wet.updatedFrame = UINT64_MAX;
    ContextLog("[WET] CONFIG Enabled=" + std::to_string(cfg.enabled ? 1 : 0) +
        " Levels=" + NarrowPath(cfg.levels) +
        " Relief=" + std::to_string(cfg.relief) +
        " Sheen=" + std::to_string(cfg.sheen) +
        " Pulse=" + std::to_string(cfg.pulse) +
        " Cavity=" + std::to_string(cfg.cavity));
    // Corridor specular & sheen ([CorridorSpecular]).
    auto specNumber = [&](const wchar_t* key, float fallback, float lo, float hi) {
        wchar_t defaultText[64]{};
        swprintf_s(defaultText, _countof(defaultText), L"%.8g", static_cast<double>(fallback));
        wchar_t text[128]{};
        GetPrivateProfileStringW(L"CorridorSpecular", key, defaultText, text,
            static_cast<DWORD>(_countof(text)), path.c_str());
        wchar_t* end = nullptr;
        const double value = std::wcstod(text, &end);
        const float result = end != text && std::isfinite(value) ? static_cast<float>(value) : fallback;
        return (std::max)(lo, (std::min)(hi, result));
    };
    auto& scfg = g_corridorSpecConfig;
    scfg.enabled = GetPrivateProfileIntW(L"CorridorSpecular", L"Enabled", 1, path.c_str()) != 0;
    scfg.dynamicSpecular = specNumber(L"DynamicSpecular", 0.85f, 0.0f, 3.0f);
    scfg.corridorSheen = specNumber(L"CorridorSheen", 0.35f, 0.0f, 2.0f);
    scfg.shininess = specNumber(L"Shininess", 32.0f, 8.0f, 128.0f);
    ContextLog("[SPEC] CONFIG Enabled=" + std::to_string(scfg.enabled ? 1 : 0) +
        " DynamicSpecular=" + std::to_string(scfg.dynamicSpecular) +
        " CorridorSheen=" + std::to_string(scfg.corridorSheen) +
        " Shininess=" + std::to_string(scfg.shininess));
}

// The current level's mission name, lower case without ".mis" ("" = none).
static std::string CurrentLevelName()
{
    const auto& s = g_missionLights;
    if (s.current < 0 || !s.loaded.load(std::memory_order_acquire)) return std::string();
    std::string name = s.missions[static_cast<size_t>(s.current)].name;
    for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const size_t dot = name.rfind('.');
    if (dot != std::string::npos) name.resize(dot);
    return name;
}
// Whether `name` is in a list of level names ("all" = every level; names
// compared without ".mis", case ignored).
static bool LevelInList(const std::string& name, const std::wstring& levels)
{
    if (name.empty()) return false;
    std::string list = NarrowPath(levels);
    for (char& c : list) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    size_t at = 0;
    while (at <= list.size())
    {
        size_t comma = list.find_first_of(",; ", at);
        if (comma == std::string::npos) comma = list.size();
        std::string entry = list.substr(at, comma - at);
        const size_t entryDot = entry.rfind('.');
        if (entryDot != std::string::npos) entry.resize(entryDot);
        if (!entry.empty() && (entry == "all" || entry == name)) return true;
        at = comma + 1;
    }
    return false;
}
// Whether the current level is one of [WetSurfaces] Levels.
static bool WetSurfacesLevelMatches()
{
    const auto& s = g_missionLights;
    if (s.current == g_wet.mission) return g_wet.levelWet;
    g_wet.mission = s.current;
    const std::string name = CurrentLevelName();
    g_wet.levelWet = LevelInList(name, g_wetConfig.levels);
    if (!name.empty())
        ContextLog("[WET] Level " + name + (g_wet.levelWet ? ": wet surfaces on" : ": off"));
    return g_wet.levelWet;
}

// Before each world draw: makes sure the wet & corridor-specular settings sit
// in slot b7 (refreshed and bound once per frame), and clears/unbinds slot b7
// if both features are disabled live (e.g. in F11).
static void WetSurfacesBeforeDraw(ID3D11DeviceContext* context)
{
    if (!context || g_insideHookPass || IsDLSSPostProcessFrame()) return;
    WetSurfacesLoadConfig();
    if (g_wet.failed) return;
    const bool wetOn = g_wetConfig.enabled && g_wetConfig.strength > 0.0f &&
        WetSurfacesLevelMatches();
    const bool specOn = g_corridorSpecConfig.enabled &&
        (g_corridorSpecConfig.dynamicSpecular > 0.0f ||
         g_corridorSpecConfig.corridorSheen > 0.0f);
    const bool on = wetOn || specOn;
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    if (!g_wet.buffer)
    {
        if (!on) return;
        ID3D11Device* device = nullptr;
        context->GetDevice(&device);
        if (!device) return;
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = 48;
        desc.Usage = D3D11_USAGE_DYNAMIC;
        desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device->CreateBuffer(&desc, nullptr, &g_wet.buffer)))
        {
            g_wet.failed = true;
            ContextLog("[WET] Constant buffer creation failed; wet/specular surfaces off");
        }
        device->Release();
        if (!g_wet.buffer) return;
    }
    if (!on)
    {
        if (!g_wet.zeroed)
        {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(context->Map(g_wet.buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) &&
                mapped.pData)
            {
                const float zeros[12]{};
                std::memcpy(mapped.pData, zeros, sizeof(zeros));
                context->Unmap(g_wet.buffer, 0);
                g_wet.zeroed = true;
                g_wet.updatedFrame = frame;
            }
            ID3D11Buffer* none = nullptr;
            context->PSSetConstantBuffers(7, 1, &none);
        }
        return;
    }
    if (g_wet.updatedFrame != frame)
    {
        g_wet.updatedFrame = frame;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(g_wet.buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) ||
            !mapped.pData) return;
        const auto& cfg = g_wetConfig;
        const auto& scfg = g_corridorSpecConfig;
        const float seconds = static_cast<float>(static_cast<double>(
            GetTickCount64() % 3600000ull) * 0.001);
        const float values[12] = {
            wetOn ? cfg.strength : 0.0f, wetOn ? cfg.relief : 0.0f,
            wetOn ? cfg.sheen : 0.0f, wetOn ? cfg.pulse : 0.0f,
            seconds, wetOn ? cfg.cavity : 0.0f,
            cfg.colourFrom, cfg.colourFull,
            specOn ? scfg.dynamicSpecular : 0.0f,
            specOn ? scfg.corridorSheen : 0.0f,
            scfg.shininess, 0.0f };
        std::memcpy(mapped.pData, values, sizeof(values));
        context->Unmap(g_wet.buffer, 0);
        g_wet.zeroed = false;
        context->PSSetConstantBuffers(7, 1, &g_wet.buffer);
    }
}

// Coloured ambient occlusion ([ColouredAO]): on the levels listed, the
// game's SSAO darkens toward the surface's own colour (light bouncing in a
// fold of red tissue is red) instead of grey. Applied where the hook moves
// the game's SSAO onto its render-size image (NativeScreenPhase.inl).
struct ColouredAOConfig
{
    bool enabled = true;
    std::wstring levels = L"many";
    float amount = 1.0f;       // 0 = grey (the game's), 1 = fully coloured
    float brightness = 0.8f;   // how bright the surfaces are taken to be
    float strength = 1.2f;     // AO power: above 1 deepens the occlusion
};
static ColouredAOConfig g_colouredAOConfig;

static void ColouredAOLoadConfig()
{
    static unsigned loadedGeneration = 0;
    if (loadedGeneration == g_configGeneration) return;
    const std::wstring& path = HookIniPath();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    loadedGeneration = g_configGeneration;
    const wchar_t* section = L"ColouredAO";
    auto number = [&](const wchar_t* key, float fallback, float lo, float hi) {
        wchar_t defaultText[64]{};
        swprintf_s(defaultText, _countof(defaultText), L"%.8g", static_cast<double>(fallback));
        wchar_t text[128]{};
        GetPrivateProfileStringW(section, key, defaultText, text,
            static_cast<DWORD>(_countof(text)), path.c_str());
        wchar_t* end = nullptr;
        const double value = std::wcstod(text, &end);
        const float result = end != text && std::isfinite(value) ? static_cast<float>(value) : fallback;
        return (std::max)(lo, (std::min)(hi, result));
    };
    auto& cfg = g_colouredAOConfig;
    cfg.enabled = GetPrivateProfileIntW(section, L"Enabled", 1, path.c_str()) != 0;
    wchar_t levels[256]{};
    GetPrivateProfileStringW(section, L"Levels", L"many", levels,
        static_cast<DWORD>(_countof(levels)), path.c_str());
    cfg.levels = levels;
    cfg.amount = number(L"Amount", 1.0f, 0.0f, 1.0f);
    cfg.brightness = number(L"Brightness", 0.8f, 0.0f, 1.0f);
    cfg.strength = number(L"Strength", 1.2f, 0.25f, 4.0f);
    ContextLog("[COLOUREDAO] CONFIG Enabled=" + std::to_string(cfg.enabled ? 1 : 0) +
        " Levels=" + NarrowPath(cfg.levels) +
        " Amount=" + std::to_string(cfg.amount) +
        " Brightness=" + std::to_string(cfg.brightness) +
        " Strength=" + std::to_string(cfg.strength));
}

static void ColouredOcclusionSettings(float out[4])
{
    ColouredAOLoadConfig();
    const auto& cfg = g_colouredAOConfig;
    if (!cfg.enabled) return;
    static int checkedMission = -2;
    static bool levelOn = false;
    if (g_missionLights.current != checkedMission)
    {
        checkedMission = g_missionLights.current;
        const std::string name = CurrentLevelName();
        levelOn = LevelInList(name, cfg.levels);
        if (!name.empty())
            ContextLog("[COLOUREDAO] Level " + name + (levelOn ? ": coloured occlusion on" : ": off"));
    }
    static unsigned listGeneration = 0;
    if (listGeneration != g_configGeneration)
    {
        listGeneration = g_configGeneration;
        levelOn = LevelInList(CurrentLevelName(), cfg.levels);
    }
    if (!levelOn) return;
    out[0] = cfg.amount;
    out[1] = cfg.brightness;
    out[2] = cfg.strength;
    out[3] = 0.0f;
}

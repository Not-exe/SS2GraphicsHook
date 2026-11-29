// ContextHook/CreatureCapture.inl
// Creature capture ([CreatureCapture], F11 menu under "Creature capture"):
// finds the draws of a creature that does not cast a character shadow yet
// and writes a ready-made mesh profile for ActorMeshProfiles.h.
//
// With Capture on, every candidate world draw (an indexed mesh that writes
// depth and is not a known character, prop or level geometry) is tinted in
// a repeating set of colours. Pick one with the menu's "Selected draw" or,
// with the menu closed, F6 (next), Shift+F6 (previous) and Ctrl+F6 (all):
// only that draw is then tinted magenta. Each time the selection changes,
// SS2CreatureCapture.txt beside the INI gets the selected draw and every
// draw of the same mesh in that frame, with a profile block to paste.
// Have only the one creature in view so the per-creature counts are right.
//
// Prop capture ([PropCapture], F11 menu "Prop catalogue capture") is the
// same tool for world props: only placed objects without a catalogue entry
// are tinted. F8 selects the object nearest the crosshair, F6 / Shift+F6
// step through the others, and F7 (or the menu's Save row) writes the
// selected object's profile, with p.prop = true, to a new
// SS2PropCapture_NNN.txt beside the INI. Captures can be repeated for any
// number of props in one session; the saved object flashes green.
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

namespace CreatureCapture
{
struct Config
{
    bool enabled = false;
    UINT selected = 0;      // 0 = tint every candidate.
    UINT minIndices = 128;
    UINT maxIndices = 50000;
    bool hideKnown = true;  // Skip meshes ActorMeshProfiles already knows.
    // [PropCapture]
    bool propEnabled = false;
    UINT propSelected = 0;
    UINT propSave = 0;      // Any change of this value saves the selection.
    // Also offer objects already in the catalogue (tinted white), to check
    // whether something was captured before.
    bool propShowKnown = false;
};
static Config config{};

struct Candidate
{
    UINT occurrence = 0;
    const void* vb = nullptr;
    const void* ib = nullptr;
    UINT vertexBytes = 0, stride = 0, indexBytes = 0, indexBits = 16;
    UINT count = 0, start = 0;
    INT base = 0;
    const void* vs = nullptr;
    const void* ps = nullptr;
    // Prop capture: the object's world position (its matrix translation).
    bool placed = false;
    float center[3]{};
    // Already in the catalogue: its profile number (0 = not catalogued).
    UINT knownNumber = 0;
    bool knownProp = false;
};
static std::vector<Candidate> thisFrame, lastFrame;
static uint64_t frameSeen = UINT64_MAX;
static UINT selected = 0;
static bool reportPending = false;
static bool listPending = false;
static bool previousF6 = false;
static ID3D11Device* shaderDevice = nullptr;
static ID3D11PixelShader* palette[12]{};
static ID3D11PixelShader* magenta = nullptr;
static ID3D11PixelShader* knownTint = nullptr;
static bool shadersFailed = false;
static bool propMode = false;
static bool savePending = false;
static bool previousF7 = false, previousF8 = false;
static uint64_t savedFlashUntil = 0;
static UINT propSavesThisSession = 0;

static void Reset()
{
    for (auto*& ps : palette) if (ps) { ps->Release(); ps = nullptr; }
    if (magenta) { magenta->Release(); magenta = nullptr; }
    if (knownTint) { knownTint->Release(); knownTint = nullptr; }
    shaderDevice = nullptr;
    shadersFailed = false;
    thisFrame.clear();
    lastFrame.clear();
    frameSeen = UINT64_MAX;
}

static void LoadConfig()
{
    static unsigned loadedGeneration = 0;
    if (loadedGeneration == g_configGeneration) return;
    loadedGeneration = g_configGeneration;
    const std::wstring& path = HookIniPath();
    const wchar_t* section = L"CreatureCapture";
    const bool wasEnabled = config.enabled;
    const UINT wasSelected = config.selected;
    config.enabled = GetPrivateProfileIntW(section, L"Enabled", 0, path.c_str()) != 0;
    config.selected = GetPrivateProfileIntW(section, L"Selected", 0, path.c_str());
    config.minIndices = GetPrivateProfileIntW(section, L"MinIndices", 128, path.c_str());
    config.maxIndices = GetPrivateProfileIntW(section, L"MaxIndices", 50000, path.c_str());
    config.hideKnown = GetPrivateProfileIntW(section, L"HideKnown", 1, path.c_str()) != 0;
    {
        const wchar_t* props = L"PropCapture";
        const bool wasProp = config.propEnabled;
        const UINT wasPropSelected = config.propSelected;
        const UINT wasSave = config.propSave;
        static bool first = true;
        config.propEnabled = GetPrivateProfileIntW(props, L"Enabled", 0, path.c_str()) != 0;
        config.propSelected = GetPrivateProfileIntW(props, L"Selected", 0, path.c_str());
        config.propSave = GetPrivateProfileIntW(props, L"Save", 0, path.c_str());
        config.propShowKnown = GetPrivateProfileIntW(props, L"ShowCatalogued", 0,
            path.c_str()) != 0;
        if (!first && config.propEnabled && config.propSave != wasSave)
            savePending = true;
        if (config.propEnabled != wasProp ||
            (config.propEnabled && config.propSelected != wasPropSelected))
            selected = config.propEnabled ? config.propSelected : config.selected;
        first = false;
    }
    if (config.enabled && !wasEnabled) { listPending = true; reportPending = config.selected != 0; }
    if (config.selected != wasSelected || (config.enabled && !wasEnabled))
    {
        selected = config.selected;
        if (selected) reportPending = true;
    }
}

static void Write(const std::string& text)
{
    static const std::wstring path = SS2HookFilePath(L"SS2CreatureCapture.txt");
    SS2BackgroundFileWriter::Instance().Append(path, text);
}

// The selected draw and every draw of the same mesh in the frame, with a
// profile block. Uses the frame that has just finished.
static std::string BuildReport(uint64_t frame, bool prop, UINT numberOffset)
{
    char line[512];
    std::string text;
    const Candidate* chosen = nullptr;
    for (const Candidate& c : lastFrame)
        if (c.occurrence == selected) { chosen = &c; break; }
    std::snprintf(line, sizeof(line),
        "\n=== Frame %llu: selected draw %u of %u candidates ===\n",
        static_cast<unsigned long long>(frame), selected, UINT(lastFrame.size()));
    text += line;
    if (!chosen)
    {
        text += "No candidate with that number this frame (fewer candidates in view).\n";
        return text;
    }
    if (prop && chosen->placed)
    {
        std::snprintf(line, sizeof(line), "Object position: %.2f %.2f %.2f\n",
            chosen->center[0], chosen->center[1], chosen->center[2]);
        text += line;
    }
    if (chosen->knownNumber)
    {
        std::snprintf(line, sizeof(line),
            "ALREADY CATALOGUED: profile %u (%s). No need to add it again.\n",
            chosen->knownNumber, chosen->knownProp ? "prop" : "character/object");
        text += line;
    }
    std::snprintf(line, sizeof(line),
        "Selected: Indices=%u Start=%u BaseVertex=%d VertexBytes=%u Stride=%u "
        "IndexBytes=%u IndexBits=%u VS=%p PS=%p\n",
        chosen->count, chosen->start, chosen->base, chosen->vertexBytes,
        chosen->stride, chosen->indexBytes, chosen->indexBits, chosen->vs, chosen->ps);
    text += line;
    // Every range drawn from the same vertex and index buffers: the
    // creature's other materials, and the same creature again if several
    // are in view.
    struct Range { UINT count, start; INT base; UINT draws; };
    std::vector<Range> ranges;
    for (const Candidate& c : lastFrame)
    {
        if (c.vb != chosen->vb || c.ib != chosen->ib) continue;
        bool found = false;
        for (Range& r : ranges)
            if (r.count == c.count && r.start == c.start && r.base == c.base)
            { ++r.draws; found = true; break; }
        if (!found) ranges.push_back({ c.count, c.start, c.base, 1u });
    }
    std::sort(ranges.begin(), ranges.end(),
        [](const Range& a, const Range& b) { return a.start < b.start; });
    text += "Same mesh this frame (draws per range):\n";
    for (const Range& r : ranges)
    {
        std::snprintf(line, sizeof(line), "  Indices=%u Start=%u BaseVertex=%d Draws=%u\n",
            r.count, r.start, r.base, r.draws);
        text += line;
    }
    UINT number = 0;
    for (UINT i = 0; i < ActorMeshProfiles::profileCount; ++i)
        number = (std::max)(number, ActorMeshProfiles::profiles[i].number);
    number += 1 + numberOffset;
    // With one creature in view, a range's draw count is its draws per
    // creature. When every range is drawn equally often that count is
    // instancesPerActor; otherwise each range gets its own drawsPerActor.
    bool equal = true;
    for (const Range& r : ranges) equal = equal && r.draws == ranges[0].draws;
    const UINT common = prop ? 1u :
        (equal && !ranges.empty() ? ranges[0].draws : 1u);
    const UINT rangeCount = (std::min)(UINT(ranges.size()), ActorMeshProfiles::kMaxRanges);
    text += prop ? "Profile for ActorMeshProfiles.h (Props section):\n" :
        "Profile for ActorMeshProfiles.h (assumes this one creature was the only one in view):\n";
    std::snprintf(line, sizeof(line),
        "    {\n        Profile p{};\n        p.number = %u;\n"
        "        p.vertexBytes = %u;\n        p.stride = %u;\n"
        "        p.indexBytes = %u;\n        p.indexBits = %u;\n"
        "        p.baseVertex = %d;\n        p.rangeCount = %u;\n"
        "        p.instancesPerActor = %u;\n",
        number, chosen->vertexBytes, chosen->stride, chosen->indexBytes,
        chosen->indexBits, ranges.empty() ? 0 : ranges[0].base, rangeCount, common);
    text += line;
    for (UINT i = 0; i < rangeCount; ++i)
    {
        std::snprintf(line, sizeof(line), "        p.ranges[%u] = {%u, %u, 0, %u};\n",
            i, ranges[i].count, ranges[i].start,
            (equal || prop) ? 0u : ranges[i].draws);
        text += line;
    }
    text += prop ? "        p.prop = true;\n" :
        "        // p.prop = true;  // keep for a world prop (bed, crate,"
        " chair); delete for a creature\n";
    text += "        profiles[profileCount++] = p;\n    }\n";
    if (ranges.size() > ActorMeshProfiles::kMaxRanges)
        text += "Note: more ranges than a profile holds; the first eight are listed.\n";
    for (const Range& r : ranges)
        if (r.base != ranges[0].base)
        {
            text += "Note: the ranges use different base vertices; check them.\n";
            break;
        }
    return text;
}
static void WriteReport(uint64_t frame)
{
    Write(BuildReport(frame, false, 0));
}
// One prop capture: a new numbered file each time.
static void WritePropCapture(uint64_t frame)
{
    bool found = false;
    for (const Candidate& c : lastFrame) found = found || c.occurrence == selected;
    if (!selected || !found)
    {
        ContextLog("[CAPTURE] Nothing saved: select an object first (F8 at the "
            "crosshair, or F6).");
        return;
    }
    static UINT next = 1;
    std::wstring path;
    for (; next < 10000; ++next)
    {
        wchar_t name[48]{};
        swprintf_s(name, _countof(name), L"SS2PropCapture_%03u.txt", next);
        path = SS2HookFilePath(name);
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) break;
    }
    const std::string text = BuildReport(frame, true, propSavesThisSession);
    FILE* file = nullptr;
    if (_wfopen_s(&file, path.c_str(), L"wb") != 0 || !file)
    {
        ContextLog("[CAPTURE] Could not write the prop capture file.");
        return;
    }
    std::fwrite(text.data(), 1, text.size(), file);
    std::fclose(file);
    ++propSavesThisSession;
    ContextLog("[CAPTURE] Saved SS2PropCapture_" + std::to_string(next) +
        " (draw " + std::to_string(selected) + ")");
    ++next;
    savedFlashUntil = frame + 45;
}
// The candidate whose object position is nearest the screen centre.
static UINT PickAtCrosshair()
{
    float projection[16]{}, view[16]{}, camera[3]{};
    if (!GetCurrentWorldCameraState(projection, view, camera, nullptr)) return 0;
    using namespace DirectX;
    const XMMATRIX vp = XMMatrixMultiply(
        XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(view)),
        XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(projection)));
    UINT best = 0;
    float bestScore = 1.0e9f;
    for (const Candidate& c : lastFrame)
    {
        if (!c.placed) continue;
        const XMVECTOR clip = XMVector4Transform(
            XMVectorSet(c.center[0], c.center[1], c.center[2], 1.0f), vp);
        const float w = XMVectorGetW(clip);
        if (w <= 0.05f) continue;
        const float x = XMVectorGetX(clip) / w, y = XMVectorGetY(clip) / w;
        if (std::fabs(x) > 1.0f || std::fabs(y) > 1.0f) continue;
        // Mostly the distance from the crosshair; nearer objects win ties.
        const float score = x * x + y * y + w * 0.0005f;
        if (score < bestScore) { bestScore = score; best = c.occurrence; }
    }
    return best;
}
static void StoreSelection()
{
    wchar_t value[16]{};
    swprintf_s(value, _countof(value), L"%u", selected);
    WritePrivateProfileStringW(L"PropCapture", L"Selected", value,
        HookIniPath().c_str());
    config.propSelected = selected;
}

// Every candidate of the finished frame, once when Capture is turned on.
static void WriteList(uint64_t frame)
{
    char line[256];
    std::snprintf(line, sizeof(line),
        "\n=== Frame %llu: %u candidates (number, indices, start, base vertex, "
        "vertex bytes, stride, index bytes) ===\n",
        static_cast<unsigned long long>(frame), UINT(lastFrame.size()));
    std::string text = line;
    for (const Candidate& c : lastFrame)
    {
        std::snprintf(line, sizeof(line), "  %u: %u %u %d %u %u %u\n", c.occurrence,
            c.count, c.start, c.base, c.vertexBytes, c.stride, c.indexBytes);
        text += line;
    }
    Write(text);
}

// Once per frame, at its first candidate draw.
static void BeginFrame(uint64_t frame)
{
    if (frameSeen == frame) return;
    frameSeen = frame;
    lastFrame.swap(thisFrame);
    thisFrame.clear();
    if (propMode)
    {
        listPending = reportPending = false;
        if (savePending && !lastFrame.empty())
        { WritePropCapture(frame - 1); savePending = false; }
        const bool f7 = (GetAsyncKeyState(VK_F7) & 0x8000) != 0;
        if (f7 && !previousF7) savePending = true;
        previousF7 = f7;
        const bool f8 = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
        if (f8 && !previousF8)
        {
            const UINT picked = PickAtCrosshair();
            if (picked) { selected = picked; StoreSelection(); }
        }
        previousF8 = f8;
    }
    if (listPending && !lastFrame.empty()) { WriteList(frame - 1); listPending = false; }
    if (reportPending && !lastFrame.empty()) { WriteReport(frame - 1); reportPending = false; }
    // Hotkeys while the menu is closed.
    const bool f6 = (GetAsyncKeyState(VK_F6) & 0x8000) != 0;
    if (f6 && !previousF6)
    {
        const UINT total = UINT(lastFrame.size());
        if (GetAsyncKeyState(VK_CONTROL) & 0x8000) selected = 0;
        else if (GetAsyncKeyState(VK_SHIFT) & 0x8000)
            selected = (selected <= 1 || selected > total) ? total : selected - 1;
        else
            selected = (selected == 0 || selected >= total) ? 1 : selected + 1;
        if (selected) reportPending = true;
        if (propMode) StoreSelection();
    }
    previousF6 = f6;
}

static bool EnsureShaders(ID3D11DeviceContext* context)
{
    if (shadersFailed) return false;
    if (magenta) return true;
    context->GetDevice(&shaderDevice);
    if (!shaderDevice) { shadersFailed = true; return false; }
    static const float colours[12][3] = {
        {1.00f, 0.02f, 0.65f}, {0.05f, 1.00f, 0.10f}, {0.00f, 0.85f, 1.00f},
        {1.00f, 0.90f, 0.00f}, {1.00f, 0.08f, 0.04f}, {0.20f, 0.20f, 1.00f},
        {1.00f, 0.40f, 0.00f}, {0.65f, 0.15f, 1.00f}, {0.00f, 1.00f, 0.70f},
        {1.00f, 0.30f, 0.65f}, {0.55f, 1.00f, 0.05f}, {0.20f, 0.55f, 1.00f} };
    auto make = [&](float r, float g, float b, ID3D11PixelShader** out) {
        char source[160];
        std::snprintf(source, sizeof(source),
            "float4 main() : SV_Target { return float4(%.4f, %.4f, %.4f, 1.0); }", r, g, b);
        ID3DBlob* blob = nullptr;
        const bool ok = CompileHookShader(shaderDevice, source, "CreatureCapture",
            "main", "ps_5_0", nullptr, &blob) && blob &&
            SUCCEEDED(shaderDevice->CreatePixelShader(blob->GetBufferPointer(),
                blob->GetBufferSize(), nullptr, out));
        if (blob) blob->Release();
        return ok;
    };
    for (UINT i = 0; i < 12; ++i)
        if (!make(colours[i][0], colours[i][1], colours[i][2], &palette[i]))
        { shadersFailed = true; return false; }
    if (!make(1.0f, 0.0f, 1.0f, &magenta)) { shadersFailed = true; return false; }
    // Catalogued objects: black and white diagonal stripes. A flat white
    // was easily confused with the bright palette colours once bloom and
    // tone mapping had brightened them.
    {
        static const char* stripes =
            "float4 main(float4 p : SV_Position) : SV_Target {"
            " return fmod(floor((p.x + p.y) / 10.0), 2.0) < 1.0 ?"
            " float4(1.0, 1.0, 1.0, 1.0) : float4(0.02, 0.02, 0.02, 1.0); }";
        ID3DBlob* blob = nullptr;
        const bool ok = CompileHookShader(shaderDevice, stripes, "CreatureCapture",
            "main", "ps_5_0", nullptr, &blob) && blob &&
            SUCCEEDED(shaderDevice->CreatePixelShader(blob->GetBufferPointer(),
                blob->GetBufferSize(), nullptr, &knownTint));
        if (blob) blob->Release();
        if (!ok) { shadersFailed = true; return false; }
    }
    return true;
}

struct SavedShader
{
    bool changed = false;
    ID3D11PixelShader* shader = nullptr;
    ID3D11ClassInstance* classes[256]{};
    UINT classCount = 256;
};

// Before a world DrawIndexed: records it if it is a candidate and, when it
// is to be tinted, swaps in a solid-colour pixel shader.
static void Begin(ID3D11DeviceContext* context, uint64_t frame, UINT count,
    UINT start, INT base, SavedShader& saved)
{
    LoadConfig();
    if (!(config.enabled || config.propEnabled) || !context) return;
    propMode = config.propEnabled;
    BeginFrame(frame);
    if (count < config.minIndices || (config.maxIndices && count > config.maxIndices))
        return;
    ID3D11Buffer* vb = nullptr;
    UINT stride = 0, vbOffset = 0;
    context->IAGetVertexBuffers(0, 1, &vb, &stride, &vbOffset);
    ID3D11Buffer* ib = nullptr;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT ibOffset = 0;
    context->IAGetIndexBuffer(&ib, &format, &ibOffset);
    bool candidate = vb && ib && vbOffset == 0 && ibOffset == 0;
    D3D11_BUFFER_DESC vd{}, id{};
    if (candidate) { vb->GetDesc(&vd); ib->GetDesc(&id); }
    // Level geometry comes in large shared buffers.
    if (candidate && vd.ByteWidth > 2u * 1024u * 1024u) candidate = false;
    if (candidate)
    {
        ID3D11DepthStencilState* depth = nullptr;
        UINT ref = 0;
        context->OMGetDepthStencilState(&depth, &ref);
        D3D11_DEPTH_STENCIL_DESC dd{};
        if (depth) { depth->GetDesc(&dd); depth->Release(); }
        candidate = depth && dd.DepthEnable &&
            dd.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL;
    }
    Candidate c{};
    if (candidate)
        c.knownNumber = ActorMeshProfiles::KnownNumber(count, start, base,
            vd.ByteWidth, stride, id.ByteWidth, format, &c.knownProp);
    // Prop capture with "Show catalogued objects" on offers known meshes too.
    const bool hideKnown = config.propEnabled ? !config.propShowKnown :
        config.hideKnown;
    if (candidate && hideKnown && c.knownNumber) candidate = false;
    // Prop capture: placed objects only (they carry a world matrix), so
    // level geometry and characters are never offered.
    if (candidate && propMode)
    {
        uint32_t drawIndex = UINT32_MAX;
        float matrix[16]{};
        candidate = KexActorDrawIndex::GetBoundStatus(context, frame, &drawIndex) ==
                KexActorDrawIndex::BoundStatus::Ready &&
            KexMutantDrawLights::GetBoundMatrix(context, frame, drawIndex, matrix) &&
            std::fabs(matrix[12]) + std::fabs(matrix[13]) + std::fabs(matrix[14]) > 0.001f;
        if (candidate)
        {
            c.placed = true;
            std::memcpy(c.center, matrix + 12, sizeof(c.center));
        }
    }
    if (candidate && thisFrame.size() < 1024)
    {
        c.occurrence = UINT(thisFrame.size()) + 1;
        c.vb = vb; c.ib = ib;
        c.vertexBytes = vd.ByteWidth; c.stride = stride;
        c.indexBytes = id.ByteWidth;
        c.indexBits = format == DXGI_FORMAT_R32_UINT ? 32u : 16u;
        c.count = count; c.start = start; c.base = base;
        ID3D11VertexShader* vs = nullptr;
        ID3D11PixelShader* ps = nullptr;
        context->VSGetShader(&vs, nullptr, nullptr);
        context->PSGetShader(&ps, nullptr, nullptr);
        c.vs = vs; c.ps = ps;
        if (vs) vs->Release();
        if (ps) ps->Release();
        thisFrame.push_back(c);
    }
    else candidate = false;
    if (vb) vb->Release();
    if (ib) ib->Release();
    if (!candidate || (selected && c.occurrence != selected)) return;
    if (!EnsureShaders(context)) return;
    context->PSGetShader(&saved.shader, saved.classes, &saved.classCount);
    // Green for a moment after a prop capture is saved, then magenta.
    context->PSSetShader(selected ? (frame < savedFlashUntil ? palette[1] : magenta) :
        c.knownNumber ? knownTint : palette[(c.occurrence - 1) % 12], nullptr, 0);
    saved.changed = true;
}

// After the draw: the game's pixel shader goes back.
static void End(ID3D11DeviceContext* context, SavedShader& saved)
{
    if (!saved.changed) return;
    context->PSSetShader(saved.shader, saved.classes, saved.classCount);
    if (saved.shader) saved.shader->Release();
    for (UINT i = 0; i < saved.classCount; ++i)
        if (saved.classes[i]) saved.classes[i]->Release();
    saved.changed = false;
}
} // namespace CreatureCapture

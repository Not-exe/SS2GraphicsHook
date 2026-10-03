#pragma once

// Generic, opt-in world DrawIndexed visual identifier.
//
// Purpose:
//   Find all draw calls that belong to a new shadow-caster object before
//   hard-coding any mesh signature.  It is intentionally separate from the
//   existing mutant probe.
//
// Controls while in game:
//   F5            Toggle tinting on/off.
//   F6            Select next candidate draw.
//   Shift + F6    Select previous candidate draw.
//   Ctrl  + F6    Return to "show all candidates" mode.
//
// In show-all mode every candidate is tinted from a repeating palette.
// In selected mode only one candidate draw is tinted magenta.
//
// A CSV containing the actual D3D11 signature of each candidate is written to
// SS2ObjectIsolation.csv beside dxgi.dll.  The first active frame dumps every
// candidate.  Changing the selected occurrence logs the newly selected draw.
//
// Include after Windows/D3D11/STL headers.
namespace ObjectIsolationProbe
{
struct SavedPixelShader
{
    ID3D11PixelShader* shader = nullptr;
    ID3D11ClassInstance* classes[256]{};
    UINT classCount = 256;
    bool changed = false;
};

static bool initialized = false;
static bool enabled = false;
static bool visible = true;
static bool previousToggle = false;
static bool previousCycle = false;

static unsigned long long lastFrame = ~0ull;
static unsigned int matchesThisFrame = 0;
static unsigned int matchesPreviousFrame = 0;
static unsigned int selectedOccurrence = 0; // 0 = show every candidate.
static unsigned int selectionGeneration = 1;
static unsigned int loggedSelectionGeneration = 0;

static unsigned int minIndices = 128;
static unsigned int maxIndices = 50000;
static unsigned int vertexBytes = 0;     // 0 = any
static unsigned int vertexStride = 0;    // 0 = any
static int worldOrdinalMin = 0;          // 0 = no lower bound
static int worldOrdinalMax = 0;          // 0 = no upper bound
static bool depthWriteOnly = true;
static bool excludeMutantMesh = true;

static bool dumpAllNextFrame = true;

static std::wstring directory;
static FILE* logFile = nullptr;
static FILE* otherDrawLogFile = nullptr;

static ID3D11Device* shaderDevice = nullptr;
static ID3D11PixelShader* paletteShaders[12]{};
static ID3D11PixelShader* selectedShader = nullptr;
static bool shaderFailed = false;

static void Log(const char* format, ...)
{
    if (!logFile) return;
    va_list args;
    va_start(args, format);
    std::vfprintf(logFile, format, args);
    va_end(args);
    std::fflush(logFile);
}

static void ReleaseShaders()
{
    for (auto*& shader : paletteShaders)
    {
        if (shader)
        {
            shader->Release();
            shader = nullptr;
        }
    }
    if (selectedShader)
    {
        selectedShader->Release();
        selectedShader = nullptr;
    }
    if (shaderDevice)
    {
        shaderDevice->Release();
        shaderDevice = nullptr;
    }
}

static void Initialize()
{
    if (initialized) return;
    initialized = true;

    HMODULE self = nullptr;
    if (!GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&Initialize), &self))
        return;

    wchar_t path[MAX_PATH]{};
    if (!GetModuleFileNameW(self, path, MAX_PATH))
        return;

    directory = path;
    const size_t slash = directory.find_last_of(L"\\/");
    if (slash == std::wstring::npos)
        return;
    directory.resize(slash + 1);

    const std::wstring ini = directory + L"SS2DLSS.ini";
    enabled = GetPrivateProfileIntW(
        L"ObjectIsolation", L"Enabled", 0, ini.c_str()) != 0;

    if (!enabled)
        return;

    visible = GetPrivateProfileIntW(
        L"ObjectIsolation", L"StartActive", 1, ini.c_str()) != 0;

    selectedOccurrence = static_cast<unsigned int>((std::max)(
        0u, GetPrivateProfileIntW(
            L"ObjectIsolation", L"SelectedOccurrence", 0, ini.c_str())));

    minIndices = static_cast<unsigned int>((std::max)(
        0u, GetPrivateProfileIntW(
            L"ObjectIsolation", L"MinIndices", 128, ini.c_str())));

    maxIndices = static_cast<unsigned int>((std::max)(
        0u, GetPrivateProfileIntW(
            L"ObjectIsolation", L"MaxIndices", 50000, ini.c_str())));

    vertexBytes = static_cast<unsigned int>((std::max)(
        0u, GetPrivateProfileIntW(
            L"ObjectIsolation", L"VertexBytes", 0, ini.c_str())));

    vertexStride = static_cast<unsigned int>((std::max)(
        0u, GetPrivateProfileIntW(
            L"ObjectIsolation", L"VertexStride", 0, ini.c_str())));

    worldOrdinalMin = GetPrivateProfileIntW(
        L"ObjectIsolation", L"WorldOrdinalMin", 0, ini.c_str());
    worldOrdinalMax = GetPrivateProfileIntW(
        L"ObjectIsolation", L"WorldOrdinalMax", 0, ini.c_str());

    depthWriteOnly = GetPrivateProfileIntW(
        L"ObjectIsolation", L"DepthWriteOnly", 1, ini.c_str()) != 0;

    excludeMutantMesh = GetPrivateProfileIntW(
        L"ObjectIsolation", L"ExcludeMutantMesh", 1, ini.c_str()) != 0;

    const std::wstring csv = directory + L"SS2ObjectIsolation.csv";
    if (_wfopen_s(&logFile, csv.c_str(), L"wb") != 0)
        logFile = nullptr;
    const std::wstring otherCsv = directory + L"SS2ObjectIsolationOtherDraws.csv";
    if (_wfopen_s(&otherDrawLogFile, otherCsv.c_str(), L"wb") != 0)
        otherDrawLogFile = nullptr;
    if (otherDrawLogFile)
    {
        std::fprintf(otherDrawLogFile,
            "Frame,WorldOrdinal,Occurrence,Selected,DrawType,ElementCount,"
            "InstanceCount,Start,Base,VS,PS,PS_T0,PS_T1,PS_T2,PS_T3,RTV0,DSV\n");
        std::fflush(otherDrawLogFile);
    }

    if (logFile)
    {
        std::fprintf(logFile,
            "# Generic world DrawIndexed object isolation probe\n");
        std::fprintf(logFile,
            "# F5 toggle; F6 next; Shift+F6 previous; Ctrl+F6 show-all\n");
        std::fprintf(logFile,
            "# SelectedOccurrence=0 means all candidates use palette colors\n");
        std::fprintf(logFile,
            "Frame,WorldOrdinal,Occurrence,Selected,IndexCount,StartIndex,"
            "BaseVertex,Topology,VB0,VBBytes,Stride,VBOffset,IB,IBBytes,"
            "IBFormat,IBOffset,VS,PS,InputLayout,VS_CB0,VS_CB0Bytes,"
            "VS_CB1,VS_CB1Bytes,VS_CB2,VS_CB2Bytes,VS_CB3,VS_CB3Bytes,"
            "PS_T0,PS_T1,PS_T2,PS_T3\n");
        std::fflush(logFile);
    }

    Log("# Config MinIndices=%u MaxIndices=%u VertexBytes=%u "
        "VertexStride=%u DepthWriteOnly=%u ExcludeMutantMesh=%u "
        "WorldOrdinalMin=%d WorldOrdinalMax=%d InitialSelected=%u\n",
        minIndices, maxIndices, vertexBytes, vertexStride,
        depthWriteOnly ? 1u : 0u, excludeMutantMesh ? 1u : 0u,
        worldOrdinalMin, worldOrdinalMax, selectedOccurrence);
}

static void WorldFrame(unsigned long long frame)
{
    Initialize();
    if (!enabled || lastFrame == frame)
        return;

    matchesPreviousFrame = matchesThisFrame;
    matchesThisFrame = 0;
    lastFrame = frame;

    const bool toggleDown =
        (GetAsyncKeyState(VK_F5) & 0x8000) != 0;
    if (toggleDown && !previousToggle)
    {
        visible = !visible;
        Log("# TintVisible=%u Frame=%llu\n",
            visible ? 1u : 0u, frame);
    }
    previousToggle = toggleDown;

    const bool cycleDown =
        (GetAsyncKeyState(VK_F6) & 0x8000) != 0;

    if (cycleDown && !previousCycle)
    {
        const bool shift =
            (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
        const bool control =
            (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;

        if (control)
        {
            selectedOccurrence = 0;
            dumpAllNextFrame = true;
        }
        else if (shift)
        {
            if (matchesPreviousFrame > 0)
            {
                if (selectedOccurrence <= 1 ||
                    selectedOccurrence > matchesPreviousFrame)
                    selectedOccurrence = matchesPreviousFrame;
                else
                    --selectedOccurrence;
            }
        }
        else
        {
            if (matchesPreviousFrame > 0)
            {
                if (selectedOccurrence == 0 ||
                    selectedOccurrence >= matchesPreviousFrame)
                    selectedOccurrence = 1;
                else
                    ++selectedOccurrence;
            }
            else
            {
                selectedOccurrence = 1;
            }
        }

        ++selectionGeneration;
        Log("# SelectionChanged Frame=%llu Selected=%u "
            "PreviousCandidateCount=%u\n",
            frame, selectedOccurrence, matchesPreviousFrame);
    }
    previousCycle = cycleDown;

    if ((frame < 10) || (frame % 120 == 0))
    {
        Log("# Frame=%llu CandidateCountPrevious=%u Selected=%u "
            "TintVisible=%u\n",
            frame, matchesPreviousFrame, selectedOccurrence,
            visible ? 1u : 0u);
    }
}

static bool CompileSolidShader(
    ID3D11Device* device,
    float r, float g, float b,
    ID3D11PixelShader** output)
{
    if (!device || !output) return false;
    *output = nullptr;

    HMODULE compilerModule = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!compilerModule)
        return false;

    typedef HRESULT(WINAPI* CompileFn)(
        LPCVOID, SIZE_T, LPCSTR,
        const D3D_SHADER_MACRO*, ID3DInclude*,
        LPCSTR, LPCSTR, UINT, UINT,
        ID3DBlob**, ID3DBlob**);

    auto compile = reinterpret_cast<CompileFn>(
        GetProcAddress(compilerModule, "D3DCompile"));

    char source[192]{};
    std::snprintf(source, sizeof(source),
        "float4 main() : SV_Target { "
        "return float4(%.8ff, %.8ff, %.8ff, 1.0f); }",
        r, g, b);

    ID3DBlob* code = nullptr;
    ID3DBlob* errors = nullptr;

    HRESULT hr = compile
        ? compile(source, std::strlen(source),
            "ObjectIsolationProbe", nullptr, nullptr,
            "main", "ps_5_0", 0, 0, &code, &errors)
        : E_FAIL;

    if (SUCCEEDED(hr) && code)
        hr = device->CreatePixelShader(
            code->GetBufferPointer(),
            code->GetBufferSize(),
            nullptr, output);

    if (FAILED(hr))
    {
        Log("# ShaderCompileFailed HRESULT=%08lx Error=%.*s\n",
            static_cast<unsigned long>(hr),
            errors ? static_cast<int>(errors->GetBufferSize()) : 0,
            errors ? static_cast<const char*>(
                errors->GetBufferPointer()) : "");
    }

    if (errors) errors->Release();
    if (code) code->Release();
    FreeLibrary(compilerModule);

    return SUCCEEDED(hr) && *output;
}

static bool EnsureShaders(ID3D11DeviceContext* context)
{
    if (!context || shaderFailed)
        return false;

    ID3D11Device* device = nullptr;
    context->GetDevice(&device);
    if (!device)
        return false;

    if (shaderDevice != device)
    {
        ReleaseShaders();
        shaderDevice = device; // Keep reference returned by GetDevice.
    }
    else
    {
        device->Release();
    }

    if (selectedShader && paletteShaders[0])
        return true;

    static const float palette[12][3] =
    {
        {1.00f, 0.02f, 0.65f}, // magenta
        {0.05f, 1.00f, 0.10f}, // green
        {0.00f, 0.85f, 1.00f}, // cyan
        {1.00f, 0.90f, 0.00f}, // yellow
        {1.00f, 0.08f, 0.04f}, // red
        {0.20f, 0.20f, 1.00f}, // blue
        {1.00f, 0.40f, 0.00f}, // orange
        {0.65f, 0.15f, 1.00f}, // violet
        {0.00f, 1.00f, 0.70f}, // aqua
        {1.00f, 0.30f, 0.65f}, // pink
        {0.55f, 1.00f, 0.05f}, // lime
        {0.20f, 0.55f, 1.00f}  // sky
    };

    for (unsigned int i = 0; i < 12; ++i)
    {
        if (!CompileSolidShader(
            shaderDevice,
            palette[i][0], palette[i][1], palette[i][2],
            &paletteShaders[i]))
        {
            shaderFailed = true;
            return false;
        }
    }

    if (!CompileSolidShader(
        shaderDevice, 1.0f, 0.0f, 1.0f,
        &selectedShader))
    {
        shaderFailed = true;
        return false;
    }

    Log("# TintShadersReady=1\n");
    return true;
}

static unsigned int BufferBytes(ID3D11Buffer* buffer)
{
    if (!buffer) return 0;
    D3D11_BUFFER_DESC desc{};
    buffer->GetDesc(&desc);
    return desc.ByteWidth;
}

static void LogCandidate(
    ID3D11DeviceContext* context,
    unsigned long long frame,
    unsigned long long ordinal,
    unsigned int occurrence,
    bool selected,
    UINT count,
    UINT start,
    INT base,
    ID3D11Buffer* vb,
    const D3D11_BUFFER_DESC& vbDesc,
    UINT stride,
    UINT vbOffset,
    ID3D11Buffer* ib,
    DXGI_FORMAT ibFormat,
    UINT ibOffset)
{
    if (!logFile || !context)
        return;

    D3D11_PRIMITIVE_TOPOLOGY topology =
        D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    context->IAGetPrimitiveTopology(&topology);

    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11InputLayout* layout = nullptr;
    ID3D11Buffer* cb[4]{};
    ID3D11ShaderResourceView* srv[4]{};

    context->VSGetShader(&vs, nullptr, nullptr);
    context->PSGetShader(&ps, nullptr, nullptr);
    context->IAGetInputLayout(&layout);
    context->VSGetConstantBuffers(0, 4, cb);
    context->PSGetShaderResources(0, 4, srv);

    ID3D11Resource* textureResource[4]{};
    for (unsigned int i = 0; i < 4; ++i)
        if (srv[i])
            srv[i]->GetResource(&textureResource[i]);

    std::fprintf(logFile,
        "%llu,%llu,%u,%u,%u,%u,%d,%u,"
        "%p,%u,%u,%u,%p,%u,%u,%u,%p,%p,%p,"
        "%p,%u,%p,%u,%p,%u,%p,%u,"
        "%p,%p,%p,%p\n",
        frame, ordinal, occurrence, selected ? 1u : 0u,
        count, start, base, static_cast<unsigned int>(topology),
        static_cast<void*>(vb), vbDesc.ByteWidth, stride, vbOffset,
        static_cast<void*>(ib), BufferBytes(ib),
        static_cast<unsigned int>(ibFormat), ibOffset,
        static_cast<void*>(vs), static_cast<void*>(ps),
        static_cast<void*>(layout),
        static_cast<void*>(cb[0]), BufferBytes(cb[0]),
        static_cast<void*>(cb[1]), BufferBytes(cb[1]),
        static_cast<void*>(cb[2]), BufferBytes(cb[2]),
        static_cast<void*>(cb[3]), BufferBytes(cb[3]),
        static_cast<void*>(textureResource[0]),
        static_cast<void*>(textureResource[1]),
        static_cast<void*>(textureResource[2]),
        static_cast<void*>(textureResource[3]));

    std::fflush(logFile);

    for (auto*& resource : textureResource)
        if (resource) resource->Release();
    for (auto*& view : srv)
        if (view) view->Release();
    for (auto*& buffer : cb)
        if (buffer) buffer->Release();
    if (layout) layout->Release();
    if (ps) ps->Release();
    if (vs) vs->Release();
}

static bool BeginOtherDraw(
    ID3D11DeviceContext* context,
    unsigned long long frame,
    unsigned long long ordinal,
    const char* drawType,
    UINT elementCount,
    UINT instanceCount,
    UINT start,
    INT base,
    SavedPixelShader& saved)
{
    Initialize();
    if (!enabled || !context || !drawType) return false;
    WorldFrame(frame);
    // Indirect and DrawAuto calls do not expose their element counts here.
    if (elementCount != 0 && elementCount < minIndices) return false;
    if (elementCount != 0 && maxIndices > 0 && elementCount > maxIndices)
        return false;
    if (worldOrdinalMin > 0 && ordinal <
        static_cast<unsigned long long>(worldOrdinalMin)) return false;
    if (worldOrdinalMax > 0 && ordinal >
        static_cast<unsigned long long>(worldOrdinalMax)) return false;

    const unsigned int occurrence = ++matchesThisFrame;
    const bool selected = selectedOccurrence > 0 &&
        occurrence == selectedOccurrence;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11ShaderResourceView* srv[4]{};
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    context->VSGetShader(&vs, nullptr, nullptr);
    context->PSGetShader(&ps, nullptr, nullptr);
    context->PSGetShaderResources(0, 4, srv);
    context->OMGetRenderTargets(1, &rtv, &dsv);
    bool shouldLog = dumpAllNextFrame;
    if (selected && loggedSelectionGeneration != selectionGeneration)
    {
        shouldLog = true;
        loggedSelectionGeneration = selectionGeneration;
    }
    if (otherDrawLogFile && shouldLog)
    {
        std::fprintf(otherDrawLogFile,
            "%llu,%llu,%u,%u,%s,%u,%u,%u,%d,%p,%p,%p,%p,%p,%p,%p,%p\n",
            frame, ordinal, occurrence, selected ? 1u : 0u, drawType,
            elementCount, instanceCount, start, base,
            static_cast<void*>(vs), static_cast<void*>(ps),
            static_cast<void*>(srv[0]), static_cast<void*>(srv[1]),
            static_cast<void*>(srv[2]), static_cast<void*>(srv[3]),
            static_cast<void*>(rtv), static_cast<void*>(dsv));
        std::fflush(otherDrawLogFile);
    }
    if (vs) vs->Release();
    if (ps) ps->Release();
    for (auto*& view : srv) if (view) view->Release();
    if (rtv) rtv->Release();
    if (dsv) dsv->Release();

    if (dumpAllNextFrame && occurrence >= 512) dumpAllNextFrame = false;
    if (!visible || (selectedOccurrence > 0 && !selected)) return false;
    if (!EnsureShaders(context)) return false;
    ID3D11PixelShader* shader = selectedOccurrence > 0
        ? selectedShader : paletteShaders[(occurrence - 1) % 12];
    context->PSGetShader(&saved.shader, saved.classes, &saved.classCount);
    context->PSSetShader(shader, nullptr, 0);
    saved.changed = true;
    return true;
}

static bool BeginIndexed(
    ID3D11DeviceContext* context,
    unsigned long long frame,
    unsigned long long ordinal,
    UINT count,
    UINT start,
    INT base,
    SavedPixelShader& saved)
{
    Initialize();
    if (!enabled || !context)
        return false;

    WorldFrame(frame);

    if (count < minIndices)
        return false;
    if (maxIndices > 0 && count > maxIndices)
        return false;

    if (worldOrdinalMin > 0 &&
        ordinal < static_cast<unsigned long long>(worldOrdinalMin))
        return false;
    if (worldOrdinalMax > 0 &&
        ordinal > static_cast<unsigned long long>(worldOrdinalMax))
        return false;

    ID3D11Buffer* vb = nullptr;
    UINT stride = 0;
    UINT vbOffset = 0;
    context->IAGetVertexBuffers(
        0, 1, &vb, &stride, &vbOffset);

    if (!vb)
        return false;

    D3D11_BUFFER_DESC vbDesc{};
    vb->GetDesc(&vbDesc);

    if (vertexBytes > 0 &&
        vbDesc.ByteWidth != vertexBytes)
    {
        vb->Release();
        return false;
    }

    if (vertexStride > 0 &&
        stride != vertexStride)
    {
        vb->Release();
        return false;
    }

    ID3D11Buffer* ib = nullptr;
    DXGI_FORMAT ibFormat = DXGI_FORMAT_UNKNOWN;
    UINT ibOffset = 0;
    context->IAGetIndexBuffer(
        &ib, &ibFormat, &ibOffset);

    if (!ib)
    {
        vb->Release();
        return false;
    }

    if (depthWriteOnly)
    {
        ID3D11DepthStencilState* depthState = nullptr;
        UINT stencilRef = 0;
        context->OMGetDepthStencilState(
            &depthState, &stencilRef);

        bool writesDepth = false;
        if (depthState)
        {
            D3D11_DEPTH_STENCIL_DESC ds{};
            depthState->GetDesc(&ds);
            writesDepth =
                ds.DepthEnable &&
                ds.DepthWriteMask ==
                    D3D11_DEPTH_WRITE_MASK_ALL;
            depthState->Release();
        }

        if (!writesDepth)
        {
            ib->Release();
            vb->Release();
            return false;
        }
    }

    // Keep the already-identified mutant mesh out of this search by default,
    // otherwise its six material draws dominate the early candidate list.
    const bool knownMutant =
        vbDesc.ByteWidth == 74976 &&
        stride == 44 &&
        ibFormat == DXGI_FORMAT_R16_UINT &&
        ibOffset == 0 &&
        base == 0 &&
        ((count == 6486 && start == 0) ||
         (count == 978 && start == 6486));

    if (excludeMutantMesh && knownMutant)
    {
        ib->Release();
        vb->Release();
        return false;
    }

    const unsigned int occurrence =
        ++matchesThisFrame;

    const bool selected =
        selectedOccurrence > 0 &&
        occurrence == selectedOccurrence;

    // Dump every candidate once, then only the currently selected draw when
    // selection changes. This keeps the CSV small enough to inspect manually.
    bool shouldLog = false;

    if (dumpAllNextFrame)
        shouldLog = true;

    if (selected &&
        loggedSelectionGeneration != selectionGeneration)
    {
        shouldLog = true;
        loggedSelectionGeneration = selectionGeneration;
    }

    if (shouldLog)
        LogCandidate(
            context, frame, ordinal, occurrence, selected,
            count, start, base,
            vb, vbDesc, stride, vbOffset,
            ib, ibFormat, ibOffset);

    // Clear the "dump all" request only after the end of the frame.  We don't
    // know that here, so keep it set while occurrence increases. WorldFrame()
    // will see the next frame and clear it after this frame has been dumped.
    // We approximate that by clearing once all candidates from the previous
    // frame have been reached, or after candidate 512 as a safety cap.
    if (dumpAllNextFrame &&
        ((matchesPreviousFrame > 0 &&
          occurrence >= matchesPreviousFrame) ||
         occurrence >= 512))
    {
        dumpAllNextFrame = false;
    }

    ib->Release();
    vb->Release();

    if (!visible)
        return false;

    if (selectedOccurrence > 0 && !selected)
        return false;

    if (!EnsureShaders(context))
        return false;

    ID3D11PixelShader* shader =
        selectedOccurrence > 0
            ? selectedShader
            : paletteShaders[(occurrence - 1) % 12];

    context->PSGetShader(
        &saved.shader,
        saved.classes,
        &saved.classCount);

    context->PSSetShader(
        shader, nullptr, 0);

    saved.changed = true;
    return true;
}

static void EndIndexed(
    ID3D11DeviceContext* context,
    SavedPixelShader& saved)
{
    if (!context || !saved.changed)
        return;

    context->PSSetShader(
        saved.shader,
        saved.classes,
        saved.classCount);

    if (saved.shader)
        saved.shader->Release();

    for (UINT i = 0; i < saved.classCount; ++i)
        if (saved.classes[i])
            saved.classes[i]->Release();

    saved.changed = false;
}

} // namespace ObjectIsolationProbe

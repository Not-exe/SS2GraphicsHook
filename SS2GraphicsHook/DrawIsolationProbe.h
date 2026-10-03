#pragma once

// Opt-in visual draw identifier. Include after Windows, D3D11, and STL headers.
// Only the caller's verified world DrawIndexed branch calls these functions.
namespace DrawIsolationProbe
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
static bool previousNext = false;
static unsigned long long lastFrame = ~0ull;
static unsigned int matchesThisFrame = 0;
static unsigned int selectedOccurrence = 0; // zero means every matching draw
static unsigned int maxOccurrence = 16;
static unsigned int vertexBytes = 74976;
static unsigned int vertexStride = 44;
static unsigned int indexCount = 6486;
static int startIndex = 0; // -1 matches all start locations
static int worldOrdinal = 0; // zero matches all world ordinals
static FILE* logFile = nullptr;
static std::wstring directory;
static ID3D11Device* shaderDevice = nullptr;
static ID3D11PixelShader* tintShader = nullptr;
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

static void Initialize()
{
    if (initialized) return;
    initialized = true;
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&Initialize), &self)) return;
    wchar_t path[MAX_PATH]{};
    if (!GetModuleFileNameW(self, path, MAX_PATH)) return;
    directory = path;
    const size_t slash = directory.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return;
    directory.resize(slash + 1);
    const std::wstring ini = directory + L"SS2DLSS.ini";
    enabled = GetPrivateProfileIntW(L"DrawIsolation", L"Enabled", 0, ini.c_str()) != 0;
    if (!enabled) return;
    visible = GetPrivateProfileIntW(L"DrawIsolation", L"StartActive", 1, ini.c_str()) != 0;
    vertexBytes = static_cast<unsigned int>(GetPrivateProfileIntW(
        L"DrawIsolation", L"VertexBytes", 74976, ini.c_str()));
    vertexStride = static_cast<unsigned int>(GetPrivateProfileIntW(
        L"DrawIsolation", L"VertexStride", 44, ini.c_str()));
    indexCount = static_cast<unsigned int>(GetPrivateProfileIntW(
        L"DrawIsolation", L"IndexCount", 6486, ini.c_str()));
    startIndex = GetPrivateProfileIntW(L"DrawIsolation", L"StartIndex", 0, ini.c_str());
    worldOrdinal = GetPrivateProfileIntW(L"DrawIsolation", L"WorldOrdinal", 0, ini.c_str());
    maxOccurrence = (std::max)(1u, (std::min)(128u,
        GetPrivateProfileIntW(L"DrawIsolation", L"MaxOccurrence", 16, ini.c_str())));
    selectedOccurrence = (std::min)(maxOccurrence,
        GetPrivateProfileIntW(L"DrawIsolation", L"Occurrence", 0, ini.c_str()));
    const std::wstring outputPath = directory + L"SS2DrawIsolation.log";
    if (_wfopen_s(&logFile, outputPath.c_str(), L"wb") != 0) logFile = nullptr;
    Log("DrawIsolation enabled. F10 toggle tint; F11 cycle occurrence (0=all).\n");
    Log("Filters: VBBytes=%u Stride=%u Indices=%u Start=%d WorldOrdinal=%d Occurrence=%u\n",
        vertexBytes, vertexStride, indexCount, startIndex, worldOrdinal,
        selectedOccurrence);
}

static void WorldFrame(unsigned long long frame)
{
    Initialize();
    if (!enabled || lastFrame == frame) return;
    lastFrame = frame;
    matchesThisFrame = 0;
    const bool toggle = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
    const bool next = (GetAsyncKeyState(VK_F11) & 0x8000) != 0;
    if (toggle && !previousToggle)
    {
        visible = !visible;
        Log("Frame=%llu Tint=%u\n", frame, visible ? 1u : 0u);
    }
    if (next && !previousNext)
    {
        selectedOccurrence = (selectedOccurrence + 1) % (maxOccurrence + 1);
        Log("Frame=%llu Occurrence=%u (0=all)\n", frame, selectedOccurrence);
    }
    previousToggle = toggle;
    previousNext = next;
}

static bool EnsureShader(ID3D11DeviceContext* context)
{
    ID3D11Device* device = nullptr;
    context->GetDevice(&device);
    if (!device) return false;
    if (shaderDevice != device)
    {
        if (tintShader) { tintShader->Release(); tintShader = nullptr; }
        if (shaderDevice) shaderDevice->Release();
        shaderDevice = device; // Keep this reference until device changes.
        shaderFailed = false;
    }
    else device->Release();
    if (tintShader) return true;
    if (shaderFailed) return false;
    HMODULE compilerModule = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!compilerModule)
    {
        shaderFailed = true;
        Log("Tint unavailable: d3dcompiler_47.dll missing.\n");
        return false;
    }
    typedef HRESULT(WINAPI* CompileFn)(LPCVOID, SIZE_T, LPCSTR,
        const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT,
        ID3DBlob**, ID3DBlob**);
    auto compile = reinterpret_cast<CompileFn>(
        GetProcAddress(compilerModule, "D3DCompile"));
    static const char source[] =
        "float4 main() : SV_Target { return float4(1.0, 0.02, 0.65, 1.0); }";
    ID3DBlob* code = nullptr;
    ID3DBlob* errors = nullptr;
    HRESULT result = compile ? compile(source, sizeof(source) - 1,
        "DrawIsolationProbe", nullptr, nullptr, "main", "ps_5_0",
        0, 0, &code, &errors) : E_FAIL;
    if (SUCCEEDED(result) && code)
        result = shaderDevice->CreatePixelShader(code->GetBufferPointer(),
            code->GetBufferSize(), nullptr, &tintShader);
    if (FAILED(result) || !tintShader)
    {
        shaderFailed = true;
        Log("Tint shader creation failed: HRESULT=%08lx %.*s\n",
            static_cast<unsigned long>(result), errors ?
            static_cast<int>(errors->GetBufferSize()) : 0,
            errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
    }
    if (errors) errors->Release();
    if (code) code->Release();
    FreeLibrary(compilerModule);
    return tintShader != nullptr;
}

static bool BeginIndexed(ID3D11DeviceContext* context, unsigned long long frame,
    unsigned long long ordinal, UINT count, UINT start, SavedPixelShader& saved)
{
    Initialize();
    if (!enabled || !context) return false;
    WorldFrame(frame);
    if ((indexCount && indexCount != count) ||
        (startIndex >= 0 && static_cast<UINT>(startIndex) != start) ||
        (worldOrdinal > 0 && static_cast<unsigned long long>(worldOrdinal) != ordinal))
        return false;
    ID3D11Buffer* vertex = nullptr;
    UINT stride = 0, offset = 0;
    context->IAGetVertexBuffers(0, 1, &vertex, &stride, &offset);
    if (!vertex) return false;
    D3D11_BUFFER_DESC desc{};
    vertex->GetDesc(&desc);
    vertex->Release();
    if ((vertexBytes && desc.ByteWidth != vertexBytes) ||
        (vertexStride && stride != vertexStride)) return false;
    const unsigned int occurrence = ++matchesThisFrame;
    if (occurrence != selectedOccurrence && selectedOccurrence != 0) return false;
    if (frame % 120 == 0 || frame < 10)
        Log("Match Frame=%llu WorldOrdinal=%llu Occurrence=%u VBBytes=%u Stride=%u Indices=%u Start=%u Tint=%u\n",
            frame, ordinal, occurrence, desc.ByteWidth, stride, count, start,
            visible ? 1u : 0u);
    if (!visible || !EnsureShader(context)) return false;
    context->PSGetShader(&saved.shader, saved.classes, &saved.classCount);
    context->PSSetShader(tintShader, nullptr, 0);
    saved.changed = true;
    return true;
}

static void EndIndexed(ID3D11DeviceContext* context, SavedPixelShader& saved)
{
    if (!saved.changed) return;
    context->PSSetShader(saved.shader, saved.classes, saved.classCount);
    if (saved.shader) saved.shader->Release();
    for (UINT i = 0; i < saved.classCount; ++i)
        if (saved.classes[i]) saved.classes[i]->Release();
    saved.changed = false;
}
} // namespace DrawIsolationProbe

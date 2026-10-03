#pragma once

// Read-only, opt-in D3D11 draw census. Include after Windows/D3D11/STL headers.
// The values are process-local IDs, not engine object IDs. No GPU readback.
namespace AnimatedDrawProbe
{
struct BufferWrite
{
    unsigned int revision = 0;
    unsigned int bytes = 0;
    unsigned int stride = 0;
    unsigned long long hash = 0;
};
struct Mapping
{
    const void* data = nullptr;
    UINT bytes = 0;
    UINT bind = 0;
};
static bool initialized = false;
static bool enabled = false;
static bool capturing = false;
static bool finished = false;
static bool keyWasDown = false;
static unsigned int frames = 120;
static unsigned int maxDraws = 2500;
static unsigned int minIndices = 24;
static unsigned int observedFrames = 0;
static unsigned int drawsThisFrame = 0;
static unsigned long long lastFrame = ~0ull;
static FILE* output = nullptr;
static std::wstring directory;
static std::unordered_map<const void*, unsigned int> ids;
static std::unordered_map<const void*, BufferWrite> writes;
static std::unordered_map<const void*, Mapping> mappings;
static unsigned int nextID = 1;

static unsigned int ID(const void* object)
{
    if (!object) return 0;
    auto it = ids.find(object);
    if (it != ids.end()) return it->second;
    const unsigned int id = nextID++;
    ids.emplace(object, id);
    return id;
}
static unsigned long long Hash(const void* data, size_t bytes)
{
    const unsigned char* p = static_cast<const unsigned char*>(data);
    unsigned long long result = 14695981039346656037ull;
    for (size_t i = 0; i < bytes; ++i)
        result = (result ^ p[i]) * 1099511628211ull;
    return result;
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
    enabled = GetPrivateProfileIntW(L"AnimatedDrawProbe", L"Enabled", 0, ini.c_str()) != 0;
    frames = (std::max)(1u, (std::min)(600u,
        GetPrivateProfileIntW(L"AnimatedDrawProbe", L"Frames", 120, ini.c_str())));
    maxDraws = (std::max)(1u, (std::min)(20000u,
        GetPrivateProfileIntW(L"AnimatedDrawProbe", L"MaxDrawsPerFrame", 2500, ini.c_str())));
    minIndices = GetPrivateProfileIntW(L"AnimatedDrawProbe", L"MinIndices", 24, ini.c_str());
}
static bool Active()
{
    Initialize();
    return enabled && capturing && !finished;
}
static void End()
{
    if (!capturing) return;
    if (output)
    {
        std::fprintf(output, "# CaptureComplete,frames=%u\n", observedFrames);
        std::fclose(output);
        output = nullptr;
    }
    capturing = false;
    finished = true;
    mappings.clear();
}
static void WorldFrame(unsigned long long frame)
{
    Initialize();
    if (!enabled || finished || lastFrame == frame) return;
    lastFrame = frame;
    const bool down = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
    if (!capturing && down && !keyWasDown)
    {
        const std::wstring path = directory + L"SS2AnimatedDraws.csv";
        if (_wfopen_s(&output, path.c_str(), L"wb") != 0) output = nullptr;
        if (output)
        {
            std::fprintf(output, "# F8 world indexed draws; IDs are process-local; hashes sample first 256 bytes\n");
            std::fprintf(output, "Frame,WorldOrdinal,DrawType,Instances,VerticesOrIndices,Start,BaseVertex,Topology,VS,PS,IB,IBFormat,IBOffset,IBRevision,VB0,VB1,VB2,VB3,CB0,CB1,CB2,CB3,CB4,CB5,CB6,CB7\n");
            capturing = true;
            observedFrames = 0;
            drawsThisFrame = 0;
        }
        else finished = true;
    }
    keyWasDown = down;
    if (capturing)
    {
        if (observedFrames == frames) { End(); return; }
        ++observedFrames;
        drawsThisFrame = 0;
        std::fflush(output);
    }
}
static void OnMap(ID3D11Resource* resource, D3D11_MAP type, void* data)
{
    if (!Active() || !resource || !data ||
        (type != D3D11_MAP_WRITE && type != D3D11_MAP_WRITE_DISCARD &&
         type != D3D11_MAP_WRITE_NO_OVERWRITE && type != D3D11_MAP_READ_WRITE)) return;
    ID3D11Buffer* buffer = nullptr;
    if (FAILED(resource->QueryInterface(__uuidof(ID3D11Buffer),
        reinterpret_cast<void**>(&buffer))) || !buffer) return;
    D3D11_BUFFER_DESC desc{};
    buffer->GetDesc(&desc);
    buffer->Release();
    if (desc.BindFlags & (D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER |
                          D3D11_BIND_CONSTANT_BUFFER))
        mappings[resource] = { data, desc.ByteWidth, desc.BindFlags };
}
static void OnUnmap(ID3D11Resource* resource)
{
    auto it = mappings.find(resource);
    if (it == mappings.end()) return;
    if (Active() && it->second.data)
    {
        BufferWrite& w = writes[resource];
        ++w.revision;
        w.bytes = it->second.bytes;
        w.hash = Hash(it->second.data, (std::min<UINT>)(it->second.bytes, 256));
    }
    mappings.erase(it);
}
static void OnUpdate(ID3D11Resource* resource, const D3D11_BOX* box,
                     const void* source)
{
    if (!Active() || !resource || !source) return;
    ID3D11Buffer* buffer = nullptr;
    if (FAILED(resource->QueryInterface(__uuidof(ID3D11Buffer),
        reinterpret_cast<void**>(&buffer))) || !buffer) return;
    D3D11_BUFFER_DESC desc{};
    buffer->GetDesc(&desc);
    buffer->Release();
    if (!(desc.BindFlags & (D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER |
                            D3D11_BIND_CONSTANT_BUFFER))) return;
    BufferWrite& w = writes[resource];
    ++w.revision;
    w.bytes = desc.ByteWidth;
    const UINT available = box ? (std::min)(desc.ByteWidth, box->right - box->left)
                               : desc.ByteWidth;
    w.hash = Hash(source, (std::min<UINT>)(available, 256));
}
static void Field(FILE* file, ID3D11Buffer* buffer, UINT stride, UINT offset)
{
    if (!buffer) { std::fprintf(file, ",0"); return; }
    D3D11_BUFFER_DESC desc{};
    buffer->GetDesc(&desc);
    const auto it = writes.find(buffer);
    const BufferWrite w = it == writes.end() ? BufferWrite{} : it->second;
    std::fprintf(file, ",%u:%u:%u:%u:%u:%llu:%016llx", ID(buffer),
        desc.ByteWidth, static_cast<unsigned>(desc.Usage), stride, offset,
        static_cast<unsigned long long>(w.revision), w.hash);
}
static void Draw(ID3D11DeviceContext* context, unsigned long long frame,
                 unsigned long long ordinal, const char* type, UINT instances,
                 UINT indices, UINT start, INT base)
{
    if (!Active() || !context || indices < minIndices ||
        drawsThisFrame++ >= maxDraws) return;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11Buffer* vb[4]{};
    ID3D11Buffer* cb[8]{};
    ID3D11Buffer* ib = nullptr;
    UINT stride[4]{}, offset[4]{}, ibOffset = 0;
    DXGI_FORMAT ibFormat = DXGI_FORMAT_UNKNOWN;
    D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    context->VSGetShader(&vs, nullptr, nullptr);
    context->PSGetShader(&ps, nullptr, nullptr);
    context->IAGetVertexBuffers(0, 4, vb, stride, offset);
    context->IAGetIndexBuffer(&ib, &ibFormat, &ibOffset);
    context->IAGetPrimitiveTopology(&topology);
    context->VSGetConstantBuffers(0, 8, cb);
    const auto ibWrite = writes.find(ib);
    const unsigned int ibRevision = ibWrite == writes.end() ? 0 : ibWrite->second.revision;
    std::fprintf(output, "%llu,%llu,%s,%u,%u,%u,%d,%u,%u,%u,%u,%u,%u,%u",
        frame, ordinal, type, instances, indices, start, base, static_cast<unsigned>(topology),
        ID(vs), ID(ps), ID(ib), static_cast<unsigned>(ibFormat), ibOffset, ibRevision);
    for (UINT i = 0; i < 4; ++i) Field(output, vb[i], stride[i], offset[i]);
    for (UINT i = 0; i < 8; ++i) Field(output, cb[i], 0, 0);
    std::fputc('\n', output);
    for (auto*& p : vb) if (p) p->Release();
    for (auto*& p : cb) if (p) p->Release();
    if (ib) ib->Release();
    if (vs) vs->Release();
    if (ps) ps->Release();
}
} // namespace AnimatedDrawProbe

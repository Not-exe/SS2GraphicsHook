#pragma once
// Opt-in diagnostic. Correlates confirmed mutant draws with CPU buffer
// upload/bind sites. RVAs are observations, never used as hook addresses.
#include <Windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include "ShaderLightProbe.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

namespace KexObjectLightPathProbe
{
struct Write
{
    uint64_t frame = UINT64_MAX, hash = 0;
    UINT bytes = 0;
    std::string kind, stack;
};
struct Mapping { const void* data = nullptr; UINT bytes = 0; D3D11_MAP type{}; };
static bool initialized = false, enabled = false, capturing = false;
static bool keyDown = false;
static UINT captureSerial = 1;
static uint64_t lastFrame = UINT64_MAX;
static UINT frames = 3, frameCount = 0, draws = 0;
static std::wstring directory;
static FILE* csv = nullptr;
static FILE* bindingsCsv = nullptr;
static FILE* dataCsv = nullptr;
static FILE* drawLightsCsv = nullptr;
static bool bindingsWritten = false;
static thread_local bool insideReadback = false;
static std::wstring vertexShaderPath;
static uint64_t lastDataFrame = UINT64_MAX;
static uint64_t commandsFrame = UINT64_MAX;
static uint32_t commandStarts[16]{}, commandCounts[16]{};
static std::unordered_map<ID3D11Resource*, Write> writes;
static std::unordered_map<ID3D11Resource*, Mapping> mappings;
static std::unordered_map<ID3D11Resource*, std::string> binds;
static std::mutex initMutex, stateMutex;

static void Initialize()
{
    std::lock_guard<std::mutex> lock(initMutex);
    if (initialized) return;
    initialized = true;
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&Initialize), &self)) return;
    wchar_t path[MAX_PATH]{};
    if (!GetModuleFileNameW(self, path, MAX_PATH)) return;
    directory = path;
    const auto slash = directory.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return;
    directory.resize(slash + 1);
    const std::wstring ini = directory + L"SS2DLSS.ini";
    enabled = GetPrivateProfileIntW(L"KexObjectLightPathProbe", L"Enabled",
        0, ini.c_str()) != 0;
    frames = (std::max)(1u, (std::min)(12u, static_cast<UINT>(
        GetPrivateProfileIntW(L"KexObjectLightPathProbe", L"Frames", 3,
            ini.c_str()))));
}

static std::string Stack()
{
    void* trace[12]{};
    const USHORT count = RtlCaptureStackBackTrace(0, 12, trace, nullptr);
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&Initialize), &self);
    std::string result;
    UINT kept = 0;
    for (USHORT i = 0; i < count && kept < 5; ++i)
    {
        HMODULE module = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(trace[i]), &module) || module == self)
            continue;
        wchar_t wide[MAX_PATH]{};
        if (!GetModuleFileNameW(module, wide, MAX_PATH)) continue;
        const wchar_t* base = wcsrchr(wide, L'\\');
        base = base ? base + 1 : wide;
        char name[MAX_PATH]{};
        WideCharToMultiByte(CP_UTF8, 0, base, -1, name, MAX_PATH, nullptr,
            nullptr);
        char site[320]{};
        std::snprintf(site, sizeof(site), "%s+0x%llx", name,
            static_cast<unsigned long long>(
                reinterpret_cast<uintptr_t>(trace[i]) -
                reinterpret_cast<uintptr_t>(module)));
        if (!result.empty()) result += ';';
        result += site;
        ++kept;
    }
    return result;
}

static uint64_t Hash(const void* data, UINT bytes)
{
    const auto* p = static_cast<const unsigned char*>(data);
    uint64_t h = 14695981039346656037ull;
    for (UINT i = 0; i < bytes; ++i) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

static bool Candidate(ID3D11Resource* resource, UINT* bytes)
{
    if (!resource) return false;
    ID3D11Buffer* buffer = nullptr;
    if (FAILED(resource->QueryInterface(__uuidof(ID3D11Buffer),
        reinterpret_cast<void**>(&buffer))) || !buffer) return false;
    D3D11_BUFFER_DESC desc{};
    buffer->GetDesc(&desc);
    buffer->Release();
    if (!(desc.BindFlags & (D3D11_BIND_CONSTANT_BUFFER |
        D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER |
        D3D11_BIND_SHADER_RESOURCE)) ||
        desc.ByteWidth == 0 || desc.ByteWidth > 131072) return false;
    *bytes = desc.ByteWidth;
    return true;
}

static void Prune(uint64_t frame)
{
    if (writes.size() <= 2048) return;
    for (auto it = writes.begin(); it != writes.end(); )
        if (frame > it->second.frame + 4) it = writes.erase(it);
        else ++it;
    if (writes.size() > 2048) { writes.clear(); binds.clear(); }
}

static void OnMap(ID3D11Resource* resource, D3D11_MAP type,
    const D3D11_MAPPED_SUBRESOURCE* mapped)
{
    Initialize();
    if (!enabled || !mapped || !mapped->pData ||
        (type != D3D11_MAP_WRITE && type != D3D11_MAP_WRITE_DISCARD &&
         type != D3D11_MAP_WRITE_NO_OVERWRITE && type != D3D11_MAP_READ_WRITE))
        return;
    UINT bytes = 0;
    if (Candidate(resource, &bytes))
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        mappings[resource] = { mapped->pData, bytes, type };
    }
}

static void OnUnmap(ID3D11Resource* resource, uint64_t frame)
{
    Initialize();
    if (!enabled) return;
    std::lock_guard<std::mutex> lock(stateMutex);
    const auto it = mappings.find(resource);
    if (it == mappings.end()) return;
    Write w{};
    w.frame = frame; w.bytes = it->second.bytes;
    w.hash = Hash(it->second.data, w.bytes);
    w.kind = "Map/Unmap"; w.stack = Stack();
    writes[resource] = std::move(w);
    mappings.erase(it);
    Prune(frame);
}

static void OnUpdate(ID3D11Resource* resource, const D3D11_BOX* box,
    const void* data, uint64_t frame)
{
    Initialize();
    if (!enabled || box || !data) return; // full buffer uploads only
    UINT bytes = 0;
    if (!Candidate(resource, &bytes)) return;
    std::lock_guard<std::mutex> lock(stateMutex);
    Write w{};
    w.frame = frame; w.bytes = bytes; w.hash = Hash(data, bytes);
    w.kind = "UpdateSubresource"; w.stack = Stack();
    writes[resource] = std::move(w);
    Prune(frame);
}

static void OnBind(UINT start, UINT count, ID3D11Buffer* const* buffers,
    const char* stage)
{
    Initialize();
    if (!enabled || !buffers) return;
    std::lock_guard<std::mutex> lock(stateMutex);
    bool any = false;
    for (UINT i = 0; i < count && i < 16; ++i)
        any |= buffers[i] != nullptr;
    if (!any) return;
    std::string stack = Stack();
    for (UINT i = 0; i < count && i < 16; ++i)
        if (buffers[i]) binds[buffers[i]] = std::string(stage) + ':' +
            std::to_string(start + i) + ':' + stack;
    if (binds.size() > 4096) binds.clear();
}

static void OnBindSRV(UINT start, UINT count,
    ID3D11ShaderResourceView* const* views, const char* stage)
{
    Initialize();
    if (!enabled || !views) return;
    std::lock_guard<std::mutex> lock(stateMutex);
    std::string stack;
    for (UINT i = 0; i < count && i < 16; ++i)
    {
        if (!views[i]) continue;
        ID3D11Resource* resource = nullptr;
        views[i]->GetResource(&resource);
        UINT bytes = 0;
        if (Candidate(resource, &bytes))
        {
            if (stack.empty()) stack = Stack();
            binds[resource] = std::string(stage) + "-SRV:" +
                std::to_string(start + i) + ':' + stack;
        }
        if (resource) resource->Release();
    }
    if (binds.size() > 4096) binds.clear();
}

static void OnCopy(ID3D11Resource* dst, ID3D11Resource* src,
    uint64_t frame, const char* kind)
{
    // The probe's own staging copy is not an engine upload. In particular,
    // do not reenter stateMutex while recording a mutant draw.
    if (insideReadback) return;
    Initialize();
    if (!enabled) return;
    UINT bytes = 0;
    if (!Candidate(dst, &bytes)) return;
    std::lock_guard<std::mutex> lock(stateMutex);
    Write w{};
    w.frame = frame; w.bytes = bytes; w.kind = kind; w.stack = Stack();
    auto from = writes.find(src);
    if (from != writes.end() && from->second.frame <= frame &&
        frame - from->second.frame <= 3) w.hash = from->second.hash;
    writes[dst] = std::move(w);
    Prune(frame);
}

static void Close()
{
    if (csv) { std::fclose(csv); csv = nullptr; }
    if (bindingsCsv) { std::fclose(bindingsCsv); bindingsCsv = nullptr; }
    if (dataCsv) { std::fclose(dataCsv); dataCsv = nullptr; }
    if (drawLightsCsv) { std::fclose(drawLightsCsv); drawLightsCsv = nullptr; }
    capturing = false;
}

static void CaptureLightData(ID3D11DeviceContext* context, uint64_t frame)
{
    if (!dataCsv || lastDataFrame == frame) return;
    lastDataFrame = frame;
    ID3D11Device* device = nullptr;
    context->GetDevice(&device);
    if (!device) return;
    ID3D11ShaderResourceView* views[2]{};
    context->VSGetShaderResources(0, 2, views);
    for (UINT slot = 0; slot < 2; ++slot)
    {
        if (!views[slot]) continue;
        ID3D11Resource* resource = nullptr;
        views[slot]->GetResource(&resource);
        ID3D11Buffer* source = nullptr;
        if (resource && SUCCEEDED(resource->QueryInterface(
            __uuidof(ID3D11Buffer), reinterpret_cast<void**>(&source))) &&
            source)
        {
            D3D11_BUFFER_DESC desc{};
            source->GetDesc(&desc);
            // Record only the two reflected structured buffers, not an
            // arbitrary SRV accidentally rebound at the same register.
            const UINT expected = slot ? 1280u : 512u;
            if (desc.ByteWidth == expected)
            {
                D3D11_BUFFER_DESC staging = desc;
                staging.Usage = D3D11_USAGE_STAGING;
                staging.BindFlags = 0;
                staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                staging.MiscFlags = 0;
                staging.StructureByteStride = 0;
                ID3D11Buffer* copy = nullptr;
                if (SUCCEEDED(device->CreateBuffer(&staging, nullptr, &copy)) &&
                    copy)
                {
                    insideReadback = true;
                    context->CopyResource(copy, source);
                    D3D11_MAPPED_SUBRESOURCE mapped{};
                    if (SUCCEEDED(context->Map(copy, 0, D3D11_MAP_READ, 0,
                        &mapped)) && mapped.pData)
                    {
                        const auto* p = static_cast<const unsigned char*>(
                            mapped.pData);
                        if (slot == 1)
                        {
                            for (UINT i = 0; i < 16; ++i)
                            {
                                std::memcpy(&commandStarts[i], p + i * 80u +
                                    64u, sizeof(uint32_t));
                                std::memcpy(&commandCounts[i], p + i * 80u +
                                    68u, sizeof(uint32_t));
                            }
                            commandsFrame = frame;
                        }
                        const UINT stride = slot ? 80u : 32u;
                        for (UINT offset = 0; offset < expected; offset += 16)
                        {
                            uint32_t u[4]{};
                            float f[4]{};
                            std::memcpy(u, p + offset, sizeof(u));
                            std::memcpy(f, p + offset, sizeof(f));
                            std::fprintf(dataCsv,
                                "%llu,%s,%u,%u,%u,%u,%u,%u,%.9g,%.9g,%.9g,%.9g\n",
                                static_cast<unsigned long long>(frame),
                                slot ? "drawCommandsArray" : "lightsArray",
                                offset / stride, offset, u[0], u[1], u[2],
                                u[3], f[0], f[1], f[2], f[3]);
                        }
                        context->Unmap(copy, 0);
                    }
                    else std::fprintf(dataCsv,
                        "%llu,readback-failed,%u,0,0,0,0,0,0,0,0,0\n",
                        static_cast<unsigned long long>(frame), slot);
                    insideReadback = false;
                    copy->Release();
                }
            }
            source->Release();
        }
        if (resource) resource->Release();
        views[slot]->Release();
    }
    device->Release();
    std::fflush(dataCsv);
}

static void CaptureDrawLightMapping(ID3D11DeviceContext* context,
    uint64_t frame, UINT draw)
{
    if (!drawLightsCsv) return;
    ID3D11Buffer* cb = nullptr;
    context->VSGetConstantBuffers(1, 1, &cb);
    if (!cb) return;
    D3D11_BUFFER_DESC desc{};
    cb->GetDesc(&desc);
    if (desc.ByteWidth == 48u)
    {
        ID3D11Device* device = nullptr;
        context->GetDevice(&device);
        if (device)
        {
            D3D11_BUFFER_DESC staging = desc;
            staging.Usage = D3D11_USAGE_STAGING;
            staging.BindFlags = 0;
            staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            staging.MiscFlags = 0;
            staging.StructureByteStride = 0;
            ID3D11Buffer* copy = nullptr;
            if (SUCCEEDED(device->CreateBuffer(&staging, nullptr, &copy)) &&
                copy)
            {
                insideReadback = true;
                context->CopyResource(copy, cb);
                D3D11_MAPPED_SUBRESOURCE mapped{};
                if (SUCCEEDED(context->Map(copy, 0, D3D11_MAP_READ, 0,
                    &mapped)) && mapped.pData)
                {
                    uint32_t index = UINT32_MAX;
                    std::memcpy(&index,
                        static_cast<const unsigned char*>(mapped.pData) + 28,
                        sizeof(index));
                    context->Unmap(copy, 0);
                    const bool valid = commandsFrame == frame && index < 16;
                    const uint32_t start = valid ? commandStarts[index] : 0;
                    const uint32_t packed = valid ? commandCounts[index] : 0;
                    const uint32_t points = packed & 0xffffu;
                    const uint32_t others = packed >> 16;
                    const bool bounds = valid && start < 16 &&
                        points <= 16 - start &&
                        others <= 16 - start - points;
                    std::fprintf(drawLightsCsv,
                        "%llu,%u,%u,%u,%u,%u,%s\n",
                        static_cast<unsigned long long>(frame), draw, index,
                        start, points, others,
                        bounds ? "candidate" : "invalid-or-unavailable");
                }
                else std::fprintf(drawLightsCsv,
                    "%llu,%u,0,0,0,0,readback-failed\n",
                    static_cast<unsigned long long>(frame), draw);
                insideReadback = false;
                copy->Release();
            }
            device->Release();
        }
    }
    cb->Release();
    std::fflush(drawLightsCsv);
}

static void CaptureVertexBindings(ID3D11DeviceContext* context)
{
    if (bindingsWritten || !bindingsCsv) return;
    ID3D11VertexShader* shader = nullptr;
    context->VSGetShader(&shader, nullptr, nullptr);
    if (!shader) return;
    const auto bytes = ShaderLightProbe::Bytecode(shader);
    shader->Release();
    if (bytes.empty())
    {
        std::fprintf(bindingsCsv, "missing-bytecode,0,0,0,0,\"VS created before hook or bytecode unavailable\"\n");
        bindingsWritten = true;
        return;
    }
    const uint64_t hash = ShaderLightProbe::Hash(bytes.data(), bytes.size());
    FILE* shaderFile = nullptr;
    if (!vertexShaderPath.empty() &&
        _wfopen_s(&shaderFile, vertexShaderPath.c_str(), L"wb") == 0 &&
        shaderFile)
    {
        std::fwrite(bytes.data(), 1, bytes.size(), shaderFile);
        std::fclose(shaderFile);
    }
    HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!compiler)
    {
        std::fprintf(bindingsCsv, "missing-compiler,%016llx,0,0,0,\"d3dcompiler_47.dll unavailable\"\n",
            static_cast<unsigned long long>(hash));
        bindingsWritten = true;
        return;
    }
    using ReflectFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, REFIID, void**);
    auto reflect = reinterpret_cast<ReflectFn>(GetProcAddress(compiler,
        "D3DReflect"));
    ID3D11ShaderReflection* info = nullptr;
    const HRESULT hr = reflect ? reflect(bytes.data(), bytes.size(),
        __uuidof(ID3D11ShaderReflection), reinterpret_cast<void**>(&info)) :
        E_NOTIMPL;
    if (FAILED(hr) || !info)
    {
        std::fprintf(bindingsCsv, "reflection-failed,%016llx,0,0,0,\"HRESULT 0x%08lx\"\n",
            static_cast<unsigned long long>(hash),
            static_cast<unsigned long>(hr));
        bindingsWritten = true;
        FreeLibrary(compiler);
        return;
    }
    D3D11_SHADER_DESC desc{};
    if (SUCCEEDED(info->GetDesc(&desc)))
    {
        for (UINT i = 0; i < desc.BoundResources; ++i)
        {
            D3D11_SHADER_INPUT_BIND_DESC binding{};
            if (FAILED(info->GetResourceBindingDesc(i, &binding))) continue;
            // Shader identifiers cannot contain CSV delimiters; strip any
            // unexpected bytes so diagnostics retain their columns.
            std::string name = binding.Name ? binding.Name : "";
            for (char& c : name)
                if (c == ',' || c == '"' || c == '\n' || c == '\r') c = '_';
            std::fprintf(bindingsCsv, "resource,%016llx,%u,%u,%u,%s\n",
                static_cast<unsigned long long>(hash),
                static_cast<UINT>(binding.Type), binding.BindPoint,
                binding.BindCount, name.c_str());
        }
        for (UINT i = 0; i < desc.ConstantBuffers; ++i)
        {
            auto* cb = info->GetConstantBufferByIndex(i);
            D3D11_SHADER_BUFFER_DESC bd{};
            if (!cb || FAILED(cb->GetDesc(&bd))) continue;
            std::string name = bd.Name ? bd.Name : "";
            for (char& c : name)
                if (c == ',' || c == '"' || c == '\n' || c == '\r') c = '_';
            std::fprintf(bindingsCsv, "constant-buffer,%016llx,%u,%u,%u,%s\n",
                static_cast<unsigned long long>(hash), i, bd.Size,
                bd.Variables, name.c_str());
        }
    }
    info->Release();
    FreeLibrary(compiler);
    std::fflush(bindingsCsv);
    bindingsWritten = true;
}

static void Row(uint64_t frame, UINT draw, const char* kind,
    const char* stage, UINT slot, ID3D11Resource* resource, UINT bytes,
    const std::string& call)
{
    const auto it = writes.find(resource);
    const bool recent = it != writes.end() && it->second.frame <= frame &&
        frame - it->second.frame <= 3;
    const auto bind = binds.find(resource);
    std::fprintf(csv, "%llu,%u,%s,%s,%u,%p,%u,%llu,%s,%016llx,\"%s\",\"%s\",\"%s\"\n",
        static_cast<unsigned long long>(frame), draw, kind, stage, slot,
        static_cast<void*>(resource), bytes,
        static_cast<unsigned long long>(recent ? it->second.frame : 0),
        recent ? it->second.kind.c_str() : "unobserved",
        static_cast<unsigned long long>(recent ? it->second.hash : 0),
        call.c_str(), recent ? it->second.stack.c_str() : "",
        bind != binds.end() ? bind->second.c_str() : "");
}

static void OnMutantDraw(ID3D11DeviceContext* context, uint64_t frame)
{
    Initialize();
    if (!enabled || !context) return;
    std::unique_lock<std::mutex> lock(stateMutex);
    const bool pressed = (GetAsyncKeyState(VK_F8) & 0x8000) != 0 &&
        (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    if (pressed && !keyDown)
    {
        // A second press starts another capture, including while one is open.
        // Pick an unused name across process restarts; never overwrite a CSV.
        if (capturing) Close();
        for (UINT attempt = 0; attempt < 10000; ++attempt)
        {
            const UINT serial = captureSerial++;
            const std::wstring path = directory +
                L"SS2KexObjectLightPath_" +
                std::to_wstring(serial) + L".csv";
            if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES)
                continue;
            if (_wfopen_s(&csv, path.c_str(), L"wb") == 0 && csv)
            {
                std::fprintf(csv, "Frame,Draw,Kind,Stage,Slot,Resource,Bytes,WriteFrame,WriteKind,Hash,DrawCall,WriteCall,BindCall\n");
                const std::wstring bindingPath = directory +
                    L"SS2MutantVertexBindings_" + std::to_wstring(serial) +
                    L".csv";
                bindingsWritten = false;
                if (_wfopen_s(&bindingsCsv, bindingPath.c_str(), L"wb") != 0)
                    bindingsCsv = nullptr;
                if (bindingsCsv)
                    std::fprintf(bindingsCsv,
                        "Kind,ShaderHash,TypeOrIndex,SlotOrSize,CountOrVariables,Name\n");
                const std::wstring dataPath = directory +
                    L"SS2MutantLightData_" + std::to_wstring(serial) +
                    L".csv";
                if (_wfopen_s(&dataCsv, dataPath.c_str(), L"wb") != 0)
                    dataCsv = nullptr;
                if (dataCsv)
                    std::fprintf(dataCsv,
                        "Frame,Array,Index,ByteOffset,U0,U1,U2,U3,F0,F1,F2,F3\n");
                const std::wstring drawLightsPath = directory +
                    L"SS2MutantDrawLights_" + std::to_wstring(serial) +
                    L".csv";
                if (_wfopen_s(&drawLightsCsv, drawLightsPath.c_str(),
                    L"wb") != 0) drawLightsCsv = nullptr;
                if (drawLightsCsv)
                    std::fprintf(drawLightsCsv,
                        "Frame,Draw,DrawIndex,LightStart,WorldPosCount,OtherCount,Status\n");
                vertexShaderPath = directory + L"SS2MutantVS_" +
                    std::to_wstring(serial) + L".dxbc";
                lastDataFrame = UINT64_MAX;
                commandsFrame = UINT64_MAX;
                capturing = true; frameCount = 0;
                lastFrame = UINT64_MAX;
            }
            break;
        }
    }
    keyDown = pressed;
    if (!capturing || !csv) return;
    if (frame != lastFrame)
    {
        lastFrame = frame; draws = 0;
        if (++frameCount > frames) { Close(); return; }
    }
    if (++draws > 8) return;
    CaptureVertexBindings(context);
    // CopyResource/Map route through our context hooks. Never hold the probe
    // mutex across those calls or their callbacks can deadlock this thread.
    lock.unlock();
    CaptureLightData(context, frame);
    CaptureDrawLightMapping(context, frame, draws);
    lock.lock();
    if (!capturing || !csv) return;
    const std::string call = Stack();
    Row(frame, draws, "mutant", "DrawIndexed", 0, nullptr, 0, call);
    for (UINT stage = 0; stage < 2; ++stage)
    {
        ID3D11Buffer* buffers[8]{};
        if (stage) context->PSGetConstantBuffers(0, 8, buffers);
        else context->VSGetConstantBuffers(0, 8, buffers);
        for (UINT slot = 0; slot < 8; ++slot)
        {
            if (!buffers[slot]) continue;
            D3D11_BUFFER_DESC d{}; buffers[slot]->GetDesc(&d);
            Row(frame, draws, "bound-buffer", stage ? "PS" : "VS", slot,
                buffers[slot], d.ByteWidth, call);
            buffers[slot]->Release();
        }
    }
    ID3D11Buffer* vb = nullptr;
    UINT stride = 0, offset = 0;
    context->IAGetVertexBuffers(0, 1, &vb, &stride, &offset);
    if (vb)
    {
        D3D11_BUFFER_DESC d{}; vb->GetDesc(&d);
        Row(frame, draws, "vertex-buffer", "IA", 0, vb, d.ByteWidth, call);
        vb->Release();
    }
    ID3D11ShaderResourceView* views[8]{};
    context->VSGetShaderResources(0, 8, views);
    for (UINT slot = 0; slot < 8; ++slot)
    {
        if (!views[slot]) continue;
        ID3D11Resource* resource = nullptr;
        views[slot]->GetResource(&resource);
        UINT bytes = 0;
        if (Candidate(resource, &bytes))
            Row(frame, draws, "buffer-srv", "VS", slot, resource, bytes,
                call);
        if (resource) resource->Release();
        views[slot]->Release();
    }
    ID3D11Buffer* ib = nullptr;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT indexOffset = 0;
    context->IAGetIndexBuffer(&ib, &format, &indexOffset);
    if (ib)
    {
        D3D11_BUFFER_DESC d{}; ib->GetDesc(&d);
        Row(frame, draws, "index-buffer", "IA", 0, ib, d.ByteWidth, call);
        ib->Release();
    }
}
} // namespace KexObjectLightPathProbe

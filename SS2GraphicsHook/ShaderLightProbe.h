#pragma once

// F6 captures one complete frame after a confirmed mutant draw. The shader
// bytecode is attached by DeviceHook at shader creation. All observations are
// diagnostic; none of these bytes drive a shadow direction.
#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace ShaderLightProbe
{
// Private data is copied by D3D11 and follows the shader object's lifetime.
static const GUID BytecodeGuid =
{0x15bb99dd,0x8b81,0x4a27,{0x94,0x22,0x3a,0xb5,0x1f,0x47,0x8d,0xc1}};

static bool enabled = false, initialized = false, keyDown = false;
static uint64_t targetFrame = UINT64_MAX;
static UINT events = 0;
static std::unordered_map<uint64_t, UINT> perShader;
static std::wstring directory;
static FILE* csv = nullptr;
static FILE* lightCsv = nullptr;
static UINT mutantSamples = 0;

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
    const auto slash = directory.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return;
    directory.resize(slash + 1);
    enabled = GetPrivateProfileIntW(L"ShaderLightProbe", L"Enabled", 0,
        (directory + L"SS2DLSS.ini").c_str()) != 0;
}

static void Close()
{
    if (csv)
    {
        std::fprintf(csv, "# Complete,events=%u,frame=%llu\n", events,
            static_cast<unsigned long long>(targetFrame));
        std::fclose(csv);
        csv = nullptr;
    }
    if (lightCsv) { std::fclose(lightCsv); lightCsv = nullptr; }
    targetFrame = UINT64_MAX;
    perShader.clear();
}

static void ArmAtMutant(uint64_t frame)
{
    Initialize();
    if (!enabled) return;
    const bool pressed = (GetAsyncKeyState(VK_F6) & 0x8000) != 0;
    if (pressed && !keyDown && !csv)
    {
        targetFrame = frame + 1; // begin before the next frame's mutant draw
        events = 0;
        mutantSamples = 0;
        perShader.clear();
        const std::wstring path = directory + L"SS2ShaderLightProbe.csv";
        if (_wfopen_s(&csv, path.c_str(), L"wb") != 0) csv = nullptr;
        if (csv)
        {
            std::fprintf(csv,
                "Frame,Event,Draw,Stage,Kind,Slot,ShaderHash,Resource,Bytes,Width,Height,Format,File\n");
            if (_wfopen_s(&lightCsv,
                (directory + L"SS2MutantLights.csv").c_str(), L"wb") != 0)
                lightCsv = nullptr;
            if (lightCsv) std::fprintf(lightCsv,
                "Frame,Draw,ShaderHash,Index,PosX,PosY,PosZ,PosW,ColorR,ColorG,ColorB,ColorA,NonzeroBytes,File,Status\n");
        }
    }
    keyDown = pressed;
}

static uint64_t Hash(const unsigned char* bytes, size_t size)
{
    uint64_t value = 14695981039346656037ull;
    for (size_t i = 0; i < size; ++i)
        value = (value ^ bytes[i]) * 1099511628211ull;
    return value;
}

static std::vector<unsigned char> Bytecode(ID3D11DeviceChild* shader)
{
    UINT size = 0;
    if (!shader) return {};
    const HRESULT query = shader->GetPrivateData(BytecodeGuid, &size, nullptr);
    if ((FAILED(query) && query != DXGI_ERROR_MORE_DATA) ||
        !size || size > 1024u * 1024u) return {};
    std::vector<unsigned char> bytes(size);
    if (FAILED(shader->GetPrivateData(BytecodeGuid, &size, bytes.data())))
        return {};
    bytes.resize(size);
    return bytes;
}

static std::wstring FileName(const wchar_t* tag, uint64_t hash,
    UINT event, UINT slot, const wchar_t* ext)
{
    wchar_t name[160]{};
    swprintf_s(name, L"SS2Light_%ls_%016llx_%03u_%02u.%ls", tag,
        static_cast<unsigned long long>(hash), event, slot, ext);
    return name;
}

static bool Write(const std::wstring& name, const void* data, size_t size)
{
    FILE* out = nullptr;
    if (_wfopen_s(&out, (directory + name).c_str(), L"wb") != 0 || !out)
        return false;
    const bool ok = std::fwrite(data, 1, size, out) == size;
    std::fclose(out);
    return ok;
}

static void Row(uint64_t frame, UINT event, const char* draw,
    const char* stage, const char* kind, UINT slot, uint64_t hash,
    const void* resource, UINT bytes, UINT width, UINT height, UINT format,
    const std::wstring& file = {})
{
    if (!csv) return;
    std::fprintf(csv, "%llu,%u,%s,%s,%s,%u,%016llx,%p,%u,%u,%u,%u,%ls\n",
        static_cast<unsigned long long>(frame), event, draw, stage, kind,
        slot, static_cast<unsigned long long>(hash), resource, bytes,
        width, height, format, file.c_str());
}

static void SaveBuffer(ID3D11DeviceContext* context, ID3D11Device* device,
    uint64_t frame, UINT event, const char* draw, const char* stage,
    const char* kind, UINT slot, uint64_t hash, ID3D11Buffer* source)
{
    if (!source) return;
    D3D11_BUFFER_DESC desc{};
    source->GetDesc(&desc);
    std::wstring file;
    if (desc.ByteWidth && desc.ByteWidth <= 65536u)
    {
        D3D11_BUFFER_DESC staging = desc;
        staging.Usage = D3D11_USAGE_STAGING;
        staging.BindFlags = 0;
        staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        staging.MiscFlags = 0;
        staging.StructureByteStride = 0;
        ID3D11Buffer* copy = nullptr;
        if (SUCCEEDED(device->CreateBuffer(&staging, nullptr, &copy)) && copy)
        {
            context->CopyResource(copy, source);
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(context->Map(copy, 0, D3D11_MAP_READ, 0,
                &mapped)) && mapped.pData)
            {
                const wchar_t* tag = stage[0] == 'C' ? L"CS" : L"PS";
                file = FileName(tag, hash, event,
                    slot + (kind[0] == 'C' ? 0u : 16u), L"bin");
                if (!Write(file, mapped.pData,
                    (std::min)(desc.ByteWidth, 16384u))) file.clear();
                context->Unmap(copy, 0);
            }
            copy->Release();
        }
    }
    Row(frame, event, draw, stage, kind, slot, hash, source,
        desc.ByteWidth, 0, 0, 0, file);
}

static void OutputView(uint64_t frame, UINT event, const char* draw,
    const char* stage, const char* kind, UINT slot, uint64_t hash,
    ID3D11View* view)
{
    if (!view) return;
    ID3D11Resource* resource = nullptr;
    view->GetResource(&resource);
    UINT width = 0, height = 0, format = 0, bytes = 0;
    ID3D11Texture2D* texture = nullptr;
    if (resource && SUCCEEDED(resource->QueryInterface(
        __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&texture))))
    {
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        width = desc.Width; height = desc.Height;
        format = static_cast<UINT>(desc.Format);
        texture->Release();
    }
    else
    {
        ID3D11Buffer* buffer = nullptr;
        if (resource && SUCCEEDED(resource->QueryInterface(
            __uuidof(ID3D11Buffer), reinterpret_cast<void**>(&buffer))))
        {
            D3D11_BUFFER_DESC desc{};
            buffer->GetDesc(&desc);
            bytes = desc.ByteWidth;
            buffer->Release();
        }
    }
    Row(frame, event, draw, stage, kind, slot, hash, resource,
        bytes, width, height, format);
    if (resource) resource->Release();
}

static void Resources(ID3D11DeviceContext* context, ID3D11Device* device,
    uint64_t frame, UINT event, const char* draw, bool compute, uint64_t hash)
{
    const char* stage = compute ? "CS" : "PS";
    ID3D11Buffer* cb[8]{};
    ID3D11ShaderResourceView* srv[16]{};
    if (compute)
    {
        context->CSGetConstantBuffers(0, 8, cb);
        context->CSGetShaderResources(0, 16, srv);
    }
    else
    {
        context->PSGetConstantBuffers(0, 8, cb);
        context->PSGetShaderResources(0, 16, srv);
    }
    for (UINT slot = 0; slot < 8; ++slot)
    {
        if (cb[slot])
        {
            SaveBuffer(context, device, frame, event, draw, stage,
                "CB", slot, hash, cb[slot]);
            cb[slot]->Release();
        }
    }
    for (UINT slot = 0; slot < 16; ++slot)
    {
        if (!srv[slot]) continue;
        ID3D11Resource* resource = nullptr;
        srv[slot]->GetResource(&resource);
        ID3D11Buffer* buffer = nullptr;
        if (resource && SUCCEEDED(resource->QueryInterface(
            __uuidof(ID3D11Buffer), reinterpret_cast<void**>(&buffer))))
        {
            SaveBuffer(context, device, frame, event, draw, stage,
                "BufferSRV", slot, hash, buffer);
            buffer->Release();
        }
        else
        {
            ID3D11Texture2D* texture = nullptr;
            if (resource && SUCCEEDED(resource->QueryInterface(
                __uuidof(ID3D11Texture2D),
                reinterpret_cast<void**>(&texture))))
            {
                D3D11_TEXTURE2D_DESC desc{};
                texture->GetDesc(&desc);
                Row(frame, event, draw, stage, "TextureSRV", slot, hash,
                    resource, 0, desc.Width, desc.Height,
                    static_cast<UINT>(desc.Format));
                texture->Release();
            }
        }
        if (resource) resource->Release();
        srv[slot]->Release();
    }
    if (compute)
    {
        ID3D11UnorderedAccessView* uav[8]{};
        context->CSGetUnorderedAccessViews(0, 8, uav);
        for (UINT slot = 0; slot < 8; ++slot)
        {
            if (!uav[slot]) continue;
            OutputView(frame, event, draw, stage, "UAV", slot, hash, uav[slot]);
            uav[slot]->Release();
        }
    }
    else
    {
        ID3D11RenderTargetView* rtv[4]{};
        ID3D11DepthStencilView* dsv = nullptr;
        context->OMGetRenderTargets(4, rtv, &dsv);
        for (UINT slot = 0; slot < 4; ++slot)
        {
            if (!rtv[slot]) continue;
            OutputView(frame, event, draw, stage, "RTV", slot, hash, rtv[slot]);
            rtv[slot]->Release();
        }
        if (dsv)
        {
            OutputView(frame, event, draw, stage, "DSV", 0, hash, dsv);
            dsv->Release();
        }
    }
}

static void Observe(ID3D11DeviceContext* context, uint64_t frame,
    const char* draw, bool compute = false)
{
    if (!csv || !context) return;
    if (frame > targetFrame) { Close(); return; }
    if (frame != targetFrame || events >= 128) return;
    ID3D11DeviceChild* shader = nullptr;
    if (compute)
    {
        ID3D11ComputeShader* cs = nullptr;
        context->CSGetShader(&cs, nullptr, nullptr);
        shader = cs;
    }
    else
    {
        ID3D11PixelShader* ps = nullptr;
        context->PSGetShader(&ps, nullptr, nullptr);
        shader = ps;
    }
    if (!shader) return;
    const auto bytes = Bytecode(shader);
    const uint64_t hash = bytes.empty() ?
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(shader)) :
        Hash(bytes.data(), bytes.size());
    const uint64_t key = hash ^ (compute ? 0x9e3779b97f4a7c15ull : 0);
    if (perShader[key]++ >= 2) { shader->Release(); return; }
    const UINT event = ++events;
    std::wstring file;
    if (!bytes.empty())
    {
        file = FileName(compute ? L"CS" : L"PS", hash, 0, 0, L"dxbc");
        if (!Write(file, bytes.data(), bytes.size())) file.clear();
    }
    Row(frame, event, draw, compute ? "CS" : "PS", "Shader", 0, hash,
        shader, static_cast<UINT>(bytes.size()), 0, 0, 0, file);
    ID3D11Device* device = nullptr;
    context->GetDevice(&device);
    if (device)
    {
        Resources(context, device, frame, event, draw, compute, hash);
        device->Release();
    }
    shader->Release();
    std::fflush(csv);
}

// The reflected KEX world shader 63c366ddf9007b63 binds an array of
// 32 darkLight_s records at PS t2. Each record is position float4 at +0
// and color float4 at +16. Sample only confirmed mutant draws to learn
// whether this array is actually populated for the actor's location.
static void ObserveMutantLights(ID3D11DeviceContext* context,
    uint64_t frame)
{
    if (!context || !csv || !lightCsv || frame != targetFrame ||
        mutantSamples >= 16) return;
    const UINT sample = ++mutantSamples;
    ID3D11PixelShader* shader = nullptr;
    context->PSGetShader(&shader, nullptr, nullptr);
    if (!shader)
    {
        std::fprintf(lightCsv,
            "%llu,%u,0,-1,0,0,0,0,0,0,0,0,0,,no-shader\n",
            static_cast<unsigned long long>(frame), sample);
        return;
    }
    const auto code = Bytecode(shader);
    shader->Release();
    const uint64_t shaderHash = code.empty() ? 0 :
        Hash(code.data(), code.size());
    if (shaderHash != 0x63c366ddf9007b63ull)
    {
        std::fprintf(lightCsv,
            "%llu,%u,%016llx,-1,0,0,0,0,0,0,0,0,0,,shader-mismatch\n",
            static_cast<unsigned long long>(frame), sample,
            static_cast<unsigned long long>(shaderHash));
        return;
    }
    ID3D11ShaderResourceView* srv = nullptr;
    context->PSGetShaderResources(2, 1, &srv);
    if (!srv)
    {
        std::fprintf(lightCsv,
            "%llu,%u,63c366ddf9007b63,-1,0,0,0,0,0,0,0,0,0,,no-t2\n",
            static_cast<unsigned long long>(frame), sample);
        return;
    }
    ID3D11Resource* resource = nullptr;
    srv->GetResource(&resource);
    srv->Release();
    ID3D11Buffer* buffer = nullptr;
    if (!resource || FAILED(resource->QueryInterface(
        __uuidof(ID3D11Buffer), reinterpret_cast<void**>(&buffer))))
    {
        if (resource) resource->Release();
        return;
    }
    resource->Release();
    D3D11_BUFFER_DESC desc{};
    buffer->GetDesc(&desc);
    if (desc.ByteWidth != 1024u)
    {
        std::fprintf(lightCsv,
            "%llu,%u,63c366ddf9007b63,-1,0,0,0,0,0,0,0,0,0,,wrong-size\n",
            static_cast<unsigned long long>(frame), sample);
        buffer->Release(); return;
    }
    ID3D11Device* device = nullptr;
    context->GetDevice(&device);
    if (!device) { buffer->Release(); return; }
    D3D11_BUFFER_DESC staging = desc;
    staging.Usage = D3D11_USAGE_STAGING;
    staging.BindFlags = 0;
    staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    staging.MiscFlags = 0;
    staging.StructureByteStride = 0;
    ID3D11Buffer* copy = nullptr;
    const HRESULT hr = device->CreateBuffer(&staging, nullptr, &copy);
    device->Release();
    if (FAILED(hr) || !copy) { buffer->Release(); return; }
    context->CopyResource(copy, buffer);
    buffer->Release();
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(context->Map(copy, 0, D3D11_MAP_READ, 0, &mapped)) &&
        mapped.pData)
    {
        const auto* raw = static_cast<const unsigned char*>(mapped.pData);
        UINT nonzero = 0;
        for (UINT i = 0; i < 1024; ++i) if (raw[i]) ++nonzero;
        const std::wstring file = FileName(L"Mutant", 0x63c366ddf9007b63ull,
            sample, 2, L"bin");
        Write(file, raw, 1024);
        std::fprintf(lightCsv, "%llu,%u,63c366ddf9007b63,-1,0,0,0,0,0,0,0,0,%u,%ls,sampled\n",
            static_cast<unsigned long long>(frame), sample, nonzero,
            file.c_str());
        for (UINT i = 0; i < 32; ++i)
        {
            float v[8]{};
            std::memcpy(v, raw + i * 32, sizeof(v));
            if (!std::isfinite(v[0]) || !std::isfinite(v[1]) ||
                !std::isfinite(v[2]) || !std::isfinite(v[4]) ||
                !std::isfinite(v[5]) || !std::isfinite(v[6])) continue;
            if (std::fabs(v[4]) + std::fabs(v[5]) + std::fabs(v[6]) < 0.0001f)
                continue;
            std::fprintf(lightCsv,
                "%llu,%u,63c366ddf9007b63,%u,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%u,%ls,light\n",
                static_cast<unsigned long long>(frame), sample, i,
                v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7],
                nonzero, file.c_str());
        }
        std::fflush(lightCsv);
        context->Unmap(copy, 0);
    }
    copy->Release();
}
} // namespace ShaderLightProbe

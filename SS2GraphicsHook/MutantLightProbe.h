#pragma once

// Opt-in capture of resources actually bound at confirmed KEX mutant draws.
// Float columns are RAW bits interpreted as floats, not identified lights.
// This probe must never drive shadow directions until a layout is validated.
#include <Windows.h>
#include <d3d11.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace MutantLightProbe
{
static bool initialized = false;
static bool enabled = false;
static bool capturing = false;
static bool finished = false;
static bool keyDown = false;
static UINT frames = 3, maxDraws = 2, maxBytes = 4096;
static UINT frameCount = 0, drawsThisFrame = 0;
static uint64_t lastFrame = UINT64_MAX;
static uint64_t lastLightingFrame = UINT64_MAX;
static UINT lightingCaptures = 0;
static uint64_t lightingDraws = 0, candidateDraws = 0;
static uint64_t uavMatches = 0, depthMatches = 0;
static uint64_t commandListFrame = UINT64_MAX;
static UINT commandListsThisFrame = 0;
static uint64_t commandListsChecked = 0, commandListsChanged = 0;
static std::wstring directory;
static FILE* output = nullptr;

static void Initialize()
{
    if (initialized) return;
    initialized = true;
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&Initialize), &self)) return;
    wchar_t modulePath[MAX_PATH]{};
    if (!GetModuleFileNameW(self, modulePath, MAX_PATH)) return;
    directory = modulePath;
    const auto slash = directory.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return;
    directory.resize(slash + 1);
    const std::wstring ini = directory + L"SS2DLSS.ini";
    enabled = GetPrivateProfileIntW(L"MutantLightProbe", L"Enabled", 0,
        ini.c_str()) != 0;
    frames = (std::max)(1u, (std::min)(30u, GetPrivateProfileIntW(
        L"MutantLightProbe", L"Frames", 3u, ini.c_str())));
    maxDraws = (std::max)(1u, (std::min)(8u, GetPrivateProfileIntW(
        L"MutantLightProbe", L"MaxDrawsPerFrame", 2u, ini.c_str())));
    maxBytes = (std::max)(64u, (std::min)(8192u, GetPrivateProfileIntW(
        L"MutantLightProbe", L"MaxBytesPerBuffer", 4096u, ini.c_str())));
}

static void Close()
{
    if (output)
    {
        std::fprintf(output,
            "# LightingStatus,draws=%llu,candidate=%llu,uav=%llu,depth=%llu,captures=%u,commandLists=%llu,changed=%llu\n",
            static_cast<unsigned long long>(lightingDraws),
            static_cast<unsigned long long>(candidateDraws),
            static_cast<unsigned long long>(uavMatches),
            static_cast<unsigned long long>(depthMatches), lightingCaptures,
            static_cast<unsigned long long>(commandListsChecked),
            static_cast<unsigned long long>(commandListsChanged));
        std::fprintf(output, "# CaptureComplete,frames=%u\n", frameCount);
        std::fclose(output);
        output = nullptr;
    }
    capturing = false;
    finished = true;
}

static bool BeginDraw(uint64_t frame)
{
    Initialize();
    if (!enabled || finished) return false;
    if (frame != lastFrame)
    {
        lastFrame = frame;
        drawsThisFrame = 0;
        const bool pressed = (GetAsyncKeyState(VK_F7) & 0x8000) != 0;
        if (!capturing && pressed && !keyDown)
        {
            const std::wstring path = directory + L"SS2MutantLightProbe.csv";
            if (_wfopen_s(&output, path.c_str(), L"wb") != 0) output = nullptr;
            if (output)
            {
                std::fprintf(output, "# F7; mutant buffers and candidate writer; command-list hashes are sampled candidate texels, not light coordinates\n");
                std::fprintf(output, "Frame,Draw,Indices,Stage,Kind,Slot,Resource,Bytes,Offset,F0,F1,F2,F3,Width,Height,Format\n");
                capturing = true;
                frameCount = 0;
            }
            else finished = true;
        }
        keyDown = pressed;
        if (capturing && ++frameCount > frames) Close();
    }
    return capturing && output && drawsThisFrame++ < maxDraws;
}

static void Buffer(ID3D11DeviceContext* context, ID3D11Device* device,
    uint64_t frame, UINT draw, UINT indices, const char* stage,
    const char* kind, UINT slot, ID3D11Buffer* source)
{
    if (!source) return;
    D3D11_BUFFER_DESC desc{};
    source->GetDesc(&desc);
    // Cap total readbacks and never try to copy nonstandard resource layouts.
    if (!desc.ByteWidth || desc.ByteWidth > 65536u)
        return;
    D3D11_BUFFER_DESC stagingDesc = desc;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    stagingDesc.MiscFlags = 0;
    stagingDesc.StructureByteStride = 0;
    ID3D11Buffer* staging = nullptr;
    if (FAILED(device->CreateBuffer(&stagingDesc, nullptr, &staging)) ||
        !staging) return;
    context->CopyResource(staging, source);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped)) &&
        mapped.pData)
    {
        const auto* bytes = static_cast<const unsigned char*>(mapped.pData);
        const UINT limit = (std::min)(desc.ByteWidth, maxBytes) & ~15u;
        for (UINT offset = 0; offset < limit; offset += 16)
        {
            float f[4]{};
            std::memcpy(f, bytes + offset, sizeof(f));
            // Values may be matrices, positions, colors, or integer bits.
            std::fprintf(output,
                "%llu,%u,%u,%s,%s,%u,%p,%u,%u,%.9g,%.9g,%.9g,%.9g,,,\n",
                static_cast<unsigned long long>(frame), draw, indices,
                stage, kind, slot, static_cast<void*>(source), desc.ByteWidth,
                offset, f[0], f[1], f[2], f[3]);
        }
        context->Unmap(staging, 0);
    }
    staging->Release();
}

static void Observe(ID3D11DeviceContext* context, uint64_t frame, UINT indices)
{
    if (!context || !BeginDraw(frame)) return;
    ID3D11Device* device = nullptr;
    context->GetDevice(&device);
    if (!device) return;
    const UINT draw = drawsThisFrame;
    for (UINT stageIndex = 0; stageIndex < 2; ++stageIndex)
    {
        const char* stage = stageIndex ? "PS" : "VS";
        ID3D11Buffer* cb[8]{};
        ID3D11ShaderResourceView* srv[16]{};
        if (stageIndex)
        {
            context->PSGetConstantBuffers(0, 8, cb);
            context->PSGetShaderResources(0, 16, srv);
        }
        else
        {
            context->VSGetConstantBuffers(0, 8, cb);
            context->VSGetShaderResources(0, 16, srv);
        }
        for (UINT slot = 0; slot < 8; ++slot)
        {
            Buffer(context, device, frame, draw, indices, stage, "CB",
                slot, cb[slot]);
            if (cb[slot]) cb[slot]->Release();
        }
        for (UINT slot = 0; slot < 16; ++slot)
        {
            if (!srv[slot]) continue;
            ID3D11Resource* resource = nullptr;
            srv[slot]->GetResource(&resource);
            ID3D11Buffer* buffer = nullptr;
            if (resource && SUCCEEDED(resource->QueryInterface(
                    __uuidof(ID3D11Buffer),
                    reinterpret_cast<void**>(&buffer))) && buffer)
            {
                Buffer(context, device, frame, draw, indices, stage,
                    "BufferSRV", slot, buffer);
                buffer->Release();
            }
            else
            {
                ID3D11Texture2D* texture = nullptr;
                if (resource && SUCCEEDED(resource->QueryInterface(
                        __uuidof(ID3D11Texture2D),
                        reinterpret_cast<void**>(&texture))) && texture)
                {
                    D3D11_TEXTURE2D_DESC desc{};
                    texture->GetDesc(&desc);
                    std::fprintf(output,
                        "%llu,%u,%u,%s,TextureSRV,%u,%p,0,0,,,,,%u,%u,%u\n",
                        static_cast<unsigned long long>(frame), draw, indices,
                        stage, slot, static_cast<void*>(resource),
                        desc.Width, desc.Height, static_cast<UINT>(desc.Format));
                    texture->Release();
                }
            }
            if (resource) resource->Release();
            srv[slot]->Release();
        }
    }
    device->Release();
    std::fflush(output);
}

// Bound candidate writer: graphics OM UAV or compute UAV. The candidate
// texture is a lighting diagnostic, not proof of a world-space light list.
static bool NeedsLightingProducer(uint64_t frame)
{
    return capturing && output && frame != lastLightingFrame &&
        lightingCaptures < frames;
}

// A small readback around three widely separated texels. This is diagnostic:
// equal hashes do not prove a command list did not write other texels.
static bool CandidateSample(ID3D11DeviceContext* context,
    ID3D11Texture2D* texture, uint64_t* hash)
{
    if (!context || !texture || !hash) return false;
    D3D11_TEXTURE2D_DESC source{};
    texture->GetDesc(&source);
    UINT bytesPerPixel = 0;
    switch (source.Format)
    {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R16G16_FLOAT: bytesPerPixel = 4; break;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R32G32_FLOAT: bytesPerPixel = 8; break;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: bytesPerPixel = 16; break;
    case DXGI_FORMAT_R8_UNORM: bytesPerPixel = 1; break;
    case DXGI_FORMAT_R16_FLOAT: bytesPerPixel = 2; break;
    default: return false;
    }
    if (source.Width < 8 || source.Height < 8 || source.SampleDesc.Count != 1 ||
        source.MipLevels != 1 || source.ArraySize != 1) return false;
    D3D11_TEXTURE2D_DESC staging = source;
    staging.Width = staging.Height = 8;
    staging.Usage = D3D11_USAGE_STAGING;
    staging.BindFlags = 0;
    staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    staging.MiscFlags = 0;
    ID3D11Device* device = nullptr;
    context->GetDevice(&device);
    if (!device) return false;
    ID3D11Texture2D* copy = nullptr;
    const HRESULT created = device->CreateTexture2D(&staging, nullptr, &copy);
    device->Release();
    if (FAILED(created) || !copy) return false;
    const UINT x[3] = {source.Width / 4, source.Width / 2, source.Width * 3 / 4};
    const UINT y[3] = {source.Height / 4, source.Height / 2, source.Height * 3 / 4};
    uint64_t result = 14695981039346656037ull;
    bool valid = true;
    for (UINT tile = 0; tile < 3; ++tile)
    {
        const UINT left = (std::min)(x[tile], source.Width - 8);
        const UINT top = (std::min)(y[tile], source.Height - 8);
        const D3D11_BOX box{left, top, 0, left + 8, top + 8, 1};
        context->CopySubresourceRegion(copy, 0, 0, 0, 0, texture, 0, &box);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(copy, 0, D3D11_MAP_READ, 0, &mapped)) ||
            !mapped.pData) { valid = false; break; }
        const auto* bytes = static_cast<const unsigned char*>(mapped.pData);
        for (UINT row = 0; row < 8; ++row)
            for (UINT col = 0; col < 8 * bytesPerPixel; ++col)
                result = (result ^ bytes[row * mapped.RowPitch + col]) *
                    1099511628211ull;
        context->Unmap(copy, 0);
    }
    copy->Release();
    if (valid) *hash = result;
    return valid;
}

static bool BeginCommandList(uint64_t frame)
{
    if (!capturing || !output) return false;
    if (frame != commandListFrame)
    {
        commandListFrame = frame;
        commandListsThisFrame = 0;
    }
    // Readbacks are deliberately bounded to avoid persistent render hitches.
    return commandListsThisFrame++ < 12;
}

static void NoteCommandList(uint64_t frame, ID3D11CommandList* list,
    bool beforeValid, uint64_t before, bool afterValid, uint64_t after)
{
    if (!capturing || !output) return;
    const bool changed = beforeValid && afterValid && before != after;
    ++commandListsChecked;
    if (changed) ++commandListsChanged;
    std::fprintf(output,
        "# CommandList,frame=%llu,list=%p,beforeValid=%u,afterValid=%u,changed=%u,before=%016llx,after=%016llx\n",
        static_cast<unsigned long long>(frame), static_cast<void*>(list),
        beforeValid ? 1u : 0u, afterValid ? 1u : 0u, changed ? 1u : 0u,
        static_cast<unsigned long long>(before),
        static_cast<unsigned long long>(after));
    std::fflush(output);
}

static void NoteLightingDraw(bool candidate, bool uav, bool depth)
{
    if (!capturing || !output) return;
    ++lightingDraws;
    if (candidate) ++candidateDraws;
    if (uav) ++uavMatches;
    if (depth) ++depthMatches;
}

static void ObserveLightingProducer(ID3D11DeviceContext* context,
    uint64_t frame)
{
    if (!context || !NeedsLightingProducer(frame)) return;
    lastLightingFrame = frame;
    ++lightingCaptures;
    ID3D11Device* device = nullptr;
    context->GetDevice(&device);
    if (!device) return;
    for (UINT stageIndex = 0; stageIndex < 2; ++stageIndex)
    {
        const char* stage = stageIndex ? "CandidateCS" : "CandidatePS";
        ID3D11Buffer* cb[8]{};
        ID3D11ShaderResourceView* srv[16]{};
        if (stageIndex)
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
            Buffer(context, device, frame, 0, 0, stage, "CB", slot,
                cb[slot]);
            if (cb[slot]) cb[slot]->Release();
        }
        for (UINT slot = 0; slot < 16; ++slot)
        {
            if (!srv[slot]) continue;
            ID3D11Resource* resource = nullptr;
            srv[slot]->GetResource(&resource);
            ID3D11Buffer* buffer = nullptr;
            if (resource && SUCCEEDED(resource->QueryInterface(
                    __uuidof(ID3D11Buffer),
                    reinterpret_cast<void**>(&buffer))) && buffer)
            {
                Buffer(context, device, frame, 0, 0, stage,
                    "BufferSRV", slot, buffer);
                buffer->Release();
            }
            else
            {
                ID3D11Texture2D* texture = nullptr;
                if (resource && SUCCEEDED(resource->QueryInterface(
                        __uuidof(ID3D11Texture2D),
                        reinterpret_cast<void**>(&texture))) && texture)
                {
                    D3D11_TEXTURE2D_DESC desc{};
                    texture->GetDesc(&desc);
                    std::fprintf(output,
                        "%llu,0,0,%s,TextureSRV,%u,%p,0,0,,,,,%u,%u,%u\n",
                        static_cast<unsigned long long>(frame), stage, slot,
                        static_cast<void*>(resource), desc.Width,
                        desc.Height, static_cast<UINT>(desc.Format));
                    texture->Release();
                }
            }
            if (resource) resource->Release();
            srv[slot]->Release();
        }
    }
    device->Release();
    std::fflush(output);
}
} // namespace MutantLightProbe

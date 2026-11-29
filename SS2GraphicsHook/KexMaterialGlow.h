#pragma once
// KexMaterialGlow.h
// CPU copies of the game's material constant buffers (DarkMaterial_Params,
// bound to the model vertex shader's slot b2), so the glow mask
// (MutantScreenShadows::MarkGlow) can skip every draw whose material is
// known not to glow instead of re-drawing it.
//
// Layout (from the model shader's reflection): float3x3 UVMatrix (3
// registers, bytes 0-47), float4 Color (48), float4 Illumination (64),
// int Shade (80), ... 108 bytes in all. The model shader lights a material
// only when Shade == 1; otherwise it is drawn full-bright.
//
// Copies are taken when the game writes a constant buffer of that size
// (Map/Unmap or UpdateSubresource). A buffer created with its contents and
// never written again is unknown here, and the GPU test decides as before.
#include <Windows.h>
#include <d3d11.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace KexMaterialGlow
{
struct Copy { int32_t shade = 1; float illumination[3]{}; uint64_t frame = 0; };
struct State
{
    std::mutex mutex;
    std::unordered_map<ID3D11Resource*, Copy> copies;
    std::unordered_map<ID3D11Resource*, void*> open;   // mapped, not yet unmapped
    std::atomic<size_t> openCount{ 0 };   // lets Unmap leave without the lock
};
inline State& Get() { static State* s = new State(); return *s; }

// Material buffers are 108 bytes rounded up to the 16-byte register size.
inline bool Candidate(const D3D11_BUFFER_DESC& desc)
{
    return (desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) &&
        desc.ByteWidth >= 112 && desc.ByteWidth <= 128;
}

inline void Store(ID3D11Resource* resource, const void* data, uint64_t frame)
{
    const auto* bytes = static_cast<const unsigned char*>(data);
    Copy c;
    std::memcpy(&c.shade, bytes + 80, 4);
    std::memcpy(c.illumination, bytes + 64, 12);
    c.frame = frame;
    State& s = Get();
    if (s.copies.size() > 65536) s.copies.clear();
    s.copies[resource] = c;
}

inline void OnMap(ID3D11Resource* resource, D3D11_MAP type,
    const D3D11_MAPPED_SUBRESOURCE* mapped, const D3D11_BUFFER_DESC& desc)
{
    if (!mapped || !mapped->pData || !Candidate(desc)) return;
    if (type != D3D11_MAP_WRITE && type != D3D11_MAP_WRITE_DISCARD &&
        type != D3D11_MAP_WRITE_NO_OVERWRITE && type != D3D11_MAP_READ_WRITE)
        return;
    State& s = Get();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.open[resource] = mapped->pData;
    s.openCount.store(s.open.size(), std::memory_order_relaxed);
}

inline void OnUnmap(ID3D11Resource* resource, uint64_t frame)
{
    State& s = Get();
    if (s.openCount.load(std::memory_order_relaxed) == 0) return;
    std::lock_guard<std::mutex> lock(s.mutex);
    const auto it = s.open.find(resource);
    if (it == s.open.end()) return;
    Store(resource, it->second, frame);
    s.open.erase(it);
    s.openCount.store(s.open.size(), std::memory_order_relaxed);
}

inline void OnUpdate(ID3D11Resource* resource, const D3D11_BOX* box,
    const void* data, uint64_t frame, const D3D11_BUFFER_DESC& desc)
{
    if (!data || !Candidate(desc)) return;
    State& s = Get();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (box) { s.copies.erase(resource); return; }   // partial: unknown now
    Store(resource, data, frame);
}

// 1: the bound material glows (unlit, or Illumination luminance at or above
// threshold). 0: it does not. -1: not known (no copy of it).
// The caller's already-fetched VS b2 (not released here).
inline int Glows(ID3D11Buffer* buffer, float threshold)
{
    if (!buffer) return -1;
    int result = -1;
    {
        State& s = Get();
        std::lock_guard<std::mutex> lock(s.mutex);
        const auto it = s.copies.find(buffer);
        if (it != s.copies.end())
        {
            const Copy& c = it->second;
            const float lum = c.illumination[0] * 0.2126f +
                c.illumination[1] * 0.7152f + c.illumination[2] * 0.0722f;
            result = (c.shade != 1 || lum >= threshold) ? 1 : 0;
        }
    }
    return result;
}
inline int Glows(ID3D11DeviceContext* context, float threshold)
{
    ID3D11Buffer* buffer = nullptr;
    context->VSGetConstantBuffers(2, 1, &buffer);
    if (!buffer) return -1;
    const int result = Glows(buffer, threshold);
    buffer->Release();
    return result;
}
inline void Reset()
{
    State& s = Get();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.copies.clear();
    s.open.clear();
    s.openCount.store(0, std::memory_order_relaxed);
}
} // namespace KexMaterialGlow

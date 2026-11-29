#pragma once
// KexAnimLights.h
// The game's animated-light brightness list: the buffer the world pixel
// shader reads as `animLightBrightness` (pixel slot t3, one float each).
// For every lightmapped polygon the shader adds, per animated light it is
// lit by, that light's lightmap page times its value here (ALINDEX and
// ALCOUNT in the vertex data pick the entries), so these numbers are the
// live flicker and on/off state of the level's flickering and switchable
// lamps.
//
// The buffer is found where the game binds it (PSSetShaderResources slot 3,
// a structured buffer of 4-byte elements) and its contents are copied on
// every CPU write (Map/Unmap or UpdateSubresource). GPU copies into it are
// counted, so the log shows if the game fills it some other way.
#include <Windows.h>
#include <d3d11.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace KexAnimLights
{
struct State
{
    std::mutex mutex;
    ID3D11Resource* target = nullptr;   // held (AddRef) while tracked
    UINT bytes = 0;
    D3D11_USAGE usage = D3D11_USAGE_DEFAULT;
    UINT cpuAccess = 0;
    std::vector<float> values;          // the latest written contents
    uint64_t writtenFrame = UINT64_MAX;
    uint64_t writes = 0, maps = 0, updates = 0, partialUpdates = 0,
        copies = 0, foundFrame = 0;
    void* mapped = nullptr;             // open Map on the target
    bool fresh = false;                 // found since the last report
    ID3D11ShaderResourceView* lastView = nullptr;
};
inline State& Get() { static State* s = new State(); return *s; }

// From the PSSetShaderResources hook: the view bound at slot 3.
inline void OnBindSlot3(ID3D11ShaderResourceView* view, uint64_t frame)
{
    if (!view) return;
    State& s = Get();
    if (view == s.lastView) return;     // same binding as before: nothing new
    s.lastView = view;
    ID3D11Resource* resource = nullptr;
    view->GetResource(&resource);
    if (!resource) return;
    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    resource->GetType(&dimension);
    bool fits = false;
    D3D11_BUFFER_DESC desc{};
    if (dimension == D3D11_RESOURCE_DIMENSION_BUFFER)
    {
        static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
        fits = (desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) &&
            desc.StructureByteStride == 4 && desc.ByteWidth >= 4 &&
            desc.ByteWidth <= (1u << 20);
    }
    if (fits)
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if (s.target != resource)
        {
            if (s.target) s.target->Release();
            s.target = resource;
            s.target->AddRef();
            s.bytes = desc.ByteWidth;
            s.usage = desc.Usage;
            s.cpuAccess = desc.CPUAccessFlags;
            s.values.assign(desc.ByteWidth / 4, 0.0f);
            s.writtenFrame = UINT64_MAX;
            s.writes = s.maps = s.updates = s.partialUpdates = s.copies = 0;
            s.foundFrame = frame;
            s.fresh = true;
        }
    }
    resource->Release();
}

inline bool IsTarget(ID3D11Resource* resource)
{
    State& s = Get();
    return resource && resource == s.target;  // pointer compare only
}

inline void OnMap(ID3D11Resource* resource, D3D11_MAP type,
    const D3D11_MAPPED_SUBRESOURCE* mapped)
{
    if (!IsTarget(resource) || !mapped || !mapped->pData) return;
    if (type != D3D11_MAP_WRITE && type != D3D11_MAP_WRITE_DISCARD &&
        type != D3D11_MAP_WRITE_NO_OVERWRITE && type != D3D11_MAP_READ_WRITE)
        return;
    State& s = Get();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.mapped = mapped->pData;
}

inline void OnUnmap(ID3D11Resource* resource, uint64_t frame)
{
    if (!IsTarget(resource)) return;
    State& s = Get();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.mapped) return;
    std::memcpy(s.values.data(), s.mapped, s.values.size() * 4);
    s.mapped = nullptr;
    s.writtenFrame = frame;
    ++s.writes;
    ++s.maps;
}

inline void OnUpdate(ID3D11Resource* resource, const D3D11_BOX* box,
    const void* data, uint64_t frame)
{
    if (!IsTarget(resource) || !data) return;
    State& s = Get();
    std::lock_guard<std::mutex> lock(s.mutex);
    UINT left = 0, right = s.bytes;
    if (box) { left = (std::min)(box->left, s.bytes); right = (std::min)(box->right, s.bytes); ++s.partialUpdates; }
    if (right > left)
        std::memcpy(reinterpret_cast<unsigned char*>(s.values.data()) + left,
            data, right - left);
    s.writtenFrame = frame;
    ++s.writes;
    ++s.updates;
}

inline void OnCopy(ID3D11Resource* dst)
{
    if (!IsTarget(dst)) return;
    State& s = Get();
    std::lock_guard<std::mutex> lock(s.mutex);
    ++s.copies;
}

// A copy of the current values (empty until the buffer has been written).
inline bool Values(std::vector<float>& out, uint64_t* frame)
{
    State& s = Get();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.writtenFrame == UINT64_MAX) return false;
    out = s.values;
    if (frame) *frame = s.writtenFrame;
    return true;
}
inline void Reset()
{
    State& s = Get();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.target) { s.target->Release(); s.target = nullptr; }
    s.bytes = 0;
    s.values.clear();
    s.writtenFrame = UINT64_MAX;
    s.mapped = nullptr;
    s.fresh = false;
    s.lastView = nullptr;
}
} // namespace KexAnimLights

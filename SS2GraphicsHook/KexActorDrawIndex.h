#pragma once

// Tracks KEX's 48-byte DarkNewParams VS b1 updates. The reflected
// nDrawIndex lives at byte offset 28. This reads the CPU map before Unmap;
// normal rendering never waits for a GPU staging readback.
#include <Windows.h>
#include <d3d11.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace KexActorDrawIndex
{
struct Pending { const void* bytes = nullptr; };
struct Value
{
    uint32_t index = UINT32_MAX;
    uint64_t frame = UINT64_MAX;
    uint64_t lastUseFrame = UINT64_MAX;
};
static std::mutex mutex;
static std::unordered_map<ID3D11Resource*, Pending> pending;
static std::unordered_map<ID3D11Resource*, Value> values;
static uint64_t evictions = 0;

static void EraseValue(ID3D11Resource* resource)
{
    const auto it = values.find(resource);
    if (it != values.end())
    {
        it->first->Release();
        values.erase(it);
    }
}
static void StoreValue(ID3D11Resource* resource, uint32_t index, uint64_t frame)
{
    auto it = values.find(resource);
    if (it == values.end())
    {
        if (values.size() >= 1024)
        {
            // Keep currently bound buffers. Clearing the entire cache made
            // unchanged KEX draw-index buffers unreadable after room reloads.
            const auto oldest = (std::min_element)(values.begin(), values.end(),
                [](const auto& a, const auto& b)
                { return a.second.lastUseFrame < b.second.lastUseFrame; });
            if (oldest != values.end())
            {
                oldest->first->Release();
                values.erase(oldest);
                ++evictions;
            }
        }
        resource->AddRef(); // Pin a cached COM identity against address reuse.
    }
    values[resource] = {index, frame, frame};
}

static bool IsCandidate(ID3D11Resource* resource)
{
    ID3D11Buffer* buffer = nullptr;
    if (!resource || FAILED(resource->QueryInterface(__uuidof(ID3D11Buffer),
        reinterpret_cast<void**>(&buffer))) || !buffer) return false;
    D3D11_BUFFER_DESC desc{};
    buffer->GetDesc(&desc);
    buffer->Release();
    return desc.ByteWidth == 48u &&
        (desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) != 0;
}

static void OnMap(ID3D11Resource* resource, D3D11_MAP type,
    const D3D11_MAPPED_SUBRESOURCE* mapped)
{
    if (!mapped || !mapped->pData ||
        (type != D3D11_MAP_WRITE && type != D3D11_MAP_WRITE_DISCARD &&
         type != D3D11_MAP_WRITE_NO_OVERWRITE &&
         type != D3D11_MAP_READ_WRITE) || !IsCandidate(resource)) return;
    std::lock_guard<std::mutex> lock(mutex);
    pending[resource] = {mapped->pData};
}

static void OnUnmap(ID3D11Resource* resource, uint64_t frame)
{
    std::lock_guard<std::mutex> lock(mutex);
    const auto it = pending.find(resource);
    if (it == pending.end()) return;
    uint32_t index = UINT32_MAX;
    std::memcpy(&index,
        static_cast<const unsigned char*>(it->second.bytes) + 28,
        sizeof(index));
    StoreValue(resource, index, frame);
    pending.erase(it);
}

static void OnUpdate(ID3D11Resource* resource, const D3D11_BOX* box,
    const void* bytes, uint64_t frame)
{
    if (!IsCandidate(resource)) return;
    if (box || !bytes)
    {
        std::lock_guard<std::mutex> lock(mutex);
        EraseValue(resource);
        return;
    }
    uint32_t index = UINT32_MAX;
    std::memcpy(&index, static_cast<const unsigned char*>(bytes) + 28,
        sizeof(index));
    std::lock_guard<std::mutex> lock(mutex);
    StoreValue(resource, index, frame);
}

static void OnCopy(ID3D11Resource* dst, ID3D11Resource* src,
    const D3D11_BOX* srcBox, uint64_t frame)
{
    if (!IsCandidate(dst)) return;
    std::lock_guard<std::mutex> lock(mutex);
    const auto it = values.find(src);
    Value copy{};
    const bool known = !srcBox && it != values.end();
    if (known) copy = it->second;
    EraseValue(dst);
    if (known) StoreValue(dst, copy.index, frame);
}

enum class BoundStatus { Ready, Unbound, NoSnapshot, FutureSnapshot, BadIndex };
static BoundStatus GetBoundStatus(ID3D11DeviceContext* context, uint64_t frame,
    uint32_t* outIndex)
{
    if (!context || !outIndex) return BoundStatus::Unbound;
    ID3D11Buffer* buffer = nullptr;
    context->VSGetConstantBuffers(1, 1, &buffer);
    if (!buffer) return BoundStatus::Unbound;
    std::lock_guard<std::mutex> lock(mutex);
    const auto it = values.find(buffer);
    BoundStatus status = BoundStatus::NoSnapshot;
    if (it != values.end())
    {
        it->second.lastUseFrame = frame;
        // The KEX command table grows as a room populates. Its current
        // buffer size is checked by GetBoundLightsStatus; 16 is only the
        // shadow-map actor capacity, not the maximum command index.
        status = it->second.frame > frame ? BoundStatus::FutureSnapshot :
            BoundStatus::Ready;
        if (status == BoundStatus::Ready) *outIndex = it->second.index;
    }
    buffer->Release();
    return status;
}
static bool GetBound(ID3D11DeviceContext* context, uint64_t frame,
    uint32_t* outIndex)
{ return GetBoundStatus(context, frame, outIndex) == BoundStatus::Ready; }
static size_t CacheEntries()
{
    std::lock_guard<std::mutex> lock(mutex);
    return values.size();
}
static uint64_t CacheEvictions()
{
    std::lock_guard<std::mutex> lock(mutex);
    return evictions;
}
} // namespace KexActorDrawIndex

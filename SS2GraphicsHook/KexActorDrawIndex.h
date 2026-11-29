#pragma once

// Tracks KEX's 48-byte DarkNewParams VS b1 updates. The reflected
// nDrawIndex lives at byte offset 28; the fog terms beside it (uFogStart 16,
// uFogEnd 20, uFogEnabled 24, iFogZonePlusOne 32) are kept too, so the
// hook's shadows can leave the game's fog alone (see FogForFrame). This reads the CPU map before Unmap;
// normal rendering never waits for a GPU staging readback.
#include <Windows.h>
#include <d3d11.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace KexActorDrawIndex
{
struct Pending { const void* bytes = nullptr; };
// The game's distance fog for one draw. Its shaders do
//   final = lerp(zoneColour, surface, saturate((end - viewDepth) / (end - start)))
// with zoneColour = cellFogZones[zonePlusOne - 1] (VS t4); fog is off unless
// enabled and zonePlusOne are both non-zero.
struct Fog
{
    float start = 0.0f, end = 0.0f;
    int32_t enabled = 0, zonePlusOne = 0;
    bool On() const { return enabled != 0 && zonePlusOne > 0 && end > start; }
    bool Same(const Fog& o) const
    { return start == o.start && end == o.end && zonePlusOne == o.zonePlusOne && On() == o.On(); }
};
struct Value
{
    uint32_t index = UINT32_MAX;
    Fog fog;
    uint64_t frame = UINT64_MAX;
    uint64_t lastUseFrame = UINT64_MAX;
};
static std::mutex mutex;
static std::unordered_map<ID3D11Resource*, Pending> pending;
// Lets Unmap leave without taking the lock when no tracked map is open.
static std::atomic<size_t> pendingCount{0};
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
static Fog ReadFog(const void* data)
{
    const auto* bytes = static_cast<const unsigned char*>(data);
    Fog f;
    std::memcpy(&f.start, bytes + 16, 4);
    std::memcpy(&f.end, bytes + 20, 4);
    std::memcpy(&f.enabled, bytes + 24, 4);
    std::memcpy(&f.zonePlusOne, bytes + 32, 4);
    return f;
}
static void StoreValue(ID3D11Resource* resource, uint32_t index, uint64_t frame,
    const Fog& fog)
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
    Value v;
    v.index = index; v.fog = fog; v.frame = frame; v.lastUseFrame = frame;
    values[resource] = v;
}

static bool IsCandidateDesc(const D3D11_BUFFER_DESC& desc)
{
    return desc.ByteWidth == 48u &&
        (desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) != 0;
}

static bool IsCandidate(ID3D11Resource* resource)
{
    ID3D11Buffer* buffer = nullptr;
    if (!resource || FAILED(resource->QueryInterface(__uuidof(ID3D11Buffer),
        reinterpret_cast<void**>(&buffer))) || !buffer) return false;
    D3D11_BUFFER_DESC desc{};
    buffer->GetDesc(&desc);
    buffer->Release();
    return IsCandidateDesc(desc);
}


// Map hook entry: the caller has already described the buffer, so each
// resource is described once instead of once per tracker.
static void OnMapBuffer(ID3D11Resource* resource, D3D11_MAP type,
    const D3D11_MAPPED_SUBRESOURCE* mapped, const D3D11_BUFFER_DESC& desc)
{
    if (!mapped || !mapped->pData ||
        (type != D3D11_MAP_WRITE && type != D3D11_MAP_WRITE_DISCARD &&
         type != D3D11_MAP_WRITE_NO_OVERWRITE &&
         type != D3D11_MAP_READ_WRITE) || !IsCandidateDesc(desc)) return;
    std::lock_guard<std::mutex> lock(mutex);
    pending[resource] = {mapped->pData};
    pendingCount.store(pending.size(), std::memory_order_relaxed);
}

static void OnUnmap(ID3D11Resource* resource, uint64_t frame)
{
    if (pendingCount.load(std::memory_order_relaxed) == 0) return;
    std::lock_guard<std::mutex> lock(mutex);
    const auto it = pending.find(resource);
    if (it == pending.end()) return;
    uint32_t index = UINT32_MAX;
    std::memcpy(&index,
        static_cast<const unsigned char*>(it->second.bytes) + 28,
        sizeof(index));
    StoreValue(resource, index, frame, ReadFog(it->second.bytes));
    pending.erase(it);
    pendingCount.store(pending.size(), std::memory_order_relaxed);
}


// UpdateSubresource hook entry; the caller has already described the buffer.
static void OnUpdateBuffer(ID3D11Resource* resource, const D3D11_BOX* box,
    const void* bytes, uint64_t frame, const D3D11_BUFFER_DESC& desc)
{
    if (!IsCandidateDesc(desc)) return;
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
    StoreValue(resource, index, frame, ReadFog(bytes));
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
    if (known) StoreValue(dst, copy.index, frame, copy.fog);
}

enum class BoundStatus { Ready, Unbound, NoSnapshot, FutureSnapshot, BadIndex };
static BoundStatus GetBoundStatusForBuffer(ID3D11Buffer* buffer, uint64_t frame,
    uint32_t* outIndex)
{
    if (!buffer || !outIndex) return BoundStatus::Unbound;
    std::lock_guard<std::mutex> lock(mutex);
    const auto it = values.find(buffer);
    BoundStatus status = BoundStatus::NoSnapshot;
    if (it != values.end())
    {
        it->second.lastUseFrame = frame;
        status = it->second.frame > frame ? BoundStatus::FutureSnapshot :
            BoundStatus::Ready;
        if (status == BoundStatus::Ready) *outIndex = it->second.index;
    }
    return status;
}
static BoundStatus GetBoundStatus(ID3D11DeviceContext* context, uint64_t frame,
    uint32_t* outIndex)
{
    if (!context || !outIndex) return BoundStatus::Unbound;
    ID3D11Buffer* buffer = nullptr;
    context->VSGetConstantBuffers(1, 1, &buffer);
    if (!buffer) return BoundStatus::Unbound;
    const BoundStatus status = GetBoundStatusForBuffer(buffer, frame, outIndex);
    buffer->Release();
    return status;
}
// One lookup for the whole draw: GetBoundStatus and VoteFog merged, so the
// draw hook takes this mutex once per draw instead of twice (and the caller
// fetches VS b1 once for every tracker). `buffer` is the caller's bound
// VS b1, not released here; indexCount weighs the draw's fog vote.
// Declared below FogVotes; defined after VoteFog's helpers.
static BoundStatus SnapshotAndVote(ID3D11DeviceContext* context,
    ID3D11Buffer* buffer, uint64_t frame, UINT indexCount, uint32_t* outIndex);

// Which fog the frame's world was drawn with: each draw votes with its
// index count for the fog its DarkNewParams carries, and the fog covering
// most geometry wins. One zone per frame: rooms with a different fog colour
// seen through a doorway get the main room's (the shadow correction there is
// clamped so it can never brighten a pixel).
struct FogVotes
{
    struct Entry { Fog fog; uint64_t weight; };
    uint64_t frame = UINT64_MAX;
    Entry entries[16]{};
    UINT count = 0;
    Fog previous;                      // last frame's winner
    bool previousKnown = false;
    ID3D11ShaderResourceView* zones = nullptr;   // cellFogZones (VS t4), held
    uint64_t zonesFrame = UINT64_MAX;
};
static FogVotes fogVotes;
static Fog FogWinner(const FogVotes& v, bool* known)
{
    const FogVotes::Entry* best = nullptr;
    for (UINT i = 0; i < v.count; ++i)
        if (!best || v.entries[i].weight > best->weight) best = &v.entries[i];
    if (known) *known = best != nullptr;
    return best ? best->fog : Fog{};
}
// From the draw hook, for each world draw.
static void VoteFog(ID3D11DeviceContext* context, uint64_t frame, UINT indexCount)
{
    if (!context) return;
    ID3D11Buffer* buffer = nullptr;
    context->VSGetConstantBuffers(1, 1, &buffer);
    if (!buffer) return;
    Fog fog;
    bool found = false;
    bool needZones = false;
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto it = values.find(buffer);
        if (it != values.end()) { fog = it->second.fog; found = true; }
        FogVotes& v = fogVotes;
        if (found)
        {
            if (v.frame != frame)
            {
                if (v.frame != UINT64_MAX)
                    v.previous = FogWinner(v, &v.previousKnown);
                v.frame = frame;
                v.count = 0;
            }
            if (!fog.On()) fog = Fog{};
            UINT i = 0;
            while (i < v.count && !v.entries[i].fog.Same(fog)) ++i;
            if (i == v.count && v.count < 16)
                v.entries[v.count++] = { fog, 0 };
            if (i < v.count) v.entries[i].weight += indexCount;
            if (fog.On() && v.zonesFrame != frame)
            {
                v.zonesFrame = frame;
                needZones = true;
            }
        }
    }
    buffer->Release();
    // The game's fog-zone colours, picked up once a frame from a fogged draw.
    if (needZones)
    {
        ID3D11ShaderResourceView* srv = nullptr;
        context->VSGetShaderResources(4, 1, &srv);
        bool fits = false;
        if (srv)
        {
            D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
            srv->GetDesc(&vd);
            ID3D11Resource* res = nullptr;
            srv->GetResource(&res);
            ID3D11Buffer* zb = nullptr;
            if (res && SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Buffer),
                    reinterpret_cast<void**>(&zb))) && zb)
            {
                D3D11_BUFFER_DESC bd{};
                zb->GetDesc(&bd);
                fits = vd.ViewDimension == D3D11_SRV_DIMENSION_BUFFER &&
                    (bd.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) &&
                    bd.StructureByteStride == 16;
                zb->Release();
            }
            if (res) res->Release();
        }
        std::lock_guard<std::mutex> lock(mutex);
        if (fits && srv != fogVotes.zones)
        {
            if (fogVotes.zones) fogVotes.zones->Release();
            fogVotes.zones = srv;
            srv = nullptr;   // reference kept
        }
        if (srv) srv->Release();
    }
}
static BoundStatus SnapshotAndVote(ID3D11DeviceContext* context,
    ID3D11Buffer* buffer, uint64_t frame, UINT indexCount, uint32_t* outIndex)
{
    if (!context || !outIndex) return BoundStatus::Unbound;
    if (!buffer) return BoundStatus::Unbound;
    BoundStatus status = BoundStatus::NoSnapshot;
    Fog fog;
    bool found = false;
    bool needZones = false;
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto it = values.find(buffer);
        if (it != values.end())
        {
            it->second.lastUseFrame = frame;
            status = it->second.frame > frame ? BoundStatus::FutureSnapshot :
                BoundStatus::Ready;
            if (status == BoundStatus::Ready) *outIndex = it->second.index;
            // The draw's fog vote, under the same lock (VoteFog's body).
            fog = it->second.fog;
            found = true;
            FogVotes& v = fogVotes;
            if (v.frame != frame)
            {
                if (v.frame != UINT64_MAX)
                    v.previous = FogWinner(v, &v.previousKnown);
                v.frame = frame;
                v.count = 0;
            }
            Fog voted = fog;
            if (!voted.On()) voted = Fog{};
            UINT i = 0;
            while (i < v.count && !v.entries[i].fog.Same(voted)) ++i;
            if (i == v.count && v.count < 16)
                v.entries[v.count++] = { voted, 0 };
            if (i < v.count) v.entries[i].weight += indexCount;
            if (fog.On() && v.zonesFrame != frame)
            {
                v.zonesFrame = frame;
                needZones = true;
            }
        }
    }
    // The game's fog-zone colours, picked up once a frame from a fogged draw
    // (the tail of VoteFog, outside the lock).
    if (needZones)
    {
        ID3D11ShaderResourceView* srv = nullptr;
        context->VSGetShaderResources(4, 1, &srv);
        bool fits = false;
        if (srv)
        {
            D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
            srv->GetDesc(&vd);
            ID3D11Resource* res = nullptr;
            srv->GetResource(&res);
            ID3D11Buffer* zb = nullptr;
            if (res && SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Buffer),
                    reinterpret_cast<void**>(&zb))) && zb)
            {
                D3D11_BUFFER_DESC bd{};
                zb->GetDesc(&bd);
                fits = vd.ViewDimension == D3D11_SRV_DIMENSION_BUFFER &&
                    (bd.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) &&
                    bd.StructureByteStride == 16;
                zb->Release();
            }
            if (res) res->Release();
        }
        std::lock_guard<std::mutex> lock(mutex);
        if (fits && srv != fogVotes.zones)
        {
            if (fogVotes.zones) fogVotes.zones->Release();
            fogVotes.zones = srv;
            srv = nullptr;   // reference kept
        }
        if (srv) srv->Release();
    }
    return status;
}
// The fog this frame's world was drawn with (or last frame's), and the
// game's zone-colour buffer. False: no fog, or not known.
static bool FogForFrame(uint64_t frame, Fog* out, ID3D11ShaderResourceView** zones)
{
    std::lock_guard<std::mutex> lock(mutex);
    const FogVotes& v = fogVotes;
    bool known = false;
    Fog fog;
    if (v.frame == frame) fog = FogWinner(v, &known);
    else if (v.frame + 1 == frame) fog = FogWinner(v, &known);
    if (!known && v.previousKnown && v.frame == frame) { fog = v.previous; known = true; }
    if (!known || !fog.On() || !v.zones) return false;
    *out = fog;
    *zones = v.zones;
    return true;
}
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
static void Reset()
{
    std::lock_guard<std::mutex> lock(mutex);
    for (auto& entry : values)
        if (entry.first) entry.first->Release();
    values.clear();
    pending.clear();
    pendingCount.store(0, std::memory_order_relaxed);
    if (fogVotes.zones) { fogVotes.zones->Release(); fogVotes.zones = nullptr; }
    fogVotes = FogVotes{};
}
} // namespace KexActorDrawIndex

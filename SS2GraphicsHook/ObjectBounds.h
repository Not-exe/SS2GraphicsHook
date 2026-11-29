#pragma once
// Model-space bounding spheres for world objects, read from their own mesh.
//
// The engine gives an object's draw only its origin, which may sit at the
// model's base or anywhere else, and says nothing about its size. The
// screen-space item shadows need the real extent: a fixed sphere around the
// origin cut the shadow of a tall pole and treated the flat faces of a
// vending machine as walls. The first time a mesh range is drawn, the
// indices it uses are copied to a CPU-readable buffer; a few frames later
// (never waiting on the GPU) they give the range of vertices it uses, and
// only those vertices are copied and read in turn. The bounds are kept for
// as long as the game runs. (Copying whole buffers stalled the frame while
// walking into new areas, where many meshes are met at once.) Positions are assumed to be three floats
// at the start of each vertex; implausible results are discarded.
// Render thread only.
#include <d3d11.h>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <unordered_map>
#include <vector>

namespace ObjectBounds
{
struct Key
{
    const void* vb = nullptr;
    const void* ib = nullptr;
    UINT vbBytes = 0, ibBytes = 0, stride = 0, vbOffset = 0, ibOffset = 0;
    UINT start = 0, count = 0;
    INT base = 0;
    UINT indexBytes = 2;
    bool operator==(const Key& o) const
    {
        return vb == o.vb && ib == o.ib && vbBytes == o.vbBytes &&
            ibBytes == o.ibBytes && stride == o.stride && vbOffset == o.vbOffset &&
            ibOffset == o.ibOffset && start == o.start && count == o.count &&
            base == o.base && indexBytes == o.indexBytes;
    }
};
struct KeyHash
{
    size_t operator()(const Key& k) const
    {
        uint64_t h = 1469598103934665603ull;
        const auto mix = [&](uint64_t v) { h ^= v; h *= 1099511628211ull; };
        mix(reinterpret_cast<uintptr_t>(k.vb)); mix(reinterpret_cast<uintptr_t>(k.ib));
        mix(k.vbBytes); mix(k.ibBytes); mix(k.stride); mix(k.vbOffset);
        mix(k.ibOffset); mix(k.start); mix(k.count);
        mix(static_cast<uint32_t>(k.base)); mix(k.indexBytes);
        return static_cast<size_t>(h);
    }
};
enum State { Pending, VerticesPending, Ready, Failed };
struct Entry
{
    State state = Pending;
    float center[3]{};
    float radius = 0.0f;
    float lo[3]{}, hi[3]{}; // Model-space box.
    ID3D11Buffer* vbCopy = nullptr;
    ID3D11Buffer* ibCopy = nullptr;
    uint64_t requested = 0;
    int64_t firstVertex = 0; // Vertex index at the start of vbCopy.
    int64_t copyOffset = 0;  // Bytes before that vertex in vbCopy.
    ID3D11Buffer* vbSource = nullptr; // Held until its range is copied.
    std::vector<uint32_t> indices;
};
static std::unordered_map<Key, Entry, KeyHash> entries;
static ID3D11Device* device = nullptr;
static uint64_t budgetFrame = UINT64_MAX;
static UINT requestsThisFrame = 0;
static UINT pendingCount = 0;
// Meshes larger than this are level geometry or shared batches, not objects.
static constexpr UINT kMaxVertexBytes = 2u * 1024u * 1024u;
static constexpr UINT kMaxIndexBytes = 1024u * 1024u;
static constexpr UINT kRequestsPerFrame = 4;

static void Release(Entry& e)
{
    if (e.vbCopy) { e.vbCopy->Release(); e.vbCopy = nullptr; }
    if (e.ibCopy) { e.ibCopy->Release(); e.ibCopy = nullptr; }
    if (e.vbSource) { e.vbSource->Release(); e.vbSource = nullptr; }
}
static void Clear()
{
    for (auto& item : entries) Release(item.second);
    entries.clear();
    pendingCount = 0;
}
static void Reset()
{
    Clear();
    if (device) { device->Release(); device = nullptr; }
    budgetFrame = UINT64_MAX;
    requestsThisFrame = 0;
}
// A CPU-readable copy of bytes [first, first + bytes) of source.
static ID3D11Buffer* StagingCopy(ID3D11DeviceContext* context, ID3D11Buffer* source,
    UINT first, UINT bytes)
{
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = (bytes + 15u) & ~15u;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Buffer* copy = nullptr;
    if (FAILED(device->CreateBuffer(&desc, nullptr, &copy)) || !copy) return nullptr;
    D3D11_BOX box{};
    box.left = first; box.right = first + bytes; box.bottom = box.back = 1;
    context->CopySubresourceRegion(copy, 0, 0, 0, 0, source, 0, &box);
    return copy;
}
static uint32_t IndexAt(const unsigned char* indices, UINT i, UINT indexBytes)
{
    if (indexBytes == 2)
    { uint16_t index16 = 0; std::memcpy(&index16, indices + size_t(i) * 2, 2); return index16; }
    uint32_t index = 0;
    std::memcpy(&index, indices + size_t(i) * 4, 4);
    return index;
}
// Reads finished copies. Cheap when nothing is waiting.
static void Resolve(ID3D11DeviceContext* context, uint64_t frame)
{
    if (!pendingCount || !context) return;
    for (auto& item : entries)
    {
        Entry& e = item.second;
        if ((e.state != Pending && e.state != VerticesPending) ||
            frame < e.requested + 2) continue;
        const Key& k = item.first;
        if (e.state == Pending)
        {
            // The indices: which vertices the draw uses.
            D3D11_MAPPED_SUBRESOURCE ib{};
            const HRESULT hi = context->Map(e.ibCopy, 0, D3D11_MAP_READ,
                D3D11_MAP_FLAG_DO_NOT_WAIT, &ib);
            if (hi == DXGI_ERROR_WAS_STILL_DRAWING) continue;
            uint32_t lowest = UINT32_MAX, highest = 0;
            if (SUCCEEDED(hi) && ib.pData)
            {
                const auto* indices = static_cast<const unsigned char*>(ib.pData);
                e.indices.resize(k.count);
                for (UINT i = 0; i < k.count; ++i)
                {
                    const uint32_t index = IndexAt(indices, i, k.indexBytes);
                    e.indices[i] = index;
                    lowest = (std::min)(lowest, index);
                    highest = (std::max)(highest, index);
                }
                context->Unmap(e.ibCopy, 0);
            }
            if (e.ibCopy) { e.ibCopy->Release(); e.ibCopy = nullptr; }
            const int64_t first = int64_t(k.base) + int64_t(lowest);
            const int64_t begin = int64_t(k.vbOffset) + first * int64_t(k.stride);
            const int64_t end = int64_t(k.vbOffset) +
                (int64_t(k.base) + int64_t(highest)) * int64_t(k.stride) + 12;
            if (e.vbCopy)
            {
                // A dynamic buffer was copied whole when it was drawn.
                if (lowest == UINT32_MAX) { e.state = Failed; Release(e); --pendingCount; continue; }
                e.firstVertex = 0;
                e.copyOffset = k.vbOffset;
                e.state = VerticesPending;
                continue;
            }
            ID3D11Buffer* vb = e.vbSource;
            if (lowest == UINT32_MAX || first < 0 || begin < 0 || end <= begin ||
                end > int64_t(k.vbBytes) || !vb)
            { e.state = Failed; Release(e); --pendingCount; continue; }
            e.vbCopy = StagingCopy(context, vb, UINT(begin), UINT(end - begin));
            e.vbSource->Release();
            e.vbSource = nullptr;
            if (!e.vbCopy) { e.state = Failed; --pendingCount; continue; }
            e.firstVertex = first;
            e.state = VerticesPending;
            e.requested = frame;
            continue;
        }
        D3D11_MAPPED_SUBRESOURCE vb{};
        const HRESULT hv = context->Map(e.vbCopy, 0, D3D11_MAP_READ,
            D3D11_MAP_FLAG_DO_NOT_WAIT, &vb);
        if (hv == DXGI_ERROR_WAS_STILL_DRAWING) continue;
        bool ok = SUCCEEDED(hv) && vb.pData && e.indices.size() == k.count;
        float lo[3] = { 1.0e30f, 1.0e30f, 1.0e30f };
        float hi3[3] = { -1.0e30f, -1.0e30f, -1.0e30f };
        if (ok)
        {
            D3D11_BUFFER_DESC copyDesc{};
            e.vbCopy->GetDesc(&copyDesc);
            const auto* vertices = static_cast<const unsigned char*>(vb.pData);
            for (UINT i = 0; i < k.count && ok; ++i)
            {
                const int64_t vertex = int64_t(k.base) + int64_t(e.indices[i]) -
                    e.firstVertex;
                const int64_t offset = e.copyOffset + vertex * int64_t(k.stride);
                if (vertex < 0 || offset + 12 > int64_t(copyDesc.ByteWidth))
                { ok = false; break; }
                float p[3];
                std::memcpy(p, vertices + offset, 12);
                for (int axis = 0; axis < 3; ++axis)
                {
                    if (!std::isfinite(p[axis])) { ok = false; break; }
                    if (p[axis] < lo[axis]) lo[axis] = p[axis];
                    if (p[axis] > hi3[axis]) hi3[axis] = p[axis];
                }
            }
        }
        if (SUCCEEDED(hv) && vb.pData) context->Unmap(e.vbCopy, 0);
        if (ok && k.count)
        {
            float half2 = 0.0f;
            for (int axis = 0; axis < 3; ++axis)
            {
                e.lo[axis] = lo[axis];
                e.hi[axis] = hi3[axis];
                e.center[axis] = (lo[axis] + hi3[axis]) * 0.5f;
                const float half = (hi3[axis] - lo[axis]) * 0.5f;
                half2 += half * half;
            }
            e.radius = std::sqrt(half2);
            // Not three floats of position after all, or not an object.
            ok = e.radius > 0.01f && e.radius < 500.0f;
        }
        e.state = ok ? Ready : Failed;
        Release(e);
        std::vector<uint32_t>().swap(e.indices);
        --pendingCount;
    }
}
// Model-space bounding sphere of the indexed draw bound on `context`, or
// false while it is still being read (or cannot be).
static bool Get(ID3D11DeviceContext* context, uint64_t frame,
    UINT count, UINT start, INT base, float center[3], float* radius,
    float boxLo[3] = nullptr, float boxHi[3] = nullptr)
{
    if (!context || !center || !radius || !count) return false;
    ID3D11Device* current = nullptr;
    context->GetDevice(&current);
    if (!current) return false;
    if (current != device) { Clear(); device = current; }
    current->Release(); // The device outlives its immediate context's draws.
    if (budgetFrame != frame)
    {
        budgetFrame = frame;
        requestsThisFrame = 0;
        Resolve(context, frame);
    }
    ID3D11Buffer* vb = nullptr;
    UINT stride = 0, vbOffset = 0;
    context->IAGetVertexBuffers(0, 1, &vb, &stride, &vbOffset);
    ID3D11Buffer* ib = nullptr;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT ibOffset = 0;
    context->IAGetIndexBuffer(&ib, &format, &ibOffset);
    bool found = false;
    if (vb && ib && stride >= 12 &&
        (format == DXGI_FORMAT_R16_UINT || format == DXGI_FORMAT_R32_UINT))
    {
        D3D11_BUFFER_DESC vd{}, id{};
        vb->GetDesc(&vd);
        ib->GetDesc(&id);
        Key key;
        key.vb = vb; key.ib = ib;
        key.vbBytes = vd.ByteWidth; key.ibBytes = id.ByteWidth;
        key.stride = stride; key.vbOffset = vbOffset; key.ibOffset = ibOffset;
        key.start = start; key.count = count; key.base = base;
        key.indexBytes = format == DXGI_FORMAT_R16_UINT ? 2u : 4u;
        const auto it = entries.find(key);
        if (it != entries.end())
        {
            if (it->second.state == Ready)
            {
                std::memcpy(center, it->second.center, sizeof(float) * 3);
                *radius = it->second.radius;
                if (boxLo) std::memcpy(boxLo, it->second.lo, sizeof(float) * 3);
                if (boxHi) std::memcpy(boxHi, it->second.hi, sizeof(float) * 3);
                found = true;
            }
        }
        else if (vd.ByteWidth <= kMaxVertexBytes && id.ByteWidth <= kMaxIndexBytes &&
            requestsThisFrame < kRequestsPerFrame && entries.size() < 8192)
        {
            ++requestsThisFrame;
            Entry entry;
            entry.requested = frame;
            const uint64_t first = uint64_t(ibOffset) + uint64_t(start) * key.indexBytes;
            const uint64_t bytes = uint64_t(count) * key.indexBytes;
            entry.ibCopy = first + bytes <= id.ByteWidth ?
                StagingCopy(context, ib, UINT(first), UINT(bytes)) : nullptr;
            if (entry.ibCopy)
            {
                // A dynamic buffer is rewritten every frame: its contents are
                // only right now, so it is copied whole, as before.
                if (vd.Usage == D3D11_USAGE_DYNAMIC)
                    entry.vbCopy = StagingCopy(context, vb, 0, vd.ByteWidth);
                else { entry.vbSource = vb; vb->AddRef(); }
                if (entry.vbCopy || entry.vbSource) ++pendingCount;
                else { Release(entry); entry.state = Failed; }
            }
            else { Release(entry); entry.state = Failed; }
            entries.emplace(key, std::move(entry));
        }
        else if (vd.ByteWidth > kMaxVertexBytes || id.ByteWidth > kMaxIndexBytes)
        {
            Entry entry;
            entry.state = Failed;
            entries.emplace(key, entry);
        }
    }
    if (vb) vb->Release();
    if (ib) ib->Release();
    return found;
}
} // namespace ObjectBounds

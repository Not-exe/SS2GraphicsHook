#pragma once

// CPU-side copies of the two structured buffers actually bound to the mutant
// vertex shader. Never map a GPU resource for readback during normal draws.
#include <Windows.h>
#include <d3d11.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace KexMutantDrawLights
{
struct Pending { const void* data = nullptr; UINT bytes = 0; };
struct Snapshot
{
    std::vector<unsigned char> data;
    UINT bytes = 0;
    uint64_t frame = UINT64_MAX;
    uint64_t lastUseFrame = UINT64_MAX;
};
static std::mutex mutex;
static std::unordered_map<ID3D11Resource*, Pending> pending;
// Lets Unmap leave without taking the lock when no tracked map is open.
static std::atomic<size_t> pendingCount{0};
static std::unordered_map<ID3D11Resource*, Snapshot> snapshots;
static uint64_t evictions = 0;

// Diagnostic only: counts how a few named buffers get written, to find out
// why a buffer bound to a draw has no CPU snapshot. Pointer identity only;
// no reference is held and nothing is dereferenced.
struct WatchStats
{
    ID3D11Resource* resource = nullptr;
    UINT maps = 0, unmaps = 0, updates = 0, copies = 0, erases = 0;
    UINT lastMapType = 0;
};
static WatchStats watched[6];
static WatchStats* FindWatch(ID3D11Resource* resource)
{
    if (!resource) return nullptr;
    for (auto& entry : watched)
        if (entry.resource == resource) return &entry;
    return nullptr;
}
static WatchStats* Watch(ID3D11Resource* resource)
{
    if (auto* found = FindWatch(resource)) return found;
    for (auto& entry : watched)
        if (!entry.resource) { entry.resource = resource; return &entry; }
    return nullptr;
}

static void EraseSnapshot(ID3D11Resource* resource)
{
    const auto it = snapshots.find(resource);
    if (it != snapshots.end())
    {
        it->first->Release();
        snapshots.erase(it);
    }
}
static void TrimSnapshots()
{
    if (snapshots.size() < 1024) return;
    // Evict one least recently bound buffer, never the whole room's light
    // cache at once. Bound buffers are refreshed in GetBoundPointStatus.
    const auto oldest = (std::min_element)(snapshots.begin(), snapshots.end(),
        [](const auto& a, const auto& b)
        { return a.second.lastUseFrame < b.second.lastUseFrame; });
    if (oldest != snapshots.end())
    {
        oldest->first->Release();
        snapshots.erase(oldest);
        ++evictions;
    }
}
static Snapshot& WritableSnapshot(ID3D11Resource* resource)
{
    auto it = snapshots.find(resource);
    if (it != snapshots.end()) return it->second;
    TrimSnapshots();
    resource->AddRef(); // Prevent a recycled COM address matching old bytes.
    return snapshots[resource];
}

static UINT BufferSize(ID3D11Resource* resource)
{
    if (!resource) return 0;
    // GetType instead of QueryInterface: no reference counting on draw paths.
    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    resource->GetType(&dimension);
    if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER) return 0;
    D3D11_BUFFER_DESC desc{};
    static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
    if (!(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE)) return 0;
    return desc.ByteWidth;
}
// Size rule shared by the resource-based and description-based entry points.
static UINT CandidateSizeFromDesc(const D3D11_BUFFER_DESC& desc)
{
    if (!(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE)) return 0;
    const UINT bytes = desc.ByteWidth;
    return bytes >= 32 && bytes <= 65536 &&
        (bytes % 32 == 0 || bytes % 80 == 0) ? bytes : 0;
}
static UINT CandidateBytes(UINT bytes)
{
    return bytes >= 32 && bytes <= 65536 &&
        (bytes % 32 == 0 || bytes % 80 == 0) ? bytes : 0;
}
static UINT CandidateSize(ID3D11Resource* resource)
{
    const UINT bytes = BufferSize(resource);
    // KEX stores 32-byte light records and 80-byte draw commands. Allow
    // variable array capacities, with a bounded CPU snapshot.
    // Room transitions can grow the bound light and command SRV buffers
    // beyond 4096 bytes. Keep CPU snapshots bounded while accepting the
    // observed 8192-byte light and 5120-byte command buffers.
    return bytes >= 32 && bytes <= 65536 &&
        (bytes % 32 == 0 || bytes % 80 == 0) ? bytes : 0;
}


// Map hook entry: the caller has already described the buffer, so each
// resource is described once instead of once per tracker.
static void OnMapBuffer(ID3D11Resource* resource, D3D11_MAP type,
    const D3D11_MAPPED_SUBRESOURCE* mapped, const D3D11_BUFFER_DESC& desc)
{
    if (!mapped || !mapped->pData ||
        (type != D3D11_MAP_WRITE && type != D3D11_MAP_WRITE_DISCARD &&
         type != D3D11_MAP_WRITE_NO_OVERWRITE &&
         type != D3D11_MAP_READ_WRITE)) return;
    const UINT bytes = CandidateSizeFromDesc(desc);
    if (!bytes) return;
    std::lock_guard<std::mutex> lock(mutex);
    pending[resource] = {mapped->pData, bytes};
    pendingCount.store(pending.size(), std::memory_order_relaxed);
}

static void OnUnmap(ID3D11Resource* resource, uint64_t frame)
{
    if (pendingCount.load(std::memory_order_relaxed) == 0) return;
    std::lock_guard<std::mutex> lock(mutex);
    const auto it = pending.find(resource);
    if (it == pending.end()) return;
    Snapshot& copy = WritableSnapshot(resource);
    copy.data.resize(it->second.bytes);
    std::memcpy(copy.data.data(), it->second.data, it->second.bytes);
    copy.bytes = it->second.bytes;
    copy.frame = frame;
    copy.lastUseFrame = frame;
    pending.erase(it);
    pendingCount.store(pending.size(), std::memory_order_relaxed);
}


// UpdateSubresource hook entry; the caller has already described the buffer.
static void OnUpdateBuffer(ID3D11Resource* resource, const D3D11_BOX* box,
    const void* data, uint64_t frame, const D3D11_BUFFER_DESC& desc)
{
    const UINT bytes = CandidateSizeFromDesc(desc);
    if (!bytes) return;
    std::lock_guard<std::mutex> lock(mutex);
    if (box || !data) { EraseSnapshot(resource); return; }
    Snapshot& copy = WritableSnapshot(resource);
    copy.data.resize(bytes);
    std::memcpy(copy.data.data(), data, bytes);
    copy.bytes = bytes;
    copy.frame = frame;
    copy.lastUseFrame = frame;
}

// A GPU-side copy can change a tracked buffer without Map/Unmap. Propagate a
// known complete CPU snapshot; otherwise invalidate it instead of using stale
// coordinates from the previous room.
static void OnCopy(ID3D11Resource* dst, ID3D11Resource* src,
    const D3D11_BOX* srcBox, uint64_t frame)
{
    const UINT dstBytes = dst ? CandidateSize(dst) : 0;
    if (!dstBytes) return;
    std::lock_guard<std::mutex> lock(mutex);
    const auto from = snapshots.find(src);
    Snapshot copy{};
    const bool known = !srcBox && from != snapshots.end() &&
        from->second.bytes == dstBytes;
    if (known) copy = from->second;
    EraseSnapshot(dst);
    if (known)
    {
        Snapshot& target = WritableSnapshot(dst);
        target = copy;
        target.frame = frame;
        target.lastUseFrame = frame;
    }
}

// nLightBits low 16 bits counts world-position entries. The remaining small
// vector entries have no proven world transform, so do not use them as points.
struct BindingInfo
{
    UINT lightBytes = 0, commandBytes = 0;
    UINT lightCandidate = 0, commandCandidate = 0;
};
enum class LightStatus { Unavailable, NoPosition, Point };
enum class LightFailure
{
    None, MissingView, UnexpectedBuffer, MissingSnapshot,
    FutureSnapshot, InvalidCommand, InvalidPoint
};
struct PointLight
{
    float position[3]{};
    float color[3]{};
    float brightness = 0.0f;
    // Selection only: the fixture's own power, and the distance-weighted
    // value (with any stickiness bonus) the two sources are chosen by.
    float raw = 0.0f, rank = 0.0f;
};
static LightStatus GetBoundLightsStatus(ID3D11DeviceContext* context,
    uint64_t frame, UINT drawIndex, PointLight out[2], UINT* outCount,
    LightFailure* failure = nullptr, BindingInfo* binding = nullptr,
    float* otherBrightness = nullptr, const float* rankPoint = nullptr,
    const float (*preferred)[3] = nullptr, UINT preferredCount = 0)
{
    if (otherBrightness) *otherBrightness = 0.0f;
    if (outCount) *outCount = 0;
    if (!context || !out || !outCount)
    {
        if (failure) *failure = LightFailure::InvalidCommand;
        return LightStatus::Unavailable;
    }
    ID3D11ShaderResourceView* views[2]{};
    ID3D11Resource* resources[2]{};
    context->VSGetShaderResources(0, 2, views);
    for (UINT i = 0; i < 2; ++i)
    {
        if (views[i])
        {
            views[i]->GetResource(&resources[i]);
            views[i]->Release();
        }
    }
    const UINT lightBytes = BufferSize(resources[0]);
    const UINT commandBytes = BufferSize(resources[1]);
    const UINT lightCandidate = CandidateBytes(lightBytes);
    const UINT commandCandidate = CandidateBytes(commandBytes);
    if (binding) *binding = {lightBytes, commandBytes,
        lightCandidate, commandCandidate};
    LightStatus status = LightStatus::Unavailable;
    LightFailure detail = LightFailure::MissingView;
    if (resources[0] && resources[1])
    {
        detail = LightFailure::UnexpectedBuffer;
        if (lightCandidate && commandCandidate &&
            lightBytes % 32 == 0 && commandBytes % 80 == 0 &&
            drawIndex < commandBytes / 80)
        {
            detail = LightFailure::MissingSnapshot;
            std::lock_guard<std::mutex> lock(mutex);
            const auto lights = snapshots.find(resources[0]);
            const auto commands = snapshots.find(resources[1]);
            if (lights != snapshots.end() && commands != snapshots.end())
            {
                lights->second.lastUseFrame = frame;
                commands->second.lastUseFrame = frame;
            }
            if (lights != snapshots.end() && commands != snapshots.end() &&
                lights->second.bytes == lightBytes &&
                commands->second.bytes == commandBytes)
            {
                detail = LightFailure::FutureSnapshot;
                if (lights->second.frame <= frame &&
                    commands->second.frame <= frame)
                {
                    detail = LightFailure::InvalidCommand;
                    const auto* cmd = commands->second.data.data() +
                        drawIndex * 80u;
                    uint32_t start = 0, counts = 0;
                    std::memcpy(&start, cmd + 64, 4);
                    std::memcpy(&counts, cmd + 68, 4);
                    const uint32_t points = counts & 0xffffu;
                    const uint32_t others = counts >> 16;
                    const uint32_t capacity = lightBytes / 32u;
                    if (start <= capacity && points <= capacity - start &&
                        others <= capacity - start - points)
                    {
                        status = LightStatus::NoPosition;
                        detail = LightFailure::None;
                        bool malformed = false;
                        std::array<PointLight,128> distinct{};
                        UINT distinctCount = 0;
                        for (uint32_t i = 0; i < points; ++i)
                        {
                            const auto* record = lights->second.data.data() +
                                (start + i) * 32u;
                            PointLight candidate{};
                            std::memcpy(candidate.position, record, 12);
                            std::memcpy(candidate.color, record + 16, 12);
                            bool finite = true;
                            for (UINT axis=0; axis<3; ++axis)
                                finite = finite &&
                                    std::isfinite(candidate.position[axis]) &&
                                    std::isfinite(candidate.color[axis]);
                            if (!finite) { malformed = true; continue; }
                            candidate.brightness = (std::max)(0.0f,
                                candidate.color[0] * 0.2126f +
                                candidate.color[1] * 0.7152f +
                                candidate.color[2] * 0.0722f);
                            candidate.raw = candidate.brightness;
                            // Optionally rank by what reaches a point, not
                            // by the fixture's own power. The game's model
                            // shader lights with colour x cos / distance (no
                            // radius), so rank by brightness / distance.
                            if (rankPoint)
                            {
                                float d2 = 0.0f;
                                for (UINT axis=0; axis<3; ++axis)
                                {
                                    const float d = candidate.position[axis] -
                                        rankPoint[axis];
                                    d2 += d * d;
                                }
                                candidate.brightness /=
                                    std::sqrt((std::max)(d2, 1.0f));
                            }
                            if (candidate.brightness <= 0.001f) continue;
                            candidate.rank = candidate.brightness;
                            // Hysteresis: a light chosen last time keeps its
                            // place until another clearly overtakes it.
                            for (UINT k=0; preferred && k<preferredCount; ++k)
                            {
                                float d2 = 0.0f;
                                for (UINT axis=0; axis<3; ++axis)
                                {
                                    const float d = candidate.position[axis] -
                                        preferred[k][axis];
                                    d2 += d * d;
                                }
                                if (d2 < 2.25f)
                                { candidate.rank *= 1.3f; break; }
                            }
                            // Deduplicate fixtures before selecting the
                            // two map sources and measuring remaining light.
                            bool duplicate = false;
                            for (UINT j=0; j<distinctCount; ++j)
                            {
                                const float dx = distinct[j].position[0] -
                                    candidate.position[0];
                                const float dy = distinct[j].position[1] -
                                    candidate.position[1];
                                const float dz = distinct[j].position[2] -
                                    candidate.position[2];
                                if (dx*dx + dy*dy + dz*dz < 2.25f)
                                {
                                    if (candidate.brightness >
                                        distinct[j].brightness)
                                        distinct[j] = candidate;
                                    duplicate = true;
                                    break;
                                }
                            }
                            if (!duplicate && distinctCount < distinct.size())
                                distinct[distinctCount++] = candidate;
                        }
                        float totalBrightness = 0.0f;
                        for (UINT j=0; j<distinctCount; ++j)
                        {
                            const auto& candidate = distinct[j];
                            totalBrightness += candidate.brightness;
                            if (*outCount < 2) out[(*outCount)++] = candidate;
                            else
                            {
                                const UINT weaker = out[0].rank <
                                    out[1].rank ? 0 : 1;
                                if (candidate.rank > out[weaker].rank)
                                    out[weaker] = candidate;
                            }
                        }
                        if (otherBrightness)
                        {
                            for (UINT j=0; j<*outCount; ++j)
                                totalBrightness -= out[j].brightness;
                            *otherBrightness = (std::max)(0.0f,
                                totalBrightness);
                        }
                        // Distance weighting decides which lights matter and
                        // their strength relative to each other. Rescale so
                        // the strongest keeps its original brightness: the
                        // shadow strength and thresholds downstream are
                        // tuned against unweighted values.
                        if (rankPoint && *outCount)
                        {
                            UINT top = 0;
                            if (*outCount > 1 &&
                                out[1].brightness > out[0].brightness) top = 1;
                            const float scale = out[top].brightness > 1.0e-6f ?
                                out[top].raw / out[top].brightness : 1.0f;
                            for (UINT j=0; j<*outCount; ++j)
                                out[j].brightness *= scale;
                            if (otherBrightness) *otherBrightness *= scale;
                        }
                        if (*outCount)
                            status = LightStatus::Point;
                        else if (malformed && points)
                        {
                            status = LightStatus::Unavailable;
                            detail = LightFailure::InvalidPoint;
                        }
                    }
                }
            }
        }
    }
    for (auto*& resource : resources)
        if (resource) resource->Release();
    if (failure) *failure = detail;
    return status;
}
// Locating the first-person weapon's transform.
//
// Observed bindings for the weapon draw: t1 holds 80-byte draw commands and
// t2/t3 hold 64-byte records (4x4 matrices). The record at the draw index is
// not the weapon's matrix, so the command must refer to its matrix through
// one of its fields. Rather than assume which, test every 32-bit field of
// the command as an index into each matrix buffer and accept the matrix
// whose translation lies within arm's reach of the camera, in world space or
// (for camera-relative rendering) of the origin. The caller locks onto the
// combination that worked.
struct MatrixHit
{
    bool found = false;
    UINT slot = 0;        // VS SRV slot of the matrix buffer
    int field = -2;       // -1 = draw index itself, else command word index
    UINT index = 0;       // record index used
    UINT layout = 0;      // 0 = translation in row 3, 1 = in column 3
    UINT relative = 0;    // 1 = translation is relative to the camera
    float m[16]{};
};
// World-space origin of the object being drawn: the draw command's matrix
// index (word 18) selects a row-layout 4x4 in the matrix buffer at VS t2.
static bool GetBoundMatrix(ID3D11DeviceContext* context, uint64_t frame,
    UINT drawIndex, float out[16], UINT* outIndex = nullptr)
{
    if (!context || !out) return false;
    ID3D11ShaderResourceView* views[2]{};
    ID3D11Resource* resources[2]{};
    context->VSGetShaderResources(1, 2, views);
    for (UINT i = 0; i < 2; ++i)
    {
        if (!views[i]) continue;
        views[i]->GetResource(&resources[i]);
        views[i]->Release();
    }
    bool found = false;
    if (resources[0] && resources[1])
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto commands = snapshots.find(resources[0]);
        const auto matrices = snapshots.find(resources[1]);
        if (commands != snapshots.end() && matrices != snapshots.end() &&
            commands->second.frame <= frame && matrices->second.frame <= frame &&
            commands->second.bytes % 80u == 0 &&
            matrices->second.bytes % 64u == 0 &&
            drawIndex < commands->second.bytes / 80u)
        {
            commands->second.lastUseFrame = frame;
            matrices->second.lastUseFrame = frame;
            uint32_t index = 0;
            std::memcpy(&index,
                commands->second.data.data() + drawIndex * 80u + 72u, 4);
            if (index < matrices->second.bytes / 64u)
            {
                float m[16]{};
                std::memcpy(m, matrices->second.data.data() + index * 64u, 64);
                found = std::isfinite(m[12]) && std::isfinite(m[13]) &&
                    std::isfinite(m[14]) && std::fabs(m[15] - 1.0f) < 0.01f;
                if (found)
                {
                    std::memcpy(out, m, 64);
                    if (outIndex) *outIndex = index;
                }
            }
        }
    }
    for (auto* resource : resources) if (resource) resource->Release();
    return found;
}
// The bound draw's alpha cut-off (darkMDDrawCmd_s.uAlphaRef, byte 76 of
// its command record): above zero for alpha-tested models.
static bool GetBoundAlphaRef(ID3D11DeviceContext* context, uint64_t frame,
    UINT drawIndex, float* out)
{
    if (!context || !out) return false;
    ID3D11ShaderResourceView* view = nullptr;
    context->VSGetShaderResources(1, 1, &view);
    ID3D11Resource* resource = nullptr;
    if (view) { view->GetResource(&resource); view->Release(); }
    bool found = false;
    if (resource)
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto commands = snapshots.find(resource);
        if (commands != snapshots.end() && commands->second.frame <= frame &&
            commands->second.bytes % 80u == 0 &&
            drawIndex < commands->second.bytes / 80u)
        {
            float value = 0.0f;
            std::memcpy(&value,
                commands->second.data.data() + drawIndex * 80u + 76u, 4);
            if (std::isfinite(value)) { *out = value; found = true; }
        }
        resource->Release();
    }
    return found;
}
// GetBoundAlphaRef and GetBoundMatrix merged for the draw hook: one
// VSGetShaderResources(1,2) and one lock for the whole draw. Writes the
// command's alpha cut-off when the command record is readable; returns
// whether a finite model matrix was found (outMatrix filled then).
static bool GetBoundDrawInfo(ID3D11DeviceContext* context, uint64_t frame,
    UINT drawIndex, float* outAlphaRef, float outMatrix[16])
{
    if (!context || !outMatrix) return false;
    ID3D11ShaderResourceView* views[2]{};
    ID3D11Resource* resources[2]{};
    context->VSGetShaderResources(1, 2, views);
    for (UINT i = 0; i < 2; ++i)
    {
        if (!views[i]) continue;
        views[i]->GetResource(&resources[i]);
        views[i]->Release();
    }
    bool found = false;
    if (resources[0])
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto commands = snapshots.find(resources[0]);
        const bool commandOk = commands != snapshots.end() &&
            commands->second.frame <= frame &&
            commands->second.bytes % 80u == 0 &&
            drawIndex < commands->second.bytes / 80u;
        if (commandOk)
        {
            commands->second.lastUseFrame = frame;
            if (outAlphaRef)
            {
                float value = 0.0f;
                std::memcpy(&value,
                    commands->second.data.data() + drawIndex * 80u + 76u, 4);
                if (std::isfinite(value)) *outAlphaRef = value;
            }
            const auto matrices = resources[1] ? snapshots.find(resources[1])
                : snapshots.end();
            if (matrices != snapshots.end() &&
                matrices->second.frame <= frame &&
                matrices->second.bytes % 64u == 0)
            {
                matrices->second.lastUseFrame = frame;
                uint32_t index = 0;
                std::memcpy(&index,
                    commands->second.data.data() + drawIndex * 80u + 72u, 4);
                if (index < matrices->second.bytes / 64u)
                {
                    float m[16]{};
                    std::memcpy(m, matrices->second.data.data() + index * 64u, 64);
                    found = std::isfinite(m[12]) && std::isfinite(m[13]) &&
                        std::isfinite(m[14]) && std::fabs(m[15] - 1.0f) < 0.01f;
                    if (found) std::memcpy(outMatrix, m, 64);
                }
            }
        }
    }
    for (auto* resource : resources) if (resource) resource->Release();
    return found;
}
static bool GetBoundTranslation(ID3D11DeviceContext* context, uint64_t frame,
    UINT drawIndex, float out[3])
{
    float m[16]{};
    if (!out || !GetBoundMatrix(context, frame, drawIndex, m)) return false;
    std::memcpy(out, m + 12, 12);
    return true;
}
static bool MatrixNearCamera(const float m[16], const float camera[3],
    UINT layout, UINT relative)
{
    const float t[3] = { layout == 0 ? m[12] : m[3],
        layout == 0 ? m[13] : m[7], layout == 0 ? m[14] : m[11] };
    const float w = layout == 0 ? m[15] : m[15];
    float d2 = 0.0f;
    for (int axis = 0; axis < 3; ++axis)
    {
        if (!std::isfinite(t[axis])) return false;
        const float delta = relative ? t[axis] : t[axis] - camera[axis];
        d2 += delta * delta;
    }
    // A real transform has w = 1 and a non-degenerate first axis.
    const float axisLength = m[0] * m[0] + m[1] * m[1] + m[2] * m[2];
    return std::fabs(w - 1.0f) < 0.01f && axisLength > 0.01f &&
        axisLength < 100.0f && d2 > 0.0025f && d2 < 16.0f;
}
static MatrixHit FindWeaponMatrix(ID3D11DeviceContext* context,
    uint64_t frame, UINT drawIndex, const float camera[3],
    const MatrixHit* locked, std::string* dump)
{
    MatrixHit hit{};
    if (!context || !camera) return hit;
    // Once the search has settled on the known location (matrix buffer at
    // t2, indexed by command word 18), read that one record directly rather
    // than copying every bound buffer each frame.
    if (locked && locked->found && locked->slot == 2 && locked->field == 18 &&
        locked->layout == 0 && locked->relative == 0)
    {
        UINT index = 0;
        if (GetBoundMatrix(context, frame, drawIndex, hit.m, &index) &&
            MatrixNearCamera(hit.m, camera, 0, 0))
        {
            hit.found = true; hit.slot = 2; hit.field = 18; hit.index = index;
            return hit;
        }
        hit = MatrixHit{};
        if (!dump) return hit; // The full search only adds diagnostics here.
    }
    struct Bound { UINT slot = 0, stride = 0;
        std::vector<unsigned char> data; };
    Bound bound[8];
    UINT boundCount = 0;
    ID3D11ShaderResourceView* views[8]{};
    context->VSGetShaderResources(0, 8, views);
    for (UINT slot = 0; slot < 8; ++slot)
    {
        if (!views[slot]) continue;
        ID3D11Resource* resource = nullptr;
        views[slot]->GetResource(&resource);
        views[slot]->Release();
        if (!resource) continue;
        D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
        resource->GetType(&dimension);
        if (dimension == D3D11_RESOURCE_DIMENSION_BUFFER)
        {
            D3D11_BUFFER_DESC desc{};
            static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
            std::lock_guard<std::mutex> lock(mutex);
            const auto found = snapshots.find(resource);
            if (found != snapshots.end() && desc.StructureByteStride >= 64u &&
                found->second.bytes % desc.StructureByteStride == 0)
            {
                found->second.lastUseFrame = frame;
                bound[boundCount].slot = slot;
                bound[boundCount].stride = desc.StructureByteStride;
                bound[boundCount].data = found->second.data;
                ++boundCount;
            }
        }
        resource->Release();
    }
    // The draw command: the 80-byte record at the draw index.
    uint32_t words[20]{};
    bool haveCommand = false;
    for (UINT i = 0; i < boundCount && !haveCommand; ++i)
    {
        if (bound[i].stride != 80u ||
            drawIndex >= bound[i].data.size() / 80u) continue;
        std::memcpy(words, bound[i].data.data() + drawIndex * 80u, 80);
        haveCommand = true;
    }
    const auto test = [&](const Bound& buffer, int field, UINT index)
    {
        if (index >= buffer.data.size() / buffer.stride) return false;
        float m[16]{};
        std::memcpy(m, buffer.data.data() + index * buffer.stride, 64);
        for (UINT relative = 0; relative < 2; ++relative)
        for (UINT layout = 0; layout < 2; ++layout)
        {
            if (locked && (locked->layout != layout ||
                locked->relative != relative)) continue;
            if (!MatrixNearCamera(m, camera, layout, relative)) continue;
            hit.found = true; hit.slot = buffer.slot; hit.field = field;
            hit.index = index; hit.layout = layout; hit.relative = relative;
            std::memcpy(hit.m, m, sizeof(m));
            return true;
        }
        return false;
    };
    for (UINT i = 0; i < boundCount && !hit.found; ++i)
    {
        const Bound& buffer = bound[i];
        if (locked && locked->slot != buffer.slot) continue;
        if ((!locked || locked->field == -1) &&
            test(buffer, -1, drawIndex)) break;
        if (!haveCommand || buffer.stride == 80u) continue;
        for (int field = 0; field < 20 && !hit.found; ++field)
        {
            if (locked && locked->field != field) continue;
            test(buffer, field, words[field]);
        }
    }
    if (!hit.found && dump)
    {
        // Everything needed to work the layout out by hand.
        char text[64];
        *dump += " Cmd=";
        for (int field = 0; field < 20; ++field)
        {
            std::snprintf(text, sizeof(text), "%s%08X", field ? "," : "",
                haveCommand ? words[field] : 0u);
            *dump += text;
        }
        for (UINT i = 0; i < boundCount; ++i)
        {
            const Bound& buffer = bound[i];
            if (buffer.stride == 80u) continue;
            const UINT records =
                static_cast<UINT>(buffer.data.size() / buffer.stride);
            *dump += " t" + std::to_string(buffer.slot) + "[" +
                std::to_string(records) + "] near=";
            UINT listed = 0;
            for (UINT index = 0; index < records && listed < 6; ++index)
            {
                float m[16]{};
                std::memcpy(m, buffer.data.data() + index * buffer.stride, 64);
                for (UINT variant = 0; variant < 4; ++variant)
                {
                    if (!MatrixNearCamera(m, camera, variant & 1u,
                            variant >> 1)) continue;
                    *dump += std::to_string(index) + "(v" +
                        std::to_string(variant) + ") ";
                    ++listed;
                    break;
                }
            }
            if (drawIndex < records)
            {
                float m[16]{};
                std::memcpy(m, buffer.data.data() +
                    drawIndex * buffer.stride, 64);
                *dump += "rec" + std::to_string(drawIndex) + "={";
                for (int k = 0; k < 16; ++k)
                {
                    std::snprintf(text, sizeof(text), "%s%.3f",
                        k ? "," : "", static_cast<double>(m[k]));
                    *dump += text;
                }
                *dump += "}";
            }
        }
    }
    return hit;
}
// Diagnostic text: the draw command at this index and the translation of
// every record in the 64-byte matrix buffer at VS t2 (and whether t3 differs),
// so the weapon's record can be identified from one log line.
static std::string DescribeWeaponData(ID3D11DeviceContext* context,
    UINT drawIndex)
{
    std::string text;
    if (!context) return text;
    ID3D11ShaderResourceView* views[4]{};
    context->VSGetShaderResources(0, 4, views);
    std::vector<unsigned char> data[4];
    UINT stride[4]{};
    for (UINT slot = 0; slot < 4; ++slot)
    {
        if (!views[slot]) continue;
        ID3D11Resource* resource = nullptr;
        views[slot]->GetResource(&resource);
        views[slot]->Release();
        if (!resource) continue;
        D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
        resource->GetType(&dimension);
        if (dimension == D3D11_RESOURCE_DIMENSION_BUFFER)
        {
            D3D11_BUFFER_DESC desc{};
            static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
            stride[slot] = desc.StructureByteStride;
            std::lock_guard<std::mutex> lock(mutex);
            const auto found = snapshots.find(resource);
            if (found != snapshots.end()) data[slot] = found->second.data;
        }
        resource->Release();
    }
    char buffer[96];
    if (stride[1] == 80u && drawIndex < data[1].size() / 80u)
    {
        uint32_t words[20]{};
        std::memcpy(words, data[1].data() + drawIndex * 80u, 80);
        text += " Cmd=";
        for (int field = 0; field < 20; ++field)
        {
            std::snprintf(buffer, sizeof(buffer), "%s%08X",
                field ? "," : "", words[field]);
            text += buffer;
        }
    }
    if (stride[2] == 64u)
    {
        const UINT records = static_cast<UINT>(data[2].size() / 64u);
        text += " T2=";
        for (UINT index = 0; index < records; ++index)
        {
            float m[16]{};
            std::memcpy(m, data[2].data() + index * 64u, 64);
            const float scale = std::sqrt(m[0] * m[0] + m[1] * m[1] +
                m[2] * m[2]);
            if (scale < 1.0e-6f && m[15] == 0.0f) continue; // Unused record.
            std::snprintf(buffer, sizeof(buffer),
                "%u:(%.2f,%.2f,%.2f|s%.2f|c%.2f,%.2f,%.2f) ", index,
                static_cast<double>(m[12]), static_cast<double>(m[13]),
                static_cast<double>(m[14]), static_cast<double>(scale),
                static_cast<double>(m[3]), static_cast<double>(m[7]),
                static_cast<double>(m[11]));
            text += buffer;
        }
    }
    return text;
}
// Looks through every record of a matrix buffer's latest CPU copy for the
// ones placed nearest a point: the nearest that is not exactly at the point
// (a record that has moved on), whether one sits exactly at it (a record
// left behind unchanged), and the record at one given index.
struct MatrixSearch
{
    bool available = false;
    UINT records = 0, valid = 0;
    uint64_t writtenFrame = UINT64_MAX;
    UINT movedIndex = UINT_MAX, exactIndex = UINT_MAX;
    float moved[3]{}, movedDistance = -1.0f;
    bool sameValid = false;
    float same[3]{};
};
// Diagnostic text: what the current draw has bound at the vertex stage.
static std::string DescribeVertexBindings(ID3D11DeviceContext* context)
{
    std::string text;
    if (!context) return text;
    ID3D11ShaderResourceView* views[8]{};
    context->VSGetShaderResources(0, 8, views);
    for (UINT slot = 0; slot < 8; ++slot)
    {
        if (!views[slot]) continue;
        ID3D11Resource* resource = nullptr;
        views[slot]->GetResource(&resource);
        views[slot]->Release();
        if (!resource) continue;
        D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
        resource->GetType(&dimension);
        text += " t" + std::to_string(slot) + "=";
        if (dimension == D3D11_RESOURCE_DIMENSION_BUFFER)
        {
            D3D11_BUFFER_DESC desc{};
            static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
            bool snapshot = false;
            uint64_t snapshotFrame = 0;
            {
                std::lock_guard<std::mutex> lock(mutex);
                const auto found = snapshots.find(resource);
                snapshot = found != snapshots.end();
                if (snapshot) snapshotFrame = found->second.frame;
            }
            text += "buf:" + std::to_string(desc.ByteWidth) + "/" +
                std::to_string(desc.StructureByteStride) + "/u" +
                std::to_string(static_cast<int>(desc.Usage)) +
                (snapshot ? "/snap@" + std::to_string(snapshotFrame)
                          : std::string("/nosnap"));
            // Counts since this buffer was first seen here: Map, Unmap,
            // UpdateSubresource, copy-into, snapshot erased, last Map type.
            if (const auto* watch = Watch(resource))
                text += "/w:m" + std::to_string(watch->maps) +
                    "u" + std::to_string(watch->unmaps) +
                    "p" + std::to_string(watch->updates) +
                    "c" + std::to_string(watch->copies) +
                    "e" + std::to_string(watch->erases) +
                    "t" + std::to_string(watch->lastMapType);
        }
        else text += "tex";
        resource->Release();
    }
    ID3D11Buffer* constants[6]{};
    context->VSGetConstantBuffers(0, 6, constants);
    for (UINT slot = 0; slot < 6; ++slot)
    {
        if (!constants[slot]) continue;
        D3D11_BUFFER_DESC desc{};
        constants[slot]->GetDesc(&desc);
        text += " b" + std::to_string(slot) + "=" +
            std::to_string(desc.ByteWidth);
        constants[slot]->Release();
    }
    return text;
}
// Every point light the bound draw-command buffer refers to this frame, for
// all draws, not just this one: each command's point range in the light
// buffer, each record visited once. Calls visit(position, brightness,
// record), record being the light's 32 raw bytes.
// Every directional light the frame's draw commands use: the entries after
// each command's point lights (nLightBits high 16 bits). The model shader
// lights with max(dot(N, pos.xyz), 0) * color, so pos.xyz is a direction
// (not normalised: its length scales the light). visit(direction, color,
// commandsUsingIt) once per distinct entry; returns the number of commands
// with any directional light, or -1 when the buffers are not readable.
template<class Visit>
static int ForEachFrameDirectionalLight(ID3D11DeviceContext* context,
    uint64_t frame, Visit visit)
{
    if (!context) return -1;
    ID3D11ShaderResourceView* views[2]{};
    ID3D11Resource* resources[2]{};
    context->VSGetShaderResources(0, 2, views);
    for (UINT i = 0; i < 2; ++i)
        if (views[i]) { views[i]->GetResource(&resources[i]); views[i]->Release(); }
    int commandsWith = -1;
    const UINT lightBytes = BufferSize(resources[0]);
    const UINT commandBytes = BufferSize(resources[1]);
    if (resources[0] && resources[1] && lightBytes && commandBytes &&
        lightBytes % 32 == 0 && commandBytes % 80 == 0)
    {
        std::vector<unsigned char> lightCopy, commandCopy;
        {
            std::lock_guard<std::mutex> lock(mutex);
            const auto lights = snapshots.find(resources[0]);
            const auto commands = snapshots.find(resources[1]);
            if (lights != snapshots.end() && commands != snapshots.end() &&
                lights->second.bytes == lightBytes &&
                commands->second.bytes == commandBytes &&
                lights->second.frame <= frame && commands->second.frame <= frame)
            {
                lightCopy = lights->second.data;
                commandCopy = commands->second.data;
            }
        }
        if (!lightCopy.empty() && !commandCopy.empty())
        {
            commandsWith = 0;
            const uint32_t capacity = lightBytes / 32u;
            std::vector<uint32_t> users(capacity, 0u);
            for (UINT c = 0; c < commandBytes / 80u; ++c)
            {
                const auto* cmd = commandCopy.data() + c * 80u;
                uint32_t start = 0, counts = 0;
                std::memcpy(&start, cmd + 64, 4);
                std::memcpy(&counts, cmd + 68, 4);
                const uint32_t points = counts & 0xffffu;
                const uint32_t directions = counts >> 16;
                if (!directions) continue;
                if (start > capacity || points > capacity - start ||
                    directions > capacity - start - points) continue;
                ++commandsWith;
                for (uint32_t i = start + points; i < start + points + directions; ++i)
                    ++users[i];
            }
            for (uint32_t i = 0; i < capacity; ++i)
            {
                if (!users[i]) continue;
                const auto* record = lightCopy.data() + i * 32u;
                float direction[3], color[3];
                std::memcpy(direction, record, 12);
                std::memcpy(color, record + 16, 12);
                visit(direction, color, users[i]);
            }
        }
    }
    for (auto*& resource : resources) if (resource) resource->Release();
    return commandsWith;
}
template<class Visit>
static bool ForEachFramePointLight(ID3D11DeviceContext* context,
    uint64_t frame, Visit visit)
{
    if (!context) return false;
    ID3D11ShaderResourceView* views[2]{};
    ID3D11Resource* resources[2]{};
    context->VSGetShaderResources(0, 2, views);
    for (UINT i = 0; i < 2; ++i)
        if (views[i]) { views[i]->GetResource(&resources[i]); views[i]->Release(); }
    bool done = false;
    const UINT lightBytes = BufferSize(resources[0]);
    const UINT commandBytes = BufferSize(resources[1]);
    if (resources[0] && resources[1] && lightBytes && commandBytes &&
        lightBytes % 32 == 0 && commandBytes % 80 == 0)
    {
        std::vector<unsigned char> lightCopy, commandCopy;
        {
            std::lock_guard<std::mutex> lock(mutex);
            const auto lights = snapshots.find(resources[0]);
            const auto commands = snapshots.find(resources[1]);
            if (lights != snapshots.end() && commands != snapshots.end() &&
                lights->second.bytes == lightBytes &&
                commands->second.bytes == commandBytes &&
                lights->second.frame <= frame && commands->second.frame <= frame)
            {
                lightCopy = lights->second.data;
                commandCopy = commands->second.data;
            }
        }
        if (!lightCopy.empty() && !commandCopy.empty())
        {
            const uint32_t capacity = lightBytes / 32u;
            std::vector<bool> seen(capacity, false);
            for (UINT c = 0; c < commandBytes / 80u; ++c)
            {
                const auto* cmd = commandCopy.data() + c * 80u;
                uint32_t start = 0, counts = 0;
                std::memcpy(&start, cmd + 64, 4);
                std::memcpy(&counts, cmd + 68, 4);
                const uint32_t points = counts & 0xffffu;
                if (start > capacity || points > capacity - start) continue;
                for (uint32_t i = start; i < start + points; ++i)
                {
                    if (seen[i]) continue;
                    seen[i] = true;
                    const auto* record = lightCopy.data() + i * 32u;
                    float position[3], color[3];
                    std::memcpy(position, record, 12);
                    std::memcpy(color, record + 16, 12);
                    bool finite = true;
                    for (UINT a = 0; a < 3; ++a)
                        finite = finite && std::isfinite(position[a]) &&
                            std::isfinite(color[a]);
                    if (!finite) continue;
                    const float brightness = color[0] * 0.2126f +
                        color[1] * 0.7152f + color[2] * 0.0722f;
                    if (brightness > 0.001f) visit(position, brightness, record);
                }
            }
            done = true;
        }
    }
    for (auto*& resource : resources) if (resource) resource->Release();
    return done;
}
static size_t CacheEntries()
{
    std::lock_guard<std::mutex> lock(mutex);
    return snapshots.size();
}
static uint64_t CacheEvictions()
{
    std::lock_guard<std::mutex> lock(mutex);
    return evictions;
}
static void Reset()
{
    std::lock_guard<std::mutex> lock(mutex);
    for (auto& entry : snapshots)
        if (entry.first) entry.first->Release();
    snapshots.clear();
    pending.clear();
    pendingCount.store(0, std::memory_order_relaxed);
    for (auto& entry : watched) entry = WatchStats{};
}
} // namespace KexMutantDrawLights

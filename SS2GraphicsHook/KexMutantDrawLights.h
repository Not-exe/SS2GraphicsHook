#pragma once

// CPU-side copies of the two structured buffers actually bound to the mutant
// vertex shader. Never map a GPU resource for readback during normal draws.
#include <Windows.h>
#include <d3d11.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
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
static std::unordered_map<ID3D11Resource*, Snapshot> snapshots;
static uint64_t evictions = 0;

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
    ID3D11Buffer* buffer = nullptr;
    if (!resource || FAILED(resource->QueryInterface(__uuidof(ID3D11Buffer),
        reinterpret_cast<void**>(&buffer))) || !buffer) return 0;
    D3D11_BUFFER_DESC desc{};
    buffer->GetDesc(&desc);
    buffer->Release();
    if (!(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE)) return 0;
    return desc.ByteWidth;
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

static void OnMap(ID3D11Resource* resource, D3D11_MAP type,
    const D3D11_MAPPED_SUBRESOURCE* mapped)
{
    if (!mapped || !mapped->pData ||
        (type != D3D11_MAP_WRITE && type != D3D11_MAP_WRITE_DISCARD &&
         type != D3D11_MAP_WRITE_NO_OVERWRITE &&
         type != D3D11_MAP_READ_WRITE)) return;
    const UINT bytes = CandidateSize(resource);
    if (!bytes) return;
    std::lock_guard<std::mutex> lock(mutex);
    pending[resource] = {mapped->pData, bytes};
}

static void OnUnmap(ID3D11Resource* resource, uint64_t frame)
{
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
}

static void OnUpdate(ID3D11Resource* resource, const D3D11_BOX* box,
    const void* data, uint64_t frame)
{
    const UINT bytes = CandidateSize(resource);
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
    if (!dst || CandidateSize(dst) == 0) return;
    std::lock_guard<std::mutex> lock(mutex);
    const auto from = snapshots.find(src);
    Snapshot copy{};
    const bool known = !srcBox && from != snapshots.end() &&
        from->second.bytes == CandidateSize(dst);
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
};
static LightStatus GetBoundLightsStatus(ID3D11DeviceContext* context,
    uint64_t frame, UINT drawIndex, PointLight out[2], UINT* outCount,
    LightFailure* failure = nullptr, BindingInfo* binding = nullptr,
    float* otherBrightness = nullptr)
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
    const UINT lightCandidate = CandidateSize(resources[0]);
    const UINT commandCandidate = CandidateSize(resources[1]);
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
                            if (candidate.brightness <= 0.001f) continue;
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
                                const UINT weaker = out[0].brightness <
                                    out[1].brightness ? 0 : 1;
                                if (candidate.brightness >
                                    out[weaker].brightness)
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
static LightStatus GetBoundPointStatus(ID3D11DeviceContext* context,
    uint64_t frame, UINT drawIndex, float position[3],
    LightFailure* failure = nullptr, BindingInfo* binding = nullptr)
{
    if (!position)
    {
        if (failure) *failure = LightFailure::InvalidCommand;
        return LightStatus::Unavailable;
    }
    PointLight lights[2]{};
    UINT count = 0;
    const auto result = GetBoundLightsStatus(context, frame, drawIndex,
        lights, &count, failure, binding);
    if (result == LightStatus::Point)
        std::memcpy(position, lights[0].position, sizeof(lights[0].position));
    return result;
}
static bool GetBoundPoint(ID3D11DeviceContext* context, uint64_t frame,
    UINT drawIndex, float position[3])
{ return GetBoundPointStatus(context, frame, drawIndex, position) ==
    LightStatus::Point; }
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
} // namespace KexMutantDrawLights

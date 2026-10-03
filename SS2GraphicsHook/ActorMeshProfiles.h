#pragma once

// Opt-in, verified draw signatures for additional actor shadow casters.
// This table describes mesh families, not permanent engine actor IDs. The
// shadow system assigns a distinct R8 mask ID for each frame-local instance.
#include <Windows.h>
#include <d3d11.h>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <string>

namespace ActorMeshProfiles
{
static constexpr UINT kMaxProfiles = 32;
static constexpr UINT kMaxRanges = 4;
struct Range
{
    UINT count = 0, start = 0, occurrences = 0;
    UINT drawsPerActor = 0; // 0 inherits Profile::instancesPerActor.
};
struct Profile
{
    UINT number = 0;
    UINT vertexBytes = 0, stride = 0, indexBytes = 0;
    UINT indexBits = 16, rangeCount = 0;
    UINT instancesPerActor = 1;
    INT baseVertex = 0;
    Range ranges[kMaxRanges]{};
};
static Profile profiles[kMaxProfiles]{};
static UINT profileCount = 0;
static uint64_t currentFrame = UINT64_MAX;
static bool loaded = false;

static void Load(const std::wstring& path)
{
    if (loaded) return;
    loaded = true;
    for (UINT number = 1; number <= kMaxProfiles; ++number)
    {
        wchar_t section[32]{};
        swprintf_s(section, _countof(section), L"ActorProfile%02u", number);
        if (GetPrivateProfileIntW(section, L"Enabled", 0, path.c_str()) != 1)
            continue;
        Profile p{};
        p.number = number;
        p.vertexBytes = GetPrivateProfileIntW(
            section, L"VertexBytes", 0, path.c_str());
        p.stride = GetPrivateProfileIntW(
            section, L"VertexStride", 0, path.c_str());
        p.indexBytes = GetPrivateProfileIntW(
            section, L"IndexBytes", 0, path.c_str());
        p.indexBits = GetPrivateProfileIntW(
            section, L"IndexBits", 16, path.c_str());
        p.baseVertex = static_cast<INT>(GetPrivateProfileIntW(
            section, L"BaseVertex", 0, path.c_str()));
        p.rangeCount = GetPrivateProfileIntW(
            section, L"RangeCount", 0, path.c_str());
        p.instancesPerActor = GetPrivateProfileIntW(
            section, L"InstancesPerActor", 1, path.c_str());
        if (!p.vertexBytes || !p.stride || !p.indexBytes ||
            (p.indexBits != 16 && p.indexBits != 32) ||
            !p.rangeCount || p.rangeCount > kMaxRanges ||
            !p.instancesPerActor || p.instancesPerActor > 255) continue;
        bool valid = true;
        for (UINT i = 0; i < p.rangeCount; ++i)
        {
            wchar_t key[32]{};
            swprintf_s(key, _countof(key), L"Range%uCount", i + 1);
            p.ranges[i].count = GetPrivateProfileIntW(
                section, key, 0, path.c_str());
            swprintf_s(key, _countof(key), L"Range%uStart", i + 1);
            p.ranges[i].start = GetPrivateProfileIntW(
                section, key, UINT_MAX, path.c_str());
            swprintf_s(key, _countof(key), L"Range%uDrawsPerActor", i + 1);
            p.ranges[i].drawsPerActor = GetPrivateProfileIntW(
                section, key, 0, path.c_str());
            const UINT totalIndices = p.indexBytes / (p.indexBits / 8);
            if (!p.ranges[i].count || p.ranges[i].count > 300000 ||
                p.ranges[i].count % 3 ||
                p.ranges[i].drawsPerActor > 255 ||
                p.ranges[i].start > totalIndices ||
                p.ranges[i].count > totalIndices - p.ranges[i].start)
                valid = false;
            for (UINT earlier = 0; earlier < i; ++earlier)
                if (p.ranges[earlier].count == p.ranges[i].count &&
                    p.ranges[earlier].start == p.ranges[i].start)
                    valid = false;
        }
        if (valid) profiles[profileCount++] = p;
    }
}

static UINT Count() { return profileCount; }

// Read buffer descriptors only when the draw range matches a configured
// profile. Normally occurrence N of every material range shares a key.
// InstancesPerActor groups consecutive occurrences within each range before
// matching that group across ranges. RangeNDrawsPerActor overrides the count
// for a specific material range (e.g. five body draws, one weapon draw).
// Verify the order and association with isolation before enabling a profile.
static bool Match(ID3D11DeviceContext* context, uint64_t frame,
    UINT count, UINT start, INT baseVertex,
    uint64_t& outKey, UINT& outProfile)
{
    if (!context || !profileCount) return false;
    if (currentFrame != frame)
    {
        currentFrame = frame;
        for (UINT i = 0; i < profileCount; ++i)
            for (auto& range : profiles[i].ranges)
                range.occurrences = 0;
    }
    for (UINT i = 0; i < profileCount; ++i)
    {
        Profile& p = profiles[i];
        if (baseVertex != p.baseVertex) continue;
        for (UINT range = 0; range < p.rangeCount; ++range)
        {
            if (p.ranges[range].count != count ||
                p.ranges[range].start != start) continue;
            ID3D11Buffer* vb = nullptr;
            UINT stride = 0, vbOffset = 0;
            context->IAGetVertexBuffers(0, 1, &vb, &stride, &vbOffset);
            ID3D11Buffer* ib = nullptr;
            DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
            UINT ibOffset = 0;
            context->IAGetIndexBuffer(&ib, &format, &ibOffset);
            D3D11_BUFFER_DESC vbDesc{}, ibDesc{};
            if (vb) vb->GetDesc(&vbDesc);
            if (ib) ib->GetDesc(&ibDesc);
            const bool matched = vb && ib && vbOffset == 0 &&
                ibOffset == 0 && vbDesc.ByteWidth == p.vertexBytes &&
                stride == p.stride && ibDesc.ByteWidth == p.indexBytes &&
                format == (p.indexBits == 16 ? DXGI_FORMAT_R16_UINT :
                    DXGI_FORMAT_R32_UINT);
            if (vb) vb->Release();
            if (ib) ib->Release();
            if (!matched) continue;
            const UINT instance = p.ranges[range].occurrences++;
            if (instance >= 255) return false;
            outProfile = p.number;
            const UINT drawsPerActor = p.ranges[range].drawsPerActor ?
                p.ranges[range].drawsPerActor : p.instancesPerActor;
            const UINT actorSlot = instance / drawsPerActor;
            outKey = ((0x50524600ull | p.number) << 32) |
                (actorSlot + 1u);
            return true;
        }
    }
    return false;
}
} // namespace ActorMeshProfiles

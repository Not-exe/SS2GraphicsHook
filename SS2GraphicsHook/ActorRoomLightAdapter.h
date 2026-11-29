#pragma once
#include "MutantScreenShadows.h"
#include "KexActorDrawIndex.h"
#include "KexMutantDrawLights.h"

// Call only after a successful CaptureWithActorKey or CaptureWithActorId.
// KEX's nDrawIndex is a frame-local draw-command slot, not a persistent actor ID.
namespace ActorRoomLightAdapter
{
struct AssignmentReport
{
    UINT indexStatus = 5, lightStatus = 3, lightFailure = 7;
    UINT sourceCount = 0;
    float brightness[2]{}, position[2][3]{}, otherBrightness = 0.0f;
};
struct FrameStats
{
    uint64_t frame = UINT64_MAX;
    UINT drawIndex[5]{}; // Ready, Unbound, NoSnapshot, Future, BadIndex.
    KexMutantDrawLights::BindingInfo firstMismatch{};
    UINT light[7]{};     // None, MissingView, WrongBuffer, MissingSnapshot,
                         // Future, InvalidCommand, InvalidPoint.
};
static FrameStats frameStats{};
inline FrameStats& StatsFor(uint64_t frame)
{
    if (frameStats.frame != frame)
    {
        frameStats = FrameStats{};
        frameStats.frame = frame;
    }
    return frameStats;
}
inline void RecordDrawIndex(uint64_t frame, KexActorDrawIndex::BoundStatus status)
{
    ++StatsFor(frame).drawIndex[static_cast<UINT>(status)];
}
// Rank an actor's lights by what reaches it instead of by fixture power.
// Set from the INI ([ActorShadows] LightRanking); 0 restores raw ranking.
static bool rankByDistance = true;
// The lights each actor used last, so the choice does not flip between two
// near-equal fixtures as the actor moves.
struct LightMemory
{
    uint64_t key = 0, frame = 0;
    UINT count = 0;
    float position[2][3]{};
};
static LightMemory lightMemory[48]{};
inline LightMemory* MemoryFor(uint64_t key, uint64_t frame)
{
    if (!key) return nullptr;
    LightMemory* oldest = &lightMemory[0];
    for (auto& entry : lightMemory)
    {
        if (entry.key == key)
        {
            // Stale memory belongs to whatever used this key before.
            if (frame < entry.frame || frame - entry.frame > 120)
                entry.count = 0;
            return &entry;
        }
        if (entry.frame < oldest->frame) oldest = &entry;
    }
    *oldest = LightMemory{};
    oldest->key = key;
    return oldest;
}
inline bool AssignForId(MutantScreenShadows& shadows,
    ID3D11DeviceContext* context, uint64_t frame, UINT actorId,
    AssignmentReport* report = nullptr, uint64_t memoryKey = 0)
{
    if (actorId == 0) return false;
    uint32_t drawIndex = UINT32_MAX;
    KexMutantDrawLights::PointLight sources[2]{};
    UINT sourceCount = 0;
    float otherBrightness = 0.0f;
    const auto indexStatus = KexActorDrawIndex::GetBoundStatus(
        context, frame, &drawIndex);
    if (report) report->indexStatus = static_cast<UINT>(indexStatus);
    RecordDrawIndex(frame, indexStatus);
    if (indexStatus != KexActorDrawIndex::BoundStatus::Ready)
        return shadows.HoldActorPoint(frame, actorId);
    KexMutantDrawLights::LightFailure detail{};
    KexMutantDrawLights::BindingInfo binding{};
    // The actor's world position, from the same per-draw matrix the item
    // shadows use. An untransformed record (origin) means the mesh is posed
    // some other way; rank by fixture power as before in that case.
    float center[3]{};
    bool haveCenter = rankByDistance &&
        KexMutantDrawLights::GetBoundTranslation(context, frame, drawIndex,
            center);
    if (haveCenter && std::fabs(center[0]) + std::fabs(center[1]) +
            std::fabs(center[2]) < 0.001f) haveCenter = false;
    LightMemory* memory = haveCenter ? MemoryFor(memoryKey, frame) : nullptr;
    const auto result = KexMutantDrawLights::GetBoundLightsStatus(
        context, frame, drawIndex, sources, &sourceCount, &detail,
        &binding, &otherBrightness, haveCenter ? center : nullptr,
        memory && memory->count ? memory->position : nullptr,
        memory ? memory->count : 0u);
    if (memory && result == KexMutantDrawLights::LightStatus::Point)
    {
        memory->frame = frame;
        memory->count = sourceCount < 2u ? sourceCount : 2u;
        for (UINT i = 0; i < memory->count; ++i)
            std::memcpy(memory->position[i], sources[i].position,
                sizeof(memory->position[i]));
    }
    if (report)
    {
        report->lightStatus = static_cast<UINT>(result);
        report->lightFailure = static_cast<UINT>(detail);
        report->sourceCount = sourceCount;
        report->otherBrightness = otherBrightness;
        for (UINT i = 0; i < sourceCount && i < 2; ++i)
        {
            report->brightness[i] = sources[i].brightness;
            for (UINT axis = 0; axis < 3; ++axis)
                report->position[i][axis] = sources[i].position[axis];
        }
    }
    auto& stats = StatsFor(frame);
    ++stats.light[static_cast<UINT>(detail)];
    if (detail == KexMutantDrawLights::LightFailure::UnexpectedBuffer &&
        stats.light[static_cast<UINT>(detail)] == 1)
        stats.firstMismatch = binding;
    if (result == KexMutantDrawLights::LightStatus::Point)
    {
        float positions[2][3]{};
        float brightness[2]{};
        for (UINT i=0; i<sourceCount; ++i)
        {
            for (UINT axis=0; axis<3; ++axis)
                positions[i][axis] = sources[i].position[axis];
            brightness[i] = sources[i].brightness;
        }
        return shadows.AssignActorLights(frame, actorId,
            positions, brightness, sourceCount, otherBrightness);
    }
    if (result == KexMutantDrawLights::LightStatus::NoPosition)
    {
        shadows.ClearActorPoint(frame, actorId);
        return false;
    }
    return shadows.HoldActorPoint(frame, actorId);
}
inline bool AssignForKey(MutantScreenShadows& shadows,
    ID3D11DeviceContext* context, uint64_t frame, uint64_t actorKey,
    AssignmentReport* report = nullptr)
{
    return AssignForId(shadows, context, frame,
        shadows.ActorIdForKey(frame, actorKey), report, actorKey);
}
} // namespace ActorRoomLightAdapter

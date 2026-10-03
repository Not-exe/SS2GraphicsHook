#pragma once
#include <cstdint>

// Pure timing logic. Mode 0: event only; 1: fire-key approximation; 2: test light.
class MuzzleFlashPulse
{
    std::uint64_t start_ = 0, lastKeyPulse_ = 0, lastSample_ = 0;
    bool active_ = false, wasDown_ = false, waitForRelease_ = false;
public:
    float Sample(std::uint64_t now, bool focused, bool down, unsigned mode,
        unsigned durationMs, unsigned repeatMs, std::uint64_t eventMs = 0)
    {
        const bool gap = lastSample_ != 0 && now - lastSample_ > 500;
        lastSample_ = now;
        if (!focused)
        {
            active_ = false; wasDown_ = down; waitForRelease_ = true;
            return 0.0f;
        }
        if (gap) { active_ = false; if (down) waitForRelease_ = true; }
        if (!down) waitForRelease_ = false;
        if (eventMs != 0 && eventMs <= now && now - eventMs < durationMs)
        { start_ = eventMs; active_ = true; }
        if (mode == 1 && down && !waitForRelease_ &&
            (!wasDown_ || (repeatMs != 0 && now - lastKeyPulse_ >= repeatMs)))
        { start_ = now; lastKeyPulse_ = now; active_ = true; }
        wasDown_ = down;
        if (mode == 2) return 1.0f;
        if (!active_ || durationMs == 0 || now < start_ || now - start_ >= durationMs)
        { active_ = false; return 0.0f; }
        return 1.0f - static_cast<float>(now - start_) / static_cast<float>(durationMs);
    }
};

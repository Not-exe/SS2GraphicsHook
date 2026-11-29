#pragma once
#include <algorithm>
#include <cmath>
#include <cfloat>
#include <cstdint>

namespace ss2fsr2
{
    struct Camera
    {
        float nearPlane = 0, farPlane = 0, verticalFov = 0;
        bool reversed = false, infinite = false;
    };

    // KEX row-vector projection: deviceZ = (A * viewZ + B) / (C * viewZ + D).
    // Derive the two D3D [0,1] depth endpoints; do not assume a near/far range.
    inline bool DecodeCamera(const float* p, Camera& result)
    {
        if (!p) return false;
        for (int i = 0; i != 16; ++i)
            if (!std::isfinite(p[i])) return false;
        if (std::fabs(p[11]) < 1e-6f || std::fabs(p[15]) > 1e-6f ||
            std::fabs(p[5]) < 1e-6f || std::fabs(p[3]) > 1e-6f ||
            std::fabs(p[7]) > 1e-6f) return false;
        const double a = p[10], b = p[14], c = p[11], d = p[15];
        const auto endpoint = [&](double z) {
            const double den = z * c - a;
            return std::fabs(den) < 1e-8 ? double(FLT_MAX) : std::fabs((b - z * d) / den);
        };
        const double z0 = endpoint(0), z1 = endpoint(1);
        const double nearZ = (std::min)(z0, z1), farZ = (std::max)(z0, z1);
        if (!(nearZ > 0 && nearZ < farZ && nearZ < FLT_MAX)) return false;
        result.reversed = z0 > z1;
        result.infinite = farZ >= FLT_MAX;
        // FSR uses the reversed ordering for reversed-Z contexts.
        result.nearPlane = static_cast<float>(z0);
        result.farPlane = static_cast<float>(z1);
        result.verticalFov = 2.0f * std::atan(1.0f / std::fabs(p[5]));
        return result.verticalFov > 0 && result.verticalFov < 3.14159265f;
    }

    inline bool FrameDiscontinuity(uint64_t previous, uint64_t current)
    {
        return previous == UINT64_MAX || current <= previous || current - previous > 4;
    }
}

#pragma once

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <d3d11.h>

#include <cstdint>

namespace ss2ngx
{
    enum class DLSSMode : uint32_t
    {
        DLAA = 0,
        Quality,
        Balanced,
        Performance,
        UltraPerformance,
        Native // No NGX; keep full-resolution world/shadow handoff.
    };

    struct Config
    {
        unsigned long long applicationId = 0x01337AFFull;

        uint32_t outputWidth = 2560;
        uint32_t outputHeight = 1440;

        // Kept for source compatibility with the earlier DLAA integration.
        bool useDLAA = false;

        DLSSMode mode = DLSSMode::Quality;

        bool autoExposure = true;

        // The current ContextHook produces render-resolution motion vectors.
        // Keep this enabled unless the motion-vector path is also changed.
        bool lowResolutionMotionVectors = true;

        // Legacy compatibility field. The INI Mode value is authoritative.
        bool forceQualityValidation = true;

        // NGX render preset hint: 0=Default, 10=J, 11=K, 12=L, 13=M.
        // Separate from scaling mode. Changes take effect after a restart.
        uint32_t renderPreset = 0;
    };

    inline Config DefaultConfig()
    {
        Config config{};
        return config;
    }

    // Loads SS2DLSS.ini from the hook DLL directory. Missing/invalid values
    // retain the supplied defaults and are reported in SS2GraphicsHook.log.
    Config LoadConfigFromIni(const Config& defaults = DefaultConfig());

    uint32_t GetOutputWidth();
    uint32_t GetOutputHeight();
    uint32_t GetRenderWidth();
    uint32_t GetRenderHeight();
    DLSSMode GetDLSSMode();
    const char* GetActiveModeName();

    // Logs the effective NGX state currently owned by this hook.
    // This is the authoritative state used to create/evaluate DLSS.
    void LogActiveSettings(const char* reason = nullptr);

    bool Initialize(
        ID3D11Device* device,
        ID3D11DeviceContext* immediateContext,
        const Config& config);

    bool CreateDLSSFeature();

    // Evaluate the active NGX temporal mode selected by SS2DLSS.ini.
    bool EvaluateDLAA(
        ID3D11DeviceContext* immediateContext);

    ID3D11Texture2D* GetInputTexture();
    ID3D11Texture2D* GetOutputTexture();
    ID3D11ShaderResourceView* GetOutputSRV();
    ID3D11UnorderedAccessView* GetOutputUAV();

    bool CopyOutputTo(
        ID3D11DeviceContext* context,
        ID3D11Texture2D* destination);

    bool IsInitialized();
    bool IsDLSSAvailable();
    bool IsFeatureReady();

    void Shutdown();
}

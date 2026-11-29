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

    enum class UpscalerBackend : uint32_t { DLSS, FSR2 };

    struct Config
    {
        unsigned long long applicationId = 0x01337AFFull;

        uint32_t outputWidth = 2560;
        uint32_t outputHeight = 1440;
        // Set when outputWidth/Height were taken from the game's swap chain:
        // the INI [Display] values are then only a fallback.
        bool outputFromSwapChain = false;

        // Kept for source compatibility with the earlier DLAA integration.
        bool useDLAA = false;

        DLSSMode mode = DLSSMode::Quality;

        bool autoExposure = false;

        // The current ContextHook produces render-resolution motion vectors.
        // Keep this enabled unless the motion-vector path is also changed.
        bool lowResolutionMotionVectors = true;

        // Legacy compatibility field. The INI Mode value is authoritative.
        bool forceQualityValidation = true;

        // NGX render preset hint: 0=Default, 10=J, 11=K, 12=L, 13=M.
        // Separate from scaling mode. Changes take effect after a restart.
        uint32_t renderPreset = 0;

        UpscalerBackend backend = UpscalerBackend::FSR2;
        float fsr2Sharpness = 0.2f;
        float fsr2ViewSpaceToMeters = 1.0f;
        bool fsr2ProjectionJitter = true;
        // FSR version: 3 = FSR 3.1 (Backend=FSR3), 2 = FSR 2.2 (Backend=FSR2).
        int fsrVersion = 3;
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
    UpscalerBackend GetUpscalerBackend();
    const char* GetActiveModeName();

    // Logs the effective NGX state currently owned by this hook.
    // This is the authoritative state used to create/evaluate DLSS.
    void LogActiveSettings(const char* reason = nullptr);

    bool Initialize(
        ID3D11Device* device,
        ID3D11DeviceContext* immediateContext,
        const Config& config);

    bool Resize(
        uint32_t outputWidth,
        uint32_t outputHeight);

    // Re-reads [Upscaling] / [DLSS] / [FSR2] from SS2DLSS.ini and rebuilds
    // the active upscaler live when Mode, Backend, FSR version, RenderPreset,
    // or Sharpness changed. Calls beforeRebuild (if non-null) right before
    // tearing down the old feature so ContextHook can flush and release
    // render-resolution targets. Returns true if a rebuild occurred.
    bool ReloadUpscalingConfig(void (*beforeRebuild)() = nullptr);

    bool CreateDLSSFeature();

    // Evaluate the selected DLSS/FSR2 temporal backend; compatibility name.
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
    // Compatibility name: reports availability of the selected backend.
    bool IsDLSSAvailable();
    bool IsFeatureReady();


    void Shutdown();
}

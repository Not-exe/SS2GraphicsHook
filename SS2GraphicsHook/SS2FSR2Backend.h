#pragma once
#include <d3d11.h>
#include <cstdint>
#include <string>

// Called only by the bridge on the rendering thread. The existing ss2ngx API
// stays source-compatible with ContextHook, including viewmodel separation.
namespace ss2fsr2
{
    struct Settings
    {
        float sharpness = 0.2f;
        float viewSpaceToMeters = 1.0f;
        bool autoExposure = true;
        // 3 = FSR 3.1 (falls back to 2.2 if it cannot run), 2 = FSR 2.2.
        int version = 3;
        // Where compiled FSR 3.1 shaders are kept (SS2ShaderCache).
        std::wstring shaderCacheDirectory;
        // Receives one-line status messages (render thread).
        void (*log)(const char*) = nullptr;
    };
    bool Initialize(ID3D11Device*, uint32_t renderWidth, uint32_t renderHeight,
        uint32_t outputWidth, uint32_t outputHeight, const Settings&);
    void Shutdown();
    bool Dispatch(ID3D11DeviceContext* immediate, ID3D11Texture2D* color,
        ID3D11Texture2D* depth, ID3D11Texture2D* motion, ID3D11Texture2D* output,
        const float* projection, const float* cameraPosition, const float* view,
        float jitterX, float jitterY, bool reset,
        // Optional R8 render-size mask: 1 = trust the current frame (the
        // first-person weapon and where it just was). May be null.
        ID3D11Texture2D* reactive = nullptr);
    // Produces a usable image when temporal inputs are unavailable. Never
    // reported as an FSR dispatch in diagnostics.
    bool SpatialFallback(ID3D11DeviceContext*, ID3D11Texture2D* color,
        ID3D11Texture2D* output);
    const char* Error();
    bool LastDispatchWasTemporal();
    // 3 when FSR 3.1 made the last temporal frame, 2 for FSR 2.2.
    int ActiveVersion();
}

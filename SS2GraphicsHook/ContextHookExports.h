#pragma once

#include <cstdint>
#include <d3d11.h>

// Borrowed pointers. Do not Release() them.
// Lifetime is owned by ContextHook.cpp and the game device.

ID3D11Texture2D* GetWorldDepthTexture();
ID3D11ShaderResourceView* GetWorldDepthSRV();

ID3D11Texture2D* GetWorldSceneColorTexture();
ID3D11ShaderResourceView* GetWorldSceneColorSRV();

ID3D11Texture2D* GetGeneratedCameraMotionTexture();
ID3D11ShaderResourceView* GetGeneratedCameraMotionSRV();

bool GetCurrentWorldCameraState(
    float outProjection[16],
    float outView[16],
    float outCameraPos[3],
    uint64_t* outFrame);

bool GetPreviousWorldCameraState(
    float outProjection[16],
    float outView[16],
    float outCameraPos[3],
    uint64_t* outFrame);

// Current per-frame projection jitter.
// Returned in DLSS render-resolution pixel units for NGX InJitterOffsetX/Y.
bool GetCurrentWorldJitter(
    float* outJitterX,
    float* outJitterY,
    uint64_t* outFrame);

// Active DLSS render-resolution world resources.
// Borrowed pointers owned by ContextHook.cpp. Do not Release().
ID3D11Texture2D* GetDLSSWorldColorTexture();
ID3D11Texture2D* GetDLSSWorldDepthTexture();

// Render-size R8 mask of where the first-person weapon is and just was, for
// the upscaler to favour the current frame there (DLSS bias-current-colour,
// FSR 2 reactive). Null when there is none this frame.
ID3D11Texture2D* GetUpscalerReactiveMask();

// The swap chain's back buffer, registered at every Present.
void RegisterSwapchainBuffer(ID3D11Texture2D* buffer);

// The hook's work at Present (settings menu, debanding, resolution check).
void ContextHookOnPresent(IDXGISwapChain* chain,uint64_t nextFrame);


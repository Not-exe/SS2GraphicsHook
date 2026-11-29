#pragma once

#include <d3d11.h>
#include <dxgi.h>
#include <cstdint>

void HookDeviceContext(ID3D11DeviceContext* context);
void ContextHookSetFrame(uint64_t frame);
// At every Present: repairs the Draw-family hooks and generates camera motion.
void ContextHookPresentMaintenance(ID3D11Device* device);
// Lifecycle hooks for in-game resolution/display/device changes.
void ContextHookOnBeforeResize(IDXGISwapChain* swapChain);
void ContextHookOnAfterResize(IDXGISwapChain* swapChain, UINT width, UINT height);
void ContextHookOnDeviceChanging(ID3D11Device* newDevice);

// Hitch probe ([Logging] HitchLog=1) timing for hooks in other files.
// Begin returns 0 while the probe is off; pass its value to End.
enum ContextHookHitchScope
{
    ContextHookHitchPresent = 0,
    ContextHookHitchCreateShader = 1,
    ContextHookHitchCreateTexture = 2,
    ContextHookHitchPresentWork = 3,
    ContextHookHitchCreateOther = 4
};
// Called by the device hook for every game vertex/pixel shader created
// ([Logging] DumpLightShaders: writes the light-reading ones to disk).
void ContextHookOnShaderCreated(const void* code, size_t length, bool pixel);
// Every game vertex shader once created (output signature bookkeeping).
void ContextHookOnVertexShaderCreated(ID3D11VertexShader* shader,
    const void* code, size_t length);
// Every game pixel shader once created (tracks level world-rep shaders).
void ContextHookOnPixelShaderCreated(ID3D11PixelShader* shader,
    const void* code, size_t length);
// Before a game pixel shader is created: for the level (world-rep) shader,
// a rebuilt one with smoother light-map filtering ([Lightmaps] Filter). On
// true *replacement holds the code to create instead (Release it after).
bool ContextHookReplacePixelShader(ID3D11Device* device, const void* code,
    size_t length, ID3DBlob** replacement);
long long ContextHookHitchBegin();
void ContextHookHitchEnd(int scope, long long start);

// [Display] FrameLimit in frames per second, or 0 when off.
float ContextHookFrameLimit();
// [Display] VSync: 0 = automatic, 1 = on, 2 = off.
int ContextHookVSync();
// [Display] VRR (G-Sync/FreeSync): flip-model swap chain, read at creation.
bool ContextHookVrrRequested();

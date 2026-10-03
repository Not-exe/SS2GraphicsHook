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

bool IsWorldFrameReadyForStreamline();

// Current per-frame projection jitter.
// Returned in DLSS render-resolution pixel units for NGX InJitterOffsetX/Y.
bool GetCurrentWorldJitter(
    float* outJitterX,
    float* outJitterY,
    uint64_t* outFrame);


// Active DLSS render-resolution world resources.
// Borrowed pointers owned by ContextHook.cpp. Do not Release().
ID3D11Texture2D* GetDLSSWorldColorTexture();
ID3D11ShaderResourceView* GetDLSSWorldColorSRV();
ID3D11Texture2D* GetDLSSWorldDepthTexture();
ID3D11ShaderResourceView* GetDLSSWorldDepthSRV();

// R8_UINT mask produced by the mutant shadow capture: 0 means no confirmed
// actor, and N+1 represents KEX DarkNewParams.nDrawIndex N. Borrowed pointer;
// valid only for the returned world frame and until device reset/resize.
ID3D11ShaderResourceView* GetMutantActorIdSRV(uint64_t* outFrame);


// Registers the exact swap-chain buffer, owning a separate COM reference internally.
void PresentTraceRegisterSwapchainBuffer(ID3D11Texture2D* buffer, uint64_t present);

// Read-only V12 manual F9 post-draw capture: called before frame counter updates at Present.
void ContextHookV11OnPresent(IDXGISwapChain* chain,uint64_t nextFrame);

// Optional hybrid dynamic shadow caster adapter. Call on the render thread
// each world frame before the world->post handoff. The VB must contain posed
// float3 POSITION at byte 0; world is a row-major row-vector matrix. The
// hook AddRefs the buffers until the next frame. Do not submit static meshes
// or the first-person weapon. Submission alone does not identify actors.
extern "C" __declspec(dllexport) BOOL STDMETHODCALLTYPE SS2HybridSubmitCaster(
    ID3D11Buffer* posedVertices, UINT stride, UINT vertexOffset,
    ID3D11Buffer* indices, DXGI_FORMAT indexFormat,
    UINT indexCount, UINT startIndex, INT baseVertex,
    const float world[16]);

// Optional engine-side bridge. Call on the render thread during each world
// frame, before the world->post handoff. Forward at most eight world-space
// lights selected by the engine for visible dynamic actors. lightId must stay
// stable for the lifetime of a fixture. position uses the same world units
// and handedness as GetCurrentWorldCameraState. brightness is positive and
// range is a finite positive radius in world units. Repeated IDs update the
// light within the current frame. An absent feed retains the fixed direction
// fallback in [MutantShadows]. No engine address or layout is assumed here.
extern "C" __declspec(dllexport) BOOL STDMETHODCALLTYPE SS2ShadowSubmitWorldLight(
    uint32_t lightId, const float position[3], float brightness, float range);

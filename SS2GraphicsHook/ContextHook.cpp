// ContextHook.cpp
// System Shock 2: 25th Anniversary Remaster (KEX engine) graphics hook.
//
// Hooks ID3D11DeviceContext to render the game's world at the upscaler's
// render size, add the hook's effects to it, and hand it to DLSS / FSR 2
// before the game's own post-processing and HUD.
//
// This file holds the D3D11 hooks and the frame flow. Everything else is in
// ContextHook/*.inl, included below in dependency order as one translation
// unit (they share the file-static state):
//
//   Core         Common, HookTypes, StallSampler, Profiling, WorldResources,
//                RenderSizeWorld, Camera, CameraMotion, Shaders
//   Game passes  NativeDepth, NativeScreenPhase, Viewmodel,
//                NativeDepthReplay, Bloom
//   Features     CharacterShadows, CreatureCapture, ItemShadows, WorldObservers,
//                GlobalIllumination (experimental), MuzzleFlash, MotionBlur,
//                Translucency, Smoke, Water, Volumetric (experimental),
//                Present
//
// A frame, in the order the game drives it:
//   1. World draws (HookDrawIndexed and friends) go to the render-size
//      targets; the weapon gets its own layer; effects observe the draws
//      they need (characters, props, rooms, lights, water, smoke, fog).
//   2. KEX's SSAO and screen-space lighting run at output resolution
//      (NativeScreenPhase) on depth replayed or rebuilt at that size.
//   3. When the game's post-processing first reads the world color
//      (HookPSSetShaderResources), the world->post handoff runs: motion
//      vectors, then RunWorldPasses (fog lift, character shadows, GI, item
//      shadows, muzzle flash, fog restore, water, smoke, volumetric light,
//      motion blur), then the upscaler, then the weapon layer.
//   4. Bloom is kept in step with the upscaled world; debanding and the
//      settings menu run at Present.
//
// The D3D11 runtime restores the Draw-family vtable entries now and then, so
// they are re-patched at every Present (ContextHookPresentMaintenance).

#include "ContextHook.h"
#include <d3d11_4.h>
#include <unordered_map>
#include "DeviceHook.h"
#include "HookLogConfig.h"
#include "SS2NGXDLSSBridge.h"
#include "MutantScreenShadows.h"
#include "ActorRoomLightAdapter.h"

#define NOMINMAX
#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <cstdarg>
#include <cwchar>
#include <cwctype>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "ActorMeshProfiles.h"
#include "DarkMissionLights.h"
#include "KexAnimLights.h"
#include "KexMaterialGlow.h"
#include <mutex>
#include <thread>
#include "SettingsOverlay.h"

// Declared here for the files below (defined in ContextHook/CameraMotion.inl).
bool GetCurrentWorldJitter(float* outJitterX, float* outJitterY, uint64_t* outFrame);

// Full-resolution native-depth replay used to keep KEX SSAO in its original
// raster space while the visible world renders at DLSS input resolution.
static bool NativeFullResDepthReplayReady(uint64_t frame);
static uint32_t NativeFullResDepthReplayCountForFrame(uint64_t frame);


// Set while the hook issues its own draws (debanding, the settings menu,
// stream-out captures) so the draw hooks pass them straight through.
static thread_local bool g_insideHookPass = false;

// Defined in the files included below; used before their definitions.
static void V17RememberCurrentWorldSRV(uint64_t,UINT,UINT,
    ID3D11ShaderResourceView* const*);
static void ObserveDraw(ID3D11DeviceContext*);
static void V19ObserveOMBind(UINT, ID3D11RenderTargetView* const*,
    ID3D11DepthStencilView*);
static void V20ObserveProjectionWrite(const float*, size_t);
static void ContextHookPrepareUpscalerHotSwap();

#include "ContextHook/Common.inl"
#include "ContextHook/HookTypes.inl"
#include "ContextHook/StallSampler.inl"
#include "ContextHook/Profiling.inl"
#include "ContextHook/WorldResources.inl"
#include "ContextHook/RenderSizeWorld.inl"
#include "ContextHook/TextureFiltering.inl"
#include "ContextHook/Camera.inl"
#include "ContextHook/CameraMotion.inl"
#include "ContextHook/Shaders.inl"
#include "ContextHook/LightmapFilter.inl"
#include "ContextHook/NativeDepth.inl"
#include "ContextHook/NativeScreenPhase.inl"
#include "ContextHook/Viewmodel.inl"
#include "ContextHook/NativeDepthReplay.inl"
#include "ContextHook/Bloom.inl"
#include "ContextHook/CharacterShadows.inl"
#include "ContextHook/CreatureCapture.inl"
#include "ContextHook/ItemShadows.inl"
#include "ContextHook/WorldObservers.inl"
#include "ContextHook/GlobalIllumination.inl"
#include "ContextHook/MuzzleFlash.inl"
#include "ContextHook/MotionBlur.inl"
#include "ContextHook/Translucency.inl"
#include "ContextHook/Smoke.inl"
#include "ContextHook/Water.inl"
#include "ContextHook/WetSurfaces.inl"
#include "ContextHook/UpscalerGuides.inl"
#include "ContextHook/Volumetric.inl"
#include "ContextHook/Present.inl"

// ---------------------------------------------------------
// Constant buffers: Map/Unmap and the *SetConstantBuffers hooks (camera capture)
// ---------------------------------------------------------
static HRESULT STDMETHODCALLTYPE HookMap(
    ID3D11DeviceContext* context,
    ID3D11Resource* pResource,
    UINT Subresource,
    D3D11_MAP MapType,
    UINT MapFlags,
    D3D11_MAPPED_SUBRESOURCE* pMappedResource)
{
    HitchProbe::Timer hitchTimer(HitchProbe::MapCall);
    HRESULT hr = g_originalMap(
        context,
        pResource,
        Subresource,
        MapType,
        MapFlags,
        pMappedResource
    );

    if (FAILED(hr) ||
        !pResource ||
        !pMappedResource ||
        !pMappedResource->pData)
    {
        return hr;
    }


    // Describe the resource once. The trackers below only follow buffers, so
    // a texture map leaves here after one GetType instead of paying a
    // QueryInterface and GetDesc in each tracker.
    D3D11_BUFFER_DESC bufferDesc{};
    ID3D11Buffer* buffer = ResourceAsBuffer(pResource, &bufferDesc);

    if (!g_insideHookPass)
    {
        if (buffer)
        {
            KexActorDrawIndex::OnMapBuffer(
                pResource, MapType, pMappedResource, bufferDesc);
            KexMutantDrawLights::OnMapBuffer(
                pResource, MapType, pMappedResource, bufferDesc);
            KexAnimLights::OnMap(pResource, MapType, pMappedResource);
            KexMaterialGlow::OnMap(pResource, MapType, pMappedResource, bufferDesc);
        }
    }

    if (!buffer)
        return hr;

    int id = FindConstantBuffer(buffer);

    // A dynamic constant buffer is often mapped before its first bind.
    // Register it directly from the resource so we do not miss its first
    // useful projection update. The checks mirror RegisterConstantBuffer so
    // vertex/index/structured buffers are rejected without calling it.
    if (id < 0 &&
        (bufferDesc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) != 0 &&
        bufferDesc.ByteWidth >= kMinInterestingCBSize &&
        bufferDesc.ByteWidth <= kMaxInterestingCBSize)
    {
        id = RegisterConstantBuffer(
            buffer,
            "MAP",
            0xFFFFFFFFu
        );
    }

    if (id < 0)
        return hr;

    const bool writeMap =
        MapType == D3D11_MAP_WRITE ||
        MapType == D3D11_MAP_WRITE_DISCARD ||
        MapType == D3D11_MAP_WRITE_NO_OVERWRITE ||
        MapType == D3D11_MAP_READ_WRITE;

    if (!writeMap)
        return hr;

    ActiveMappedCB active{};
    active.buffer = g_constantBuffers[id].buffer;
    active.mappedPtr = pMappedResource->pData;
    active.subresource = Subresource;
    active.mapType = MapType;
    active.mapFlags = MapFlags;

    g_activeMappedConstantBuffers[pResource] = active;


    return hr;
}

static void RepairImmediateDrawHooksIfNeeded(
    ID3D11DeviceContext* context,
    const char* reason);

static void STDMETHODCALLTYPE HookUnmap(
    ID3D11DeviceContext* context,
    ID3D11Resource* pResource,
    UINT Subresource)
{
    HitchProbe::Timer hitchTimer(HitchProbe::UnmapCall);
    // Inspect CPU-visible writes before the runtime invalidates the map.
    if (!g_insideHookPass)
    {
        const uint64_t frame = g_frame.load(std::memory_order_relaxed);
        KexActorDrawIndex::OnUnmap(pResource, frame);
        KexMutantDrawLights::OnUnmap(pResource, frame);
        KexAnimLights::OnUnmap(pResource, frame);
        KexMaterialGlow::OnUnmap(pResource, frame);
    }
    auto it =
        g_activeMappedConstantBuffers.find(pResource);

    if (it != g_activeMappedConstantBuffers.end())
    {
        // The entry was recorded from the registered buffer in HookMap.
        const int id =
            FindConstantBuffer(it->second.buffer);

        if (id >= 0 &&
            it->second.mappedPtr)
        {
            const uint64_t frame =
                g_frame.load(std::memory_order_relaxed);

            ConstantBufferInfo& info =
                g_constantBuffers[id];

            if (info.mapFrame != frame)
            {
                info.mapFrame = frame;
                info.mapWritesThisFrame = 0;
            }

            const uint32_t writeInFrame =
                info.mapWritesThisFrame++;

            const uint64_t sequence =
                info.mapWriteSequence++;

            if (info.desc.ByteWidth >= sizeof(info.projectionData))
            {
                std::memcpy(info.projectionData, it->second.mappedPtr,
                    sizeof(info.projectionData));
                info.projectionDataValid = true;
            }


            // Capture the camera/projection BEFORE modifying the game's mapped
            // constant buffer. DLSS expects camera motion and jitter to be two
            // separate signals; storing the jittered matrix here caused our
            // generated MVs to disagree with InJitterOffsetX/Y.
            CaptureWorldCameraFromConstants(
                info,
                it->second.mappedPtr,
                "Unmap",
                frame,
                sequence,
                writeInFrame
            );

            if (info.desc.ByteWidth >= sizeof(float) * 213u)
            {
                MaybeApplyProjectionJitter(
                    reinterpret_cast<float*>(it->second.mappedPtr),
                    info.desc.ByteWidth / sizeof(float),
                    frame,
                    sequence,
                    writeInFrame);
            }
        }

        g_activeMappedConstantBuffers.erase(it);
    }

    g_originalUnmap(
        context,
        pResource,
        Subresource
    );

    // The D3D11 runtime restores Draw-family vtable slots repeatedly.
    // Re-arm immediately after resource updates, especially CB0 Unmap.
    RepairImmediateDrawHooksIfNeeded(
        context,
        "AfterUnmap"
    );
}

static void STDMETHODCALLTYPE HookVSSetConstantBuffers(
    ID3D11DeviceContext* context,
    UINT StartSlot,
    UINT NumBuffers,
    ID3D11Buffer* const* ppConstantBuffers)
{
    HitchProbe::Timer hitchCall(HitchProbe::OtherCall);
    g_originalVSSetConstantBuffers(
        context,
        StartSlot,
        NumBuffers,
        ppConstantBuffers
    );

    InspectConstantBuffers(
        context,
        "VS",
        StartSlot,
        NumBuffers,
        ppConstantBuffers
    );
}

static void STDMETHODCALLTYPE HookPSSetConstantBuffers(
    ID3D11DeviceContext* context,
    UINT StartSlot,
    UINT NumBuffers,
    ID3D11Buffer* const* ppConstantBuffers)
{
    HitchProbe::Timer hitchCall(HitchProbe::OtherCall);
    g_originalPSSetConstantBuffers(
        context,
        StartSlot,
        NumBuffers,
        ppConstantBuffers
    );

    InspectConstantBuffers(
        context,
        "PS",
        StartSlot,
        NumBuffers,
        ppConstantBuffers
    );
}

static void STDMETHODCALLTYPE HookGSSetConstantBuffers(
    ID3D11DeviceContext* context,
    UINT StartSlot,
    UINT NumBuffers,
    ID3D11Buffer* const* ppConstantBuffers)
{
    HitchProbe::Timer hitchCall(HitchProbe::OtherCall);
    g_originalGSSetConstantBuffers(
        context,
        StartSlot,
        NumBuffers,
        ppConstantBuffers
    );

    InspectConstantBuffers(
        context,
        "GS",
        StartSlot,
        NumBuffers,
        ppConstantBuffers
    );
}

static void STDMETHODCALLTYPE HookHSSetConstantBuffers(
    ID3D11DeviceContext* context,
    UINT StartSlot,
    UINT NumBuffers,
    ID3D11Buffer* const* ppConstantBuffers)
{
    HitchProbe::Timer hitchCall(HitchProbe::OtherCall);
    g_originalHSSetConstantBuffers(
        context,
        StartSlot,
        NumBuffers,
        ppConstantBuffers
    );

    InspectConstantBuffers(
        context,
        "HS",
        StartSlot,
        NumBuffers,
        ppConstantBuffers
    );
}

static void STDMETHODCALLTYPE HookDSSetConstantBuffers(
    ID3D11DeviceContext* context,
    UINT StartSlot,
    UINT NumBuffers,
    ID3D11Buffer* const* ppConstantBuffers)
{
    HitchProbe::Timer hitchCall(HitchProbe::OtherCall);
    g_originalDSSetConstantBuffers(
        context,
        StartSlot,
        NumBuffers,
        ppConstantBuffers
    );

    InspectConstantBuffers(
        context,
        "DS",
        StartSlot,
        NumBuffers,
        ppConstantBuffers
    );
}

static void STDMETHODCALLTYPE HookCSSetConstantBuffers(
    ID3D11DeviceContext* context,
    UINT StartSlot,
    UINT NumBuffers,
    ID3D11Buffer* const* ppConstantBuffers)
{
    HitchProbe::Timer hitchCall(HitchProbe::OtherCall);
    g_originalCSSetConstantBuffers(
        context,
        StartSlot,
        NumBuffers,
        ppConstantBuffers
    );

    InspectConstantBuffers(
        context,
        "CS",
        StartSlot,
        NumBuffers,
        ppConstantBuffers
    );
}

// ---------------------------------------------------------
// Render targets: redirecting the world pass to the render-size targets
// ---------------------------------------------------------
static void STDMETHODCALLTYPE HookOMSetRenderTargets(
    ID3D11DeviceContext* context,
    UINT NumViews,
    ID3D11RenderTargetView* const* ppRenderTargetViews,
    ID3D11DepthStencilView* pDepthStencilView)
{
    HitchProbe::Timer hitchCall(HitchProbe::TargetCall);
    UpdateCurrentRenderTargets(
        NumViews,
        ppRenderTargetViews,
        pDepthStencilView
    );

    const uint64_t frame =
        g_frame.load(std::memory_order_relaxed);

    // Refresh the paired KEX world resource on EVERY actual world OM bind.
    // A 2560x1440 RTV alone is insufficient (it can be the backbuffer).
    if (ppRenderTargetViews && NumViews > 0 &&
        CaptureDLSSWorldPairAtOM(context, ppRenderTargetViews[0], pDepthStencilView, "OM"))
    {
        CaptureWorldDepthTargetFromViews(context, ppRenderTargetViews[0], pDepthStencilView);
        EnsureDLSSLowResWorldTargets(context);
    }

    ID3D11RenderTargetView*
        redirectedRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};

    ID3D11RenderTargetView* const* actualRTVs =
        ppRenderTargetViews;

    ID3D11DepthStencilView* actualDSV =
        pDepthStencilView;

    bool redirectedWorld = false;

    if (g_dlssLowResWorldTargetsReady &&
        WorldCameraRecent(frame) &&
        g_dlssWorldPairCapturedFrame == frame &&
        !IsDLSSPostProcessFrame() &&
        !NativeScreenSpacePhaseActive(frame) &&
        ppRenderTargetViews &&
        NumViews <= D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT)
    {
        for (UINT i = 0; i < NumViews; ++i)
        {
            redirectedRTVs[i] =
                ppRenderTargetViews[i];

            if (ViewUsesTexture2D(
                    ppRenderTargetViews[i],
                    g_worldSceneColorTexture))
            {
                redirectedRTVs[i] =
                    g_dlssWorldColorRTV;

                redirectedWorld = true;
            }
        }

        actualRTVs = redirectedRTVs;
    }

    if (g_dlssLowResWorldTargetsReady &&
        WorldCameraRecent(frame) &&
        g_dlssWorldPairCapturedFrame == frame &&
        !IsDLSSPostProcessFrame() &&
        !NativeScreenSpacePhaseActive(frame) &&
        ViewUsesTexture2D(
            pDepthStencilView,
            g_worldDepthTexture))
    {
        actualDSV =
            g_dlssWorldDepthDSV;

        redirectedWorld = true;
    }

    if (redirectedWorld)
        g_worldRedirectFrame = frame;

    const bool wasLowRes =
        g_dlssLowResWorldTargetBound;

    g_dlssLowResWorldTargetBound =
        redirectedWorld ||
        (NumViews > 0 &&
         ppRenderTargetViews &&
         ViewUsesTexture2D(
             ppRenderTargetViews[0],
             g_dlssWorldColorTexture));

    if (IsDLSSPostProcessFrame() && ppRenderTargetViews &&
        NumViews > 0 &&
        NumViews <= D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT)
    {
        for (UINT i = 0; i < NumViews; ++i)
        {
            if (ViewUsesTexture2D(ppRenderTargetViews[i], g_worldSceneColorTexture))
            {
                static unsigned int s_postBindLogCount = 0;
                if (s_postBindLogCount++ < 12)
                    ContextLog("*** DLSS POST HANDOFF ORIGINAL WORLD RTV REQUESTED via=OM Frame=" +
                        std::to_string(frame) + " Slot=" + std::to_string(i));
                break;
            }
        }
    }

    // Rendering is moving to a real target other than the low-resolution
    // world pair. Bring the native depth up to date now so a reader whose
    // binding persists from an earlier frame never samples stale depth.
    // Null binds are ignored: the hook's own capture passes unbind and then
    // restore the world pair around a single draw.
    if (!g_dlssLowResWorldTargetBound &&
        (pDepthStencilView ||
         (NumViews > 0 && ppRenderTargetViews && ppRenderTargetViews[0])))
        EnsureNativeDepthReconstructed(context, frame, "OM");

    V19ObserveOMBind(NumViews,ppRenderTargetViews,pDepthStencilView);
    g_originalOMSetRenderTargets(
        context,
        NumViews,
        actualRTVs,
        actualDSV
    );

    if (g_dlssLowResWorldTargetBound)
    {
        ForceDLSSLowResViewport(
            context
        );
    }
    else if (wasLowRes)
    {
        RestorePreLowResViewport(
            context
        );
    }

    RepairImmediateDrawHooksIfNeeded(
        context,
        "AfterOMSetRenderTargets"
    );
}

static void STDMETHODCALLTYPE HookOMSetRenderTargetsAndUAVs(
    ID3D11DeviceContext* context,
    UINT NumRTVs,
    ID3D11RenderTargetView* const* ppRTVs,
    ID3D11DepthStencilView* pDSV,
    UINT UAVStartSlot,
    UINT NumUAVs,
    ID3D11UnorderedAccessView* const* ppUAVs,
    const UINT* pUAVInitialCounts)
{
    HitchProbe::Timer hitchCall(HitchProbe::OtherCall);
    UpdateCurrentRenderTargets(
        NumRTVs,
        ppRTVs,
        pDSV
    );

    const uint64_t frame =
        g_frame.load(std::memory_order_relaxed);

    // Refresh the paired KEX world resource on EVERY actual world OM bind.
    // A 2560x1440 RTV alone is insufficient (it can be the backbuffer).
    if (ppRTVs && NumRTVs > 0 &&
        CaptureDLSSWorldPairAtOM(context, ppRTVs[0], pDSV, "OM+UAV"))
    {
        CaptureWorldDepthTargetFromViews(context, ppRTVs[0], pDSV);
        EnsureDLSSLowResWorldTargets(context);
    }

    ID3D11RenderTargetView*
        redirectedRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};

    ID3D11RenderTargetView* const* actualRTVs =
        ppRTVs;

    ID3D11DepthStencilView* actualDSV =
        pDSV;

    bool redirectedWorld = false;

    if (g_dlssLowResWorldTargetsReady &&
        WorldCameraRecent(frame) &&
        g_dlssWorldPairCapturedFrame == frame &&
        !IsDLSSPostProcessFrame() &&
        !NativeScreenSpacePhaseActive(frame) &&
        ppRTVs &&
        NumRTVs <= D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT)
    {
        for (UINT i = 0; i < NumRTVs; ++i)
        {
            redirectedRTVs[i] =
                ppRTVs[i];

            if (ViewUsesTexture2D(
                    ppRTVs[i],
                    g_worldSceneColorTexture))
            {
                redirectedRTVs[i] =
                    g_dlssWorldColorRTV;

                redirectedWorld = true;
            }
        }

        actualRTVs = redirectedRTVs;
    }

    if (g_dlssLowResWorldTargetsReady &&
        WorldCameraRecent(frame) &&
        g_dlssWorldPairCapturedFrame == frame &&
        !IsDLSSPostProcessFrame() &&
        !NativeScreenSpacePhaseActive(frame) &&
        ViewUsesTexture2D(
            pDSV,
            g_worldDepthTexture))
    {
        actualDSV =
            g_dlssWorldDepthDSV;

        redirectedWorld = true;
    }

    if (redirectedWorld)
        g_worldRedirectFrame = frame;

    const bool wasLowRes =
        g_dlssLowResWorldTargetBound;

    g_dlssLowResWorldTargetBound =
        redirectedWorld ||
        (NumRTVs > 0 &&
         ppRTVs &&
         ViewUsesTexture2D(
             ppRTVs[0],
             g_dlssWorldColorTexture));

    if (IsDLSSPostProcessFrame() && ppRTVs &&
        NumRTVs > 0 &&
        NumRTVs <= D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT)
    {
        for (UINT i = 0; i < NumRTVs; ++i)
        {
            if (ViewUsesTexture2D(ppRTVs[i], g_worldSceneColorTexture))
            {
                static unsigned int s_postBindLogCount = 0;
                if (s_postBindLogCount++ < 12)
                    ContextLog("*** DLSS POST HANDOFF ORIGINAL WORLD RTV REQUESTED via=OM+UAV Frame=" +
                        std::to_string(frame) + " Slot=" + std::to_string(i));
                break;
            }
        }
    }

    if (!g_dlssLowResWorldTargetBound &&
        (pDSV || (NumRTVs > 0 && ppRTVs && ppRTVs[0])))
        EnsureNativeDepthReconstructed(context, frame, "OM+UAV");

    V19ObserveOMBind(NumRTVs,ppRTVs,pDSV);
    g_originalOMSetRenderTargetsAndUAVs(
        context,
        NumRTVs,
        actualRTVs,
        actualDSV,
        UAVStartSlot,
        NumUAVs,
        ppUAVs,
        pUAVInitialCounts
    );

    if (g_dlssLowResWorldTargetBound)
    {
        ForceDLSSLowResViewport(
            context
        );
    }
    else if (wasLowRes)
    {
        RestorePreLowResViewport(
            context
        );
    }

    RepairImmediateDrawHooksIfNeeded(
        context,
        "AfterOMSetRTAndUAV"
    );
}

// Every draw: the first-person weapon phase and the muzzle-flash watch.
static void ObserveDraw(ID3D11DeviceContext* ctx)
{
    RefreshViewmodelProjection(ctx);
    V19ObserveDrawPhase(ctx);
    MuzzleFlashObserveDraw(ctx);
}

// ---------------------------------------------------------
// World passes at the world->post handoff
// ---------------------------------------------------------

static void RunWorldPasses(ID3D11DeviceContext* context, uint64_t frame)
{
    if (SS2HookLoggingEnabled())
        ContextLog("[FRAME_STATE] Frame=" + std::to_string(frame) +
            " ProjectionWrites=" + std::to_string(g_vmDiag.projections) +
            " WeaponDraws=" + std::to_string(g_vmDiag.isolated) +
            " Missed=" + std::to_string(g_vmDiag.notIsolated) +
            " WeaponDepth=" + std::to_string(g_v19Viewmodel.privateDepthCleared) +
            " PairBinds=" + std::to_string(g_v19Viewmodel.originalWorldPairBinds) +
            " GlassDraws=" + std::to_string(g_translucent.GlassForFrame(frame)));
    RunTranslucentLift(context, frame);
    RunCharacterShadowPass(context, frame);
    RunGlobalIlluminationPass(context, frame);
    RunItemShadowPass(context, frame);
    RunMuzzleFlashPass(context, frame);
    RunTranslucentRestore(context, frame);
    RunWaterPass(context, frame);
    RunSmokePass(context, frame);
    RunVolumetricPass(context, frame);
    RunMotionBlurPass(context, frame);
}

// When the upscaler cannot deliver a frame: a plain bilinear stretch of the
// render-size world into KEX's output-size world texture, so the scene still
// shows (softer, without the upscaler's reconstruction).
static ID3D11RenderTargetView* g_upscaleFallbackRTV = nullptr;
static ID3D11Texture2D* g_upscaleFallbackRTVTexture = nullptr;

static void ReleaseUpscaleFallbackRTV()
{
    if (g_upscaleFallbackRTV) { g_upscaleFallbackRTV->Release(); g_upscaleFallbackRTV = nullptr; }
    g_upscaleFallbackRTVTexture = nullptr;
}

static void UpscaleFallbackCopy(ID3D11DeviceContext* context, uint64_t frame,
    UINT startSlot, UINT numViews, ID3D11ShaderResourceView* const* views,
    bool nativeShadowMode)
{
    static uint64_t s_failures = 0;
    ++s_failures;
    if (!context || !g_worldSceneColorTexture || !g_dlssWorldColorSRV) return;
    if (g_upscaleFallbackRTVTexture != g_worldSceneColorTexture)
    {
        ReleaseUpscaleFallbackRTV();
        ID3D11Device* device = nullptr;
        context->GetDevice(&device);
        if (!device) return;
        const HRESULT hr = device->CreateRenderTargetView(
            g_worldSceneColorTexture, nullptr, &g_upscaleFallbackRTV);
        device->Release();
        if (FAILED(hr) || !g_upscaleFallbackRTV) { g_upscaleFallbackRTV = nullptr; return; }
        g_upscaleFallbackRTVTexture = g_worldSceneColorTexture;
    }
    D3D11_TEXTURE2D_DESC desc{};
    g_worldSceneColorTexture->GetDesc(&desc);
    ID3D11ShaderResourceView* empty[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
    if (views && numViews <= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT)
        g_originalPSSetShaderResources(context, startSlot, numViews, empty);
    if (!nativeShadowMode)
        CopyWorldDepthToNative(context, frame);
    const bool stretched = StretchWorldColor(context, g_dlssWorldColorSRV, g_upscaleFallbackRTV,
        desc.Width, desc.Height, "UPSCALE_FALLBACK", frame, false, nullptr, nullptr);
    if (stretched)
    {
        BloomSyncBeginFrame(frame);
        g_bloomSync.sawDLSSCopyback = true;
        g_bloomSync.worldTexture = reinterpret_cast<uintptr_t>(g_worldSceneColorTexture);
        g_lastDLSSCopybackFrame = frame;
    }
    if (views && numViews <= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT)
        g_originalPSSetShaderResources(context, startSlot, numViews, views);
    if (s_failures <= 4 || s_failures % 600 == 0)
        ContextLog("[UPSCALING] Upscaler output unavailable; stretched the world"
            " instead Frame=" + std::to_string(frame) + " Stretched=" +
            std::to_string(stretched ? 1 : 0) + " Count=" + std::to_string(s_failures));
}

static void STDMETHODCALLTYPE HookPSSetShaderResources(
    ID3D11DeviceContext* context,
    UINT StartSlot,
    UINT NumViews,
    ID3D11ShaderResourceView* const* ppShaderResourceViews)
{
    HitchProbe::Timer hitchCall(HitchProbe::ShaderBindCall);
    // NGX itself issues D3D11 resource-binding calls while evaluating.
    // Bypass all substitution/diagnostic logic for those recursive calls.
    static thread_local bool s_insideNGXEvaluation = false;

    if (s_insideNGXEvaluation)
    {
        g_originalPSSetShaderResources(
            context,
            StartSlot,
            NumViews,
            ppShaderResourceViews
        );

        return;
    }

    const uint64_t frame =
        g_frame.load(std::memory_order_relaxed);

    // The world shader's animated-light brightness list (KexAnimLights.h).
    if (!g_insideHookPass && ppShaderResourceViews && StartSlot <= 3u &&
        3u < StartSlot + NumViews)
        KexAnimLights::OnBindSlot3(ppShaderResourceViews[3u - StartSlot], frame);

    bool consumesWorldSceneColor = false;
    bool consumesOriginalWorldDepth = false;

    if (ppShaderResourceViews)
    {
        for (UINT i = 0; i < NumViews; ++i)
        {
            // This runs for every material bind. Resolve the view's resource
            // once and compare it against each tracked texture, instead of a
            // GetResource/QueryInterface round trip per test.
            ID3D11Resource* const boundResource =
                ViewResourceIdentity(ppShaderResourceViews[i]);

            if (boundResource && g_worldSceneColorTexture &&
                boundResource == g_worldSceneColorTexture)
            {
                consumesWorldSceneColor = true;
            }
            if (boundResource && g_worldDepthTexture &&
                boundResource == g_worldDepthTexture)
            {
                consumesOriginalWorldDepth = true;
                if (IsDLSSPostProcessFrame())
                {
                    static unsigned int s_depthReadLogCount = 0;
                    if (s_depthReadLogCount++ < 12)
                        ContextLog("*** DLSS POST HANDOFF ORIGINAL WORLD DEPTH SAMPLED Frame=" +
                            std::to_string(frame) + " Slot=" +
                            std::to_string(StartSlot + i));
                }
            }

        }
    }


    // Single-submission mode: geometry was only drawn at low resolution.
    // Rebuild KEX's native D32 now, before the native screen-space phase
    // checks for it and before the real bind lets the consumer sample it.
    if (consumesOriginalWorldDepth)
        EnsureNativeDepthReconstructed(context, frame, "PS");

    // KEX's SSAO/lighting chain is authored in output-resolution screen space.
    // Once geometry is complete, seed the original native world color and stop
    // redirecting native screen-space passes into the arbitrary NGX render size.
    if (consumesOriginalWorldDepth &&
        !IsDLSSPostProcessFrame() &&
        g_dlssWorldPairCapturedFrame == frame &&
        g_dlssLowResDrawFrame == frame &&
        g_dlssLowResDrawCount > 0 &&
        !NativeScreenSpacePhaseActive(frame))
    {
        GpuProfiler::Mark(context, "NativeScreenBegin");
        const bool beganNativeScreenPhase =
            BeginNativeScreenSpacePhase(context, frame);
        GpuProfiler::Mark(context, "WorldLate");

        static uint64_t s_nativePhaseTriggerLogs = 0;
        if (++s_nativePhaseTriggerLogs <= 12 ||
            (s_nativePhaseTriggerLogs % 600) == 0)
        {
            ContextLog("*** SSAO NATIVE SCREEN PHASE TRIGGER Frame=" +
                std::to_string(frame) +
                " Began=" + std::to_string(beganNativeScreenPhase ? 1 : 0) +
                " Replay=" +
                std::to_string(NativeFullResDepthReplayCountForFrame(frame)));
        }
    }

    // KEX reconstructs a full-resolution screen-space auxiliary/normal buffer
    // during the lighting phase by sampling the ORIGINAL output-resolution
    // depth SRV. In native-low-res mode that texture is otherwise still clear
    // (1.0) because geometry was redirected to g_dlssWorldDepthTexture.
    // Restore it immediately before the first such read. This must happen
    // before the real PSSetShaderResources call so that the consumer sees the
    // current frame's depth on its very first draw.
    if (consumesOriginalWorldDepth &&
        !IsDLSSPostProcessFrame() &&
        g_dlssWorldPairCapturedFrame == frame &&
        g_dlssLowResDrawFrame == frame &&
        g_dlssLowResDrawCount > 0 &&
        g_nativeDepthCopyFrame != frame)
    {
        static uint64_t s_earlyDepthLogCount=0;
        if (++s_earlyDepthLogCount <= 12 || (s_earlyDepthLogCount % 600)==0)
            ContextLog("*** SSAO EARLY DEPTH RESTORE TRIGGER Frame="+
                std::to_string(frame)+" WorldDraws="+
                std::to_string(g_dlssLowResDrawCount)+" Replayed="+
                std::to_string(NativeFullResDepthReplayCountForFrame(frame))+
                " PSSlot="+std::to_string(StartSlot));

        const bool restored=CopyWorldDepthToNative(context,frame);
        if (s_earlyDepthLogCount <= 12 || (s_earlyDepthLogCount % 600)==0)
            ContextLog("*** SSAO EARLY DEPTH RESTORE RESULT Frame="+
                std::to_string(frame)+" Executed="+
                std::to_string(restored ? 1 : 0));
    }

    // Bind KEX's requested SRVs first. This is important because the world
    // color was previously an RTV; letting the real D3D11 call execute here
    // resolves the normal RTV->SRV input/output binding hazard before NGX
    // copies/reads the texture.
    g_originalPSSetShaderResources(
        context,
        StartSlot,
        NumViews,
        ppShaderResourceViews
    );

    if (consumesWorldSceneColor &&
        g_dlssWorldPairCapturedFrame == frame &&
        g_dlssLowResDrawFrame == frame &&
        g_dlssLowResDrawCount > 0 &&
        context &&
        ppShaderResourceViews &&
        NumViews <= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT &&
        !IsDLSSPostProcessFrame() && // Exactly one NGX evaluation/copyback per Present frame.
        ss2ngx::IsFeatureReady())
    {
        ID3D11Device* device = nullptr;
        context->GetDevice(&device);

        if (device)
        {
            // Sampling the native low-res texture while it is still bound
            // as RTV/DSV is an input/output hazard. The world->post boundary
            // must release those bindings before NGX consumes the texture.
            ID3D11RenderTargetView* boundRTV = nullptr;
            ID3D11DepthStencilView* boundDSV = nullptr;
            context->OMGetRenderTargets(1, &boundRTV, &boundDSV);
            const bool stillBound =
                ViewUsesTexture2D(boundRTV, g_dlssWorldColorTexture) ||
                ViewUsesTexture2D(boundDSV, g_dlssWorldDepthTexture);
            if (boundRTV) boundRTV->Release();
            if (boundDSV) boundDSV->Release();
            if (stillBound)
            {
                ContextLog("*** DLSS LOWRES HAZARD: world RTV/DSV still bound at PS handoff; unbinding");
                g_originalOMSetRenderTargets(context, 0, nullptr, nullptr);
                g_dlssLowResWorldTargetBound = false;
                RestorePreLowResViewport(context);
            }
            GpuProfiler::Mark(context, "NativeScreenResolve");
            if (NativeScreenSpacePhaseActive(frame))
            {
                if (!ResolveNativeScreenSpacePhaseToLowRes(context, frame))
                {
                    ContextLog("*** DLSS HANDOFF WARNING native screen phase resolve failed Frame=" +
                        std::to_string(frame));
                }
            }


            // This is the irreversible world->post boundary for this frame.
            // Do not redirect subsequent KEX postprocess binds or clears to
            // the low-res world RT/DSV after the full-res DLSS copyback.
            g_dlssPostProcessFrame = frame;
            static unsigned int s_handoffLogCount = 0;
            if (s_handoffLogCount++ < 8)
                ContextLog("*** DLSS POST HANDOFF REDIRECTION DISABLED Frame=" +
                    std::to_string(frame));

            // Present-time generation was too late for post-processing.
            // Generate the current camera MV immediately before KEX first
            // consumes the completed world scene color.

            GpuProfiler::Mark(context, "MotionVectors");
            const bool nativeShadowMode =
                ss2ngx::GetDLSSMode() == ss2ngx::DLSSMode::Native;
            if (!nativeShadowMode)
            {
                GenerateFullResolutionCameraMotion(device, context);
                // Moving objects (doors, lifts), then the characters.
                ObjectMotionMerge(context, frame);
                ActorVelocityWriteMotion(context, frame);
            }


            // The world passes, in order, each reading and writing the
            // render-size world color before the upscaler runs.
            RunWorldPasses(context, frame);

            s_insideNGXEvaluation = !nativeShadowMode;

            GpuProfiler::Mark(context, "Upscale");
            const LONGLONG hitchUpscale = HitchProbe::Begin();
            const UINT64 ngxStart = GetTickCount64();
            if (!nativeShadowMode)
            {
                BuildViewmodelUpscalerMask(context, frame);
                // Haze, glows and changing lamps join the weapon mask.
                BuildUpscalerGuideMask(context, frame);
            }
            const bool dlssSucceeded = nativeShadowMode ||
                ss2ngx::EvaluateDLAA(context);
            const UINT64 ngxCPUms = GetTickCount64() - ngxStart;
            HitchProbe::End(HitchProbe::Upscale, hitchUpscale);
            GpuProfiler::Mark(context, "AfterUpscale");
            static UINT ngxTimedSamples = 0;
            if (ngxTimedSamples++ < 8 || ngxCPUms > 1000)
                ContextLog(std::string(nativeShadowMode ?
                    "[WORLD] Native shadow handoff CPUms=" :
                    "[UPSCALING] Evaluate CPUms=") +
                    std::to_string(ngxCPUms) + " Frame=" +
                    std::to_string(frame) + " Success=" +
                    std::to_string(dlssSucceeded));

            s_insideNGXEvaluation = false;

            bool worldCopied = false;
            if (dlssSucceeded)
            {
                // KEX can read the original world-color resource through
                // additional SRVs, shaders or later passes. Substituting just
                // one PS slot left that original resource black. Instead,
                // transfer the full-resolution NGX result into the original
                // world-color resource so *all* original views see the result.
                ID3D11Texture2D* dlssOutput = nativeShadowMode ?
                    g_dlssWorldColorTexture : ss2ngx::GetOutputTexture();

                // NGX reconstructs the world alone. Composite the current
                // weapon layer into a separate texture before KEX bloom/post;
                // never overwrite the NGX output used by its temporal path.
                if (!nativeShadowMode)
                {
                    GpuProfiler::Mark(context, "WeaponComposite");
                    ID3D11Texture2D* composite=
                        CompositeViewmodelAfterDLSS(context,frame);
                    if (composite) dlssOutput=composite;
                    GpuProfiler::Mark(context, "PostAndHUD");
                }

                if (dlssOutput && g_worldSceneColorTexture)
                {
                    D3D11_TEXTURE2D_DESC sourceDesc{};
                    D3D11_TEXTURE2D_DESC destinationDesc{};
                    dlssOutput->GetDesc(&sourceDesc);
                    g_worldSceneColorTexture->GetDesc(&destinationDesc);

                    const bool compatible =
                        sourceDesc.Width == destinationDesc.Width &&
                        sourceDesc.Height == destinationDesc.Height &&
                        sourceDesc.Format == destinationDesc.Format &&
                        sourceDesc.SampleDesc.Count == destinationDesc.SampleDesc.Count &&
                        sourceDesc.MipLevels == destinationDesc.MipLevels &&
                        sourceDesc.ArraySize == destinationDesc.ArraySize;

                    if (compatible)
                    {
                        // The earlier g_originalPSSetShaderResources() call
                        // bound the original world color as input. Temporarily
                        // unbind this whole requested range before writing it.
                        ID3D11ShaderResourceView* emptyViews[
                            D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
                        g_originalPSSetShaderResources(
                            context, StartSlot, NumViews, emptyViews);

                        if (!nativeShadowMode)
                            CopyWorldDepthToNative(context,frame);

                        // Do not call the hooked CopyResource diagnostic path.
                        // This is an immediate-context GPU-to-GPU copy, not a
                        // CPU readback, and preserves KEX's resource identity.
                        context->CopyResource(
                            g_worldSceneColorTexture, dlssOutput);
                        worldCopied = true;
                        BloomSyncBeginFrame(frame);
                        g_bloomSync.sawDLSSCopyback=true;
                        g_bloomSync.worldTexture=
                            reinterpret_cast<uintptr_t>(g_worldSceneColorTexture);
                        g_lastDLSSCopybackFrame=frame;
                        V17RememberCurrentWorldSRV(
                            frame,StartSlot,NumViews,ppShaderResourceViews);

                        // Rebind *exactly* the original KEX views: no DLSS
                        // SRV substitution. Other passes using this texture
                        // now receive the same upscaled content automatically.
                        g_originalPSSetShaderResources(
                            context, StartSlot, NumViews,
                            ppShaderResourceViews);


                        // Confirm D3D11 actually kept KEX's original SRV.
                        if (StartSlot < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT)
                        {
                            ID3D11ShaderResourceView* actualSRV = nullptr;
                            context->PSGetShaderResources(StartSlot, 1, &actualSRV);
                            static unsigned int s_bindVerifyCount = 0;
                            if (s_bindVerifyCount++ < 8)
                                ContextLog(std::string("*** DLSS COPYBACK SRV BIND VERIFY Frame=") +
                                    std::to_string(frame) +
                                    " Requested=" + std::to_string(reinterpret_cast<uintptr_t>(ppShaderResourceViews[0])) +
                                    " Actual=" + std::to_string(reinterpret_cast<uintptr_t>(actualSRV)));
                            if (actualSRV) actualSRV->Release();
                        }

                        static uint64_t s_lastCopybackFrame = UINT64_MAX;
                        if (SS2HookLoggingEnabled() && s_lastCopybackFrame != frame)
                        {
                            ContextLogEvery(
                                std::string(nativeShadowMode ?
                                    "[WORLD] Native shadow copyback Frame=" :
                                    "[NGX] DLSS COPYBACK into original world color Frame=") +
                                std::to_string(frame) +
                                " Source=" + std::to_string(sourceDesc.Width) +
                                "x" + std::to_string(sourceDesc.Height) +
                                " Slot=" + std::to_string(StartSlot));
                            s_lastCopybackFrame = frame;
                        }
                    }
                    else
                    {
                        static bool s_loggedMismatch = false;
                        if (!s_loggedMismatch)
                        {
                            std::ostringstream ss;
                            ss << "[NGX] DLSS COPYBACK incompatible textures"
                               << " Source=" << sourceDesc.Width << "x" << sourceDesc.Height
                               << " Fmt=" << static_cast<int>(sourceDesc.Format)
                               << " Mips=" << sourceDesc.MipLevels
                               << " Arrays=" << sourceDesc.ArraySize
                               << " Destination=" << destinationDesc.Width
                               << "x" << destinationDesc.Height
                               << " Fmt=" << static_cast<int>(destinationDesc.Format)
                               << " Mips=" << destinationDesc.MipLevels
                               << " Arrays=" << destinationDesc.ArraySize;
                            ContextLog(ss.str());
                            s_loggedMismatch = true;
                        }
                    }
                }
                else
                {
                    static bool s_loggedMissingCopyback = false;
                    if (!s_loggedMissingCopyback)
                    {
                        ContextLog("[NGX] DLSS COPYBACK missing output or original world color");
                        s_loggedMissingCopyback = true;
                    }
                }
            }
            else
            {
                static uint64_t
                    s_lastFailedEvaluationFrame =
                        UINT64_MAX;

                if (s_lastFailedEvaluationFrame !=
                    frame)
                {
                    std::ostringstream ss;
                    ss
                        << "[NGX] DIRECT evaluation not ready/failed"
                        << " Frame=" << frame
                        << " LowResColor="
                        << GetDLSSWorldColorTexture()
                        << " LowResDepth="
                        << GetDLSSWorldDepthTexture()
                        << " Motion="
                        << GetGeneratedCameraMotionTexture();

                    ContextLog(ss.str());

                    s_lastFailedEvaluationFrame =
                        frame;
                }
            }

            // The upscaler failed or its result could not be copied: the
            // world was drawn only into the render-size target, so without
            // this the game would show a black 3D view under its HUD.
            // Stretch the render-size world into KEX's world texture instead.
            if (!worldCopied)
                UpscaleFallbackCopy(context, frame, StartSlot, NumViews,
                    ppShaderResourceViews, nativeShadowMode);

            device->Release();
        }
    }
    else if (consumesWorldSceneColor &&
        g_worldRedirectFrame == frame &&
        g_dlssLowResDrawFrame != frame &&
        g_lastWorldProjectionFrame != frame &&
        context &&
        NumViews <= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT &&
        !IsDLSSPostProcessFrame())
    {
        // The world was moved to the render-size target this frame but the
        // upscaler hand-off above did not arm (the camera was not found this
        // frame). Show the render-size world stretched rather than nothing.
        ID3D11RenderTargetView* boundRTV = nullptr;
        ID3D11DepthStencilView* boundDSV = nullptr;
        context->OMGetRenderTargets(1, &boundRTV, &boundDSV);
        const bool stillBound =
            ViewUsesTexture2D(boundRTV, g_dlssWorldColorTexture) ||
            ViewUsesTexture2D(boundDSV, g_dlssWorldDepthTexture);
        if (boundRTV) boundRTV->Release();
        if (boundDSV) boundDSV->Release();
        if (stillBound)
        {
            g_originalOMSetRenderTargets(context, 0, nullptr, nullptr);
            g_dlssLowResWorldTargetBound = false;
            RestorePreLowResViewport(context);
        }
        g_dlssPostProcessFrame = frame;
        UpscaleFallbackCopy(context, frame, StartSlot, NumViews,
            ppShaderResourceViews,
            ss2ngx::GetDLSSMode() == ss2ngx::DLSSMode::Native);
    }

    // Observe KEX's original SRVs; the upscaled pixels were copied back
    // into the original resource, not substituted into this binding.
}




// ---------------------------------------------------------
// Indirect and auto draws
// ---------------------------------------------------------
static void STDMETHODCALLTYPE HookDrawAuto(
    ID3D11DeviceContext* context)
{
    HitchProbe::Timer hitchCall(HitchProbe::OtherCall);
    ScopedDrawState drawStateScope(context);

    RecordActiveProjectionDraw(
        context,
        false,
        false,
        0
    );


    ObserveDraw(context);
    V19ViewmodelDrawScope lateSurface=V19BeforeIndexedDraw(context);
    UpdateOpaqueReceiverDepth(context, lateSurface, [&]() {
        g_originalDrawAuto(context);
    });
    g_originalDrawAuto(context);
    if (WorldTranslucencyDrawEligible(lateSurface))
        TranslucencyCapture(context, [&]() {
            g_originalDrawAuto(context);
        });
    V19AfterIndexedDraw(context,lateSurface);


}

static void STDMETHODCALLTYPE HookDrawIndexedInstancedIndirect(
    ID3D11DeviceContext* context,
    ID3D11Buffer* args,
    UINT offset)
{
    HitchProbe::Timer hitchCall(HitchProbe::OtherCall);
    ScopedDrawState drawStateScope(context);

    RecordActiveProjectionDraw(
        context,
        true,
        true,
        0
    );


    ObserveDraw(context);
    V19ViewmodelDrawScope lateSurface=V19BeforeIndexedDraw(context);
    UpdateOpaqueReceiverDepth(context, lateSurface, [&]() {
        g_originalDrawIndexedInstancedIndirect(context, args, offset);
    });
    g_originalDrawIndexedInstancedIndirect(context, args, offset);
    if (WorldTranslucencyDrawEligible(lateSurface))
        TranslucencyCapture(context, [&]() {
            g_originalDrawIndexedInstancedIndirect(context, args, offset);
        });
    V19AfterIndexedDraw(context,lateSurface);


}

static void STDMETHODCALLTYPE HookDrawInstancedIndirect(
    ID3D11DeviceContext* context,
    ID3D11Buffer* args,
    UINT offset)
{
    HitchProbe::Timer hitchCall(HitchProbe::OtherCall);
    ScopedDrawState drawStateScope(context);

    RecordActiveProjectionDraw(
        context,
        false,
        true,
        0
    );


    ObserveDraw(context);
    V19ViewmodelDrawScope lateSurface=V19BeforeIndexedDraw(context);
    UpdateOpaqueReceiverDepth(context, lateSurface, [&]() {
        g_originalDrawInstancedIndirect(context, args, offset);
    });
    g_originalDrawInstancedIndirect(context, args, offset);
    if (WorldTranslucencyDrawEligible(lateSurface))
        TranslucencyCapture(context, [&]() {
            g_originalDrawInstancedIndirect(context, args, offset);
        });
    V19AfterIndexedDraw(context,lateSurface);


}

// ---------------------------------------------------------
// Clears, viewports, copies and the other shader-resource stages
// ---------------------------------------------------------
static void STDMETHODCALLTYPE HookClearRenderTargetView(
    ID3D11DeviceContext* context,
    ID3D11RenderTargetView* view,
    const FLOAT color[4])
{
    HitchProbe::Timer hitchCall(HitchProbe::OtherCall);
    ID3D11RenderTargetView* actualView =
        view;

    const uint64_t clearFrame =
        g_frame.load(std::memory_order_relaxed);

    if (g_dlssLowResWorldTargetsReady &&
        WorldCameraRecent(clearFrame) &&
        !IsDLSSPostProcessFrame() &&
        !NativeScreenSpacePhaseActive(clearFrame) &&
        ViewUsesTexture2D(
            view,
            g_worldSceneColorTexture))
    {
        actualView =
            g_dlssWorldColorRTV;
    }

    if (view && color)
    {
        ID3D11Resource* res = nullptr;
        view->GetResource(&res);
        ID3D11Texture2D* tex = nullptr;
        if (res)
        {
            res->QueryInterface(__uuidof(ID3D11Texture2D),
                reinterpret_cast<void**>(&tex));
            res->Release();
        }
        if (tex)
        {
            D3D11_TEXTURE2D_DESC d{};
            tex->GetDesc(&d);
            if (tex == g_worldSceneColorTexture ||
                (d.Width == DLSSOutputWidth() && d.Height == DLSSOutputHeight() &&
                 d.Format == DXGI_FORMAT_R8G8B8A8_UNORM &&
                 (d.BindFlags & D3D11_BIND_RENDER_TARGET)))
            {
                std::memcpy(g_lastWorldColorClearValue, color,
                    sizeof(g_lastWorldColorClearValue));
                g_lastWorldColorClearFrame =
                    g_frame.load(std::memory_order_relaxed);
            }
            tex->Release();
        }
    }

    if (IsDLSSPostProcessFrame() &&
        ViewUsesTexture2D(view, g_worldSceneColorTexture))
    {
        static unsigned int s_postClearLogCount = 0;
        if (s_postClearLogCount++ < 12)
            ContextLog("*** DLSS POST HANDOFF WORLD COLOR CLEARED Frame=" +
                std::to_string(g_frame.load(std::memory_order_relaxed)));
    }

    g_originalClearRenderTargetView(
        context,
        actualView,
        color);
}

static void STDMETHODCALLTYPE HookClearDepthStencilView(
    ID3D11DeviceContext* context,
    ID3D11DepthStencilView* view,
    UINT clearFlags,
    FLOAT depth,
    UINT8 stencil)
{
    HitchProbe::Timer hitchCall(HitchProbe::OtherCall);
    ID3D11DepthStencilView* actualView =
        view;

    const uint64_t clearFrame =
        g_frame.load(std::memory_order_relaxed);

    if (g_dlssLowResWorldTargetsReady &&
        WorldCameraRecent(clearFrame) &&
        !IsDLSSPostProcessFrame() &&
        !NativeScreenSpacePhaseActive(clearFrame) &&
        ViewUsesTexture2D(
            view,
            g_worldDepthTexture))
    {
        actualView =
            g_dlssWorldDepthDSV;
    }

    if (view && (clearFlags & D3D11_CLEAR_DEPTH))
    {
        ID3D11Resource* res = nullptr;
        view->GetResource(&res);
        ID3D11Texture2D* tex = nullptr;
        if (res)
        {
            res->QueryInterface(__uuidof(ID3D11Texture2D),
                reinterpret_cast<void**>(&tex));
            res->Release();
        }
        if (tex)
        {
            D3D11_TEXTURE2D_DESC d{};
            tex->GetDesc(&d);
            if (tex == g_worldDepthTexture ||
                (d.Width == DLSSOutputWidth() && d.Height == DLSSOutputHeight() &&
                 d.Format == DXGI_FORMAT_R32_TYPELESS))
            {
                g_lastWorldDepthClearFrame =
                    g_frame.load(std::memory_order_relaxed);
                g_lastWorldDepthClearValue = depth;
            }
            tex->Release();
        }
    }


    if (SS2HookLoggingEnabled() && view &&
                (ViewUsesTexture2D(view,g_worldDepthTexture) ||
                 ViewUsesTexture2D(view,g_dlssWorldDepthTexture)))
        ContextLog("*** DEPTH CONSUMER CLEAR Frame="+
            std::to_string(g_frame.load(std::memory_order_relaxed))+
            " Flags="+std::to_string(clearFlags)+
            " Depth="+std::to_string(depth)+
            " Redirected="+std::to_string(actualView!=view));
    g_originalClearDepthStencilView(
        context,
        actualView,
        clearFlags,
        depth,
        stencil);
}

static void STDMETHODCALLTYPE HookRSSetViewports(
    ID3D11DeviceContext* context,
    UINT NumViewports,
    const D3D11_VIEWPORT* pViewports)
{
    HitchProbe::Timer hitchCall(HitchProbe::OtherCall);
    const uint64_t viewportFrame =
        g_frame.load(std::memory_order_relaxed);

    if (g_insideDLSSViewportSet ||
        NativeScreenSpacePhaseActive(viewportFrame) ||
        !g_dlssLowResWorldTargetBound ||
        !pViewports ||
        NumViewports == 0 ||
        NumViewports >
            D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE)
    {
        g_originalRSSetViewports(
            context,
            NumViewports,
            pViewports);
        return;
    }

    D3D11_VIEWPORT adjusted[
        D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};

    const float scaleX =
        static_cast<float>(DLSSRenderWidth()) /
        static_cast<float>(DLSSOutputWidth());

    const float scaleY =
        static_cast<float>(DLSSRenderHeight()) /
        static_cast<float>(DLSSOutputHeight());

    float jitterX = 0.0f;
    float jitterY = 0.0f;
    const uint64_t jitterFrame =
        g_frame.load(std::memory_order_relaxed);
    GetDLSSViewportJitterForFrame(
        jitterFrame, &jitterX, &jitterY);

    for (UINT i = 0; i < NumViewports; ++i)
    {
        adjusted[i] = pViewports[i];

        // Scale KEX world/output-resolution viewports into DLSS render space.
        adjusted[i].TopLeftX *= scaleX;
        adjusted[i].TopLeftY *= scaleY;
        adjusted[i].Width *= scaleX;
        adjusted[i].Height *= scaleY;

        // Keep the sub-pixel sample stable across KEX viewport rebinds during
        // the same world frame.
        adjusted[i].TopLeftX += jitterX;
        adjusted[i].TopLeftY += jitterY;
    }

    g_originalRSSetViewports(
        context,
        NumViewports,
        adjusted);
}



static void STDMETHODCALLTYPE HookCopyResource(
    ID3D11DeviceContext* context,
    ID3D11Resource* dst,
    ID3D11Resource* src)
{
    HitchProbe::Timer hitchCall(HitchProbe::CopyCall);

    if (src && g_worldDepthTexture && src == g_worldDepthTexture)
        EnsureNativeDepthReconstructed(context,
            g_frame.load(std::memory_order_relaxed), "CopyResource");

    g_originalCopyResource(context, dst, src);
    if (!g_insideHookPass)
    {
        const uint64_t frame = g_frame.load(std::memory_order_relaxed);
        // Both trackers ignore non-buffer destinations. Texture copies (the
        // common case, including this hook's own passes) skip them.
        if (ResourceIsBuffer(dst))
        {
            KexActorDrawIndex::OnCopy(dst, src, nullptr, frame);
            KexMutantDrawLights::OnCopy(dst, src, nullptr, frame);
            KexAnimLights::OnCopy(dst);
        }
    }

}

static void STDMETHODCALLTYPE HookCopySubresourceRegion(
    ID3D11DeviceContext* context,
    ID3D11Resource* dst,
    UINT dstSubresource,
    UINT dstX,
    UINT dstY,
    UINT dstZ,
    ID3D11Resource* src,
    UINT srcSubresource,
    const D3D11_BOX* srcBox)
{
    HitchProbe::Timer hitchCall(HitchProbe::CopyCall);

    if (src && g_worldDepthTexture && src == g_worldDepthTexture)
        EnsureNativeDepthReconstructed(context,
            g_frame.load(std::memory_order_relaxed), "CopySubresourceRegion");

    g_originalCopySubresourceRegion(
        context, dst, dstSubresource,
        dstX, dstY, dstZ,
        src, srcSubresource, srcBox
    );
    if (!g_insideHookPass)
    {
        const uint64_t frame = g_frame.load(std::memory_order_relaxed);
        D3D11_BOX partial{};
        const D3D11_BOX* complete = (dstX == 0 && dstY == 0 &&
            dstZ == 0 && srcBox == nullptr) ? nullptr : &partial;
        if (ResourceIsBuffer(dst))
        {
            KexActorDrawIndex::OnCopy(dst, src, complete, frame);
            KexMutantDrawLights::OnCopy(dst, src, complete, frame);
            KexAnimLights::OnCopy(dst);
        }
    }

}

static void STDMETHODCALLTYPE HookUpdateSubresource(
    ID3D11DeviceContext* context,
    ID3D11Resource* dst,
    UINT dstSubresource,
    const D3D11_BOX* dstBox,
    const void* srcData,
    UINT srcRowPitch,
    UINT srcDepthPitch)
{
    HitchProbe::Timer hitchCall(HitchProbe::UpdateCall);

    // Describe the destination once for the trackers and the constant-buffer
    // capture below; texture uploads skip all of them after one GetType.
    D3D11_BUFFER_DESC desc{};
    ID3D11Buffer* buffer = ResourceAsBuffer(dst, &desc);

    if (!g_insideHookPass)
    {
        const uint64_t frame = g_frame.load(std::memory_order_relaxed);
        if (buffer)
        {
            KexActorDrawIndex::OnUpdateBuffer(
                dst, dstBox, srcData, frame, desc);
            KexMutantDrawLights::OnUpdateBuffer(
                dst, dstBox, srcData, frame, desc);
            KexAnimLights::OnUpdate(dst, dstBox, srcData, frame);
            KexMaterialGlow::OnUpdate(dst, dstBox, srcData, frame, desc);
        }
    }

    const void* effectiveSrcData = srcData;
    std::vector<unsigned char> jitterPatchedUpload;

    // Capture complete constant-buffer UpdateSubresource writes.  Partial
    // buffer boxes do not contain the full matrix, so skip those here.
    if (srcData && dstBox == nullptr)
    {
        if (buffer)
        {
            if ((desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) != 0)
            {
                int id = FindConstantBuffer(buffer);

                if (id < 0)
                {
                    id = RegisterConstantBuffer(
                        buffer,
                        "UpdateSubresource",
                        0xFFFFFFFFu
                    );
                }

                if (id >= 0)
                {
                    ConstantBufferInfo& info =
                        g_constantBuffers[id];

                    const uint64_t frame =
                        g_frame.load(std::memory_order_relaxed);

                    if (info.mapFrame != frame)
                    {
                        info.mapFrame = frame;
                        info.mapWritesThisFrame = 0;
                    }

                    if (!g_insideHookPass && desc.ByteWidth >= sizeof(info.projectionData))
                    {
                        std::memcpy(info.projectionData, srcData, sizeof(info.projectionData));
                        info.projectionDataValid = true;
                    }

                    const uint32_t writeInFrame =
                        info.mapWritesThisFrame++;

                    const uint64_t sequence =
                        info.mapWriteSequence++;

                    if (desc.ByteWidth >= sizeof(float) * 213u)
                    {
                        jitterPatchedUpload.resize(desc.ByteWidth);
                        std::memcpy(
                            jitterPatchedUpload.data(),
                            srcData,
                            desc.ByteWidth);

                        MaybeApplyProjectionJitter(
                            reinterpret_cast<float*>(jitterPatchedUpload.data()),
                            desc.ByteWidth / sizeof(float),
                            frame,
                            sequence,
                            writeInFrame);

                        effectiveSrcData = jitterPatchedUpload.data();
                    }

                    // Keep projection diagnostics/camera interpretation in the
                    // engine's unjittered space. Only the data uploaded to D3D11 is
                    // patched with the temporal jitter above.
                }
            }
        }
    }

    g_originalUpdateSubresource(
        context, dst, dstSubresource, dstBox,
        effectiveSrcData, srcRowPitch, srcDepthPitch
    );

}

static void STDMETHODCALLTYPE HookResolveSubresource(
    ID3D11DeviceContext* context,
    ID3D11Resource* dst,
    UINT dstSubresource,
    ID3D11Resource* src,
    UINT srcSubresource,
    DXGI_FORMAT format)
{
    HitchProbe::Timer hitchCall(HitchProbe::OtherCall);

    g_originalResolveSubresource(
        context, dst, dstSubresource,
        src, srcSubresource, format
    );

}


static void STDMETHODCALLTYPE HookVSSetShaderResources(
    ID3D11DeviceContext* c, UINT s, UINT n,
    ID3D11ShaderResourceView* const* v)
{
    HitchProbe::Timer hitchCall(HitchProbe::OtherCall);
    NativeDepthReconstructOnSRVBind(c, "VS", n, v);
    g_originalVSSetShaderResources(c, s, n, v);
}

static void STDMETHODCALLTYPE HookGSSetShaderResources(
    ID3D11DeviceContext* c, UINT s, UINT n,
    ID3D11ShaderResourceView* const* v)
{
    HitchProbe::Timer hitchCall(HitchProbe::OtherCall);
    NativeDepthReconstructOnSRVBind(c, "GS", n, v);
    g_originalGSSetShaderResources(c, s, n, v);
}

static void STDMETHODCALLTYPE HookHSSetShaderResources(
    ID3D11DeviceContext* c, UINT s, UINT n,
    ID3D11ShaderResourceView* const* v)
{
    HitchProbe::Timer hitchCall(HitchProbe::OtherCall);
    NativeDepthReconstructOnSRVBind(c, "HS", n, v);
    g_originalHSSetShaderResources(c, s, n, v);
}

static void STDMETHODCALLTYPE HookDSSetShaderResources(
    ID3D11DeviceContext* c, UINT s, UINT n,
    ID3D11ShaderResourceView* const* v)
{
    HitchProbe::Timer hitchCall(HitchProbe::OtherCall);
    NativeDepthReconstructOnSRVBind(c, "DS", n, v);
    g_originalDSSetShaderResources(c, s, n, v);
}

static void STDMETHODCALLTYPE HookCSSetShaderResources(
    ID3D11DeviceContext* c, UINT s, UINT n,
    ID3D11ShaderResourceView* const* v)
{
    HitchProbe::Timer hitchCall(HitchProbe::OtherCall);
    NativeDepthReconstructOnSRVBind(c, "CS", n, v);
    g_originalCSSetShaderResources(c, s, n, v);
}


// ---------------------------------------------------------
// Generic vtable patch helper
// ---------------------------------------------------------

static bool PatchContextEntry(
    void** vtable,
    size_t index,
    void* hook,
    void** original,
    const char* name)
{
    void** target = &vtable[index];

    if (*target == hook)
    {
        ContextLog(
            std::string(name) + " already hooked"
        );
        return true;
    }

    if (*original == nullptr)
        *original = *target;

    DWORD oldProtect = 0;

    if (!VirtualProtect(
        target,
        sizeof(void*),
        PAGE_EXECUTE_READWRITE,
        &oldProtect))
    {
        ContextLog(
            std::string("VirtualProtect failed for ") +
            name
        );
        return false;
    }

    InterlockedExchangePointer(
        target,
        hook
    );

    DWORD unused = 0;

    VirtualProtect(
        target,
        sizeof(void*),
        oldProtect,
        &unused
    );

    ContextLog(
        std::string(name) + " hook installed"
    );

    return true;
}

// ---------------------------------------------------------
// Immediate-context draws: the world, weapon, characters and effects
// ---------------------------------------------------------
static void STDMETHODCALLTYPE HookDrawIndexed(
    ID3D11DeviceContext* context,
    UINT IndexCount,
    UINT StartIndexLocation,
    INT BaseVertexLocation)
{
    HitchProbe::Timer hitchTimer(HitchProbe::DrawIndexedCall);
    ScopedDrawState drawStateScope(context);

    RecordActiveProjectionDraw(
        context,
        true,
        false,
        static_cast<uint64_t>(IndexCount)
    );


    ObserveDraw(context);
    // Wet surfaces on the organic levels: the rebuilt level shader reads
    // its settings from slot b7 (WetSurfaces.inl).
    WetSurfacesBeforeDraw(context);
    V19ViewmodelDrawScope v19Viewmodel=V19BeforeIndexedDraw(context);
    UpdateOpaqueReceiverDepth(context, v19Viewmodel, [&]() {
        g_originalDrawIndexed(context, IndexCount, StartIndexLocation, BaseVertexLocation);
    });
    // First-person weapon mesh: watch it for recoil (muzzle flash trigger).
    if (v19Viewmodel.viewmodel ||
        (g_viewmodelProjection &&
         g_viewmodelProjectionFrame ==
            g_frame.load(std::memory_order_relaxed) &&
         !IsDLSSPostProcessFrame()))
    {
        MuzzleFlashObserveWeaponDraw(context, IndexCount);
    }

    // Build KEX's native output-resolution depth in parallel with the low-res
    // world, with the game's own material shader, so alpha-tested geometry
    // keeps the game's original clip/discard behavior.
    NativeFullResDepthReplayScope nativeDepthReplay{};
    if (!v19Viewmodel.active)
        nativeDepthReplay =
            BeginNativeFullResDepthReplay(context, "DrawIndexed");
    if (nativeDepthReplay.active)
    {
        g_originalDrawIndexed(
            context, IndexCount, StartIndexLocation, BaseVertexLocation);
        EndNativeFullResDepthReplay(context, nativeDepthReplay, true);
    }

    // [CreatureCapture]: tint candidate world meshes to find a new creature.
    CreatureCapture::SavedShader captureTint{};
    if (!g_insideHookPass && g_dlssLowResWorldTargetBound &&
        !IsDLSSPostProcessFrame() && !v19Viewmodel.active &&
        !g_v19Viewmodel.isolateDepthWritingGeometry)
        CreatureCapture::Begin(context, g_frame.load(std::memory_order_relaxed),
            IndexCount, StartIndexLocation, BaseVertexLocation, captureTint);

    const NativeDepthViewportFixState nativeAOVP =
        MaybeCorrectNativeDepthConsumerViewport(context, "DrawIndexed");

    g_originalDrawIndexed(
        context,
        IndexCount,
        StartIndexLocation,
        BaseVertexLocation
    );

    RestoreNativeDepthConsumerViewport(context, nativeAOVP);
    CreatureCapture::End(context, captureTint);
    WaterObserveDraw(context, v19Viewmodel, [&]() {
        g_originalDrawIndexed(context, IndexCount, StartIndexLocation,
            BaseVertexLocation);
    });
    // Late see-through draws (the game's haze and smoke sprites) are drawn
    // inside the routed late-world scope: only the first-person weapon is
    // left out, as the smoke capture does.
    if (WorldTranslucencyDrawEligible(v19Viewmodel))
        TranslucencyCapture(context, [&]() {
            g_originalDrawIndexed(context, IndexCount,
                StartIndexLocation, BaseVertexLocation);
        });
    // The draw's alpha cut-off, for every shadow capture below: an
    // alpha-tested caster (a grate, a railing) gets its holes in the shadow.
    float drawAlphaRef = 0.0f;
    // Where the draw stands (its model matrix), for telling a character's
    // remembered off-screen copy from the character itself.
    float drawMatrix[16]{};
    bool drawPlaced = false;
    // One fetch of VS b1 (DarkNewParams) and b2 (material) via DrawStateCache
    // for the whole draw. The status/index lookup, the fog vote, the alpha-ref
    // and matrix reads, downstream observers and the glow check all reuse it.
    auto drawIndexStatus = KexActorDrawIndex::BoundStatus::Unbound;
    uint32_t drawIndexValue = UINT32_MAX;
    const bool actorDrawGate = g_actorShadowConfig.enabled &&
        !g_insideHookPass && g_dlssLowResWorldTargetBound &&
        !IsDLSSPostProcessFrame();
    if (actorDrawGate)
    {
        const uint64_t frame = g_frame.load(std::memory_order_relaxed);
        const DrawPlacementInfo& placement =
            DrawStatePlacement(context, frame, IndexCount, true);
        drawIndexStatus = placement.status;
        drawIndexValue = placement.drawIndex;
        drawPlaced = placement.hasMatrix;
        if (drawPlaced)
        {
            drawAlphaRef = placement.alphaRef;
            std::memcpy(drawMatrix, placement.matrix, sizeof(drawMatrix));
        }
        // Only models on [PropModels] AlphaCut (grates): the game sets an
        // alpha cut-off on every model.
        const char* alphaModel = nullptr;
        if (drawAlphaRef > 0.0f && !PropModelAlphaCut(context, &alphaModel))
            drawAlphaRef = 0.0f;
        static UINT alphaLogs = 0;
        if (drawAlphaRef > 0.0f && alphaLogs < 16 && SS2HookLoggingEnabled())
        {
            ++alphaLogs;
            ID3D11ShaderResourceView* view = nullptr;
            context->PSGetShaderResources(0, 1, &view);
            D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
            UINT width = 0, height = 0;
            if (view)
            {
                view->GetDesc(&vd);
                ID3D11Resource* resource = nullptr;
                view->GetResource(&resource);
                D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
                if (resource) resource->GetType(&dim);
                if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D)
                {
                    D3D11_TEXTURE2D_DESC td{};
                    static_cast<ID3D11Texture2D*>(resource)->GetDesc(&td);
                    width = td.Width; height = td.Height;
                }
                if (resource) resource->Release();
                view->Release();
            }
            char line[200];
            sprintf_s(line, "[ALPHACASTER] Frame=%llu Model=%s AlphaRef=%.3f Mesh=%u@%u%+d"
                " Texture0=%s %ux%u Format=%d", static_cast<unsigned long long>(frame),
                alphaModel ? alphaModel : "-",
                drawAlphaRef, IndexCount, StartIndexLocation, BaseVertexLocation,
                view ? "bound" : "none", width, height, static_cast<int>(vd.Format));
            ContextLog(line);
        }
    }
    g_actorShadows.SetDrawAlphaRef(drawAlphaRef);
    g_actorShadows.SetDrawOrigin(drawPlaced ? drawMatrix + 12 : nullptr);
    // A magenta-only test verified this shared mesh across multiple mutants,
    // alive and dead. Replay both material ranges with the ORIGINAL KEX VS
    // into a private actor depth mask. Never reinterpret the bind-pose VB as
    // already-posed world coordinates for the old Hybrid Submit API.
    if (!g_insideHookPass && g_dlssLowResWorldTargetBound &&
        !IsDLSSPostProcessFrame() && !v19Viewmodel.active &&
        !g_v19Viewmodel.isolateDepthWritingGeometry &&
        g_dlssWorldColorTexture && g_originalOMSetRenderTargets &&
        ((IndexCount == 6486 && StartIndexLocation == 0) ||
         (IndexCount == 978 && StartIndexLocation == 6486)) &&
        BaseVertexLocation == 0)
    {
        ActorShadowLoadConfig();
        if (g_actorShadowConfig.enabled)
        {
            ID3D11Buffer* vb = nullptr;
            UINT stride = 0, offset = 0;
            context->IAGetVertexBuffers(0, 1, &vb, &stride, &offset);
            D3D11_BUFFER_DESC vbDesc{};
            if (vb) vb->GetDesc(&vbDesc);
            ID3D11Buffer* ib = nullptr;
            DXGI_FORMAT ibFormat = DXGI_FORMAT_UNKNOWN;
            UINT ibOffset = 0;
            context->IAGetIndexBuffer(&ib, &ibFormat, &ibOffset);
            const bool mutantMesh = vb && ib &&
                vbDesc.ByteWidth == 74976 && stride == 44 &&
                ibFormat == DXGI_FORMAT_R16_UINT && ibOffset == 0;
            if (vb) vb->Release();
            if (ib) ib->Release();
            if (mutantMesh)
            {
                const auto frame = g_frame.load(std::memory_order_relaxed);
                // The per-draw snapshot from above; looked up fresh only when
                // ActorShadowLoadConfig() just turned the feature on.
                const DrawPlacementInfo& mutantPlacement =
                    DrawStatePlacement(context, frame);
                const uint32_t drawIndex = actorDrawGate ? drawIndexValue :
                    mutantPlacement.drawIndex;
                const auto indexStatus = actorDrawGate ? drawIndexStatus :
                    mutantPlacement.status;
                const bool hasDrawIndex =
                    indexStatus == KexActorDrawIndex::BoundStatus::Ready;
                if (!hasDrawIndex)
                    ActorRoomLightAdapter::RecordDrawIndex(frame, indexStatus);
                const uint64_t actorKey = hasDrawIndex ?
                    (0x4D55544100000000ull | uint64_t(drawIndex + 1u)) : 0;
                HitchProbe::Timer hitchCapture(HitchProbe::ActorCapture);
                const bool captured = hasDrawIndex ?
                    g_actorShadows.CaptureWithActorKey(context, frame,
                        g_dlssWorldColorTexture, actorKey, IndexCount,
                        StartIndexLocation, BaseVertexLocation,
                        g_originalDrawIndexed, g_originalOMSetRenderTargets) :
                    g_actorShadows.Capture(context, frame,
                        g_dlssWorldColorTexture, IndexCount,
                        StartIndexLocation, BaseVertexLocation,
                        g_originalDrawIndexed, g_originalOMSetRenderTargets);
                if (captured)
                {
                    if (hasDrawIndex)
                        ActorRoomLightAdapter::AssignForKey(
                            g_actorShadows, context, frame, actorKey);
                    static uint64_t captures = 0;
                    if (++captures <= 8 || captures % 1200 == 0)
                        ContextLog("[ACTOR] Actor depth captured Frame=" +
                            std::to_string(frame) + " Indices=" +
                            std::to_string(IndexCount) + " Draws=" +
                            std::to_string(g_actorShadows.CaptureCount()));
                }
                else
                {
                    static uint64_t failures = 0;
                    if (++failures <= 8 || failures % 600 == 0)
                        ContextLog("[ACTOR] Capture failed: " +
                            g_actorShadows.Error());
                }
            }
        }
    }

    // Actor mesh profiles (ActorMeshProfiles.h). A profile describes one mesh
    // family and its material ranges; it does not hard-code a mask ID.
    // The pipe mutant keeps its own path above; the human/corpse mesh
    // (144@0, 1260@144, 4068@1404) is profile 18. Both stay out of the item
    // and prop shadows below.
    const bool knownMutantRange = BaseVertexLocation == 0 &&
        ((IndexCount == 6486 && StartIndexLocation == 0) ||
         (IndexCount == 978 && StartIndexLocation == 6486));
    const bool knownHumanRange = BaseVertexLocation == 0 &&
        ((IndexCount == 144 && StartIndexLocation == 0) ||
         (IndexCount == 1260 && StartIndexLocation == 144) ||
         (IndexCount == 4068 && StartIndexLocation == 1404));
    ItemShadowLoadConfig();
    bool itemCandidate = g_itemShadowConfig.enabled &&
        !knownMutantRange && !knownHumanRange &&
        !g_insideHookPass && g_dlssLowResWorldTargetBound &&
        !IsDLSSPostProcessFrame() && !v19Viewmodel.active &&
        !v19Viewmodel.viewmodel &&
        !(g_viewmodelProjection &&
          g_viewmodelProjectionFrame ==
            g_frame.load(std::memory_order_relaxed));
    // The same kind of draw, for prop shadow maps and for the GI's list of
    // engine lights.
    bool propCandidate =
        ((g_actorShadowConfig.enabled && g_actorShadowConfig.propCasters) ||
         (g_screenSpaceGIConfig.enabled &&
          g_screenSpaceGIConfig.engineLights > 0.0f) ||
         SmokeWantsLights() || VolumetricWantsLights()) &&
        !knownMutantRange && !knownHumanRange &&
        !g_insideHookPass && g_dlssLowResWorldTargetBound &&
        !IsDLSSPostProcessFrame() && !v19Viewmodel.active &&
        !v19Viewmodel.viewmodel &&
        !g_v19Viewmodel.isolateDepthWritingGeometry &&
        !(g_viewmodelProjection &&
          g_viewmodelProjectionFrame ==
            g_frame.load(std::memory_order_relaxed));
    if (g_actorShadowConfig.enabled && ActorMeshProfiles::Count() &&
        !knownMutantRange &&
        !g_insideHookPass && g_dlssLowResWorldTargetBound &&
        !IsDLSSPostProcessFrame() && !v19Viewmodel.active &&
        // The weapon in the player's hand can share a catalogued object's
        // mesh (the wrench): it must never cast as a world object.
        !v19Viewmodel.viewmodel &&
        !(g_viewmodelProjection &&
          g_viewmodelProjectionFrame ==
            g_frame.load(std::memory_order_relaxed)) &&
        !g_v19Viewmodel.isolateDepthWritingGeometry &&
        g_dlssWorldColorTexture && g_originalOMSetRenderTargets)
    {
        const uint64_t frame = g_frame.load(std::memory_order_relaxed);
        uint64_t actorKey = 0;
        UINT profile = 0;
        if (ActorMeshProfiles::Match(context, frame, IndexCount,
            StartIndexLocation, BaseVertexLocation, actorKey, profile))
        {
            // Actors have real shadow maps; some (the eggs) keep the short
            // screen-space contact shadow too.
            itemCandidate = itemCandidate &&
                ActorMeshProfiles::WantsScreenShadows(profile);
            propCandidate = false;
            HitchProbe::Timer hitchCapture(HitchProbe::ActorCapture);
            // A moving platform: motion vectors only, no shadow.
            const bool motionOnly = ActorMeshProfiles::MotionOnly(profile);
            const bool captured = motionOnly ?
                g_actorShadows.CaptureMotionOnly(context, frame,
                    g_dlssWorldColorTexture, actorKey, IndexCount,
                    StartIndexLocation, BaseVertexLocation,
                    g_originalDrawIndexed) :
                g_actorShadows.CaptureWithActorKey(
                    context, frame, g_dlssWorldColorTexture, actorKey,
                    IndexCount, StartIndexLocation, BaseVertexLocation,
                    g_originalDrawIndexed, g_originalOMSetRenderTargets);
            if (captured && !motionOnly)
                ActorRoomLightAdapter::AssignForKey(
                    g_actorShadows, context, frame, actorKey);
            static UINT profileLogs = 0;
            if (++profileLogs <= 24 || profileLogs % 1200 == 0)
                ContextLog("[ACTOR] Profile=" + std::to_string(profile) +
                    " Frame=" + std::to_string(frame) +
                    " Key=" + std::to_string(actorKey) +
                    " Indices=" + std::to_string(IndexCount) +
                    " Start=" + std::to_string(StartIndexLocation) +
                    " Captured=" + std::to_string(captured) +
                    " ActorSlots=" + std::to_string(
                        g_actorShadows.ActorCount()) +
                    " Error=" + (captured ? "none" :
                        g_actorShadows.Error()));
        }
    }
    // A see-through draw (the game's haze and glow sheets, glass) blocks
    // no light: it never casts an item shadow.
    if (itemCandidate && DrawStateBlend(context).blendEnable)
    {
        itemCandidate = false;
        ++g_itemSeeThroughSkipped;
    }
    if (itemCandidate)
        ItemShadowObserveDraw(context, IndexCount, StartIndexLocation,
            BaseVertexLocation);
    // Moving objects get their own motion vectors (UpscalerGuides.inl).
    if (!knownMutantRange && !knownHumanRange && !g_insideHookPass &&
        g_dlssLowResWorldTargetBound && !IsDLSSPostProcessFrame() &&
        !v19Viewmodel.active && !v19Viewmodel.viewmodel &&
        !g_v19Viewmodel.isolateDepthWritingGeometry)
        ObjectMotionObserveDraw(context, IndexCount, StartIndexLocation,
            BaseVertexLocation, [&]() {
                g_originalDrawIndexed(context, IndexCount,
                    StartIndexLocation, BaseVertexLocation);
            }, actorDrawGate, drawPlaced ? drawMatrix : nullptr);
    if (propCandidate)
        WorldPropObserveDraw(context, IndexCount, StartIndexLocation,
            BaseVertexLocation);
    if (g_actorShadowConfig.enabled && g_actorShadowConfig.occlusion &&
        !knownMutantRange && !knownHumanRange && !g_insideHookPass &&
        g_dlssLowResWorldTargetBound && !IsDLSSPostProcessFrame() &&
        !v19Viewmodel.active && !v19Viewmodel.viewmodel &&
        !g_v19Viewmodel.isolateDepthWritingGeometry &&
        !(g_viewmodelProjection &&
          g_viewmodelProjectionFrame ==
            g_frame.load(std::memory_order_relaxed)))
        RoomObserveDraw(context, IndexCount, StartIndexLocation,
            BaseVertexLocation);

    // Glowing surfaces (unlit or self-illuminated models) receive no
    // shadow: their pixels are marked in the actor mask.
    if (g_actorShadowConfig.enabled && !g_insideHookPass &&
        g_dlssLowResWorldTargetBound && !IsDLSSPostProcessFrame() &&
        !v19Viewmodel.active && !v19Viewmodel.viewmodel &&
        !g_v19Viewmodel.isolateDepthWritingGeometry &&
        g_dlssWorldColorTexture && g_originalOMSetRenderTargets &&
        g_actorShadows.GlowEnabled())
    {
        const uint64_t frame = g_frame.load(std::memory_order_relaxed);
        // The per-draw snapshot from above (this gate implies actorDrawGate).
        if (drawIndexStatus == KexActorDrawIndex::BoundStatus::Ready)
        {
            // Materials known from the game's own writes are decided here;
            // only glowing or unknown ones are re-drawn into the mask.
            // Level (DarkWorldRep) draws bind their material at PS b1 rather
            // than VS b2, so stale VS b2 from an earlier glowing model draw
            // must never mark room walls as glowing.
            const int glows = KexMaterialGlow::Glows(
                DrawStateMaterialCB(context),
                g_actorShadows.GlowThreshold());
            if (glows == 0) g_glowSkipped.fetch_add(1, std::memory_order_relaxed);
            else if (!IsWorldRepPixelShaderBound(context))
            {
                if (glows < 0) g_glowUnknown.fetch_add(1, std::memory_order_relaxed);
                g_actorShadows.MarkGlow(context, frame, g_dlssWorldColorTexture,
                    IndexCount, StartIndexLocation, BaseVertexLocation,
                    g_originalDrawIndexed, g_originalOMSetRenderTargets);
            }
        }
    }
    g_actorShadows.SetDrawAlphaRef(0.0f);
    g_actorShadows.SetDrawOrigin(nullptr);

    V19AfterIndexedDraw(context,v19Viewmodel);


}

static void STDMETHODCALLTYPE HookDraw(
    ID3D11DeviceContext* context,
    UINT VertexCount,
    UINT StartVertexLocation)
{
    HitchProbe::Timer hitchCall(HitchProbe::DrawCall);
    ScopedDrawState drawStateScope(context);

    RecordActiveProjectionDraw(
        context,
        false,
        false,
        static_cast<uint64_t>(VertexCount)
    );




    ObserveDraw(context);
    V13Intercept v13Bloom=V13BloomBeforeDraw(context);
    V14BloomState v14Bloom=V14BloomBefore(context);
    V19ViewmodelDrawScope v19Viewmodel=V19BeforeIndexedDraw(context);
    UpdateOpaqueReceiverDepth(context, v19Viewmodel, [&]() {
        g_originalDraw(context, VertexCount, StartVertexLocation);
    });

    NativeFullResDepthReplayScope nativeDepthReplay{};
    if (!v19Viewmodel.active)
        nativeDepthReplay =
            BeginNativeFullResDepthReplay(context, "Draw");
    if (nativeDepthReplay.active)
    {
        g_originalDraw(context, VertexCount, StartVertexLocation);
        EndNativeFullResDepthReplay(context, nativeDepthReplay, true);
    }

    const NativeDepthViewportFixState nativeAOVP =
        MaybeCorrectNativeDepthConsumerViewport(context, "Draw");

    g_originalDraw(
        context,
        VertexCount,
        StartVertexLocation
    );

    RestoreNativeDepthConsumerViewport(context, nativeAOVP);
    if (WorldTranslucencyDrawEligible(v19Viewmodel))
        TranslucencyCapture(context, [&]() {
            g_originalDraw(context, VertexCount, StartVertexLocation);
        });
    WaterObserveDraw(context, v19Viewmodel, [&]() {
        g_originalDraw(context, VertexCount, StartVertexLocation);
    });
    V19AfterIndexedDraw(context,v19Viewmodel);
    V14BloomAfter(context,v14Bloom);
    V13BloomAfterDraw(context,v13Bloom);


}

static void STDMETHODCALLTYPE HookDrawIndexedInstanced(
    ID3D11DeviceContext* context,
    UINT IndexCountPerInstance,
    UINT InstanceCount,
    UINT StartIndexLocation,
    INT BaseVertexLocation,
    UINT StartInstanceLocation)


{
    HitchProbe::Timer hitchCall(HitchProbe::OtherCall);
    ScopedDrawState drawStateScope(context);

    RecordActiveProjectionDraw(
        context,
        true,
        true,
        static_cast<uint64_t>(IndexCountPerInstance) *
        static_cast<uint64_t>(InstanceCount)
    );



    ObserveDraw(context);

    V19ViewmodelDrawScope lateSurface=V19BeforeIndexedDraw(context);
    UpdateOpaqueReceiverDepth(context, lateSurface, [&]() {
        g_originalDrawIndexedInstanced(context, IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
    });
    NativeFullResDepthReplayScope nativeDepthReplay{};
    if (!lateSurface.active)
        nativeDepthReplay=BeginNativeFullResDepthReplay(context, "DrawIndexedInstanced");
    if (nativeDepthReplay.active)
    {
        g_originalDrawIndexedInstanced(
            context, IndexCountPerInstance, InstanceCount,
            StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
        EndNativeFullResDepthReplay(context, nativeDepthReplay, true);
    }

    g_originalDrawIndexedInstanced(
        context,
        IndexCountPerInstance,
        InstanceCount,
        StartIndexLocation,
        BaseVertexLocation,
        StartInstanceLocation
    );
    if (WorldTranslucencyDrawEligible(lateSurface))
        TranslucencyCapture(context, [&]() {
            g_originalDrawIndexedInstanced(context,
                IndexCountPerInstance, InstanceCount,
                StartIndexLocation, BaseVertexLocation,
                StartInstanceLocation);
        });
    WaterObserveDraw(context, lateSurface, [&]() {
        g_originalDrawIndexedInstanced(context, IndexCountPerInstance,
            InstanceCount, StartIndexLocation, BaseVertexLocation,
            StartInstanceLocation);
    });
    V19AfterIndexedDraw(context,lateSurface);

}


static void STDMETHODCALLTYPE HookDrawInstanced(
    ID3D11DeviceContext* context,
    UINT VertexCountPerInstance,
    UINT InstanceCount,
    UINT StartVertexLocation,
    UINT StartInstanceLocation)
{
    HitchProbe::Timer hitchCall(HitchProbe::OtherCall);
    ScopedDrawState drawStateScope(context);

    RecordActiveProjectionDraw(
        context,
        false,
        true,
        static_cast<uint64_t>(VertexCountPerInstance) *
        static_cast<uint64_t>(InstanceCount)
    );


    ObserveDraw(context);

    V19ViewmodelDrawScope lateSurface=V19BeforeIndexedDraw(context);
    UpdateOpaqueReceiverDepth(context, lateSurface, [&]() {
        g_originalDrawInstanced(context, VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation);
    });
    NativeFullResDepthReplayScope nativeDepthReplay{};
    if (!lateSurface.active)
        nativeDepthReplay=BeginNativeFullResDepthReplay(context, "DrawInstanced");
    if (nativeDepthReplay.active)
    {
        g_originalDrawInstanced(
            context, VertexCountPerInstance, InstanceCount,
            StartVertexLocation, StartInstanceLocation);
        EndNativeFullResDepthReplay(context, nativeDepthReplay, true);
    }

    g_originalDrawInstanced(
        context,
        VertexCountPerInstance,
        InstanceCount,
        StartVertexLocation,
        StartInstanceLocation
    );
    if (WorldTranslucencyDrawEligible(lateSurface))
        TranslucencyCapture(context, [&]() {
            g_originalDrawInstanced(context, VertexCountPerInstance,
                InstanceCount, StartVertexLocation, StartInstanceLocation);
        });
    WaterObserveDraw(context, lateSurface, [&]() {
        g_originalDrawInstanced(context, VertexCountPerInstance,
            InstanceCount, StartVertexLocation, StartInstanceLocation);
    });
    V19AfterIndexedDraw(context,lateSurface);

}




static void RepairImmediateDrawHooksIfNeeded(
    ID3D11DeviceContext* context,
    const char* reason)
{
    if (!context)
        return;

    void** vtable =
        *reinterpret_cast<void***>(context);

    UINT repairedSlots = 0;

    struct Slot { size_t index; void* hook; };
    const Slot slots[] = {
        { 12, reinterpret_cast<void*>(&HookDrawIndexed) },
        { 13, reinterpret_cast<void*>(&HookDraw) },
        { 20, reinterpret_cast<void*>(&HookDrawIndexedInstanced) },
        { 21, reinterpret_cast<void*>(&HookDrawInstanced) },
        { 38, reinterpret_cast<void*>(&HookDrawAuto) },
        { 39, reinterpret_cast<void*>(&HookDrawIndexedInstancedIndirect) },
        { 40, reinterpret_cast<void*>(&HookDrawInstancedIndirect) },
    };
    bool intact = true;
    for (const Slot& slot : slots)
        intact = intact && vtable[slot.index] == slot.hook;

    // The slots are restored about once a frame. Open the whole range with
    // one protection change instead of two per slot, and skip the
    // instruction-cache flush: these are data pointers, not code.
    if (!intact)
    {
        DWORD oldProtect = 0;
        const SIZE_T bytes = (40 - 12 + 1) * sizeof(void*);
        if (VirtualProtect(&vtable[12], bytes, PAGE_EXECUTE_READWRITE,
                &oldProtect))
        {
            for (const Slot& slot : slots)
            {
                if (vtable[slot.index] == slot.hook) continue;
                InterlockedExchangePointer(&vtable[slot.index], slot.hook);
                ++repairedSlots;
            }
            DWORD unused = 0;
            VirtualProtect(&vtable[12], bytes, oldProtect, &unused);
        }
    }

    if (repairedSlots > 0)
    {
        static std::atomic<uint64_t>
            s_rearmLogCount{ 0 };

        const uint64_t rearmIndex =
            s_rearmLogCount.fetch_add(
                1,
                std::memory_order_relaxed
            ) + 1;

        // Keep diagnostics useful without flooding the log.
        if (rearmIndex <= 20 ||
            (rearmIndex % 1000) == 0)
        {
            std::ostringstream log;
            log
                << "*** DRAW HOOKS REARMED"
                << " Index=" << rearmIndex
                << " Frame="
                << g_frame.load(std::memory_order_relaxed)
                << " Reason="
                << (reason ? reason : "Unknown")
                << " Slots=" << repairedSlots
                << " Context=" << context
                << " VTable=" << vtable;

            ContextLog(log.str());
        }
    }
}


static ID3D11Device* g_trackedDevice = nullptr;
static void** g_hookedContextVtable = nullptr;

// Releases hook-owned references to swapchain/world/render targets before a
// resize, mode switch or device recreation. When deviceChanged is true, also
// tears down all device-bound shaders, buffers, states and deferred contexts.
static void ContextHookResetResources(bool deviceChanged, ID3D11DeviceContext* immediate = nullptr)
{
    // 1. Drop backbuffer ownership first so IDXGISwapChain::ResizeBuffers can
    //    never fail with DXGI_ERROR_INVALID_CALL due to an outstanding ref.
    RegisterSwapchainBuffer(nullptr);
    ReleaseUpscaleFallbackRTV();

    // 2. Drop KEX world target & view references and all render-size targets.
    ReleaseDLSSLowResWorldTargets();
    g_vmMaskFailed = false;
    g_v19Viewmodel = V19ViewmodelPhaseState{};
    g_vmDiag = ViewmodelDiag{};
    g_viewmodelProjection = false;
    g_viewmodelProjectionFrame = UINT64_MAX;
    g_underwaterDistortion = 0.0f;

    if (g_worldSceneColorSRV) { g_worldSceneColorSRV->Release(); g_worldSceneColorSRV = nullptr; }
    if (g_sceneColorSRVSourceTexture) { g_sceneColorSRVSourceTexture->Release(); g_sceneColorSRVSourceTexture = nullptr; }
    if (g_worldSceneColorTexture) { g_worldSceneColorTexture->Release(); g_worldSceneColorTexture = nullptr; }
    if (g_worldDepthTexture) { g_worldDepthTexture->Release(); g_worldDepthTexture = nullptr; }
    if (g_worldDepthStaging) { g_worldDepthStaging->Release(); g_worldDepthStaging = nullptr; }

    g_dlssWorldPairCapturedFrame = UINT64_MAX;
    g_dlssWorldInitializedFrame = UINT64_MAX;
    g_dlssPostProcessFrame = UINT64_MAX;
    g_dlssLowResDrawFrame = UINT64_MAX;
    g_dlssLowResDrawCount = 0;
    g_lastWorldDepthClearFrame = UINT64_MAX;
    g_lastWorldColorClearFrame = UINT64_MAX;
    g_worldRedirectDisabled = false;
    g_worldRedirectFrame = UINT64_MAX;
    g_worldHandoffMissed = 0;
    g_havePreLowResWorldViewports = false;
    g_preLowResWorldViewportCount = 0;
    g_currentRTV0 = nullptr;
    g_currentDSV = nullptr;

    // 3. Native depth, screen-space phase, bloom, camera motion, upscaler guides.
    ReleaseNativeFullResDepthReplayDSV();
    g_nativeFullResDepthReplayFrame = UINT64_MAX;
    g_nativeFullResDepthReplayClearFrame = UINT64_MAX;
    g_nativeFullResDepthReplayCount = 0;
    g_nativeDepthCopyFrame = UINT64_MAX;

    ReleaseNativeScreenDepthSRV();
    ReleaseNativeScreenColorSnapshots();
    g_nativeScreenSpacePhaseFrame = UINT64_MAX;
    g_nativeScreenSpacePhaseActive = false;

    ReleaseBloomResources(deviceChanged);
    ReleaseCameraMotionResources(deviceChanged);

    ObjectMotionRelease();
    g_objectMotion.failed = false;
    g_objectMotion.current.clear();
    g_objectMotion.previous.clear();
    g_objectMotion.previousByMesh.clear();
    g_objectMotion.frame = UINT64_MAX;
    g_objectMotion.previousFrame = UINT64_MAX;
    g_objectMotion.clearedFrame = UINT64_MAX;
    g_objectMotion.vpValid = false;
    g_objectMotion.previousVPValid = false;

    GuideMaskRelease();
    g_guideMask.failed = false;
    g_guideMask.frame = UINT64_MAX;

    // 4. Reset camera history and raw buffer/projection caches so stale KEX
    //    pointers cannot be dereferenced after KEX rebuilds its resources.
    g_currentWorldCamera = WorldCameraState{};
    g_previousWorldCamera = WorldCameraState{};
    g_currentWorldJitter = WorldJitterState{};
    g_previousWorldJitter = WorldJitterState{};
    g_lastWorldProjectionFrame = UINT64_MAX;
    g_constantBufferCount = 0;
    std::memset(g_constantBuffers, 0, sizeof(g_constantBuffers));
    g_activeMappedConstantBuffers.clear();
    ReleaseActiveProjectionCapturedState();
    g_activeProjection = ActiveProjectionState{};

    if (deviceChanged)
    {
        ClearStateDescCaches();
        TextureFilteringReleaseCache();
        ReleaseDepthCopybackResources();
        ReleaseWorldColorStretchResources();
        WetSurfacesRelease();
        GpuProfiler::Reset();
        CreatureCapture::Reset();
        LevelGeometryResetDevice();
        SmokeTextures::Reset();
        ObjectBounds::Reset();

        KexActorDrawIndex::Reset();
        KexMutantDrawLights::Reset();
        KexAnimLights::Reset();
        KexMaterialGlow::Reset();

        g_actorShadows.Reset();
        g_screenSpaceGI.Shutdown();
        g_water.Shutdown();
        g_smoke.Shutdown();
        g_volumetric.Shutdown();
        g_translucent.Shutdown();
        g_itemShadows.Shutdown();
        g_muzzleFlash.Shutdown();
        g_actorVelocity.Shutdown();
        g_actorMotionBlur.Shutdown();
        g_debanding.Shutdown();
        g_settingsMenu.Shutdown();

        g_hookedContextVtable = nullptr;
        g_immediateContextHooksInstalled.store(false, std::memory_order_release);
    }

    // Unbind render targets and flush so DXGI releases internal backbuffer refs.
    if (immediate)
    {
        ID3D11RenderTargetView* nullRTVs[8]{};
        if (g_originalOMSetRenderTargets)
            g_originalOMSetRenderTargets(immediate, 8, nullRTVs, nullptr);
        else
            immediate->OMSetRenderTargets(8, nullRTVs, nullptr);
        immediate->Flush();
    }
}

static void ContextHookPrepareUpscalerHotSwap()
{
    ID3D11DeviceContext* immediate = nullptr;
    if (g_trackedDevice)
        g_trackedDevice->GetImmediateContext(&immediate);
    ContextHookResetResources(false, immediate);
    if (immediate) immediate->Release();
}

void ContextHookOnBeforeResize(IDXGISwapChain* swapChain)
{
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* immediate = nullptr;
    if (swapChain && SUCCEEDED(swapChain->GetDevice(__uuidof(ID3D11Device),
            reinterpret_cast<void**>(&device))) && device)
    {
        device->GetImmediateContext(&immediate);
    }
    const bool deviceChanged = device && g_trackedDevice && device != g_trackedDevice;
    ContextLog(std::string("[DISPLAY] Pre-resize teardown DeviceChanged=") +
        (deviceChanged ? "1" : "0"));
    SS2HookLogFlush();
    ContextHookResetResources(deviceChanged, immediate);
    if (device) g_trackedDevice = device;
    if (immediate) immediate->Release();
    if (device) device->Release();
}

void ContextHookOnAfterResize(IDXGISwapChain* swapChain, UINT width, UINT height)
{
    if (!swapChain || width < 640 || height < 480) return;
    ID3D11Device* device = nullptr;
    if (FAILED(swapChain->GetDevice(__uuidof(ID3D11Device),
            reinterpret_cast<void**>(&device))) || !device)
        return;
    ID3D11DeviceContext* immediate = nullptr;
    device->GetImmediateContext(&immediate);
    if (immediate)
    {
        HookDeviceContext(immediate);
        if (ss2ngx::IsInitialized())
        {
            const bool ok = ss2ngx::Resize(width, height);
            ContextLog("[DISPLAY] Post-resize upscaler update Size=" +
                std::to_string(width) + "x" + std::to_string(height) +
                " Success=" + std::to_string(ok ? 1 : 0));
        }
        else
        {
            ss2ngx::Config cfg = ss2ngx::DefaultConfig();
            cfg.applicationId = 0x01337AFFull;
            cfg.outputWidth = width;
            cfg.outputHeight = height;
            cfg.outputFromSwapChain = true;
            const bool ok = ss2ngx::Initialize(device, immediate, cfg);
            ContextLog("[DISPLAY] Post-resize upscaler init Size=" +
                std::to_string(width) + "x" + std::to_string(height) +
                " Success=" + std::to_string(ok ? 1 : 0));
        }
        immediate->Release();
    }
    device->Release();
}

void ContextHookOnDeviceChanging(ID3D11Device* newDevice)
{
    if (!newDevice) return;
    if (!g_trackedDevice)
    {
        g_trackedDevice = newDevice;
        return;
    }
    const bool deviceChanged = newDevice != g_trackedDevice;
    ContextLog(std::string("[DISPLAY] SwapChain/Device rebuild detected DeviceChanged=") +
        (deviceChanged ? "1" : "0"));
    SS2HookLogFlush();
    // Only pass immediate context for flush when the device is the same; if
    // the old device is being replaced, avoid touching the old device's context.
    ID3D11DeviceContext* immediate = nullptr;
    if (!deviceChanged) newDevice->GetImmediateContext(&immediate);
    ContextHookResetResources(deviceChanged, immediate);
    if (immediate) immediate->Release();
    g_trackedDevice = newDevice;
}

// Called at every Present: repairs the Draw-family hooks and generates the
// frame's camera motion.
void ContextHookPresentMaintenance(
    ID3D11Device* device)
{
    if (!device)
        return;

    if (g_trackedDevice && g_trackedDevice != device)
        ContextHookOnDeviceChanging(device);
    else if (!g_trackedDevice)
        g_trackedDevice = device;

    ID3D11DeviceContext* context = nullptr;
    device->GetImmediateContext(&context);

    if (!context)
        return;

    // If a new device/context appeared, ensure its vtable is hooked.
    HookDeviceContext(context);

    // Repair the Draw-family hooks on every Present.
    // The runtime/game restores these slots shortly after startup,
    // while the other context hooks remain intact.
    RepairImmediateDrawHooksIfNeeded(
        context,
        "Present"
    );


    GenerateFullResolutionCameraMotion(
        device,
        context
    );

    context->Release();
}


static void STDMETHODCALLTYPE HookPSSetSamplers(
    ID3D11DeviceContext* context,
    UINT StartSlot,
    UINT NumSamplers,
    ID3D11SamplerState* const* ppSamplers)
{
    if (!g_originalPSSetSamplers) return;
    if (!context || !ppSamplers || !NumSamplers ||
        StartSlot >= D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT ||
        g_insideHookPass || IsDLSSPostProcessFrame())
    {
        g_originalPSSetSamplers(context, StartSlot, NumSamplers, ppSamplers);
        return;
    }
    const UINT count = (std::min)(NumSamplers,
        static_cast<UINT>(D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot));
    ID3D11SamplerState* remapped[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT]{};
    if (TextureFilteringRemapSamplers(context, ppSamplers, count, remapped))
    {
        g_originalPSSetSamplers(context, StartSlot, count, remapped);
        return;
    }
    g_originalPSSetSamplers(context, StartSlot, NumSamplers, ppSamplers);
}

// Timed only for the hitch log: a game waiting on the GPU (polling a query
// until a frame finishes) shows up here instead of as "Elsewhere".
using GetData_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*,
    ID3D11Asynchronous*, void*, UINT, UINT);
using Flush_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*);
static GetData_t g_originalGetData = nullptr;
static Flush_t g_originalFlush = nullptr;
static HRESULT STDMETHODCALLTYPE HookGetData(ID3D11DeviceContext* context,
    ID3D11Asynchronous* async, void* data, UINT size, UINT flags)
{
    HitchProbe::Timer hitchCall(HitchProbe::GetDataCall);
    return g_originalGetData(context, async, data, size, flags);
}
static void STDMETHODCALLTYPE HookFlush(ID3D11DeviceContext* context)
{
    HitchProbe::Timer hitchCall(HitchProbe::FlushCall);
    g_originalFlush(context);
}

void HookDeviceContext(ID3D11DeviceContext* context)
{
    if (!context)
    {
        ContextLog("HookDeviceContext received NULL");
        return;
    }

    void** currentVtable = *reinterpret_cast<void***>(context);
    if (g_immediateContextHooksInstalled.load(std::memory_order_acquire) &&
        g_hookedContextVtable == currentVtable)
    {
        return; // already installed for this vtable
    }
    g_immediateContextHooksInstalled.store(true, std::memory_order_release);
    g_hookedContextVtable = currentVtable;

    {
        void** earlyVtable =
            *reinterpret_cast<void***>(context);

        std::ostringstream log;
        log
            << "*** INSTALLING IMMEDIATE CONTEXT HOOKS"
            << " Context=" << context
            << " VTable=" << earlyVtable
            << " Frame="
            << g_frame.load(std::memory_order_relaxed)
            << " DrawIndexedBefore="
            << earlyVtable[12]
            << " DrawBefore="
            << earlyVtable[13];

        ContextLog(log.str());
    }

    static bool s_startupInitDone = false;
    if (!s_startupInitDone)
    {
        s_startupInitDone = true;
        ContextLog("*** LIGHT_DIAG_BUILD_ID=V31_EMISSIVE_SAFE_AO WORLD_MODE=NATIVE_LOWRES Extraction=KEX_ORIGINAL_REPLAY CopybackDepth=0 ViewmodelDepth=PRIVATE_D32 Detection=SHORT_RANGE_PROJECTION F9=VIEWMODEL_FRAME");
        ContextLog("[ACTOR] BUILD=V32_GROWING_LIGHT_BUFFERS Source=ContextHook.cpp");
        ActorShadowLoadConfig();
        if (g_actorShadowConfig.enabled)
        {
            ActorMeshProfiles::Load(HookIniPath());
            ContextLog("[ACTOR] Verified extra mesh profiles=" +
                std::to_string(ActorMeshProfiles::Count()));
            {
                // Compiled shadow shaders are kept with the hook's other cached
                // shaders, so only the first start after a change compiles them.
                std::wstring folder = HookIniPath();
                const size_t slash = folder.find_last_of(L"/\\");
                folder = (slash == std::wstring::npos ? std::wstring() :
                    folder.substr(0, slash + 1)) + L"SS2ShaderCache";
                CreateDirectoryW(folder.c_str(), nullptr);
                MutantScreenShadows::ShaderCacheFolder() = folder;
            }
            g_actorShadows.BeginPrecompile();
            ContextLog("[ACTOR] Shader compilation started on background thread");
        }
        ContextLog("*** DLSS TEMPORAL FIX V26: CameraMatrices=UNJITTERED MotionVectors=UNJITTERED Jitter=VIEWPORT_RENDER_PIXEL_SPACE NGXJitter=SEPARATE");
    }

    void** vtable =
        *reinterpret_cast<void***>(context);

    PatchContextEntry(
        vtable,
        33,
        reinterpret_cast<void*>(&HookOMSetRenderTargets),
        reinterpret_cast<void**>(&g_originalOMSetRenderTargets),
        "ID3D11DeviceContext::OMSetRenderTargets"
    );

    PatchContextEntry(
        vtable,
        34,
        reinterpret_cast<void*>(&HookOMSetRenderTargetsAndUAVs),
        reinterpret_cast<void**>(&g_originalOMSetRenderTargetsAndUAVs),
        "ID3D11DeviceContext::OMSetRenderTargetsAndUnorderedAccessViews"
    );

    PatchContextEntry(
        vtable,
        8,
        reinterpret_cast<void*>(&HookPSSetShaderResources),
        reinterpret_cast<void**>(&g_originalPSSetShaderResources),
        "ID3D11DeviceContext::PSSetShaderResources"
    );

    PatchContextEntry(
        vtable,
        10,
        reinterpret_cast<void*>(&HookPSSetSamplers),
        reinterpret_cast<void**>(&g_originalPSSetSamplers),
        "ID3D11DeviceContext::PSSetSamplers"
    );

    PatchContextEntry(
        vtable,
        12,
        reinterpret_cast<void*>(
            &HookDrawIndexed
            ),
        reinterpret_cast<void**>(
            &g_originalDrawIndexed
            ),
        "ID3D11DeviceContext::DrawIndexed"
    );

    PatchContextEntry(
        vtable,
        13,
        reinterpret_cast<void*>(
            &HookDraw
            ),
        reinterpret_cast<void**>(
            &g_originalDraw
            ),
        "ID3D11DeviceContext::Draw"
    );

    PatchContextEntry(
        vtable,
        20,
        reinterpret_cast<void*>(
            &HookDrawIndexedInstanced
            ),
        reinterpret_cast<void**>(
            &g_originalDrawIndexedInstanced
            ),
        "ID3D11DeviceContext::DrawIndexedInstanced"
    );

    PatchContextEntry(
        vtable,
        21,
        reinterpret_cast<void*>(
            &HookDrawInstanced
            ),
        reinterpret_cast<void**>(
            &g_originalDrawInstanced
            ),
        "ID3D11DeviceContext::DrawInstanced"
    );
    if (HitchProbe::Enabled() && !g_originalGetData)
    {
        PatchContextEntry(vtable, 29, reinterpret_cast<void*>(&HookGetData),
            reinterpret_cast<void**>(&g_originalGetData),
            "ID3D11DeviceContext::GetData");
        PatchContextEntry(vtable, 111, reinterpret_cast<void*>(&HookFlush),
            reinterpret_cast<void**>(&g_originalFlush),
            "ID3D11DeviceContext::Flush");
    }
    // Dynamic constant-buffer write tracing.
    PatchContextEntry(vtable, 14,
        reinterpret_cast<void*>(&HookMap),
        reinterpret_cast<void**>(&g_originalMap),
        "ID3D11DeviceContext::Map");

    PatchContextEntry(vtable, 15,
        reinterpret_cast<void*>(&HookUnmap),
        reinterpret_cast<void**>(&g_originalUnmap),
        "ID3D11DeviceContext::Unmap");

    // Constant-buffer discovery.
    PatchContextEntry(vtable, 7,
        reinterpret_cast<void*>(&HookVSSetConstantBuffers),
        reinterpret_cast<void**>(&g_originalVSSetConstantBuffers),
        "ID3D11DeviceContext::VSSetConstantBuffers");

    PatchContextEntry(vtable, 16,
        reinterpret_cast<void*>(&HookPSSetConstantBuffers),
        reinterpret_cast<void**>(&g_originalPSSetConstantBuffers),
        "ID3D11DeviceContext::PSSetConstantBuffers");

    PatchContextEntry(vtable, 22,
        reinterpret_cast<void*>(&HookGSSetConstantBuffers),
        reinterpret_cast<void**>(&g_originalGSSetConstantBuffers),
        "ID3D11DeviceContext::GSSetConstantBuffers");

    PatchContextEntry(vtable, 62,
        reinterpret_cast<void*>(&HookHSSetConstantBuffers),
        reinterpret_cast<void**>(&g_originalHSSetConstantBuffers),
        "ID3D11DeviceContext::HSSetConstantBuffers");

    PatchContextEntry(vtable, 66,
        reinterpret_cast<void*>(&HookDSSetConstantBuffers),
        reinterpret_cast<void**>(&g_originalDSSetConstantBuffers),
        "ID3D11DeviceContext::DSSetConstantBuffers");

    PatchContextEntry(vtable, 71,
        reinterpret_cast<void*>(&HookCSSetConstantBuffers),
        reinterpret_cast<void**>(&g_originalCSSetConstantBuffers),
        "ID3D11DeviceContext::CSSetConstantBuffers");

    // Exhaustive candidate read/write tracing.
    PatchContextEntry(vtable, 25,
        reinterpret_cast<void*>(&HookVSSetShaderResources),
        reinterpret_cast<void**>(&g_originalVSSetShaderResources),
        "ID3D11DeviceContext::VSSetShaderResources");

    PatchContextEntry(vtable, 31,
        reinterpret_cast<void*>(&HookGSSetShaderResources),
        reinterpret_cast<void**>(&g_originalGSSetShaderResources),
        "ID3D11DeviceContext::GSSetShaderResources");

    PatchContextEntry(vtable, 38,
        reinterpret_cast<void*>(&HookDrawAuto),
        reinterpret_cast<void**>(&g_originalDrawAuto),
        "ID3D11DeviceContext::DrawAuto");

    PatchContextEntry(vtable, 39,
        reinterpret_cast<void*>(&HookDrawIndexedInstancedIndirect),
        reinterpret_cast<void**>(&g_originalDrawIndexedInstancedIndirect),
        "ID3D11DeviceContext::DrawIndexedInstancedIndirect");

    PatchContextEntry(vtable, 40,
        reinterpret_cast<void*>(&HookDrawInstancedIndirect),
        reinterpret_cast<void**>(&g_originalDrawInstancedIndirect),
        "ID3D11DeviceContext::DrawInstancedIndirect");



    PatchContextEntry(vtable, 44,
        reinterpret_cast<void*>(&HookRSSetViewports),
        reinterpret_cast<void**>(&g_originalRSSetViewports),
        "ID3D11DeviceContext::RSSetViewports");

    PatchContextEntry(vtable, 46,
        reinterpret_cast<void*>(&HookCopySubresourceRegion),
        reinterpret_cast<void**>(&g_originalCopySubresourceRegion),
        "ID3D11DeviceContext::CopySubresourceRegion");

    PatchContextEntry(vtable, 47,
        reinterpret_cast<void*>(&HookCopyResource),
        reinterpret_cast<void**>(&g_originalCopyResource),
        "ID3D11DeviceContext::CopyResource");

    PatchContextEntry(vtable, 48,
        reinterpret_cast<void*>(&HookUpdateSubresource),
        reinterpret_cast<void**>(&g_originalUpdateSubresource),
        "ID3D11DeviceContext::UpdateSubresource");

    PatchContextEntry(vtable, 50,
        reinterpret_cast<void*>(&HookClearRenderTargetView),
        reinterpret_cast<void**>(&g_originalClearRenderTargetView),
        "ID3D11DeviceContext::ClearRenderTargetView");

    PatchContextEntry(vtable, 53,
        reinterpret_cast<void*>(&HookClearDepthStencilView),
        reinterpret_cast<void**>(&g_originalClearDepthStencilView),
        "ID3D11DeviceContext::ClearDepthStencilView");



    PatchContextEntry(vtable, 57,
        reinterpret_cast<void*>(&HookResolveSubresource),
        reinterpret_cast<void**>(&g_originalResolveSubresource),
        "ID3D11DeviceContext::ResolveSubresource");

    // The hook's own passes run their recorded command lists through the
    // original ExecuteCommandList (slot 58), which is not hooked.
    if (!g_originalExecuteCommandList)
        g_originalExecuteCommandList =
            reinterpret_cast<ExecuteCommandList_t>(vtable[58]);

    PatchContextEntry(vtable, 59,
        reinterpret_cast<void*>(&HookHSSetShaderResources),
        reinterpret_cast<void**>(&g_originalHSSetShaderResources),
        "ID3D11DeviceContext::HSSetShaderResources");

    PatchContextEntry(vtable, 63,
        reinterpret_cast<void*>(&HookDSSetShaderResources),
        reinterpret_cast<void**>(&g_originalDSSetShaderResources),
        "ID3D11DeviceContext::DSSetShaderResources");

    PatchContextEntry(vtable, 67,
        reinterpret_cast<void*>(&HookCSSetShaderResources),
        reinterpret_cast<void**>(&g_originalCSSetShaderResources),
        "ID3D11DeviceContext::CSSetShaderResources");


}

void HookDeviceContextEarlyFromDevice(
    ID3D11Device* device)
{
    if (!device)
    {
        ContextLog(
            "*** EARLY CONTEXT HOOK: device is NULL"
        );
        return;
    }

    ID3D11DeviceContext* context = nullptr;
    device->GetImmediateContext(&context);

    if (!context)
    {
        ContextLog(
            "*** EARLY CONTEXT HOOK: GetImmediateContext returned NULL"
        );
        return;
    }

    {
        void** vtable =
            *reinterpret_cast<void***>(context);

        std::ostringstream log;
        log
            << "*** EARLY CONTEXT HOOK REQUEST"
            << " Device=" << device
            << " Context=" << context
            << " VTable=" << vtable
            << " DrawIndexed[12]=" << vtable[12]
            << " Draw[13]=" << vtable[13]
            << " Frame="
            << g_frame.load(std::memory_order_relaxed);

        ContextLog(log.str());
    }

    HookDeviceContext(context);

    context->Release();
}

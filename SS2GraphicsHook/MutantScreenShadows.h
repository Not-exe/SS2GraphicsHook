#pragma once

// Geometry-based dynamic-object shadows. Replay the original vertex shader
// into stream output, preserving posed triangles, then rasterize six light-space
// depth slices per KEX-assigned positional light and frame-local actor. A camera
// depth + R8_UINT ID mask still rejects actors as receivers.
//
// Capture(...) remains the legacy mutant auto-grouping path.
// CaptureWithActorId(...) accepts a caller-supplied 1..255 ID.
// CaptureWithActorKey(...) accepts a caller-defined per-frame object key and
// allocates/reuses a collision-free R8_UINT ID automatically.
//
// This does not assume the shared VB is posed or know KEX's skinning/instance
// transform format.
#include <Windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <DirectXMath.h>
#include <algorithm>
#include <atomic>
#include <string>
#include <thread>
#include <vector>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

class MutantScreenShadows
{
public:
    using DrawIndexedFn = void (STDMETHODCALLTYPE*)(
        ID3D11DeviceContext*, UINT, UINT, INT);
    using SetTargetsFn = void (STDMETHODCALLTYPE*)(
        ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*,
        ID3D11DepthStencilView*);
    using ExecuteFn = void (STDMETHODCALLTYPE*)(
        ID3D11DeviceContext*, ID3D11CommandList*, BOOL);

    ~MutantScreenShadows() { if (!SS2IsProcessTerminating()) Reset(); }
    void Reset()
    {
        Drop(actorIdRTV_); Drop(actorIdSRV_); Drop(actorId_);
        Drop(actorIdDepthRTV_); Drop(actorIdDepthSRV_); Drop(actorIdDepth_);
        Drop(actorNormalRTV_); Drop(actorNormalSRV_); Drop(actorNormal_);
        Drop(shadowRTV_); Drop(shadowSRV_); Drop(shadow_);
        Drop(outputRTV_); Drop(output_);
        Drop(maskPS_); Drop(maskNormalPS_); Drop(fullVS_); Drop(tracePS_); Drop(filterPS_);
        Drop(captureGS_); Drop(lightVS_); Drop(lightLayout_);
        Drop(captureAlphaGS_); Drop(lightAlphaVS_); Drop(lightAlphaPS_);
        Drop(lightAlphaLayout_); Drop(alphaCB_); Drop(glowPS_); Drop(glowCB_);
        glowCBValue_ = -1.0f;
        Drop(upsamplePS_); Drop(traceRTV_); Drop(traceSRV_); Drop(trace_);
        traceWidth_ = traceHeight_ = 0;
        Drop(shadowTileCS_); Drop(filterHPS_); Drop(filterVPS_);
        Drop(shadowTileUAV_); Drop(shadowTileSRV_); Drop(shadowTile_);
        shadowTileWidth_ = shadowTileHeight_ = 0;
        Drop(shadowTempRTV_); Drop(shadowTempSRV_); Drop(shadowTemp_);
        Drop(lightDSVState_); Drop(lightRaster_);
        for (auto& d : lightDSV_) Drop(d);
        Drop(lightSRV_); Drop(lightTexture_);
        Drop(tileUAV_); Drop(tileSRV_); Drop(tileTexture_); Drop(tileCS_);
        ReleaseRoom(true);
        ReleaseVolumeMaps(); Drop(volumeCB_);
        exportFrame_ = UINT64_MAX;
        Drop(roomVS_); Drop(roomPS_); Drop(roomConvertCS_); Drop(roomConvertCB_);
        lightCapacity_ = 0;
        allocatedMapResolution_ = 0;
        for (auto& batch : geometry_)
        { Drop(batch.buffer); DropAlpha(batch.alpha); batch.capacity = batch.count = 0; }
        for (auto& batch : motion_)
        { Drop(batch.buffer); batch.capacity = batch.count = 0; }
        motionCount_ = 0;
        ClearCachedGeometry();
        Drop(equalDepth_); Drop(depthOff_); Drop(noCull_);
        Drop(opaqueBlend_); Drop(constantBuffer_); Drop(faceBuffer_);
        Drop(actorIdBuffer_);
        Drop(deferred_); Drop(device_);
        width_ = height_ = 0; geometryCount_ = lightCount_ =
            secondaryMapCount_ = 0;
        pipelineInitMs_ = pipelineDeviceInitMs_ =
            screenResourcesInitMs_ = lightMapInitMs_ = 0;
        ResetFrameTracking();
    }
    bool HasActors(uint64_t frame) const
    { return frame_ == frame && (geometryCount_ > 0 || cacheUsedCount_ > 0); }
    // This frame's captured actor geometry (clip-space float4 per vertex),
    // for consumers that reuse the capture, such as actor motion vectors.
    // Motion-only meshes (moving platforms) follow the shadow geometry.
    UINT CapturedBatchCount(uint64_t frame) const
    { return frame_ == frame ? geometryCount_ + motionCount_ : 0u; }
    bool CapturedBatch(UINT index, ID3D11Buffer** buffer, UINT* vertices,
        uint64_t* actorKey) const
    {
        if (!buffer || !vertices || !actorKey) return false;
        if (index >= geometryCount_)
        {
            index -= geometryCount_;
            if (index >= motionCount_ || !motion_[index].buffer) return false;
            *buffer = motion_[index].buffer;
            *vertices = motion_[index].count;
            *actorKey = motion_[index].actorKey;
            return true;
        }
        // World props are not refreshed every frame, so they have no
        // frame-to-frame motion to offer.
        if (geometry_[index].groupKey) return false;
        *buffer = geometry_[index].buffer;
        *vertices = geometry_[index].count;
        *actorKey = geometry_[index].actorKey;
        return true;
    }
    UINT CaptureCount() const { return captures_; }
    UINT64 PipelineInitMs() const { return pipelineInitMs_; }
    UINT64 PipelineDeviceInitMs() const { return pipelineDeviceInitMs_; }
    UINT64 ScreenResourcesInitMs() const { return screenResourcesInitMs_; }
    UINT64 LightMapInitMs() const { return lightMapInitMs_; }
    UINT LightMapCapacity() const { return lightCapacity_; }
    UINT ShadowMapResolution() const { return mapResolution_; }
    // Changes rebuild the light-depth array at the next Composite. Keep posed
    // geometry and light tracking intact; allocation commits only on success.
    void ConfigureShadowMapResolution(UINT resolution)
    {
        switch (resolution)
        {
        case 256: case 512: case 1024: case 2048:
            mapResolution_ = resolution;
            break;
        default:
            mapResolution_ = kDefaultMapResolution;
            break;
        }
    }
    // Folder for compiled shadow shaders (SS2ShaderCache beside the INI).
    // Set before BeginPrecompile; empty = no disk cache.
    static std::wstring& ShaderCacheFolder()
    { static std::wstring folder; return folder; }
    void BeginPrecompile()
    {
        auto& shaders = Precompiled();
        LONG expected = 0;
        if (!shaders.state.compare_exchange_strong(expected, 1)) return;
        HANDLE thread = CreateThread(nullptr, 0, &CompileThread,
            &shaders, 0, nullptr);
        if (thread) CloseHandle(thread);
        else
        {
            shaders.error = "Actor shader worker could not start";
            shaders.state.store(3);
        }
    }
    // The background shadow-shader build: 0 not started, 1 compiling,
    // 2 ready, 3 failed (for the settings menu's status line).
    static LONG ShaderState() { return Precompiled().state.load(); }
    UINT SecondaryLightCount() const { return secondaryMapCount_; }
    UINT ActorCount() const { return actorCount_; }
    UINT GeometryBatchCount() const { return geometryCount_; }
    UINT CachedBatchCount() const { return cacheUsedCount_; }
    UINT MappedActorCount() const { return lightCount_; }
    UINT MaxMappedActorCount() const { return kMaxLights; }
    UINT HighestActorId() const { return highestActorId_; }
    UINT VerifiedLightCount() const
    {
        UINT count = 0;
        for (UINT i=0; i<lightCount_; ++i)
            if (pointValid_[i] && pointSource_[i] == 2) ++count;
        return count;
    }
    UINT HeldLightCount() const
    {
        UINT count = 0;
        for (UINT i=0; i<lightCount_; ++i)
            if (pointValid_[i] && pointSource_[i] == 1) ++count;
        return count;
    }
    UINT ZeroLightCount() const
    {
        UINT count = 0;
        for (UINT i=0; i<lightCount_; ++i)
            if (zeroPositionSeen_[i] && pointSource_[i] == 0) ++count;
        return count;
    }
    UINT UnavailableLightCount() const
    {
        UINT count = 0;
        for (UINT i=0; i<lightCount_; ++i)
            if (pointSource_[i] == 0 && !zeroPositionSeen_[i]) ++count;
        return count;
    }
    ID3D11Texture2D* Output() const { return output_; }
    ID3D11ShaderResourceView* ActorIdSRV() const { return actorIdSRV_; }
    const std::string& Error() const { return error_; }
    UINT ActorIdForKey(uint64_t frame, uint64_t key) const
    {
        if (frame_ != frame || key == 0) return 0;
        for (UINT i=0; i<actorKeyCount_; ++i)
            if (actorKeys_[i].key == key) return actorKeys_[i].id;
        return 0;
    }
    void ConfigureLightTransitions(UINT riseFrames, UINT fadeFrames,
        UINT holdFrames, float brightnessReference)
    {
        riseFrames_ = (std::max)(1u, (std::min)(riseFrames, 30u));
        fadeFrames_ = (std::max)(1u, (std::min)(fadeFrames, 60u));
        holdFrames_ = (std::min)(holdFrames, 4u);
        brightnessReference_ = (std::max)(0.1f,
            (std::min)(brightnessReference, 32.0f));
    }

    // Independent of the optional broad camera-depth occluder.
    void ConfigureFloorSeparation(bool enabled, UINT steps, float bias, UINT upAxis)
    {
        floorSeparation_ = enabled;
        floorSteps_ = (std::max)(4u, (std::min)(steps, 20u));
        floorBias_ = (std::max)(0.03f, (std::min)(bias, 0.5f));
        floorUpAxis_ = (std::min)(upAxis, 2u);
    }
    void ConfigureReceiverOcclusion(UINT steps, float radius,
        float lightRelief)
    {
        occluderSteps_ = (std::max)(0u, (std::min)(steps, 20u));
        occluderRadius_ = (std::max)(0.08f,
            (std::min)(radius, 0.8f));
        receiverLightRelief_ = (std::max)(0.0f,
            (std::min)(lightRelief, 1.0f));
    }
    // The room occluder exists to stop a shadow leaking through a wall or
    // floor into another space. Geometry narrower than this extent (pipes,
    // rails, cables) between caster and receiver does not qualify: the shadow
    // continues past it along the light direction. 0 = any surface blocks.
    void ConfigureOccluderBarrier(float extent)
    { occluderBarrierExtent_ = (std::max)(0.0f, (std::min)(extent, 8.0f)); }
    // 0 = all mapped KEX sources; 1 = primary only; 2 = secondary only.
    // This is an isolation aid, not a change to source tracking.
    void ConfigureSourceIsolation(UINT mode)
    { sourceIsolation_ = (std::min)(mode, 2u); }
    void ConfigureSourceDistances(float primary, float secondary)
    {
        primaryMaxDistance_ = (std::max)(0.25f,
            (std::min)(primary, 120.0f));
        secondaryMaxDistance_ = (std::max)(0.25f,
            (std::min)(secondary, 120.0f));
    }
    void ConfigureSecondaryLightRatio(float ratio)
    { secondaryMinLightRatio_ = (std::max)(0.0f,
        (std::min)(ratio, 0.95f)); }
    // Penumbra model. lightSize is the emitter diameter in world units: the
    // shadow edge widens with the caster-to-receiver distance and stays tight
    // at contact. maxTexels bounds the filter footprint in shadow-map texels.
    void ConfigureSoftShadows(float lightSize, float maxTexels)
    {
        lightSize_ = (std::max)(0.0f, (std::min)(lightSize, 4.0f));
        maxPenumbraTexels_ = (std::max)(1.5f, (std::min)(maxTexels, 24.0f));
    }
    // How dark a shadow gets. Model 1: a shadow takes away the share of the
    // receiver's light that its source provides, so where one light lights
    // a room its shadows stay dark all the way out. ambient is the fill
    // light no shadow removes. Model 0: the older distance fade.
    void ConfigureShadowDarkness(UINT model, float ambient)
    {
        shadowModel_ = model ? 1u : 0u;
        shadowAmbient_ = (std::max)(0.005f, (std::min)(ambient, 2.0f));
    }
    // Characters and props receive shadows from all casters, their own
    // included. gap: how far (world units) a caster must be from the
    // receiving surface to shadow it, so a body's lit skin is not speckled
    // by its own depth (raise it if characters show dark stripes).
    // Whether prop shadows may land on walls and ceilings (floors always).
    void ConfigurePropWallShadows(bool enabled) { propWallShadows_ = enabled; }
    // Whether props (furniture, crates) receive shadows on themselves.
    void ConfigurePropSelfShadows(bool enabled) { propSelfShadow_ = enabled; }
    // Characters' own surfaces use the model's smooth (interpolated vertex)
    // normals for their self-shadowing instead of normals rebuilt from the
    // depth buffer, which are flat per triangle and showed the low polygon
    // count as flat light and dark panels. Off: the depth normals, as before.
    void ConfigureSmoothNormals(bool enabled) { smoothNormals_ = enabled; }

    // The game's vertex shaders whose outputs start SV_Position, NORMAL (o0,
    // o1): only their draws can feed the smooth-normal mask shader. Every
    // created vertex shader is noted (a freed pointer can be reused).
    static void NoteVertexShader(ID3D11VertexShader* vs, const void* code, size_t length)
    {
        if (!vs) return;
        const bool normal = OutputsPositionThenNormal(code, length);
        std::lock_guard<std::mutex> lock(NormalShaderLock());
        if (normal) NormalShaders().insert(vs);
        else NormalShaders().erase(vs);
    }
    static bool VertexShaderHasNormal(ID3D11VertexShader* vs)
    {
        if (!vs) return false;
        std::lock_guard<std::mutex> lock(NormalShaderLock());
        return NormalShaders().count(vs) != 0;
    }
    static size_t NormalShaderCount()
    {
        std::lock_guard<std::mutex> lock(NormalShaderLock());
        return NormalShaders().size();
    }
    void ConfigureActorSelfShadows(bool enabled, float gap)
    {
        actorSelfShadow_ = enabled;
        actorSelfGap_ = (std::max)(0.05f, (std::min)(gap, 2.0f));
    }
    // Frames a secondary source keeps casting after it stops being comparably
    // strong to the primary. Its shadow still scales with its own brightness,
    // so a decaying explosion fades out instead of being cut off. 0 = off.
    void ConfigureSecondaryHold(UINT frames)
    { secondaryHoldFrames_ = (std::min)(frames, 600u); }
    void ConfigureOffscreenHold(UINT frames)
    {
        offscreenHoldFrames_ = (std::min)(frames, 600u);
        if (!offscreenHoldFrames_)
            for (UINT i = 0; i < cachedCount_;)
                if (!cached_[i].groupKey) EraseCachedAt(i);
                else ++i;
    }
    // World props (crates, furniture, machinery) as shadow casters. Props
    // lit by the same light share one of the light maps; each prop's posed
    // triangles are remembered so it keeps casting while off screen.
    //   holdFrames    how long an unseen prop is remembered
    //   refreshFrames how often a prop that has not moved is captured again
    //   maxSlots      light maps props may use (the rest stay for characters)
    //   strength      prop shadow darkness relative to character shadows
    //   minGap        world distance behind a prop's surface before its
    //                 shadow starts, so a prop does not shade itself
    //   capturesPerFrame  most props captured in one frame
    //   maxDistance   how far behind a prop its shadow reaches
    void ConfigureProps(bool enabled, UINT holdFrames, UINT refreshFrames,
        UINT maxSlots, float strength, float minGap, UINT capturesPerFrame,
        float maxDistance)
    {
        propEnabled_ = enabled;
        propMaxDistance_ = (std::max)(1.0f, (std::min)(maxDistance, 120.0f));
        propCaptureBudget_ = (std::max)(1u, (std::min)(capturesPerFrame, 128u));
        propHoldFrames_ = (std::max)(1u, (std::min)(holdFrames, 216000u));
        propRefreshFrames_ = (std::max)(1u, (std::min)(refreshFrames, 600u));
        propMaxSlots_ = (std::min)(maxSlots, kMaxLights - 2u);
        propStrength_ = (std::max)(0.0f, (std::min)(strength, 1.0f));
        propMinGap_ = (std::max)(0.0f, (std::min)(minGap, 2.0f));
        if (!propEnabled_)
            for (UINT i = 0; i < cachedCount_;)
                if (cached_[i].groupKey) EraseCachedAt(i);
                else ++i;
    }
    UINT PropBatchCount() const
    {
        UINT count = 0;
        for (UINT i = 0; i < geometryCount_; ++i)
            if (geometry_[i].groupKey) ++count;
        return count;
    }
    UINT CachedPropCount() const
    {
        UINT count = 0;
        for (UINT i = 0; i < cachedCount_; ++i)
            if (cached_[i].groupKey) ++count;
        return count;
    }
    UINT ActivePropCount() const
    {
        UINT count = 0;
        for (UINT i = 0; i < cachedCount_; ++i)
            if (cached_[i].groupKey && cached_[i].active) ++count;
        return count;
    }
    UINT PropLightSlots() const { return propSliceCount_; }
    // Diagnostics: how prop draws ended in CaptureProp since the last call
    // (prepare failed, seen-list full, no light slot, no id, reused memory,
    // budget spent, capture failed, captured). Cleared when read.
    void TakePropOutcomes(UINT out[8])
    {
        std::memcpy(out, propOutcome_, sizeof(propOutcome_));
        std::memset(propOutcome_, 0, sizeof(propOutcome_));
    }

    // Per-batch world bounds (see EnsureRoomBuffers).
    struct RoomBatch { UINT first = 0, count = 0; float lo[3]{}, hi[3]{};
        unsigned char state = 0; };  // 0 unknown, 1 known, 2 empty
    struct BoundsReadback { ID3D11Buffer* staging = nullptr; UINT first = 0,
        count = 0; uint64_t frame = 0, epoch = 0; bool busy = false; };
    struct RoomPending
    {
        bool used = false, matrixSet = false;
        ID3D11Buffer* clip = nullptr;
        UINT capacity = 0, count = 0;
        uint64_t key = 0, frame = 0;
        ID3D11Query* query = nullptr;
        float inverseVP[16]{};
    };

    // ---- Light-space room occlusion ----
    // The room's own walls and floors are captured once from the world
    // draws (in camera clip space), turned into world space, and drawn into
    // a second depth cube per light. A character's shadow then only falls
    // where the room does not already hide the receiver from that light.
    void ConfigureRoomOcclusion(bool enabled, UINT resolution, float bias,
        UINT capturesPerFrame)
    {
        roomEnabled_ = enabled;
        roomResolution_ = (resolution == 256 || resolution == 512 ||
            resolution == 1024) ? resolution : 512u;
        roomBias_ = (std::max)(0.05f, (std::min)(bias, 2.0f));
        roomCaptureBudget_ = (std::max)(1u, (std::min)(capturesPerFrame, 256u));
    }
    bool RoomOcclusionEnabled() const { return roomEnabled_; }
    UINT RoomBatchCount() const { return roomBatches_; }
    UINT RoomVertexCount() const { return roomVertices_; }
    UINT RoomFailedCount() const { return roomFailed_; }
    UINT RoomFullCount() const { return roomFull_; }
    UINT RoomSlotsRendered() const { return roomSlotsRendered_; }
    UINT RoomReadyMask() const { return roomReadyMask_; }

    // ---- Shared with the volumetric light ----
    // One face of a light's depth cube: the same matrix every map here uses
    // (faces +X, -X, +Y, -Y, +Z, -Z; 90 degrees; depth 0.1 to 128).
    static void FaceMatrix(const float eye[3], UINT face, float out[16])
    {
        using namespace DirectX;
        static const float axes[6][6] = {
            { 1,0,0, 0,1,0 }, {-1,0,0, 0,1,0},
            { 0,1,0, 0,0,-1 }, { 0,-1,0, 0,0,1 },
            { 0,0,1, 0,1,0 }, { 0,0,-1, 0,1,0 }
        };
        const XMVECTOR position = XMVectorSet(eye[0], eye[1], eye[2], 1);
        const XMVECTOR forward = XMVectorSet(axes[face][0], axes[face][1],
            axes[face][2], 0);
        const XMVECTOR up = XMVectorSet(axes[face][3], axes[face][4],
            axes[face][5], 0);
        const XMMATRIX matrix = XMMatrixMultiply(
            XMMatrixLookToLH(position, forward, up),
            XMMatrixPerspectiveFovLH(XM_PIDIV2, 1.0f, 0.1f, 128.0f));
        XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(out), matrix);
    }
    // The character/prop shadow maps drawn this frame: their light
    // positions and depth array (slice = slot * 6 + face).
    bool ActorMapsForFrame(uint64_t frame) const
    { return exportFrame_ == frame && lightSRV_ != nullptr; }
    UINT ActorMapCount() const { return exportCount_; }
    bool ActorMapLight(UINT slot, float out[3]) const
    {
        if (slot >= kMaxLights || !exportValid_[slot]) return false;
        std::memcpy(out, exportPositions_[slot], sizeof(float) * 3);
        return true;
    }
    ID3D11ShaderResourceView* ActorMapSRV() const { return lightSRV_; }
    UINT ActorMapResolution() const { return allocatedMapResolution_; }
    bool HasRoomGeometry() const { return roomVertices_ > 0 && roomWorld_; }

    // Room-only depth cubes for arbitrary lights (the volumetric light's).
    // A light's cube is drawn when it is new or has moved; when more of the
    // room has been captured, one stale cube is redrawn per frame.
    bool RenderVolumeRoomMaps(ID3D11DeviceContext* immediate,
        const float (*lights)[4], UINT count, UINT resolution, float radius,
        ExecuteFn execute)
    {
        volumeCullRadius_ = (std::max)(4.0f, radius);
        if (!immediate || !deferred_ || !roomVS_ || !roomPS_ || !lightLayout_ ||
            !roomWorld_ || !roomVertices_ || !lights) return false;
        count = (std::min)(count, kVolumeLights);
        if (resolution != 256 && resolution != 512 && resolution != 1024)
            resolution = 256;
        if (!EnsureVolumeMaps(resolution)) return false;
        UINT render[kVolumeLights]{};
        UINT renderCount = 0;
        bool refreshed = false;
        // At most a few cubes are drawn per frame, so a burst of new or
        // moved lights is spread over frames instead of one long frame. A
        // light whose cube is not drawn yet is reported not ready.
        volumeReadyMask_ = 0;
        for (UINT i = 0; i < count; ++i)
        {
            if (lights[i][3] <= 0.0f) continue; // Unused slot.
            uint64_t stamp = 1469598103934665603ull;
            for (UINT axis = 0; axis < 3; ++axis)
            {
                const int32_t q = static_cast<int32_t>(std::lround(
                    lights[i][axis] * 64.0f));
                stamp = (stamp ^ static_cast<uint32_t>(q)) * 1099511628211ull;
            }
            const bool moved = volumeStamp_[i] != stamp;
            const bool budget = renderCount < kRoomRedrawsPerFrame;
            if (!moved) volumeReadyMask_ |= 1u << i;
            if (budget && (moved || (volumeDirty_[i] && !refreshed)))
            {
                volumeReadyMask_ |= 1u << i;
                render[renderCount++] = i;
                if (!moved) refreshed = true;
                volumeStamp_[i] = stamp;
                volumeDirty_[i] = false;
                std::memcpy(volumeLight_[i], lights[i], sizeof(float) * 3);
            }
        }
        volumeRendered_ = renderCount;
        if (!renderCount) return true;
        ID3D11DeviceContext* dc = deferred_;
        dc->ClearState();
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(dc->Map(volumeCB_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) ||
            !mapped.pData)
        {
            ID3D11CommandList* discard = nullptr;
            dc->FinishCommandList(FALSE, &discard);
            Drop(discard);
            return false;
        }
        auto* constants = static_cast<ShadowConstants*>(mapped.pData);
        std::memset(constants, 0, sizeof(ShadowConstants));
        for (UINT i = 0; i < count; ++i)
            for (UINT face = 0; face < kFaces; ++face)
                FaceMatrix(lights[i], face, constants->lightVP[i * kFaces + face]);
        dc->Unmap(volumeCB_, 0);
        D3D11_VIEWPORT viewport{};
        viewport.Width = viewport.Height = float(resolution);
        viewport.MaxDepth = 1.0f;
        dc->RSSetViewports(1, &viewport);
        dc->RSSetState(lightRaster_);
        dc->OMSetDepthStencilState(lightDSVState_, 0);
        dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        dc->IASetInputLayout(lightLayout_);
        UINT stride = sizeof(float) * 4, offset = 0;
        dc->IASetVertexBuffers(0, 1, &roomWorld_, &stride, &offset);
        dc->VSSetShader(roomVS_, nullptr, 0);
        dc->VSSetConstantBuffers(0, 1, &volumeCB_);
        dc->VSSetConstantBuffers(1, 1, &faceBuffer_);
        dc->PSSetShader(roomPS_, nullptr, 0);
        for (UINT n = 0; n < renderCount; ++n)
            for (UINT face = 0; face < kFaces; ++face)
            {
                const UINT slice = render[n] * kFaces + face;
                D3D11_MAPPED_SUBRESOURCE mapFace{};
                if (FAILED(dc->Map(faceBuffer_, 0, D3D11_MAP_WRITE_DISCARD, 0,
                        &mapFace)) || !mapFace.pData) continue;
                FaceConstants faceData{};
                faceData.index = slice;
                std::memcpy(mapFace.pData, &faceData, sizeof(faceData));
                dc->Unmap(faceBuffer_, 0);
                dc->ClearDepthStencilView(volumeDSV_[slice], D3D11_CLEAR_DEPTH,
                    1.0f, 0);
                dc->OMSetRenderTargets(0, nullptr, volumeDSV_[slice]);
                DrawRoomNear(dc, volumeLight_[render[n]], face, volumeCullRadius_);
            }
        dc->OMSetRenderTargets(0, nullptr, nullptr);
        ID3D11CommandList* list = nullptr;
        if (FAILED(dc->FinishCommandList(FALSE, &list)) || !list) return false;
        if (execute) execute(immediate, list, TRUE);
        else immediate->ExecuteCommandList(list, TRUE);
        list->Release();
        return true;
    }
    ID3D11ShaderResourceView* VolumeRoomSRV() const { return volumeSRV_; }
    // Lights whose room cube matches their current position.
    UINT VolumeRoomReadyMask() const { return volumeReadyMask_; }
    UINT VolumeRoomResolution() const { return volumeResolution_; }
    UINT VolumeMapsRendered() const { return volumeRendered_; }
    // One solid world draw. key identifies the draw (buffers, range,
    // shader); each is captured once. Returns 1 when captured now.
    UINT CaptureRoom(ID3D11DeviceContext* context, uint64_t frame,
        ID3D11Texture2D* worldColor, uint64_t key, UINT indices, UINT start,
        INT base, DrawIndexedFn drawOriginal)
    {
        if (!roomEnabled_ || !drawOriginal || !key || !context) return 0;
        if (indices < 3 || indices % 3 || indices > kRoomMaxCaptureIndices)
            return 0;
        if (roomKeys_.find(key) != roomKeys_.end()) return 2;
        if (roomBudgetFrame_ != frame)
        { roomBudgetFrame_ = frame; roomCapturesNow_ = 0; roomIndicesNow_ = 0; }
        if (roomCapturesNow_ >= roomCaptureBudget_) return 0;
        // Also limited by size: a few large draws are as much work as many
        // small ones. One draw is always allowed, so nothing waits forever.
        if (roomCapturesNow_ && roomIndicesNow_ + indices > kRoomIndicesPerFrame)
            return 0;
        if (roomVertices_ + indices > kRoomMaxVertices)
        { ++roomFull_; return 0; }
        if (roomKeys_.size() > 200000) return 0;
        UINT slot = kRoomPending;
        for (UINT i = 0; i < kRoomPending; ++i)
            if (!roomPending_[i].used) { slot = i; break; }
        if (slot == kRoomPending) return 0;
        if (!PrepareFrame(context, frame, worldColor, nullptr, nullptr))
            return 0;
        RoomPending& pending = roomPending_[slot];
        if (!StreamOutTo(context, pending, indices, start, base, drawOriginal))
            return 0;
        pending.used = true;
        pending.matrixSet = false;
        pending.count = indices;
        pending.key = key;
        pending.frame = frame;
        roomKeys_[key] = 1;
        ++roomCapturesNow_;
        roomIndicesNow_ += indices;
        return 1;
    }
    // Once a frame at the world handoff, with this frame's camera: gives
    // this frame's captures their camera, converts confirmed captures into
    // the room, and forgets the room after a level change or teleport.
    void FinishRoomFrame(ID3D11DeviceContext* immediate, uint64_t frame,
        const float view[16], const float projection[16])
    {
        if (!immediate || !view || !projection || !device_) return;
        using namespace DirectX;
        const XMMATRIX v = XMLoadFloat4x4(
            reinterpret_cast<const XMFLOAT4X4*>(view));
        const XMMATRIX p = XMLoadFloat4x4(
            reinterpret_cast<const XMFLOAT4X4*>(projection));
        XMVECTOR determinant{};
        const XMMATRIX inverse = XMMatrixInverse(&determinant,
            XMMatrixMultiply(v, p));
        if (std::abs(XMVectorGetX(determinant)) < 1.0e-9f) return;
        XMVECTOR viewDeterminant{};
        XMFLOAT3 camera{};
        XMStoreFloat3(&camera, XMVector3TransformCoord(XMVectorZero(),
            XMMatrixInverse(&viewDeterminant, v)));
        if (roomHaveCamera_)
        {
            const float dx = camera.x - roomLastCamera_[0];
            const float dy = camera.y - roomLastCamera_[1];
            const float dz = camera.z - roomLastCamera_[2];
            if (dx * dx + dy * dy + dz * dz > 25.0f * 25.0f) ReleaseRoom(false);
        }
        roomLastCamera_[0] = camera.x; roomLastCamera_[1] = camera.y;
        roomLastCamera_[2] = camera.z; roomHaveCamera_ = true;
        if (!roomEnabled_) return;
        ReadRoomBounds(immediate, frame);
        float inverseVP[16]{};
        XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(inverseVP), inverse);
        bool stateSaved = false;
        ID3D11ComputeShader* oldCS = nullptr;
        ID3D11ShaderResourceView* oldSRV = nullptr;
        ID3D11UnorderedAccessView* oldUAV[2]{};
        ID3D11Buffer* oldCB = nullptr;
        for (auto& pending : roomPending_)
        {
            if (!pending.used) continue;
            if (!pending.matrixSet)
            {
                if (pending.frame != frame)
                {
                    // Its camera is unknown: let the draw be captured again.
                    roomKeys_.erase(pending.key);
                    FreePending(pending);
                    continue;
                }
                std::memcpy(pending.inverseVP, inverseVP, sizeof(inverseVP));
                pending.matrixSet = true;
            }
            D3D11_QUERY_DATA_SO_STATISTICS stats{};
            const HRESULT hr = pending.query ? immediate->GetData(
                pending.query, &stats, sizeof(stats),
                D3D11_ASYNC_GETDATA_DONOTFLUSH) : E_FAIL;
            if (hr == S_FALSE)
            {
                if (frame - pending.frame > 60)
                { roomKeys_.erase(pending.key); FreePending(pending); }
                continue;
            }
            const bool complete = SUCCEEDED(hr) &&
                stats.NumPrimitivesWritten * 3ull == pending.count;
            if (!complete || roomVertices_ + pending.count > kRoomMaxVertices ||
                !EnsureRoomBuffers())
            {
                roomKeys_[pending.key] = 2;
                ++roomFailed_;
                FreePending(pending);
                continue;
            }
            if (!stateSaved)
            {
                immediate->CSGetShader(&oldCS, nullptr, nullptr);
                immediate->CSGetShaderResources(0, 1, &oldSRV);
                immediate->CSGetUnorderedAccessViews(0, 2, oldUAV);
                immediate->CSGetConstantBuffers(0, 1, &oldCB);
                stateSaved = true;
            }
            D3D11_BOX range{};
            range.right = pending.count * 16u; range.bottom = range.back = 1;
            immediate->CopySubresourceRegion(roomScratch_, 0, 0, 0, 0,
                pending.clip, 0, &range);
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(immediate->Map(roomConvertCB_, 0,
                    D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData)
            { FreePending(pending); continue; }
            if (roomBoundsClear_ && roomBoundsUAV_)
            {
                const UINT zero[4] = { 0, 0, 0, 0 };
                immediate->ClearUnorderedAccessViewUint(roomBoundsUAV_, zero);
                roomBoundsClear_ = false;
            }
            RoomConvertConstants cb{};
            cb.count = pending.count;
            cb.offset = roomVertices_;
            const UINT batchIndex = static_cast<UINT>(roomBatchList_.size());
            cb.batch = batchIndex < kRoomMaxBounds ? batchIndex : 0xffffffffu;
            std::memcpy(cb.inverseVP, pending.inverseVP, sizeof(cb.inverseVP));
            std::memcpy(mapped.pData, &cb, sizeof(cb));
            immediate->Unmap(roomConvertCB_, 0);
            immediate->CSSetShader(roomConvertCS_, nullptr, 0);
            immediate->CSSetShaderResources(0, 1, &roomScratchSRV_);
            ID3D11UnorderedAccessView* convertUAV[2] = { roomWorldUAV_, roomBoundsUAV_ };
            immediate->CSSetUnorderedAccessViews(0, 2, convertUAV, nullptr);
            immediate->CSSetConstantBuffers(0, 1, &roomConvertCB_);
            immediate->Dispatch((pending.count + 63u) / 64u, 1, 1);
            ID3D11ShaderResourceView* noSRV = nullptr;
            ID3D11UnorderedAccessView* noUAV[2]{};
            immediate->CSSetShaderResources(0, 1, &noSRV);
            immediate->CSSetUnorderedAccessViews(0, 2, noUAV, nullptr);
            RoomBatch batch{};
            batch.first = roomVertices_;
            batch.count = pending.count;
            roomBatchList_.push_back(batch);
            roomVertices_ += pending.count;
            ++roomBatches_;
            ++roomGeneration_;
            FreePending(pending);
        }
        if (stateSaved)
        {
            immediate->CSSetShader(oldCS, nullptr, 0);
            immediate->CSSetShaderResources(0, 1, &oldSRV);
            immediate->CSSetUnorderedAccessViews(0, 2, oldUAV, nullptr);
            immediate->CSSetConstantBuffers(0, 1, &oldCB);
            Drop(oldCS); Drop(oldSRV); Drop(oldUAV[0]); Drop(oldUAV[1]); Drop(oldCB);
        }
        RequestRoomBounds(immediate, frame);
    }

    // One draw of a world prop. lightHash identifies the light it is lit by
    // (props sharing it share a map), propHash the object, poseHash its
    // current transform. No ID mask is drawn: props stay shadow receivers.
    // Returns 0 = not taken, 1 = captured now, 2 = remembered copy reused.
    UINT CaptureProp(ID3D11DeviceContext* context, uint64_t frame,
        ID3D11Texture2D* worldColor, uint32_t lightHash, uint32_t propHash,
        uint64_t poseHash, const float origin[3],
        UINT indices, UINT start, INT base, DrawIndexedFn drawOriginal)
    {
        if (!propEnabled_ || !drawOriginal || !origin) return 0;
        if (!PrepareFrame(context, frame, worldColor, nullptr, nullptr))
        { ++propOutcome_[0]; return 0; }
        const uint64_t groupKey = (kPropGroupTag << 32) | lightHash;
        const uint64_t propKey = (kPropTag << 32) | propHash;
        RankPropGroup(groupKey, origin);
        // Which of this prop's draws (material ranges) this is.
        UINT ordinal = 0;
        bool counted = false;
        for (UINT i = 0; i < propSeenCount_; ++i)
            if (propSeen_[i].key == propKey)
            { ordinal = propSeen_[i].count++; counted = true; break; }
        if (!counted)
        {
            if (propSeenCount_ >= kMaxBatches) { ++propOutcome_[1]; return 0; }
            propSeen_[propSeenCount_].key = propKey;
            propSeen_[propSeenCount_].count = 1;
            ++propSeenCount_;
        }
        // The light map this prop's group draws into.
        UINT actorId = 0;
        for (UINT i = 0; i < actorKeyCount_; ++i)
            if (actorKeys_[i].key == groupKey) { actorId = actorKeys_[i].id; break; }
        UINT slice = kMaxLights;
        for (UINT i = 0; actorId && i < lightCount_; ++i)
            if (lightActorIds_[i] == actorId) { slice = i; break; }
        if (slice == kMaxLights)
        {
            if (lightCount_ >= kMaxLights || propSliceCount_ >= propMaxSlots_ ||
                !PropGroupAllowed(groupKey))
            { ++propOutcome_[2]; return 0; }
            if (!actorId) actorId = ResolveActorId(groupKey);
            if (!actorId) { ++propOutcome_[3]; return 0; }
            slice = lightCount_++;
            lightActorIds_[slice] = actorId;
            actorSeen_[actorId] = true;
            ++propSliceCount_;
        }
        // A prop that has not moved is not captured again every frame: its
        // remembered triangles are drawn instead, refreshed now and then.
        // Captures are also rationed per frame, so walking into a room full
        // of props spreads the work over several frames.
        const bool due = propRefreshFrames_ <= 1u ||
            (frame + propHash) % propRefreshFrames_ == 0;
        const bool spent = propCaptures_ >= propCaptureBudget_;
        if (!due || spent)
            for (UINT i = 0; i < cachedCount_; ++i)
            {
                auto& cache = cached_[i];
                if (cache.actorKey != propKey || cache.ordinal != ordinal ||
                    !cache.groupKey) continue;
                if (!cache.buffer || cache.dead || cache.count != indices)
                    break;
                // A prop that moved is captured again, unless this frame's
                // captures are used up: then its last pose serves once more.
                if (cache.poseHash != poseHash && !spent) break;
                cache.slice = slice;
                cache.groupKey = groupKey;
                cache.active = true;
                cache.reusedFrame = cache.lastVisibleFrame = frame;
                cache.missed = 0;
                ++propOutcome_[4];
                return 2;
            }
        if (spent || geometryCount_ + kActorBatchReserve >= kMaxBatches)
        { ++propOutcome_[5]; return 0; }
        ++propCaptures_;
        const UINT before = geometryCount_;
        CaptureGeometry(context, actorId, indices, start, base, drawOriginal);
        if (geometryCount_ == before) { ++propOutcome_[6]; return 0; }
        ++propOutcome_[7];
        GeometryBatch& batch = geometry_[before];
        batch.actorKey = propKey;
        batch.groupKey = groupKey;
        batch.poseHash = poseHash;
        batch.ordinal = ordinal;
        std::memcpy(batch.origin, origin, sizeof(batch.origin));
        batch.hasOrigin = true;
        return 1;
    }
    // The light of a prop group, reported with each of its props.
    bool AssignPropLight(uint64_t frame, uint32_t lightHash,
        const float position[3], float brightness, float otherBrightness)
    {
        const UINT id = ActorIdForKey(frame, (kPropGroupTag << 32) | lightHash);
        if (!id || !position) return false;
        float positions[2][3]{};
        float levels[2]{};
        std::memcpy(positions[0], position, sizeof(positions[0]));
        levels[0] = brightness;
        return AssignActorLights(frame, id, positions, levels, 1,
            otherBrightness);
    }

    // Call at world handoff even if KEX culled every actor draw. The mask is
    // cleared for this frame; retained triangles can still cast on receivers.
    bool RestoreOffscreenCasters(ID3D11DeviceContext* context,
        uint64_t frame, ID3D11Texture2D* worldColor)
    {
        if ((!offscreenHoldFrames_ && !propEnabled_) || !cachedCount_)
            return HasActors(frame);
        if (!PrepareFrame(context, frame, worldColor, nullptr, nullptr))
            return false;
        cacheUsedCount_ = 0;
        const UINT visibleKeyCount = actorKeyCount_;
        for (UINT i = 0; i < cachedCount_;)
        {
            auto& batch = cached_[i];
            const bool prop = batch.groupKey != 0;
            // A prop drawn this frame from its remembered copy is already
            // placed in its group's map.
            const bool reused = prop && batch.reusedFrame == frame;
            if (!reused) batch.active = false;
            const UINT hold = prop ? propHoldFrames_ : offscreenHoldFrames_;
            if (batch.dead || (prop && !propEnabled_) ||
                frame < batch.lastVisibleFrame ||
                frame - batch.lastVisibleFrame > hold)
            { EraseCachedAt(i); continue; }
            if (reused) { ++cacheUsedCount_; ++i; continue; }
            if (!prop && StaleCharacterCopy(batch, frame)) { EraseCachedAt(i); continue; }
            bool visible = false;
            if (prop)
                for (UINT j = 0; j < geometryCount_; ++j)
                    visible |= geometry_[j].actorKey == batch.actorKey;
            else
                for (UINT j = 0; j < visibleKeyCount; ++j)
                    visible |= actorKeys_[j].key == batch.actorKey;
            if (visible) { ++i; continue; }
            // A prop's map belongs to its light group, an actor's to itself.
            const uint64_t ownerKey = prop ? batch.groupKey : batch.actorKey;
            if (prop) RankPropGroup(ownerKey, batch.origin);
            if (!FindTransition(ownerKey)) { ++i; continue; }
            // One cached actor consumes one of the existing map slots, no
            // matter how many material batches it has.
            UINT slice = kMaxLights;
            for (UINT j = 0; j < lightCount_; ++j)
                if (ActorKeyForId(lightActorIds_[j]) == ownerKey)
                { slice = j; break; }
            if (slice == kMaxLights)
            {
                if (lightCount_ >= kMaxLights ||
                    (prop && (propSliceCount_ >= propMaxSlots_ ||
                        !PropGroupAllowed(ownerKey)))) { ++i; continue; }
                const UINT id = ResolveActorId(ownerKey);
                if (!id) { ++i; continue; }
                if (prop) ++propSliceCount_;
                slice = lightCount_++;
                lightActorIds_[slice] = id;
                if (!actorSeen_[id])
                {
                    actorSeen_[id] = true;
                    ++actorCount_;
                    highestActorId_ = (std::max)(highestActorId_, id);
                }
                // The last verified source remains at its world position
                // while the cached pose is valid. It expires with the pose.
                pointSource_[slice] = 1;
            }
            batch.slice = slice;
            batch.active = true;
            ++cacheUsedCount_;
            ++i;
        }
        return HasActors(frame);
    }

    // Legacy compatibility path for the verified mutant mesh. The first
    // material range (6486 @ 0) starts a new actor; subsequent material ranges
    // reuse that actor. New object families should use CaptureWithActorKey/Id.
    // The game's alpha cut-off (uAlphaRef) of the draw about to be captured;
    // 0 for none. Set by the draw hook before any capture call.
    void SetDrawAlphaRef(float alphaRef)
    { drawAlphaRef_ = std::isfinite(alphaRef) && alphaRef > 0.0f ? alphaRef : 0.0f; }
    // Where the draw about to be captured stands (its model matrix's
    // translation), or null when unknown. Set by the draw hook with the
    // alpha cut-off. Characters are keyed by their draw order, which changes
    // when another character comes into or leaves view; their position
    // tells a remembered copy apart from the same character under a new key.
    void SetDrawOrigin(const float* origin)
    {
        drawOriginValid_ = origin && std::isfinite(origin[0]) &&
            std::isfinite(origin[1]) && std::isfinite(origin[2]);
        if (drawOriginValid_) std::memcpy(drawOrigin_, origin, sizeof(drawOrigin_));
    }
    void ConfigureGlow(bool enabled, float threshold)
    {
        glowMask_ = enabled;
        glowThreshold_ = (std::max)(0.0f, (std::min)(threshold, 64.0f));
    }
    bool GlowEnabled() const { return glowMask_ && glowPS_ && glowCB_; }
    // The game's fog for this frame's composite (see FogZone in the
    // shader). zones: the game's cellFogZones view, used this frame only.
    void SetFog(bool on, float start, float end, int zonePlusOne,
        ID3D11ShaderResourceView* zones)
    {
        fogOn_ = on && zones && zonePlusOne > 0 && end > start;
        fogStart_ = start; fogEnd_ = end; fogZone_ = zonePlusOne - 1;
        fogZones_ = fogOn_ ? zones : nullptr;
    }
    bool FogApplied() const { return fogOn_; }
    // Trace shadows on a quarter of the pixels (one per 2x2 block) and
    // spread the result back out, edge-aware. Falls back to full
    // resolution when the upsample shader or its target is missing.
    void ConfigureHalfResTrace(bool enabled) { halfResTrace_ = enabled; }
    bool HalfResTrace() const
    { return halfResTrace_ && upsamplePS_ && traceRTV_ && traceSRV_; }
    float GlowThreshold() const { return glowThreshold_; }
    uint64_t GlowMarks() const { return glowMarks_; }
    uint64_t AlphaCasters() const { return alphaCasters_; }
    uint64_t SlotsReused() const { return slotsReused_; }
    uint64_t SlotsDrawn() const { return slotsDrawn_; }
    // Character draws whose smooth normals were kept (total).
    uint64_t NormalMarks() const { return normalMarks_; }
    bool SmoothNormalShaderReady() const { return maskNormalPS_ != nullptr; }
    bool AlphaShadersReady() const { return captureAlphaGS_ && lightAlphaVS_ && lightAlphaPS_; }
    // A model draw with a glowing material (unlit, or self-illuminated past
    // the threshold) marks its pixels 255 in the actor mask: they receive
    // no shadow. The game's own material constants decide, on the GPU.
    bool MarkGlow(ID3D11DeviceContext* context, uint64_t frame,
        ID3D11Texture2D* worldColor, UINT indices, UINT start, INT base,
        DrawIndexedFn drawOriginal, SetTargetsFn setTargetsOriginal)
    {
        if (!glowMask_ || !drawOriginal || !setTargetsOriginal) return false;
        if (!PrepareFrame(context, frame, worldColor, drawOriginal,
                setTargetsOriginal) || !glowPS_ || !glowCB_ || !actorIdRTV_ ||
            !actorIdDepthRTV_)
            return false;
        // Only surfaces that write depth: a translucent draw would mark the
        // surface behind it.
        ID3D11DepthStencilState* depthState = nullptr;
        UINT stencilRef = 0;
        context->OMGetDepthStencilState(&depthState, &stencilRef);
        if (depthState)
        {
            D3D11_DEPTH_STENCIL_DESC dd{};
            depthState->GetDesc(&dd);
            if (!dd.DepthEnable || dd.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ZERO)
            { Drop(depthState); return false; }
        }
        ID3D11Buffer* material = nullptr;
        context->VSGetConstantBuffers(2, 1, &material);
        if (!material) { Drop(depthState); return false; }
        if (glowCBValue_ != glowThreshold_)
        {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(context->Map(glowCB_, 0, D3D11_MAP_WRITE_DISCARD, 0,
                    &mapped)) && mapped.pData)
            {
                float values[4] = { glowThreshold_, 0.0f, 0.0f, 0.0f };
                std::memcpy(mapped.pData, values, sizeof(values));
                context->Unmap(glowCB_, 0);
                glowCBValue_ = glowThreshold_;
            }
        }
        ID3D11RenderTargetView* originalRTV = nullptr;
        ID3D11DepthStencilView* originalDSV = nullptr;
        context->OMGetRenderTargets(1, &originalRTV, &originalDSV);
        if (!originalRTV || !originalDSV)
        {
            Drop(originalRTV); Drop(originalDSV); Drop(material); Drop(depthState);
            return false;
        }
        ID3D11PixelShader* originalPS = nullptr;
        ID3D11ClassInstance* instances[256]{};
        UINT instanceCount = 256;
        context->PSGetShader(&originalPS, instances, &instanceCount);
        ID3D11BlendState* originalBlend = nullptr;
        FLOAT factors[4]{};
        UINT sampleMask = 0;
        context->OMGetBlendState(&originalBlend, factors, &sampleMask);
        ID3D11Buffer* originalPSCB[2]{};
        context->PSGetConstantBuffers(0, 2, originalPSCB);
        ID3D11RenderTargetView* glowTargets[2] = { actorIdRTV_, actorIdDepthRTV_ };
        setTargetsOriginal(context, 2, glowTargets, originalDSV);
        context->OMSetDepthStencilState(equalDepth_, 0);
        context->OMSetBlendState(opaqueBlend_, nullptr, 0xffffffffu);
        context->PSSetShader(glowPS_, nullptr, 0);
        ID3D11Buffer* glowBuffers[2] = { material, glowCB_ };
        context->PSSetConstantBuffers(0, 2, glowBuffers);
        drawOriginal(context, indices, start, base);
        context->PSSetConstantBuffers(0, 2, originalPSCB);
        context->PSSetShader(originalPS, instances, instanceCount);
        context->OMSetBlendState(originalBlend, factors, sampleMask);
        context->OMSetDepthStencilState(depthState, stencilRef);
        ID3D11RenderTargetView* restoreTargets[2] = { originalRTV, nullptr };
        setTargetsOriginal(context, 2, restoreTargets, originalDSV);
        for (UINT i = 0; i < instanceCount; ++i) Drop(instances[i]);
        Drop(originalPSCB[0]); Drop(originalPSCB[1]);
        Drop(originalPS); Drop(originalBlend); Drop(depthState);
        Drop(originalRTV); Drop(originalDSV); Drop(material);
        ++glowMarks_;
        return true;
    }
    bool Capture(ID3D11DeviceContext* context, uint64_t frame,
        ID3D11Texture2D* worldColor, UINT indices, UINT start, INT base,
        DrawIndexedFn drawOriginal, SetTargetsFn setTargetsOriginal)
    {
        if (!drawOriginal || !setTargetsOriginal) return false;
        if (!PrepareFrame(context, frame, worldColor,
            drawOriginal, setTargetsOriginal))
            return false;

        if (indices == 6486 && start == 0)
            ++legacyActorOrdinal_;
        else if (legacyActorOrdinal_ == 0)
            legacyActorOrdinal_ = 1;

        const uint64_t actorKey =
            0x4D55544100000000ull |
            static_cast<uint64_t>(legacyActorOrdinal_);

        const UINT actorId = ResolveActorId(actorKey);
        if (actorId == 0)
        {
            error_ = "No free actor IDs remain in the R8_UINT mask";
            return false;
        }

        return CapturePrepared(context, actorId,
            indices, start, base, drawOriginal, setTargetsOriginal);
    }

    // Generic explicit-ID path. ID 0 remains reserved for "no caster".
    // All material draws belonging to one object must use the same ID.
    bool CaptureWithActorId(ID3D11DeviceContext* context, uint64_t frame,
        ID3D11Texture2D* worldColor, UINT actorId,
        UINT indices, UINT start, INT base,
        DrawIndexedFn drawOriginal, SetTargetsFn setTargetsOriginal)
    {
        if (!drawOriginal || !setTargetsOriginal) return false;
        if (!PrepareFrame(context, frame, worldColor,
            drawOriginal, setTargetsOriginal))
            return false;

        if (actorId == 0 || actorId > 255)
        {
            error_ = "Explicit actor ID must be in the range 1..255";
            return false;
        }

        return CapturePrepared(context, actorId,
            indices, start, base, drawOriginal, setTargetsOriginal);
    }

    // Preferred generic path. actorKey is any non-zero caller-defined identity
    // that is stable across all material draws for the same object in this
    // frame. The class maps the key to a collision-free 1..255 mask ID.
    bool CaptureWithActorKey(ID3D11DeviceContext* context, uint64_t frame,
        ID3D11Texture2D* worldColor, uint64_t actorKey,
        UINT indices, UINT start, INT base,
        DrawIndexedFn drawOriginal, SetTargetsFn setTargetsOriginal)
    {
        if (!drawOriginal || !setTargetsOriginal) return false;
        if (!PrepareFrame(context, frame, worldColor,
            drawOriginal, setTargetsOriginal))
            return false;

        if (actorKey == 0)
        {
            error_ = "Actor key 0 is reserved";
            return false;
        }

        const UINT actorId = ResolveActorId(actorKey);
        if (actorId == 0)
        {
            error_ = "No free actor IDs remain in the R8_UINT mask";
            return false;
        }

        return CapturePrepared(context, actorId,
            indices, start, base, drawOriginal, setTargetsOriginal);
    }

    // A mesh that only needs motion vectors (a moving platform): its posed
    // triangles are stream-captured like a character's for the motion pass,
    // but it gets no mask ID, no light and no shadow map.
    bool CaptureMotionOnly(ID3D11DeviceContext* context, uint64_t frame,
        ID3D11Texture2D* worldColor, uint64_t key,
        UINT indices, UINT start, INT base, DrawIndexedFn drawOriginal)
    {
        if (!drawOriginal || !key) return false;
        if (!PrepareFrame(context, frame, worldColor, drawOriginal, nullptr))
            return false;
        if (!captureGS_ || motionCount_ >= kMaxMotionBatches ||
            indices == 0 || indices > 300000 || indices % 3) return false;
        D3D11_PRIMITIVE_TOPOLOGY topology{};
        context->IAGetPrimitiveTopology(&topology);
        if (topology != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST) return false;
        ID3D11GeometryShader* oldGS = nullptr;
        ID3D11ClassInstance* gsInstances[256]{};
        UINT gsCount = 256;
        context->GSGetShader(&oldGS, gsInstances, &gsCount);
        ID3D11Buffer* oldSO[4]{};
        context->SOGetTargets(4, oldSO);
        bool conflict = oldGS != nullptr;
        for (auto*& target : oldSO) { conflict |= target != nullptr; Drop(target); }
        if (conflict)
        {
            Drop(oldGS);
            for (UINT i = 0; i < gsCount; ++i) Drop(gsInstances[i]);
            return false;
        }
        GeometryBatch& batch = motion_[motionCount_];
        const UINT bytes = indices * sizeof(float) * 4;
        if (batch.capacity < bytes)
        {
            Drop(batch.buffer);
            UINT size = 16u * 1024u;
            while (size < bytes) size *= 2u;
            D3D11_BUFFER_DESC desc{};
            desc.ByteWidth = size;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_VERTEX_BUFFER |
                D3D11_BIND_STREAM_OUTPUT;
            if (FAILED(device_->CreateBuffer(&desc, nullptr, &batch.buffer)))
            { batch.capacity = 0; return false; }
            batch.capacity = size;
        }
        ID3D11PixelShader* oldPS = nullptr;
        ID3D11ClassInstance* psInstances[256]{};
        UINT psCount = 256;
        context->PSGetShader(&oldPS, psInstances, &psCount);
        context->PSSetShader(nullptr, nullptr, 0);
        context->GSSetShader(captureGS_, nullptr, 0);
        UINT offset = 0;
        context->SOSetTargets(1, &batch.buffer, &offset);
        drawOriginal(context, indices, start, base);
        ID3D11Buffer* nullSO = nullptr;
        context->SOSetTargets(1, &nullSO, &offset);
        context->GSSetShader(oldGS, gsInstances, gsCount);
        context->PSSetShader(oldPS, psInstances, psCount);
        Drop(oldPS); Drop(oldGS);
        for (UINT i = 0; i < gsCount; ++i) Drop(gsInstances[i]);
        for (UINT i = 0; i < psCount; ++i) Drop(psInstances[i]);
        batch.count = indices;
        batch.actorKey = key;
        batch.groupKey = batch.poseHash = 0; batch.ordinal = 0;
        ++motionCount_;
        return true;
    }

private:
    bool PrepareFrame(ID3D11DeviceContext* context, uint64_t frame,
        ID3D11Texture2D* worldColor,
        DrawIndexedFn drawOriginal, SetTargetsFn setTargetsOriginal)
    {
        if (!context || !worldColor)
            return false;
        (void)drawOriginal; (void)setTargetsOriginal;
        if (!Ensure(context, worldColor))
            return false;

        if (frame_ != frame)
        {
            frame_ = frame;
            captures_ = 0;
            actorCount_ = 0;
            highestActorId_ = 0;
            legacyActorOrdinal_ = 0;
            actorKeyCount_ = 0;
            std::memset(actorSeen_, 0, sizeof(actorSeen_));
            geometryCount_ = 0; lightCount_ = 0; secondaryMapCount_ = 0;
            motionCount_ = 0;
            cacheUsedCount_ = 0;
            propSliceCount_ = 0; propSeenCount_ = 0; propCaptures_ = 0;
            SettlePropRanks();
            std::memset(pointValid_, 0, sizeof(pointValid_));
            std::memset(pointSource_, 0, sizeof(pointSource_));
            std::memset(zeroPositionSeen_, 0, sizeof(zeroPositionSeen_));

            const float clearActor[] = { 0.0f, 0.0f, 0.0f, 0.0f };
            const float clearActorDepth[] = { 1.0f, 1.0f, 1.0f, 1.0f };
            context->ClearRenderTargetView(actorIdRTV_, clearActor);
            if (actorIdDepthRTV_) context->ClearRenderTargetView(actorIdDepthRTV_, clearActorDepth);
            if (actorNormalRTV_) context->ClearRenderTargetView(actorNormalRTV_, clearActor);
        }
        return true;
    }

    UINT ResolveActorId(uint64_t actorKey)
    {
        for (UINT i = 0; i < actorKeyCount_; ++i)
        {
            if (actorKeys_[i].key == actorKey)
                return actorKeys_[i].id;
        }

        UINT freeId = 0;
        // 255 is reserved: glowing surfaces (MarkGlow).
        for (UINT candidate = 1; candidate <= 254; ++candidate)
        {
            bool reservedByKey = false;
            for (UINT i = 0; i < actorKeyCount_; ++i)
            {
                if (actorKeys_[i].id == candidate)
                {
                    reservedByKey = true;
                    break;
                }
            }

            if (!actorSeen_[candidate] && !reservedByKey)
            {
                freeId = candidate;
                break;
            }
        }

        if (freeId == 0 || actorKeyCount_ >= 254)
            return 0;

        actorKeys_[actorKeyCount_].key = actorKey;
        actorKeys_[actorKeyCount_].id = freeId;
        ++actorKeyCount_;
        return freeId;
    }

    bool CapturePrepared(ID3D11DeviceContext* context, UINT actorId,
        UINT indices, UINT start, INT base,
        DrawIndexedFn drawOriginal, SetTargetsFn setTargetsOriginal)
    {
        ID3D11RenderTargetView* originalRTV = nullptr;
        ID3D11DepthStencilView* originalDSV = nullptr;
        context->OMGetRenderTargets(1, &originalRTV, &originalDSV);
        if (!originalRTV || !originalDSV)
        {
            Drop(originalRTV); Drop(originalDSV);
            error_ = "World RTV/DSV unavailable at caster draw";
            return false;
        }
        ID3D11PixelShader* originalPS = nullptr;
        ID3D11ClassInstance* instances[256]{};
        UINT instanceCount = 256;
        context->PSGetShader(&originalPS, instances, &instanceCount);
        ID3D11DepthStencilState* originalDepthState = nullptr;
        UINT stencilRef = 0;
        context->OMGetDepthStencilState(&originalDepthState, &stencilRef);
        ID3D11BlendState* originalBlend = nullptr;
        FLOAT factors[4]{};
        UINT sampleMask = 0;
        context->OMGetBlendState(&originalBlend, factors, &sampleMask);

        if (!actorSeen_[actorId])
        {
            actorSeen_[actorId] = true;
            ++actorCount_;
            highestActorId_ = (std::max)(highestActorId_, actorId);
        }

        D3D11_MAPPED_SUBRESOURCE actorMap{};
        if (FAILED(context->Map(actorIdBuffer_, 0, D3D11_MAP_WRITE_DISCARD,
            0, &actorMap)) || !actorMap.pData)
        {
            Drop(originalPS); Drop(originalDepthState); Drop(originalBlend);
            Drop(originalRTV); Drop(originalDSV);
            error_ = "Actor ID constant map failed";
            return false;
        }
        auto* actorConstants = static_cast<ActorIdConstants*>(actorMap.pData);
        actorConstants->actorId = actorId;
        actorConstants->pad[0] = actorConstants->pad[1] = actorConstants->pad[2] = 0;
        context->Unmap(actorIdBuffer_, 0);

        // With a vertex shader that outputs a normal, the smooth normal is
        // kept beside the ID (second target).
        ID3D11VertexShader* drawVS = nullptr;
        context->VSGetShader(&drawVS, nullptr, nullptr);
        const bool keepNormal = smoothNormals_ && maskNormalPS_ && actorNormalRTV_ &&
            VertexShaderHasNormal(drawVS);
        Drop(drawVS);
        if (keepNormal)
        {
            ID3D11RenderTargetView* targets[3] = { actorIdRTV_, actorNormalRTV_, actorIdDepthRTV_ };
            setTargetsOriginal(context, 3, targets, originalDSV);
            ++normalMarks_;
        }
        else
        {
            ID3D11RenderTargetView* targets[2] = { actorIdRTV_, actorIdDepthRTV_ };
            setTargetsOriginal(context, 2, targets, originalDSV);
        }
        context->OMSetDepthStencilState(equalDepth_, 0);
        context->OMSetBlendState(opaqueBlend_, nullptr, 0xffffffffu);
        ID3D11Buffer* originalPSCB0 = nullptr;
        context->PSGetConstantBuffers(0, 1, &originalPSCB0);
        context->PSSetShader(keepNormal ? maskNormalPS_ : maskPS_, nullptr, 0);
        context->PSSetConstantBuffers(0, 1, &actorIdBuffer_);
        drawOriginal(context, indices, start, base);
        context->PSSetConstantBuffers(0, 1, &originalPSCB0);
        context->PSSetShader(originalPS, instances, instanceCount);
        context->OMSetBlendState(originalBlend, factors, sampleMask);
        context->OMSetDepthStencilState(originalDepthState, stencilRef);
        ID3D11RenderTargetView* restoreTargets[3] = { originalRTV, nullptr, nullptr };
        setTargetsOriginal(context, keepNormal ? 3 : 2, restoreTargets, originalDSV);

        for (UINT i = 0; i < instanceCount; ++i) Drop(instances[i]);
        Drop(originalPSCB0);
        Drop(originalPS); Drop(originalDepthState); Drop(originalBlend);
        Drop(originalRTV); Drop(originalDSV);
        // Pose the same triangles with the original VS and retain clip-space
        // vertices for the light-space depth pass at composite time.
        CaptureGeometry(context, actorId, indices, start, base, drawOriginal);
        ++captures_;
        return true;
    }

    static constexpr UINT kMaxBatches = 256;
    // Batches kept free for characters when world props fill the list.
    static constexpr UINT kActorBatchReserve = 48;
    static constexpr uint64_t kPropTag = 0x50524F50ull;      // "PROP"
    static constexpr uint64_t kPropGroupTag = 0x50524C54ull; // "PRLT"
    static bool IsPropGroup(uint64_t key)
    { return (key >> 32) == kPropGroupTag; }
    // Shadow maps (point-light cubes) per frame, characters and prop groups
    // together. The shader's cbuffer arrays below are sized to match.
    static constexpr UINT kMaxLights = 24;
    static constexpr UINT kFaces = 6;
    static constexpr UINT kDefaultMapResolution = 512;
    // An alpha-tested caster (grates, railings, foliage): its texture
    // coordinates, the game's base texture and sampler for the draw, and the
    // draw's alpha cut-off, so its shadow has the same holes as its surface.
    struct AlphaCut
    {
        ID3D11Buffer* uv = nullptr;
        UINT uvCapacity = 0;
        ID3D11ShaderResourceView* texture = nullptr;
        ID3D11SamplerState* sampler = nullptr;
        float alphaRef = 0.0f;
    };
    static void DropAlphaRefs(AlphaCut& a)
    { Drop(a.texture); Drop(a.sampler); a.alphaRef = 0.0f; }
    static void DropAlpha(AlphaCut& a)
    { DropAlphaRefs(a); Drop(a.uv); a.uvCapacity = 0; }
    struct GeometryBatch
    {
        ID3D11Buffer* buffer = nullptr;
        AlphaCut alpha;
        UINT capacity = 0, count = 0, slice = 0;
        uint64_t actorKey = 0;
        // World props only (groupKey != 0): the light group whose map the
        // prop is drawn into, which of the prop's draws this is, a hash of
        // its pose, and where it stands.
        uint64_t groupKey = 0, poseHash = 0;
        UINT ordinal = 0;
        float origin[3]{};
        bool hasOrigin = false;
    };
    struct CachedBatch
    {
        ID3D11Buffer* buffer = nullptr;
        AlphaCut alpha;
        UINT capacity = 0, count = 0, slice = kMaxLights;
        uint64_t actorKey = 0, lastVisibleFrame = UINT64_MAX;
        float inverseVP[16]{};
        bool active = false;
        // World props only; see GeometryBatch.
        uint64_t groupKey = 0, poseHash = 0;
        uint64_t captureFrame = UINT64_MAX, reusedFrame = UINT64_MAX;
        UINT ordinal = 0, missed = 0;
        float origin[3]{};
        bool hasOrigin = false;
        bool dead = false;
    };
    // A remembered character batch whose character is on screen this frame
    // under a different key: a captured batch of the same mesh (index count)
    // stands within a few units of where the remembered one stood.
    template<class Batch>
    bool StaleCharacterCopy(const Batch& old, uint64_t frame) const
    {
        if (old.groupKey || !old.hasOrigin || old.lastVisibleFrame == frame) return false;
        for (UINT i = 0; i < geometryCount_; ++i)
        {
            const auto& now = geometry_[i];
            if (now.groupKey || !now.hasOrigin || now.actorKey == old.actorKey ||
                now.count != old.count) continue;
            const float dx = now.origin[0] - old.origin[0];
            const float dy = now.origin[1] - old.origin[1];
            const float dz = now.origin[2] - old.origin[2];
            if (dx * dx + dy * dy + dz * dz < 16.0f) return true;
        }
        return false;
    }
    // Whether a prop (by its prop key) was drawn by the game this frame.
    bool PropDrawnThisFrame(uint64_t propKey) const
    {
        for (UINT i = 0; i < propSeenCount_; ++i)
            if (propSeen_[i].key == propKey) return true;
        return false;
    }
    void EraseCachedAt(UINT index)
    {
        Drop(cached_[index].buffer);
        DropAlpha(cached_[index].alpha);
        for (UINT j = index + 1; j < cachedCount_; ++j)
            cached_[j - 1] = cached_[j];
        cached_[--cachedCount_] = CachedBatch{};
    }
    void ClearCachedGeometry()
    {
        while (cachedCount_) EraseCachedAt(cachedCount_ - 1);
        cacheUsedCount_ = 0;
    }
    void SaveVisibleGeometry(ID3D11DeviceContext* context, uint64_t frame,
        const float inverseVP[16])
    {
        if (!offscreenHoldFrames_ && !propEnabled_) return;
        // Reuse each actor/material buffer across frames. Stealing the live
        // stream-output buffer would allocate another one every visible frame.
        for (UINT i = 0; i < geometryCount_; ++i)
        {
            auto& source = geometry_[i];
            if (!source.buffer || !source.count || !source.actorKey) continue;
            const bool prop = source.groupKey != 0;
            if (prop ? !propEnabled_ : !offscreenHoldFrames_) continue;
            UINT ordinal = prop ? source.ordinal : 0u;
            for (UINT j = 0; !prop && j < i; ++j)
                if (geometry_[j].actorKey == source.actorKey) ++ordinal;
            UINT targetIndex = cachedCount_, seen = 0;
            for (UINT j = 0; j < cachedCount_; ++j)
                if (cached_[j].actorKey == source.actorKey)
                {
                    if (prop ? cached_[j].ordinal == ordinal : seen++ == ordinal)
                    { targetIndex = j; break; }
                }
            if (prop && targetIndex == cachedCount_)
            {
                // A prop seen for the first time at this spot may be one that
                // moved: its copy at the old spot must not keep casting.
                for (UINT j = 0; j < cachedCount_;)
                {
                    const auto& old = cached_[j];
                    const float dx = old.origin[0] - source.origin[0];
                    const float dy = old.origin[1] - source.origin[1];
                    const float dz = old.origin[2] - source.origin[2];
                    // The same object's copy for its other light (same
                    // spot, other group) is still in use: keep it.
                    // A neighbour that is still being drawn this frame has
                    // not moved: identical crates stacked closer than this
                    // test's 1.5 units erased each other's shadows.
                    // A copy of the same mesh that stopped being drawn just
                    // as this one appeared, a few units away, is the same
                    // object picked up, pushed or thrown: a plant moved
                    // more than the close test's 1.5 units left its old
                    // shadow behind.
                    const float d2 = dx*dx + dy*dy + dz*dz;
                    const bool justVanished = old.lastVisibleFrame + 4u >= frame;
                    const bool moved =
                        (d2 < 2.25f && (old.groupKey == source.groupKey ||
                            frame - old.lastVisibleFrame > 2)) ||
                        (d2 < 64.0f && justVanished);
                    if (old.groupKey && old.actorKey != source.actorKey &&
                        !PropDrawnThisFrame(old.actorKey) &&
                        old.lastVisibleFrame != frame &&
                        old.count == source.count && moved) EraseCachedAt(j);
                    else ++j;
                }
                targetIndex = cachedCount_;
            }
            if (targetIndex == cachedCount_ && cachedCount_ >= kMaxBatches)
            {
                UINT oldest = 0;
                for (UINT j = 1; j < cachedCount_; ++j)
                    if (cached_[j].lastVisibleFrame <
                        cached_[oldest].lastVisibleFrame) oldest = j;
                // Everything remembered is in use this frame: no room.
                if (cached_[oldest].lastVisibleFrame == frame) continue;
                const uint64_t oldKey = cached_[oldest].actorKey;
                for (UINT j = 0; j < cachedCount_;)
                    if (cached_[j].actorKey == oldKey) EraseCachedAt(j);
                    else ++j;
                targetIndex = cachedCount_;
            }
            auto& target = cached_[targetIndex];
            // A material's triangle count can vary with LOD or animation.
            // Keep a larger cached buffer instead of reallocating when the
            // source gets smaller; copy only the valid stream-output range.
            const UINT needed = source.count * 16u;
            if (!needed || needed > source.capacity) continue;
            if (target.capacity < needed)
            {
                UINT size = 16u * 1024u;
                while (size < needed) size *= 2u;
                D3D11_BUFFER_DESC desc{};
                desc.ByteWidth = size;
                desc.Usage = D3D11_USAGE_DEFAULT;
                desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
                ID3D11Buffer* replacement = nullptr;
                if (FAILED(device_->CreateBuffer(&desc, nullptr,
                    &replacement))) continue;
                Drop(target.buffer);
                target.buffer = replacement;
                target.capacity = size;
            }
            if (!target.buffer) continue;
            D3D11_BOX sourceRange{};
            sourceRange.right = needed;
            sourceRange.bottom = sourceRange.back = 1;
            context->CopySubresourceRegion(target.buffer, 0, 0, 0, 0,
                source.buffer, 0, &sourceRange);
            // The alpha-tested caster's texture coordinates and texture
            // travel with it.
            bool alphaKept = false;
            if (source.alpha.alphaRef > 0.0f && source.alpha.uv &&
                source.alpha.texture && source.alpha.sampler)
            {
                const UINT uvNeeded = source.count * 8u;
                if (target.alpha.uvCapacity < uvNeeded)
                {
                    Drop(target.alpha.uv);
                    target.alpha.uvCapacity = 0;
                    UINT size = 8u * 1024u;
                    while (size < uvNeeded) size *= 2u;
                    D3D11_BUFFER_DESC desc{};
                    desc.ByteWidth = size;
                    desc.Usage = D3D11_USAGE_DEFAULT;
                    desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
                    if (SUCCEEDED(device_->CreateBuffer(&desc, nullptr,
                            &target.alpha.uv)))
                        target.alpha.uvCapacity = size;
                }
                if (target.alpha.uv && uvNeeded <= source.alpha.uvCapacity)
                {
                    D3D11_BOX uvRange{};
                    uvRange.right = uvNeeded;
                    uvRange.bottom = uvRange.back = 1;
                    context->CopySubresourceRegion(target.alpha.uv, 0, 0, 0, 0,
                        source.alpha.uv, 0, &uvRange);
                    source.alpha.texture->AddRef();
                    source.alpha.sampler->AddRef();
                    DropAlphaRefs(target.alpha);
                    target.alpha.texture = source.alpha.texture;
                    target.alpha.sampler = source.alpha.sampler;
                    target.alpha.alphaRef = source.alpha.alphaRef;
                    alphaKept = true;
                }
            }
            if (!alphaKept) DropAlphaRefs(target.alpha);
            if (targetIndex == cachedCount_) ++cachedCount_;
            target.count = source.count;
            target.actorKey = source.actorKey;
            target.lastVisibleFrame = frame;
            std::memcpy(target.inverseVP, inverseVP, sizeof(target.inverseVP));
            target.active = false;
            target.groupKey = source.groupKey;
            target.poseHash = source.poseHash;
            target.ordinal = prop ? source.ordinal : 0u;
            std::memcpy(target.origin, source.origin, sizeof(target.origin));
            target.hasOrigin = source.hasOrigin;
            target.captureFrame = frame;
            target.reusedFrame = UINT64_MAX;
            target.missed = 0;
            target.dead = false;
        }
        // A character seen this frame under one key and remembered under
        // another (its draw order changed when another character came into
        // or left view) must not also cast from the remembered copy.
        for (UINT j = 0; j < cachedCount_;)
        {
            if (StaleCharacterCopy(cached_[j], frame)) EraseCachedAt(j);
            else ++j;
        }
        // A material omitted from an actor's new pose must not retain its
        // previous silhouette while the other material batches are current.
        for (UINT j = 0; j < cachedCount_;)
        {
            bool visible = false;
            for (UINT i = 0; i < geometryCount_; ++i)
                visible |= geometry_[i].actorKey == cached_[j].actorKey;
            if (visible && cached_[j].lastVisibleFrame != frame)
                EraseCachedAt(j);
            else ++j;
        }
    }
    // The slot's query and buffer are kept for its next capture: creating
    // them for every new draw stalled walking into new areas.
    void FreePending(RoomPending& pending)
    {
        pending.used = pending.matrixSet = false;
        pending.count = 0; pending.key = 0;
    }
    // Forgets the captured room. full: also releases every resource.
    void ReleaseRoom(bool full)
    {
        for (auto& pending : roomPending_)
        {
            FreePending(pending);
            if (full) { Drop(pending.clip); Drop(pending.query); pending.capacity = 0; }
        }
        roomKeys_.clear();
        roomVertices_ = roomBatches_ = 0;
        ++roomGeneration_;
        std::memset(roomPositionStamp_, 0, sizeof(roomPositionStamp_));
        roomBatchList_.clear();
        roomBoundsRequested_ = 0;
        ++roomEpoch_;
        roomBoundsClear_ = true;
        for (auto& dirty : volumeDirty_) dirty = true;
        for (auto& dirty : roomDirty_) dirty = true;
        if (!full) return;
        Drop(roomBoundsUAV_); Drop(roomBounds_);
        for (auto& r : roomReadback_) { Drop(r.staging); r.busy = false; }
        Drop(roomWorldUAV_); Drop(roomWorld_);
        Drop(roomScratchSRV_); Drop(roomScratch_);
        for (auto& view : roomDSV_) Drop(view);
        Drop(roomSRV_); Drop(roomTexture_); Drop(roomCubeSpare_);
        roomCapacity_ = allocatedRoomResolution_ = 0;
        roomHaveCamera_ = false;
        roomFailed_ = roomFull_ = 0;
    }
    // Squared distance from a point to a batch's box.
    static float BoxDistance2(const RoomBatch& b, const float p[3])
    {
        float d2 = 0.0f;
        for (int a = 0; a < 3; ++a)
        {
            const float d = p[a] < b.lo[a] ? b.lo[a] - p[a] :
                (p[a] > b.hi[a] ? p[a] - b.hi[a] : 0.0f);
            d2 += d * d;
        }
        return d2;
    }
    // Whether any of the batch can be inside a cube face's view: within
    // radius of the light and in the face's 90-degree pyramid.
    static bool BatchReaches(const RoomBatch& b, const float light[3],
        UINT face, float radius)
    {
        if (b.state == 0) return true;   // Bounds not read back yet.
        if (b.state == 2) return false;  // Nothing usable in it.
        if (BoxDistance2(b, light) > radius * radius) return false;
        const UINT k = face / 2u;
        const float lo = b.lo[k] - light[k], hi = b.hi[k] - light[k];
        const float along = (face & 1u) ? -lo : hi;
        float across = 0.0f;
        for (UINT o = 1; o < 3; ++o)
        {
            const UINT a = (k + o) % 3u;
            const float l = b.lo[a] - light[a], h = b.hi[a] - light[a];
            const float nearest = (l <= 0.0f && h >= 0.0f) ? 0.0f :
                (std::min)(std::fabs(l), std::fabs(h));
            across = (std::max)(across, nearest);
        }
        return along >= across - 0.01f;
    }
    // Draws the captured room for one cube face: only batches that can be
    // seen from it, adjacent ones merged into a single draw.
    void DrawRoomNear(ID3D11DeviceContext* dc, const float light[3], UINT face,
        float radius)
    {
        UINT runFirst = 0, runCount = 0;
        for (const RoomBatch& b : roomBatchList_)
        {
            if (!BatchReaches(b, light, face, radius)) continue;
            if (runCount && runFirst + runCount == b.first) { runCount += b.count; continue; }
            if (runCount) dc->Draw(runCount, runFirst);
            runFirst = b.first; runCount = b.count;
        }
        if (runCount) dc->Draw(runCount, runFirst);
    }
    static float DecodeBoundKey(UINT key)
    {
        const UINT bits = (key & 0x80000000u) ? (key & 0x7fffffffu) : ~key;
        float value;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    }
    // Reads back batch bounds copied a few frames ago (never waiting), and
    // marks the room cubes of lights near a newly known batch for redraw.
    void ReadRoomBounds(ID3D11DeviceContext* immediate, uint64_t frame)
    {
        for (auto& r : roomReadback_)
        {
            if (!r.busy || !r.staging || frame < r.frame + 2) continue;
            D3D11_MAPPED_SUBRESOURCE mapped{};
            const HRESULT hr = immediate->Map(r.staging, 0, D3D11_MAP_READ,
                D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING) continue;
            r.busy = false;
            if (FAILED(hr) || !mapped.pData) continue;
            if (r.epoch == roomEpoch_)
            {
                const UINT* keys = static_cast<const UINT*>(mapped.pData);
                for (UINT i = 0; i < r.count; ++i)
                {
                    const UINT index = r.first + i;
                    if (index >= roomBatchList_.size()) break;
                    RoomBatch& b = roomBatchList_[index];
                    const UINT* k = keys + i * (kRoomBoundsBytes / 4u);
                    if (!k[3] && !k[4] && !k[5]) { b.state = 2; continue; }
                    for (int a = 0; a < 3; ++a)
                    {
                        b.lo[a] = DecodeBoundKey(~k[a]);
                        b.hi[a] = DecodeBoundKey(k[3 + a]);
                    }
                    b.state = 1;
                    for (UINT slot = 0; slot < kMaxLights; ++slot)
                        if (roomPositionStamp_[slot] &&
                            BoxDistance2(b, roomSlotLight_[slot]) <=
                                roomCullRadius_ * roomCullRadius_)
                            roomDirty_[slot] = true;
                    for (UINT l = 0; l < kVolumeLights; ++l)
                        if (volumeStamp_[l] &&
                            BoxDistance2(b, volumeLight_[l]) <=
                                volumeCullRadius_ * volumeCullRadius_)
                            volumeDirty_[l] = true;
                }
            }
            immediate->Unmap(r.staging, 0);
        }
    }
    void RequestRoomBounds(ID3D11DeviceContext* immediate, uint64_t frame)
    {
        if (!roomBounds_) return;
        const UINT available = static_cast<UINT>((std::min)(
            roomBatchList_.size(), size_t(kRoomMaxBounds)));
        for (auto& r : roomReadback_)
        {
            if (roomBoundsRequested_ >= available) break;
            if (r.busy || !r.staging) continue;
            const UINT count = (std::min)(available - roomBoundsRequested_, kRoomPending);
            D3D11_BOX box{};
            box.left = roomBoundsRequested_ * kRoomBoundsBytes;
            box.right = box.left + count * kRoomBoundsBytes;
            box.bottom = box.back = 1;
            immediate->CopySubresourceRegion(r.staging, 0, 0, 0, 0, roomBounds_, 0, &box);
            r.first = roomBoundsRequested_;
            r.count = count;
            r.frame = frame;
            r.epoch = roomEpoch_;
            r.busy = true;
            roomBoundsRequested_ += count;
        }
    }
    bool EnsureRoomBuffers()
    {
        if (roomWorld_ && roomScratch_ && roomBounds_) return true;
        if (!device_) return false;
        Drop(roomWorldUAV_); Drop(roomWorld_);
        Drop(roomScratchSRV_); Drop(roomScratch_);
        Drop(roomBoundsUAV_); Drop(roomBounds_);
        for (auto& r : roomReadback_) Drop(r.staging);
        D3D11_BUFFER_DESC world{};
        world.ByteWidth = kRoomMaxVertices * 16u;
        world.BindFlags = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_UNORDERED_ACCESS;
        world.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        D3D11_BUFFER_DESC scratch{};
        scratch.ByteWidth = kRoomMaxCaptureIndices * 16u;
        scratch.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        scratch.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R32_TYPELESS;
        uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        uav.Buffer.NumElements = world.ByteWidth / 4u;
        uav.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R32_TYPELESS;
        srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        srv.BufferEx.NumElements = scratch.ByteWidth / 4u;
        srv.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        HRESULT hr = device_->CreateBuffer(&world, nullptr, &roomWorld_);
        if (SUCCEEDED(hr)) hr = device_->CreateUnorderedAccessView(
            roomWorld_, &uav, &roomWorldUAV_);
        if (SUCCEEDED(hr)) hr = device_->CreateBuffer(&scratch, nullptr,
            &roomScratch_);
        if (SUCCEEDED(hr)) hr = device_->CreateShaderResourceView(
            roomScratch_, &srv, &roomScratchSRV_);
        // Each batch's world bounds, gathered on the GPU as it is converted
        // and read back a few frames later, so a light's room cube only
        // draws the batches that can lie between it and what it lights.
        D3D11_BUFFER_DESC bounds{};
        bounds.ByteWidth = kRoomMaxBounds * kRoomBoundsBytes;
        bounds.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        bounds.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        uav.Buffer.NumElements = bounds.ByteWidth / 4u;
        if (SUCCEEDED(hr)) hr = device_->CreateBuffer(&bounds, nullptr, &roomBounds_);
        if (SUCCEEDED(hr)) hr = device_->CreateUnorderedAccessView(
            roomBounds_, &uav, &roomBoundsUAV_);
        D3D11_BUFFER_DESC staging{};
        staging.ByteWidth = kRoomPending * kRoomBoundsBytes;
        staging.Usage = D3D11_USAGE_STAGING;
        staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        for (auto& r : roomReadback_)
        {
            r.busy = false;
            if (SUCCEEDED(hr)) hr = device_->CreateBuffer(&staging, nullptr, &r.staging);
        }
        roomBoundsClear_ = true;
        if (FAILED(hr))
        {
            Drop(roomBoundsUAV_); Drop(roomBounds_);
            for (auto& r : roomReadback_) Drop(r.staging);
            Drop(roomWorldUAV_); Drop(roomWorld_);
            Drop(roomScratchSRV_); Drop(roomScratch_);
            error_ = "Room buffers could not be created";
            roomEnabled_ = false;
            return false;
        }
        return true;
    }
    // A depth cube per light slot for the room, matching the light maps.
    bool EnsureRoomCapacity()
    {
        const UINT capacity = lightCapacity_;
        if (!capacity || !device_) return false;
        if (roomTexture_ && roomCapacity_ == capacity &&
            allocatedRoomResolution_ == roomResolution_) return true;
        for (auto& view : roomDSV_) Drop(view);
        Drop(roomSRV_); Drop(roomTexture_); Drop(roomCubeSpare_);
        roomCapacity_ = allocatedRoomResolution_ = 0;
        std::memset(roomPositionStamp_, 0, sizeof(roomPositionStamp_));
        D3D11_TEXTURE2D_DESC map{};
        map.Width = map.Height = roomResolution_;
        map.MipLevels = 1; map.ArraySize = capacity * kFaces;
        map.Format = DXGI_FORMAT_R32_TYPELESS;
        map.SampleDesc.Count = 1;
        map.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        HRESULT hr = device_->CreateTexture2D(&map, nullptr, &roomTexture_);
        if (SUCCEEDED(hr))
        {
            D3D11_TEXTURE2D_DESC scratch = map;
            scratch.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            hr = device_->CreateTexture2D(&scratch, nullptr, &roomCubeSpare_);
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R32_FLOAT;
        srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        srv.Texture2DArray.MipLevels = 1;
        srv.Texture2DArray.ArraySize = capacity * kFaces;
        if (SUCCEEDED(hr)) hr = device_->CreateShaderResourceView(
            roomTexture_, &srv, &roomSRV_);
        for (UINT i = 0; i < capacity * kFaces && SUCCEEDED(hr); ++i)
        {
            D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
            dsv.Format = DXGI_FORMAT_D32_FLOAT;
            dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
            dsv.Texture2DArray.FirstArraySlice = i;
            dsv.Texture2DArray.ArraySize = 1;
            hr = device_->CreateDepthStencilView(roomTexture_, &dsv, &roomDSV_[i]);
        }
        if (FAILED(hr))
        {
            for (auto& view : roomDSV_) Drop(view);
            Drop(roomSRV_); Drop(roomTexture_); Drop(roomCubeSpare_);
            error_ = "Room map creation failed";
            return false;
        }
        roomCapacity_ = capacity;
        allocatedRoomResolution_ = roomResolution_;
        return true;
    }
    // Replays one game draw into pending.clip through stream output (camera
    // clip-space vertices), counting what was written with a query.
    bool StreamOutTo(ID3D11DeviceContext* context, RoomPending& pending,
        UINT indices, UINT start, INT base, DrawIndexedFn drawOriginal)
    {
        if (!captureGS_ || !device_) return false;
        D3D11_PRIMITIVE_TOPOLOGY topology{};
        context->IAGetPrimitiveTopology(&topology);
        if (topology != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST) return false;
        ID3D11GeometryShader* oldGS = nullptr;
        ID3D11ClassInstance* gsInstances[256]{};
        UINT gsCount = 256;
        context->GSGetShader(&oldGS, gsInstances, &gsCount);
        ID3D11Buffer* oldSO[4]{};
        context->SOGetTargets(4, oldSO);
        bool conflict = oldGS != nullptr;
        for (auto* target : oldSO) conflict |= target != nullptr;
        if (conflict)
        {
            Drop(oldGS);
            for (UINT i = 0; i < gsCount; ++i) Drop(gsInstances[i]);
            for (auto& target : oldSO) Drop(target);
            return false;
        }
        const UINT bytes = indices * 16u;
        if (pending.capacity < bytes)
        {
            Drop(pending.clip);
            // Grown in large steps, so a slot is rarely reallocated.
            UINT size = 64u * 1024u;
            while (size < bytes) size *= 2u;
            D3D11_BUFFER_DESC desc{};
            desc.ByteWidth = size;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_STREAM_OUTPUT;
            if (FAILED(device_->CreateBuffer(&desc, nullptr, &pending.clip)))
            { pending.capacity = 0; Drop(oldGS); return false; }
            pending.capacity = size;
        }
        if (!pending.query)
        {
            D3D11_QUERY_DESC queryDesc{};
            queryDesc.Query = D3D11_QUERY_SO_STATISTICS;
            if (FAILED(device_->CreateQuery(&queryDesc, &pending.query)))
            { Drop(oldGS); return false; }
        }
        // The game's render targets stay bound: the capture shader sends
        // nothing to the rasterizer, so they are never written. Unbinding and
        // rebinding them went through the hook's own target tracking, which
        // took the pair of binds for a change of render phase, and the next
        // world draw could be dropped (a piece of wall flashing black).
        ID3D11PixelShader* oldPS = nullptr;
        ID3D11ClassInstance* psInstances[256]{};
        UINT psCount = 256;
        context->PSGetShader(&oldPS, psInstances, &psCount);
        context->PSSetShader(nullptr, nullptr, 0);
        context->GSSetShader(captureGS_, nullptr, 0);
        UINT offset = 0;
        context->SOSetTargets(1, &pending.clip, &offset);
        context->Begin(pending.query);
        drawOriginal(context, indices, start, base);
        context->End(pending.query);
        ID3D11Buffer* nullSO = nullptr;
        context->SOSetTargets(1, &nullSO, &offset);
        context->GSSetShader(oldGS, gsInstances, gsCount);
        context->PSSetShader(oldPS, psInstances, psCount);
        Drop(oldPS); Drop(oldGS);
        for (UINT i = 0; i < gsCount; ++i) Drop(gsInstances[i]);
        for (UINT i = 0; i < psCount; ++i) Drop(psInstances[i]);
        return true;
    }
    void CaptureGeometry(ID3D11DeviceContext* context, UINT actorId,
        UINT indices, UINT start, INT base, DrawIndexedFn drawOriginal)
    {
        if (!captureGS_ || geometryCount_ >= kMaxBatches ||
            indices == 0 || indices > 300000 || indices % 3) return;
        D3D11_PRIMITIVE_TOPOLOGY topology{};
        context->IAGetPrimitiveTopology(&topology);
        if (topology != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST) return;
        ID3D11GeometryShader* oldGS = nullptr;
        ID3D11ClassInstance* gsInstances[256]{};
        UINT gsCount = 256;
        context->GSGetShader(&oldGS, gsInstances, &gsCount);
        ID3D11Buffer* oldSO[4]{};
        context->SOGetTargets(4, oldSO);
        // A pre-existing GS/SO would make original shader linkage ambiguous.
        bool conflict = oldGS != nullptr;
        for (auto* target : oldSO) conflict |= target != nullptr;
        if (conflict)
        {
            Drop(oldGS);
            for (UINT i=0; i<gsCount; ++i) Drop(gsInstances[i]);
            for (auto& target : oldSO) Drop(target);
            return;
        }
        UINT slice = kMaxLights;
        for (UINT i=0; i<lightCount_; ++i)
            if (lightActorIds_[i] == actorId) { slice = i; break; }
        const bool newSlice = slice == kMaxLights;
        if (newSlice && lightCount_ < kMaxLights)
            slice = lightCount_;
        if (slice == kMaxLights) { Drop(oldGS); return; }
        GeometryBatch& batch = geometry_[geometryCount_];
        const UINT bytes = indices * sizeof(float) * 4;
        if (batch.capacity < bytes)
        {
            Drop(batch.buffer);
            UINT size = 16u * 1024u;
            while (size < bytes) size *= 2u;
            D3D11_BUFFER_DESC desc{};
            desc.ByteWidth = size;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_VERTEX_BUFFER |
                D3D11_BIND_STREAM_OUTPUT;
            if (FAILED(device_->CreateBuffer(&desc, nullptr, &batch.buffer)))
            { batch.capacity = 0; Drop(oldGS); return; }
            batch.capacity = size;
        }
        // The game's render targets stay bound: the capture shader sends
        // nothing to the rasterizer, so they are never written. Unbinding and
        // rebinding them went through the hook's own target tracking, which
        // took the pair of binds for a change of render phase, and the next
        // world draw could be dropped (a piece of wall flashing black).
        ID3D11PixelShader* oldPS = nullptr;
        ID3D11ClassInstance* psInstances[256]{};
        UINT psCount = 256;
        context->PSGetShader(&oldPS, psInstances, &psCount);
        // An alpha-tested draw (the game's uAlphaRef above zero) keeps its
        // texture coordinates and texture, so its shadow gets its holes.
        bool alpha = drawAlphaRef_ > 0.0f && captureAlphaGS_ && lightAlphaVS_ &&
            lightAlphaPS_ && lightAlphaLayout_ && alphaCB_;
        if (alpha && batch.alpha.uvCapacity < indices * 8u)
        {
            Drop(batch.alpha.uv);
            batch.alpha.uvCapacity = 0;
            UINT size = 8u * 1024u;
            while (size < indices * 8u) size *= 2u;
            D3D11_BUFFER_DESC desc{};
            desc.ByteWidth = size;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_STREAM_OUTPUT;
            if (SUCCEEDED(device_->CreateBuffer(&desc, nullptr, &batch.alpha.uv)))
                batch.alpha.uvCapacity = size;
            else alpha = false;
        }
        ID3D11ShaderResourceView* texture = nullptr;
        ID3D11SamplerState* sampler = nullptr;
        if (alpha)
        {
            context->PSGetShaderResources(0, 1, &texture);
            context->PSGetSamplers(0, 1, &sampler);
            if (!texture || !sampler) { Drop(texture); Drop(sampler); alpha = false; }
        }
        DropAlphaRefs(batch.alpha);
        context->PSSetShader(nullptr, nullptr, 0);
        UINT offset = 0;
        if (alpha)
        {
            context->GSSetShader(captureAlphaGS_, nullptr, 0);
            ID3D11Buffer* targets[2] = { batch.buffer, batch.alpha.uv };
            UINT offsets[2] = { 0, 0 };
            context->SOSetTargets(2, targets, offsets);
            batch.alpha.texture = texture;
            batch.alpha.sampler = sampler;
            batch.alpha.alphaRef = drawAlphaRef_;
            ++alphaCasters_;
        }
        else
        {
            context->GSSetShader(captureGS_, nullptr, 0);
            context->SOSetTargets(1, &batch.buffer, &offset);
        }
        drawOriginal(context, indices, start, base);
        ID3D11Buffer* nullSO[2] = { nullptr, nullptr };
        UINT nullOffsets[2] = { 0, 0 };
        context->SOSetTargets(2, nullSO, nullOffsets);
        context->GSSetShader(oldGS, gsInstances, gsCount);
        context->PSSetShader(oldPS, psInstances, psCount);
        Drop(oldPS); Drop(oldGS);
        for (UINT i=0; i<gsCount; ++i) Drop(gsInstances[i]);
        for (UINT i=0; i<psCount; ++i) Drop(psInstances[i]);
        if (newSlice) lightActorIds_[lightCount_++] = actorId;
        batch.count = indices; batch.slice = slice;
        batch.actorKey = ActorKeyForId(actorId);
        batch.groupKey = batch.poseHash = 0; batch.ordinal = 0;
        batch.hasOrigin = drawOriginValid_;
        if (drawOriginValid_) std::memcpy(batch.origin, drawOrigin_, sizeof(batch.origin));
        ++geometryCount_;
    }

public:
    // Call after Capture for a frame-local actor ID, using only a KEX light
    // present in that actor's nLightStart/nLightBits world-position range.
    // Never assign a light from another draw slot or from the direction-like
    // records that follow the position entries.
    // Source positions are matched between frames, so a flashing fixture does
    // not make the actor's only shadow map jump to another fixture.
    bool AssignActorLights(uint64_t frame, UINT actorId,
        const float positions[2][3], const float brightness[2], UINT count,
        float otherBrightness)
    {
        if (frame_ != frame || actorId == 0 || count > 2) return false;
        for (UINT i=0; i<lightCount_; ++i)
        {
            if (lightActorIds_[i] != actorId) continue;
            const bool alreadyVerified = pointSource_[i] == 2;
            LightTransition* state = TransitionFor(ActorKeyForId(actorId));
            if (!state) return false;
            if (!alreadyVerified && (frame < state->lastSeenFrame ||
                frame - state->lastSeenFrame > holdFrames_ + 2u))
            {
                const uint64_t key = state->key;
                *state = LightTransition{};
                state->key = key;
            }
            bool used[2]{};
            if (!alreadyVerified)
            {
                for (UINT j=0; j<2; ++j)
                    state->sources[j].target = 0.0f;
                state->otherTarget = 0.0f;
            }
            if (std::isfinite(otherBrightness))
                state->otherTarget = (std::max)(state->otherTarget,
                    (std::max)(0.0f, (std::min)(
                        otherBrightness / brightnessReference_, 4.0f)));
            for (UINT n=0; n<count; ++n)
            {
                bool valid = std::isfinite(brightness[n]) &&
                    brightness[n] > 0.001f;
                for (UINT axis=0; axis<3; ++axis)
                    valid = valid && std::isfinite(positions[n][axis]);
                if (!valid) continue;
                UINT choice = 2;
                float best = 1.0f; // Match a moving fixture within one unit.
                for (UINT j=0; j<2; ++j)
                {
                    if (used[j] || !state->sources[j].active) continue;
                    const float d2 = PointDistanceSquared(
                        positions[n], state->sources[j].position);
                    if (d2 < best) { best = d2; choice = j; }
                }
                if (choice == 2)
                {
                    for (UINT j=0; j<2; ++j)
                        if (!used[j] && !state->sources[j].active)
                        { choice = j; break; }
                }
                if (choice == 2)
                {
                    // Replace the weakest unmatched old source. Its depth
                    // slot is reused without interpolating through the room.
                    choice = used[0] ? 1u : used[1] ? 0u :
                        (state->sources[0].weight <
                         state->sources[1].weight ? 0u : 1u);
                }
                auto& source = state->sources[choice];
                const bool newSource = !source.active ||
                    PointDistanceSquared(positions[n], source.position) >= 1.0f;
                std::memcpy(source.position, positions[n],
                    sizeof(source.position));
                source.active = true;
                source.target = (std::max)(0.0f,
                    (std::min)(brightness[n] / brightnessReference_, 1.0f));
                if (newSource && state->lastSeenFrame == UINT64_MAX)
                    source.weight = source.target; // First sighting.
                else if (newSource) source.weight = 0.0f;
                source.lastObservedFrame = frame;
                used[choice] = true;
            }
            state->lastOtherObservedFrame = frame;
            state->lastSeenFrame = frame;
            pointSource_[i] = 2;
            zeroPositionSeen_[i] = false;
            return true;
        }
        return false;
    }

    bool HoldActorPoint(uint64_t frame, UINT actorId)
    {
        if (frame_ != frame || actorId == 0) return false;
        for (UINT i=0; i<lightCount_; ++i)
        {
            if (lightActorIds_[i] != actorId) continue;
            if (pointSource_[i] == 2) return true;
            if (zeroPositionSeen_[i]) return false;
            if (pointSource_[i] == 1) return true;
            LightTransition* state = FindTransition(ActorKeyForId(actorId));
            if (!state || frame < state->lastSeenFrame ||
                frame - state->lastSeenFrame > holdFrames_) return false;
            bool recent = false;
            for (const auto& source : state->sources)
                recent |= source.active &&
                    source.lastObservedFrame <= frame &&
                    frame - source.lastObservedFrame <= holdFrames_;
            if (!recent) return false;
            pointSource_[i] = 1;
            state->lastSeenFrame = frame;
            return true;
        }
        return false;
    }
    void ClearActorPoint(uint64_t frame, UINT actorId)
    {
        if (frame_ != frame) return;
        for (UINT i=0; i<lightCount_; ++i)
        {
            if (lightActorIds_[i] != actorId) continue;
            if (pointSource_[i] == 2) return;
            pointSource_[i] = 0;
            zeroPositionSeen_[i] = true;
            if (auto* state = FindTransition(ActorKeyForId(actorId)))
                state->lastSeenFrame = frame;
            // Do not erase source identity. An intermittent light fades out
            // and can be matched when it flashes on again.
            return;
        }
    }

    bool Composite(ID3D11DeviceContext* immediate, uint64_t frame,
        ID3D11Texture2D* color, ID3D11ShaderResourceView* colorSRV,
        ID3D11ShaderResourceView* sceneDepth,
        ID3D11ShaderResourceView* weaponDepth,
        const float view[16], const float projection[16],
        const float lightDirection[3], float jitterX, float jitterY,
        float distance, float thickness, float strength, float stepLength,
        float softRadius, float casterExpandRadius, float gapFillRadius,
        float gapFillStrength, float depthSigma, float endFade,
        float shadowGamma, float filterRadius, float artifactReject,
        float screenStepPixels, UINT maxSteps, UINT debugMask,
        ExecuteFn execute)
    {
        if (!HasActors(frame) || !immediate || !color || !colorSRV ||
            !sceneDepth || !view || !projection || !lightDirection)
            return false;
        if (!Ensure(immediate, color)) return false;
        using namespace DirectX;
        const XMMATRIX v = XMLoadFloat4x4(
            reinterpret_cast<const XMFLOAT4X4*>(view));
        const XMMATRIX p = XMLoadFloat4x4(
            reinterpret_cast<const XMFLOAT4X4*>(projection));
        const XMMATRIX vp = XMMatrixMultiply(v, p);
        XMVECTOR determinant{};
        const XMMATRIX inverse = XMMatrixInverse(&determinant, vp);
        if (std::abs(XMVectorGetX(determinant)) < 1.0e-9f)
        { error_ = "Camera matrix cannot be inverted"; return false; }
        XMVECTOR viewDeterminant{};
        const XMMATRIX inverseView = XMMatrixInverse(&viewDeterminant, v);
        XMFLOAT3 camera{};
        XMStoreFloat3(&camera, XMVector3TransformCoord(
            XMVectorZero(), inverseView));
        if (lastCameraFrame_ != UINT64_MAX &&
            frame == lastCameraFrame_ + 1u)
        {
            const float dx = camera.x - lastCamera_[0];
            const float dy = camera.y - lastCamera_[1];
            const float dz = camera.z - lastCamera_[2];
            if (dx*dx + dy*dy + dz*dz > 25.0f*25.0f)
            {
                // Respawn/teleport: frame-local slots may now mean another
                // actor. Do not project the previous room's point this frame.
                transitionCount_ = 0;
                std::memset(pointValid_, 0, sizeof(pointValid_));
                std::memset(pointSource_, 0, sizeof(pointSource_));
                ClearCachedGeometry();
                if (!geometryCount_) return false;
            }
        }
        lastCamera_[0] = camera.x;
        lastCamera_[1] = camera.y;
        lastCamera_[2] = camera.z;
        lastCameraFrame_ = frame;
        // Advance each source exactly once per composite, after all material
        // draws have reported their light arrays for this actor.
        for (UINT actor=0; actor<lightCount_; ++actor)
        {
            LightTransition* state = FindTransition(
                ActorKeyForId(lightActorIds_[actor]));
            pointValid_[actor] = false;
            if (!state) continue;
            if (pointSource_[actor] != 1 &&
                state->lastOtherObservedFrame != frame)
                state->otherTarget = 0.0f;
            const float otherFrames = state->otherTarget > state->otherWeight ?
                float(riseFrames_) : float(fadeFrames_);
            state->otherWeight +=
                (state->otherTarget - state->otherWeight) / otherFrames;
            for (auto& source : state->sources)
            {
                if (!source.active) continue;
                if (source.lastObservedFrame != frame &&
                    pointSource_[actor] != 1) source.target = 0.0f;
                const float frames = source.target > source.weight ?
                    float(riseFrames_) : float(fadeFrames_);
                if (source.target < 0.001f)
                    source.weight = (std::max)(0.0f,
                        source.weight - 1.0f / float(fadeFrames_));
                else source.weight +=
                    (source.target - source.weight) / frames;
                if (source.target == 0.0f && source.weight < 0.005f)
                {
                    source.weight = 0.0f;
                    source.active = false;
                }
            }
            // Secondary admission with release hold. The gate opens at once
            // when the two sources are comparably strong and closes over
            // secondaryHoldFrames_, so a source that was casting does not
            // vanish the frame its brightness drops below the ratio.
            {
                const float weakerWeight = (std::min)(
                    state->sources[0].weight, state->sources[1].weight);
                const float strongerWeight = (std::max)(
                    state->sources[0].weight, state->sources[1].weight);
                state->secondaryGate = SecondaryGate(weakerWeight,
                    strongerWeight, state->secondaryGate);
            }
            UINT strongest = state->primary & 1u;
            {
                const auto& current = state->sources[strongest];
                const auto& other = state->sources[1u - strongest];
                if (other.active && (!current.active ||
                        current.weight < 0.005f ||
                        other.weight > current.weight * 1.3f))
                    strongest = 1u - strongest;
                state->primary = strongest;
            }
            const auto& primary = state->sources[strongest];
            if (primary.active && primary.weight > 0.005f)
            {
                for (UINT axis=0; axis<3; ++axis)
                    pointPositions_[actor][axis] = primary.position[axis];
                pointPositions_[actor][3] = primary.weight;
                pointValid_[actor] = true;
            }
        }
        // A remembered prop the engine has stopped drawing although the
        // spot it stood on is well inside the view has been picked up,
        // destroyed or moved away: forget it instead of leaving its shadow.
        for (UINT i = 0; i < cachedCount_; ++i)
        {
            auto& batch = cached_[i];
            if (!batch.groupKey || !batch.active || batch.reusedFrame == frame)
                continue;
            const XMVECTOR clip = XMVector4Transform(XMVectorSet(
                batch.origin[0], batch.origin[1], batch.origin[2], 1.0f), vp);
            const float w = XMVectorGetW(clip);
            const bool inView = w > 1.0f &&
                std::fabs(XMVectorGetX(clip)) < 0.8f * w &&
                std::fabs(XMVectorGetY(clip)) < 0.8f * w;
            if (!inView) { batch.missed = 0; continue; }
            // Ten seconds, not twenty frames: the game also skips drawing a
            // prop that is hidden behind another (a chair behind the table,
            // seen from across the room), and after a third of a second its
            // shadow was dropped, then came back when the chair did. Close
            // by (under 8 units) that is rare, and a prop the player just
            // picked up or carried off must not leave its shadow for ten
            // seconds: three quarters of a second there.
            const UINT patience = w < 8.0f ? 45u : 600u;
            if (++batch.missed > patience) { batch.active = false; batch.dead = true; }
        }
        ShadowConstants data{};
        XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(data.inverseVP), inverse);
        float currentInverseVP[16]{};
        std::memcpy(currentInverseVP, data.inverseVP,
            sizeof(currentInverseVP));
        XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(data.viewProjection), vp);
        const float length = std::sqrt(lightDirection[0] * lightDirection[0] +
            lightDirection[1] * lightDirection[1] +
            lightDirection[2] * lightDirection[2]);
        if (length < 0.001f) return false;
        // The shader no longer uses a directional light. These three floats
        // carry the penumbra parameters (SoftParams in the shader).
        data.towardLight[0] = lightSize_;
        data.towardLight[1] = maxPenumbraTexels_;
        data.towardLight[2] = occluderBarrierExtent_;
        const float globalDistance = (std::max)(0.25f,
            (std::min)(distance, 120.0f));
        data.maxDistance = (std::min)(globalDistance, primaryMaxDistance_);
        data.size[0] = static_cast<float>(width_);
        data.size[1] = static_cast<float>(height_);
        const bool halfTrace = HalfResTrace();
        data.traceScale = halfTrace ? 2.0f : 1.0f;
        data.fogStart = fogStart_;
        data.fogEnd = fogEnd_;
        data.fogZone = fogOn_ ? fogZone_ : -1;
        data.jitter[0] = jitterX; data.jitter[1] = jitterY;
        // This cbuffer slot was reserved for the unused screen-space
        // Thickness argument. Reuse it for the secondary map distance.
        (void)thickness;
        data.thickness = (std::min)(globalDistance, secondaryMaxDistance_);
        data.strength = (std::max)(0.0f, (std::min)(strength, 1.0f));
        data.hasWeapon = weaponDepth ? 1.0f : 0.0f;
        data.debugMask = float((std::min)(debugMask, 5u));
        data.softRadius = (std::max)(0.0f, (std::min)(softRadius, 4.0f));
        data.casterExpandRadius = (std::max)(0.0f,
            (std::min)(casterExpandRadius, 2.0f));
        data.gapFillRadius = (std::max)(0.0f,
            (std::min)(gapFillRadius, 2.0f));
        data.gapFillStrength = (std::max)(0.0f,
            (std::min)(gapFillStrength, 1.0f));
        data.depthSigma = (std::max)(0.00002f, (std::min)(depthSigma, 0.02f));
        data.endFade = (std::max)(0.05f, (std::min)(endFade, 0.6f));

        // V3 quality shaping:
        //  - gamma < 1 darkens established shadows without increasing geometry
        //    thickness/tolerance (which would create more false positives).
        //  - filterRadius drives a 5x5 depth-aware bilateral kernel.
        //  - artifactReject removes weak/single-sample ray hits before gamma.
        data.shadowGamma = (std::max)(0.35f, (std::min)(shadowGamma, 1.5f));
        data.filterRadius = (std::max)(0.5f, (std::min)(filterRadius, 2.0f));
        data.artifactReject = (std::max)(0.0f, (std::min)(artifactReject, 0.45f));

        // Actor primaries use their original slots. Extra sources use only
        // currently unused slots of the light texture.
        UINT mapOwner[kMaxLights]{};
        bool mapValid[kMaxLights]{};
        UINT mapCount = lightCount_;
        for (UINT actor=0; actor<lightCount_; ++actor)
        {
            mapOwner[actor] = actor;
            if (!pointValid_[actor]) continue;
            std::memcpy(data.pointPositions[actor], pointPositions_[actor],
                sizeof(pointPositions_[actor]));
            mapValid[actor] = true;
        }
        // Only a comparably strong second source should create another clear
        // silhouette. Blend it in as the sources approach equal strength,
        // including when a flashing primary goes dark. SourceIsolation=2
        // bypasses this artistic gate so its diagnostic stays useful.
        bool secondaryAdded[kMaxLights]{};
        while (mapCount < kMaxLights)
        {
            UINT bestActor = kMaxLights;
            float bestWeight = 0.005f;
            float bestGate = 0.0f;
            for (UINT actor=0; actor<lightCount_; ++actor)
            {
                if (secondaryAdded[actor] || !pointValid_[actor]) continue;
                LightTransition* state = FindTransition(
                    ActorKeyForId(lightActorIds_[actor]));
                if (!state) continue;
                const float weaker = (std::min)(
                    state->sources[0].weight, state->sources[1].weight);
                const float stronger = (std::max)(
                    state->sources[0].weight, state->sources[1].weight);
                (void)stronger;
                float gate = 1.0f;
                if (sourceIsolation_ != 2 && secondaryMinLightRatio_ > 0.0f)
                    gate = state->secondaryGate;
                if (weaker * gate > bestWeight)
                { bestWeight = weaker * gate; bestActor = actor;
                    bestGate = gate; }
            }
            if (bestActor == kMaxLights) break;
            secondaryAdded[bestActor] = true;
            LightTransition* state = FindTransition(
                ActorKeyForId(lightActorIds_[bestActor]));
            const UINT secondary = 1u - (state->primary & 1u);
            const auto& source = state->sources[secondary];
            mapOwner[mapCount] = bestActor;
            mapValid[mapCount] = true;
            for (UINT axis=0; axis<3; ++axis)
                data.pointPositions[mapCount][axis] = source.position[axis];
            data.pointPositions[mapCount][3] = source.weight * bestGate;
            ++mapCount;
        }
        for (UINT slot=0; slot<mapCount; ++slot)
        {
            if (!mapValid[slot]) continue;
            for (UINT face=0; face<kFaces; ++face)
                FaceMatrix(data.pointPositions[slot], face,
                    data.lightVP[slot * kFaces + face]);
        }
        // Shared with the volumetric light: which maps exist, and where.
        exportFrame_ = frame;
        exportCount_ = mapCount;
        for (UINT slot = 0; slot < kMaxLights; ++slot)
        {
            exportValid_[slot] = slot < mapCount && mapValid[slot];
            if (exportValid_[slot])
                std::memcpy(exportPositions_[slot], data.pointPositions[slot],
                    sizeof(exportPositions_[slot]));
        }
        for (UINT slot=0; slot<mapCount; ++slot)
            data.lightOwners[slot] = mapOwner[slot];
        for (UINT actor=0; actor<lightCount_; ++actor)
        {
            const auto* state = FindTransition(
                ActorKeyForId(lightActorIds_[actor]));
            if (state) data.otherLight[actor] = state->otherWeight;
        }
        for (UINT actor=0; actor<lightCount_; ++actor)
            if (IsPropGroup(ActorKeyForId(lightActorIds_[actor])))
            {
                data.propOwnerMask |= 1u << actor;
                const UINT id = lightActorIds_[actor] & 255u;
                data.propIdMask[id >> 5] |= 1u << (id & 31u);
            }
        data.propStrength = propStrength_;
        data.propMinGap = propMinGap_;
        data.propMaxDistance = propMaxDistance_;
        // Reuse two unused constant fields to avoid changing the GPU layout.
        data.pad0 = float(lightCount_);
        data.occluderPadding = float(sourceIsolation_);
        secondaryMapCount_ = mapCount - lightCount_;
        data.lightCount = mapCount;
        data.mapSize = float(mapResolution_);
        data.depthBias = 0.0002f;
        data.occluderRadius = occluderRadius_;
        data.receiverLightRelief = receiverLightRelief_;
        data.occluderSteps = occluderSteps_;
        data.floorEnabled = floorSeparation_ ? 1u : 0u;
        data.floorSteps = floorSteps_;
        data.floorBias = floorBias_;
        data.floorUpAxis = floorUpAxis_;
        // V6: TraceSteps is now a SCREEN-SPACE DDA safety cap. The old
        // world-space TraceStepLength argument is retained for source/API
        // compatibility but no longer determines the traversal phase.
        (void)stepLength;
        data.screenStepPixels =
            (std::max)(0.50f, (std::min)(screenStepPixels, 2.0f));
        data.traceSteps =
            (std::max)(32u, (std::min)(maxSteps, 512u));

        if (!EnsureLightCapacity(mapCount)) return false;

        // Room maps: redraw a light's map when the light has moved (at
        // once), or when more of the room has been captured (one light per
        // frame, the old map serving meanwhile).
        UINT roomRender[kMaxLights]{};
        UINT roomRenderCount = 0;
        data.occlusionMode = roomEnabled_ ? 1u : 0u;
        data.shadowAmbient = shadowAmbient_;
        data.shadowModel = shadowModel_;
        data.actorSelfShadow = actorSelfShadow_ ? 1u : 0u;
        data.actorSelfGap = actorSelfGap_;
        data.propWallShadows = propWallShadows_ ? 1u : 0u;
        data.propSelfShadow = propSelfShadow_ ? 1u : 0u;
        data.roomSize = float(roomResolution_);
        data.roomBias = roomBias_;
        // Room cubes are stored by slot, but a light's slot changes whenever
        // the order lights are met in a frame changes (a character stepping
        // into view, a prop's light missing for a frame). Only three cubes
        // are redrawn per frame, so the rest fell back to the screen-space
        // test until their turn, and prop shadows flashed in and out. A light
        // whose cube sits in another slot now has that cube copied over.
        UINT roomMoveFrom[kMaxLights]{}, roomMoveTo[kMaxLights]{};
        UINT roomMoveCount = 0;
        if (roomEnabled_ && roomVertices_ && EnsureRoomCapacity())
        {
            uint64_t previousStamp[kMaxLights]{};
            bool previousDirty[kMaxLights]{};
            float previousLight[kMaxLights][3]{};
            std::memcpy(previousStamp, roomPositionStamp_, sizeof(previousStamp));
            std::memcpy(previousDirty, roomDirty_, sizeof(previousDirty));
            std::memcpy(previousLight, roomSlotLight_, sizeof(previousLight));
            bool refreshed = false;
            for (UINT slot = 0; slot < mapCount && slot < roomCapacity_; ++slot)
            {
                if (!mapValid[slot]) continue;
                uint64_t stamp = 1469598103934665603ull;
                for (UINT axis = 0; axis < 3; ++axis)
                {
                    const int32_t q = static_cast<int32_t>(std::lround(
                        data.pointPositions[slot][axis] * 64.0f));
                    stamp = (stamp ^ static_cast<uint32_t>(q)) * 1099511628211ull;
                }
                if (previousStamp[slot] != stamp && roomCubeSpare_)
                    for (UINT k = 0; k < roomCapacity_; ++k)
                        if (k != slot && previousStamp[k] == stamp)
                        {
                            roomMoveFrom[roomMoveCount] = k;
                            roomMoveTo[roomMoveCount++] = slot;
                            roomPositionStamp_[slot] = stamp;
                            roomDirty_[slot] = previousDirty[k];
                            std::memcpy(roomSlotLight_[slot], previousLight[k],
                                sizeof(float) * 3);
                            break;
                        }
                const bool budget = roomRenderCount < kRoomRedrawsPerFrame;
                const bool moved = roomPositionStamp_[slot] != stamp;
                // Past this frame's budget, a moved light's old cube would
                // be wrong: it uses the screen-space test until its turn.
                if (moved && !budget) continue;
                if (budget && (moved || (roomDirty_[slot] && !refreshed)))
                {
                    roomRender[roomRenderCount++] = slot;
                    if (!moved) refreshed = true;
                    roomPositionStamp_[slot] = stamp;
                    roomDirty_[slot] = false;
                    std::memcpy(roomSlotLight_[slot], data.pointPositions[slot],
                        sizeof(float) * 3);
                }
                data.roomReadyMask |= 1u << slot;
            }
        }
        roomSlotsRendered_ = roomRenderCount;
        roomReadyMask_ = data.roomReadyMask;

        ID3D11DeviceContext* dc = deferred_;
        dc->ClearState();
        // Through the scratch array, so two lights trading slots both keep
        // their cubes. Done before this frame's redraws.
        for (int pass = 0; pass < 2; ++pass)
            for (UINT m = 0; m < roomMoveCount; ++m)
                for (UINT face = 0; face < kFaces; ++face)
                {
                    const UINT from = (pass ? roomMoveTo[m] : roomMoveFrom[m]) * kFaces + face;
                    const UINT to = roomMoveTo[m] * kFaces + face;
                    dc->CopySubresourceRegion(pass ? roomTexture_ : roomCubeSpare_,
                        to, 0, 0, 0, pass ? roomCubeSpare_ : roomTexture_, from, nullptr);
                }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(dc->Map(constantBuffer_, 0, D3D11_MAP_WRITE_DISCARD,
            0, &mapped)) || !mapped.pData)
        { error_ = "Shadow constant map failed"; return false; }
        std::memcpy(mapped.pData, &data, sizeof(data));
        dc->Unmap(constantBuffer_, 0);
        D3D11_VIEWPORT viewport{};
        viewport.Width = data.size[0]; viewport.Height = data.size[1];
        viewport.MaxDepth = 1.0f;
        dc->RSSetViewports(1, &viewport);
        dc->RSSetState(noCull_);
        dc->OMSetDepthStencilState(depthOff_, 0);
        dc->OMSetBlendState(opaqueBlend_, nullptr, 0xffffffffu);
        dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        dc->IASetInputLayout(nullptr);
        dc->VSSetShader(fullVS_, nullptr, 0);
        dc->PSSetConstantBuffers(0, 1, &constantBuffer_);

        // Each actor has six faces; draw all of its material batches into
        // each face's D32 depth map, with depth clipping.
        D3D11_VIEWPORT lightViewport{};
        lightViewport.Width = lightViewport.Height = float(mapResolution_);
        lightViewport.MaxDepth = 1.0f;
        dc->RSSetViewports(1, &lightViewport);
        dc->RSSetState(lightRaster_);
        dc->OMSetDepthStencilState(lightDSVState_, 0);
        dc->VSSetShader(lightVS_, nullptr, 0);
        dc->VSSetConstantBuffers(0, 1, &constantBuffer_);
        dc->VSSetConstantBuffers(1, 1, &faceBuffer_);
        dc->IASetInputLayout(lightLayout_);
        dc->PSSetShader(nullptr, nullptr, 0);
        // A cube face can only be reached by a prop lying roughly on its
        // side of the light. Skipping the others saves most prop draws.
        const auto faceReaches = [&](UINT slot, UINT face,
            const float origin[3]) -> bool
        {
            const float d[3] = {
                origin[0] - data.pointPositions[slot][0],
                origin[1] - data.pointPositions[slot][1],
                origin[2] - data.pointPositions[slot][2] };
            const UINT k = face / 2u;
            const float along = (face & 1u) ? -d[k] : d[k];
            const float across = (std::max)(std::fabs(d[(k + 1u) % 3u]),
                std::fabs(d[(k + 2u) % 3u]));
            const float reach = 6.0f; // Generous bound on a prop's size.
            return along + reach >= across - reach;
        };
        // An alpha-tested caster: drawn with its texture, cutting the texels
        // the game's alpha test cuts. False: not alpha-tested (or no
        // shaders), so it is drawn the plain way.
        const auto drawAlpha = [&](const AlphaCut& a, ID3D11Buffer* buffer,
            UINT count, const float* inverseVP, UINT slice) -> bool
        {
            if (a.alphaRef <= 0.0f || !a.uv || !a.texture || !a.sampler ||
                !buffer || !lightAlphaVS_ || !lightAlphaPS_ ||
                !lightAlphaLayout_ || !alphaCB_) return false;
            D3D11_MAPPED_SUBRESOURCE mappedAlpha{};
            if (FAILED(dc->Map(alphaCB_, 0, D3D11_MAP_WRITE_DISCARD, 0,
                    &mappedAlpha)) || !mappedAlpha.pData) return false;
            AlphaConstants constants{};
            std::memcpy(constants.lightVP, data.lightVP[slice],
                sizeof(constants.lightVP));
            std::memcpy(constants.inverseVP, inverseVP,
                sizeof(constants.inverseVP));
            constants.alphaRef = a.alphaRef;
            std::memcpy(mappedAlpha.pData, &constants, sizeof(constants));
            dc->Unmap(alphaCB_, 0);
            dc->VSSetShader(lightAlphaVS_, nullptr, 0);
            dc->VSSetConstantBuffers(2, 1, &alphaCB_);
            dc->PSSetShader(lightAlphaPS_, nullptr, 0);
            dc->PSSetConstantBuffers(2, 1, &alphaCB_);
            dc->PSSetShaderResources(0, 1, &a.texture);
            dc->PSSetSamplers(0, 1, &a.sampler);
            dc->IASetInputLayout(lightAlphaLayout_);
            ID3D11Buffer* buffers[2] = { buffer, a.uv };
            UINT strides[2] = { sizeof(float) * 4, sizeof(float) * 2 };
            UINT offsets[2] = { 0, 0 };
            dc->IASetVertexBuffers(0, 2, buffers, strides, offsets);
            dc->Draw(count, 0);
            ID3D11Buffer* noBuffer = nullptr;
            UINT zero = 0;
            dc->IASetVertexBuffers(1, 1, &noBuffer, &zero, &zero);
            ID3D11ShaderResourceView* noView = nullptr;
            dc->PSSetShaderResources(0, 1, &noView);
            dc->IASetInputLayout(lightLayout_);
            dc->PSSetShader(nullptr, nullptr, 0);
            dc->VSSetShader(lightVS_, nullptr, 0);
            return true;
        };
        // What a slot's six faces depend on: the lamp's position (the face
        // matrices follow from it alone) and the casters drawn into it.
        // Order-independent, since props are met in draw order.
        const auto slotSignature = [&](UINT slot, bool* dynamic) -> uint64_t
        {
            const auto mix = [](uint64_t h, uint64_t v)
            { h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2); return h; };
            const auto quantize = [](float v) -> uint64_t
            { return static_cast<uint64_t>(static_cast<int64_t>(std::lround(v * 256.0f))); };
            *dynamic = false;
            uint64_t sum = 0, xorred = 0, count = 0;
            const auto add = [&](uint64_t groupKey, uint64_t actorKey,
                uint64_t poseHash, UINT n, const float origin[3], float alphaRef)
            {
                if (!groupKey) { *dynamic = true; return; }  // a character
                uint64_t h = mix(mix(mix(actorKey, poseHash), n), groupKey);
                for (int a = 0; a < 3; ++a) h = mix(h, quantize(origin[a]));
                uint32_t alphaBits = 0;
                std::memcpy(&alphaBits, &alphaRef, 4);
                h = mix(h, alphaBits);
                sum += h;
                xorred ^= h * 0xff51afd7ed558ccdull;
                ++count;
            };
            for (UINT i = 0; i < geometryCount_; ++i)
                if (geometry_[i].slice == mapOwner[slot] && geometry_[i].buffer)
                    add(geometry_[i].groupKey, geometry_[i].actorKey,
                        geometry_[i].poseHash, geometry_[i].count,
                        geometry_[i].origin, geometry_[i].alpha.alphaRef);
            for (UINT i = 0; i < cachedCount_; ++i)
            {
                const auto& batch = cached_[i];
                if (batch.active && batch.slice == mapOwner[slot] && batch.buffer)
                    add(batch.groupKey, batch.actorKey, batch.poseHash,
                        batch.count, batch.origin, batch.alpha.alphaRef);
            }
            uint64_t h = mix(mix(sum, xorred), count);
            for (int a = 0; a < 3; ++a)
                h = mix(h, quantize(data.pointPositions[slot][a]));
            return mix(h, mapResolution_);
        };
        for (UINT slot = 0; slot < mapCount; ++slot)
        {
            if (!mapValid[slot]) continue;
            {
                bool dynamic = false;
                const uint64_t signature = slotSignature(slot, &dynamic);
                if (!dynamic && slotSignatureValid_[slot] &&
                    slotSignature_[slot] == signature)
                { ++slotsReused_; continue; }
                slotSignature_[slot] = signature;
                slotSignatureValid_[slot] = !dynamic;
                ++slotsDrawn_;
            }
            for (UINT face = 0; face < kFaces; ++face)
            {
                const UINT slice = slot * kFaces + face;
                // Each batch is unprojected with the camera matrix it was
                // captured under; batches of one frame share theirs.
                uint64_t boundMatrix = UINT64_MAX - 1u;
                const auto bindMatrix = [&](const float* matrix,
                    uint64_t tag) -> bool
                {
                    if (tag == boundMatrix) return true;
                    D3D11_MAPPED_SUBRESOURCE mapFace{};
                    if (FAILED(dc->Map(faceBuffer_, 0,
                        D3D11_MAP_WRITE_DISCARD, 0, &mapFace)) || !mapFace.pData)
                        return false;
                    FaceConstants faceData{};
                    faceData.index = slice;
                    std::memcpy(faceData.inverseVP, matrix,
                        sizeof(faceData.inverseVP));
                    std::memcpy(mapFace.pData, &faceData, sizeof(faceData));
                    dc->Unmap(faceBuffer_, 0);
                    boundMatrix = tag;
                    return true;
                };
                if (!bindMatrix(currentInverseVP, UINT64_MAX))
                { error_ = "Point map constant update failed"; return false; }
                dc->ClearDepthStencilView(lightDSV_[slice],
                    D3D11_CLEAR_DEPTH, 1.0f, 0);
                dc->OMSetRenderTargets(0, nullptr, lightDSV_[slice]);
                for (UINT i = 0; i < geometryCount_; ++i)
                {
                    if (geometry_[i].slice != mapOwner[slot] ||
                        !geometry_[i].buffer) continue;
                    if (geometry_[i].groupKey &&
                        !faceReaches(slot, face, geometry_[i].origin)) continue;
                    if (drawAlpha(geometry_[i].alpha, geometry_[i].buffer,
                            geometry_[i].count, currentInverseVP, slice))
                        continue;
                    UINT stride = sizeof(float) * 4, offset = 0;
                    dc->IASetVertexBuffers(0, 1, &geometry_[i].buffer,
                        &stride, &offset);
                    dc->Draw(geometry_[i].count, 0);
                }
                for (UINT i = 0; i < cachedCount_; ++i)
                {
                    const auto& batch = cached_[i];
                    if (!batch.active || batch.slice != mapOwner[slot] ||
                        !batch.buffer) continue;
                    if (batch.groupKey &&
                        !faceReaches(slot, face, batch.origin)) continue;
                    if (drawAlpha(batch.alpha, batch.buffer, batch.count,
                            batch.inverseVP, slice))
                        continue;
                    if (!bindMatrix(batch.inverseVP, batch.captureFrame))
                    { error_ = "Cached caster matrix map failed"; return false; }
                    UINT stride = sizeof(float) * 4, offset = 0;
                    dc->IASetVertexBuffers(0, 1, &batch.buffer,
                        &stride, &offset);
                    dc->Draw(batch.count, 0);
                }
            }
        }
        dc->OMSetRenderTargets(0, nullptr, nullptr);
        // Reduce each face to its nearest depth per tile for the trace's
        // early-out.
        {
            const UINT tilesPerSide = (std::max)(mapResolution_ / kTile, 1u);
            dc->CSSetShader(tileCS_, nullptr, 0);
            dc->CSSetShaderResources(0, 1, &lightSRV_);
            dc->CSSetUnorderedAccessViews(0, 1, &tileUAV_, nullptr);
            dc->Dispatch(tilesPerSide, tilesPerSide, mapCount * kFaces);
            ID3D11ShaderResourceView* noSRV = nullptr;
            ID3D11UnorderedAccessView* noUAV = nullptr;
            dc->CSSetShaderResources(0, 1, &noSRV);
            dc->CSSetUnorderedAccessViews(0, 1, &noUAV, nullptr);
            dc->CSSetShader(nullptr, nullptr, 0);
        }
        if (roomRenderCount)
        {
            D3D11_VIEWPORT roomViewport{};
            roomViewport.Width = roomViewport.Height = float(roomResolution_);
            roomViewport.MaxDepth = 1.0f;
            dc->RSSetViewports(1, &roomViewport);
            dc->RSSetState(lightRaster_);
            dc->OMSetDepthStencilState(lightDSVState_, 0);
            dc->VSSetShader(roomVS_, nullptr, 0);
            dc->VSSetConstantBuffers(0, 1, &constantBuffer_);
            dc->VSSetConstantBuffers(1, 1, &faceBuffer_);
            dc->IASetInputLayout(lightLayout_);
            dc->PSSetShader(roomPS_, nullptr, 0);
            UINT stride = sizeof(float) * 4, offset = 0;
            dc->IASetVertexBuffers(0, 1, &roomWorld_, &stride, &offset);
            for (UINT n = 0; n < roomRenderCount; ++n)
                for (UINT face = 0; face < kFaces; ++face)
                {
                    const UINT slice = roomRender[n] * kFaces + face;
                    D3D11_MAPPED_SUBRESOURCE mapFace{};
                    if (FAILED(dc->Map(faceBuffer_, 0, D3D11_MAP_WRITE_DISCARD,
                            0, &mapFace)) || !mapFace.pData)
                    { error_ = "Room map constant update failed"; return false; }
                    FaceConstants faceData{};
                    faceData.index = slice;
                    std::memcpy(mapFace.pData, &faceData, sizeof(faceData));
                    dc->Unmap(faceBuffer_, 0);
                    dc->ClearDepthStencilView(roomDSV_[slice],
                        D3D11_CLEAR_DEPTH, 1.0f, 0);
                    dc->OMSetRenderTargets(0, nullptr, roomDSV_[slice]);
                    DrawRoomNear(dc, roomSlotLight_[roomRender[n]], face,
                        roomCullRadius_);
                }
            dc->OMSetRenderTargets(0, nullptr, nullptr);
            dc->PSSetShader(nullptr, nullptr, 0);
        }
        dc->RSSetViewports(1, &viewport);
        dc->RSSetState(noCull_);
        dc->OMSetDepthStencilState(depthOff_, 0);
        dc->IASetInputLayout(nullptr);
        ID3D11Buffer* nullVB = nullptr;
        UINT zero = 0;
        dc->IASetVertexBuffers(0, 1, &nullVB, &zero, &zero);
        dc->VSSetShader(fullVS_, nullptr, 0);
        if (halfTrace)
        {
            D3D11_VIEWPORT traceViewport = viewport;
            traceViewport.Width = float(traceWidth_);
            traceViewport.Height = float(traceHeight_);
            dc->RSSetViewports(1, &traceViewport);
            dc->OMSetRenderTargets(1, &traceRTV_, nullptr);
        }
        else dc->OMSetRenderTargets(1, &shadowRTV_, nullptr);
        dc->PSSetShader(tracePS_, nullptr, 0);
        ID3D11ShaderResourceView* normals = smoothNormals_ ? actorNormalSRV_ : nullptr;
        ID3D11ShaderResourceView* inputs[12] =
            { nullptr, sceneDepth, nullptr, weaponDepth,
              actorIdSRV_, actorIdDepthSRV_, nullptr, lightSRV_, tileSRV_, roomSRV_,
              nullptr, normals };
        dc->PSSetShaderResources(0, 12, inputs);
        dc->Draw(3, 0);
        ID3D11ShaderResourceView* empty[12]{};
        dc->PSSetShaderResources(0, 12, empty);
        if (halfTrace)
        {
            // Spread the half-size trace back to every pixel.
            dc->RSSetViewports(1, &viewport);
            dc->OMSetRenderTargets(1, &shadowRTV_, nullptr);
            dc->PSSetShader(upsamplePS_, nullptr, 0);
            ID3D11ShaderResourceView* upInputs[6] =
                { nullptr, sceneDepth, traceSRV_, nullptr, actorIdSRV_, actorIdDepthSRV_ };
            dc->PSSetShaderResources(0, 6, upInputs);
            dc->Draw(3, 0);
            dc->PSSetShaderResources(0, 6, empty);
        }
        const bool fastFilter = debugMask == 0 && shadowTileCS_ && filterHPS_ &&
            filterVPS_ && shadowTileSRV_ && shadowTileUAV_ &&
            shadowTempRTV_ && shadowTempSRV_;
        if (fastFilter)
        {
            // Unbind shadowRTV_ before reading shadowSRV_ in ShadowTileCS so
            // D3D11 does not null out the SRV due to an RTV/SRV resource hazard.
            dc->OMSetRenderTargets(0, nullptr, nullptr);
            // Coarse 16x16 shadow tile mask so unshadowed warps early-out in 1-4
            // L1-cached loads, followed by separable H + V edge-aware bilateral.
            dc->CSSetShader(shadowTileCS_, nullptr, 0);
            dc->CSSetShaderResources(0, 1, &shadowSRV_);
            dc->CSSetUnorderedAccessViews(0, 1, &shadowTileUAV_, nullptr);
            dc->Dispatch(shadowTileWidth_, shadowTileHeight_, 1);
            ID3D11ShaderResourceView* noTileSRV = nullptr;
            ID3D11UnorderedAccessView* noTileUAV = nullptr;
            dc->CSSetShaderResources(0, 1, &noTileSRV);
            dc->CSSetUnorderedAccessViews(0, 1, &noTileUAV, nullptr);
            dc->CSSetShader(nullptr, nullptr, 0);

            dc->OMSetRenderTargets(1, &shadowTempRTV_, nullptr);
            dc->PSSetShader(filterHPS_, nullptr, 0);
            ID3D11ShaderResourceView* hInputs[13] =
                { nullptr, sceneDepth, shadowSRV_, weaponDepth, actorIdSRV_,
                  actorIdDepthSRV_, shadowTileSRV_, nullptr, nullptr, nullptr,
                  nullptr, normals, nullptr };
            dc->PSSetShaderResources(0, 13, hInputs);
            dc->Draw(3, 0);
            ID3D11ShaderResourceView* emptyFilter[13]{};
            dc->PSSetShaderResources(0, 13, emptyFilter);

            dc->OMSetRenderTargets(1, &outputRTV_, nullptr);
            dc->PSSetShader(filterVPS_, nullptr, 0);
            ID3D11ShaderResourceView* vInputs[13] =
                { colorSRV, sceneDepth, nullptr, weaponDepth, actorIdSRV_,
                  actorIdDepthSRV_, shadowTileSRV_, nullptr, nullptr, nullptr,
                  fogOn_ ? fogZones_ : nullptr, normals, shadowTempSRV_ };
            dc->PSSetShaderResources(0, 13, vInputs);
            dc->Draw(3, 0);
            dc->PSSetShaderResources(0, 13, emptyFilter);
        }
        else
        {
            dc->OMSetRenderTargets(1, &outputRTV_, nullptr);
            dc->PSSetShader(filterPS_, nullptr, 0);
            ID3D11ShaderResourceView* filterInputs[12] =
                {colorSRV, sceneDepth, shadowSRV_, weaponDepth, actorIdSRV_,
                 actorIdDepthSRV_, nullptr, nullptr, nullptr, nullptr,
                 fogOn_ ? fogZones_ : nullptr, normals};
            dc->PSSetShaderResources(0, 12, filterInputs);
            dc->Draw(3, 0);
            ID3D11ShaderResourceView* emptyFilter[12]{};
            dc->PSSetShaderResources(0, 12, emptyFilter);
        }
        dc->OMSetRenderTargets(0, nullptr, nullptr);
        ID3D11CommandList* commands = nullptr;
        HRESULT hr = dc->FinishCommandList(FALSE, &commands);
        if (FAILED(hr) || !commands)
        { error_ = "Shadow command list failed"; return false; }
        if (execute) execute(immediate, commands, TRUE);
        else immediate->ExecuteCommandList(commands, TRUE);
        commands->Release();
        SaveVisibleGeometry(immediate, frame, currentInverseVP);
        return true;
    }

private:
    struct alignas(16) ActorIdConstants
    {
        UINT actorId;
        UINT pad[3];
    };
    static_assert(sizeof(ActorIdConstants) == 16, "Actor ID constants layout");
    struct alignas(16) FaceConstants
    {
        UINT index;
        UINT pad[3];
        float inverseVP[16];
    };
    static_assert(sizeof(FaceConstants) == 80, "Light face constants layout");
    struct alignas(16) AlphaConstants
    {
        float lightVP[16];
        float inverseVP[16];
        float alphaRef;
        float pad[3];
    };
    static_assert(sizeof(AlphaConstants) == 144, "Alpha caster constants layout");

    struct alignas(16) ShadowConstants
    {
        float inverseVP[16], viewProjection[16];
        float towardLight[3], maxDistance;
        float size[2], jitter[2];
        float thickness, strength, hasWeapon, debugMask;
        float softRadius, depthSigma, endFade;
        UINT traceSteps;
        float casterExpandRadius, gapFillRadius, gapFillStrength, pad0;
        float shadowGamma, filterRadius, artifactReject, screenStepPixels;
        float lightVP[kMaxLights * kFaces][16];
        float pointPositions[kMaxLights][4];
        UINT lightOwners[kMaxLights];
        float otherLight[kMaxLights];
        UINT lightCount, currentMapIndex;
        float mapSize, depthBias;
        float occluderRadius, receiverLightRelief;
        UINT occluderSteps;
        float occluderPadding;
        UINT floorEnabled, floorSteps;
        float floorBias;
        UINT floorUpAxis;
        UINT propOwnerMask;
        float propStrength, propMinGap, propMaxDistance;
        UINT roomReadyMask;
        float roomSize, roomBias;
        UINT occlusionMode;
        // Light-share darkness (see TracePS): fill light that no shadow
        // removes, relative to the shadowing light's brightness at the
        // caster, and the model switch (0 = the older distance fade).
        float shadowAmbient;
        UINT shadowModel;
        // Characters receive shadows, their own included: casters closer
        // than actorSelfGap (world units) to the receiving surface are
        // ignored so a body does not shadow its own lit skin.
        UINT actorSelfShadow;
        float actorSelfGap;
        // 0 = prop shadows land on floors only. Props are often one piece of
        // a fixture (pipes without their junction box, a frame without its
        // wall), and their partial shadows on walls looked broken.
        UINT propWallShadows;
        // Props (furniture, crates) receive shadows, their own included.
        UINT propSelfShadow;
        float traceScale;   // 1 = full resolution, 2 = half (see TraceScale)
        float propPad;
        // Bit per actor-mask ID: the ID belongs to a prop group, so its
        // pixels follow propSelfShadow rather than actorSelfShadow.
        UINT propIdMask[8];
        float fogStart, fogEnd;
        int fogZone;          // -1: no fog
        float fogPad;
    };
    static_assert(sizeof(ShadowConstants) == 10176, "Shadow constants layout");
    static_assert(offsetof(ShadowConstants, shadowAmbient) == 10096,
        "Shadow constants: light-share terms start a new register");
    struct alignas(16) RoomConvertConstants
    {
        UINT count, offset, batch, pad;
        float inverseVP[16];
    };
    static_assert(sizeof(RoomConvertConstants) == 80, "Room convert layout");
    struct PropSeen
    {
        uint64_t key = 0;
        UINT count = 0;
    };
    // Prop light maps go to the light groups nearest the camera. Each frame
    // records how near every requesting group's props are; the next frame
    // only the nearest PropLightSlots groups may claim a map, so a far group
    // drawn early no longer takes the map a nearby one needed (shadows that
    // appeared only once the player walked up to them).
    struct PropRank { uint64_t group = 0; float distance2 = 0.0f; };
    static constexpr UINT kMaxPropRanks = 64;
    PropRank propRank_[kMaxPropRanks]{};
    UINT propRankCount_ = 0;
    uint64_t propAllowed_[kMaxLights]{};
    UINT propAllowedCount_ = 0;
    // More groups wanted a map last frame than there were maps.
    bool propRationed_ = false;
    void RankPropGroup(uint64_t group, const float origin[3])
    {
        if (!roomHaveCamera_ || !origin) return;
        float d2 = 0.0f;
        for (UINT axis = 0; axis < 3; ++axis)
        {
            const float d = origin[axis] - roomLastCamera_[axis];
            d2 += d * d;
        }
        for (UINT i = 0; i < propRankCount_; ++i)
            if (propRank_[i].group == group)
            {
                propRank_[i].distance2 = (std::min)(propRank_[i].distance2, d2);
                return;
            }
        if (propRankCount_ < kMaxPropRanks)
            propRank_[propRankCount_++] = { group, d2 };
    }
    bool PropGroupAllowed(uint64_t group) const
    {
        if (!propRationed_) return true;
        for (UINT i = 0; i < propAllowedCount_; ++i)
            if (propAllowed_[i] == group) return true;
        return false;
    }
    // At the start of a frame: last frame's nearest groups get the maps.
    // A group that held a map keeps it against one up to 25% nearer, so two
    // groups at much the same distance do not trade it back and forth.
    void SettlePropRanks()
    {
        for (UINT i = 0; i < propRankCount_; ++i)
            for (UINT j = 0; j < propAllowedCount_; ++j)
                if (propAllowed_[j] == propRank_[i].group)
                { propRank_[i].distance2 *= 0.64f; break; }
        std::sort(propRank_, propRank_ + propRankCount_,
            [](const PropRank& a, const PropRank& b)
            { return a.distance2 < b.distance2; });
        const UINT slots = (std::min)(propMaxSlots_, kMaxLights);
        propRationed_ = propRankCount_ > slots;
        propAllowedCount_ = (std::min)(propRankCount_, slots);
        for (UINT i = 0; i < propAllowedCount_; ++i)
            propAllowed_[i] = propRank_[i].group;
        propRankCount_ = 0;
    }
    struct ActorKeyEntry
    {
        uint64_t key = 0;
        UINT id = 0;
    };
    struct SourceTrack
    {
        float position[3]{};
        float weight = 0.0f, target = 0.0f;
        uint64_t lastObservedFrame = UINT64_MAX;
        bool active = false;
    };
    struct LightTransition
    {
        uint64_t key = 0;
        SourceTrack sources[2]{};
        float otherWeight = 0.0f, otherTarget = 0.0f;
        float secondaryGate = 0.0f;
        // Which source casts the main shadow. Kept until the other is
        // clearly brighter, so two similar lights do not swap it back and
        // forth (the shadow jumping between directions).
        UINT primary = 0;
        uint64_t lastOtherObservedFrame = UINT64_MAX;
        uint64_t lastSeenFrame = UINT64_MAX;
    };
    float SecondaryGate(float weaker, float stronger, float previous) const
    {
        const float ratio = weaker / (std::max)(stronger, 0.005f);
        const float t = (std::max)(0.0f, (std::min)(1.0f,
            (ratio - secondaryMinLightRatio_) /
            (std::min)(0.2f, 1.0f - secondaryMinLightRatio_)));
        const float open = t * t * (3.0f - 2.0f * t);
        if (!secondaryHoldFrames_) return open;
        return (std::max)(open,
            previous - 1.0f / float(secondaryHoldFrames_));
    }
    static float PointDistanceSquared(const float a[3], const float b[3])
    {
        const float dx=a[0]-b[0], dy=a[1]-b[1], dz=a[2]-b[2];
        return dx*dx + dy*dy + dz*dz;
    }
    uint64_t ActorKeyForId(UINT actorId) const
    {
        for (UINT i=0; i<actorKeyCount_; ++i)
            if (actorKeys_[i].id == actorId) return actorKeys_[i].key;
        return 0x4558504C00000000ull | uint64_t(actorId);
    }
    LightTransition* FindTransition(uint64_t key)
    {
        for (UINT i=0; i<transitionCount_; ++i)
            if (transitions_[i].key == key) return &transitions_[i];
        return nullptr;
    }
    LightTransition* TransitionFor(uint64_t key)
    {
        if (auto* found = FindTransition(key)) return found;
        if (transitionCount_ >= 255)
        {
            UINT oldest = 0;
            for (UINT i=1; i<transitionCount_; ++i)
                if (transitions_[i].lastSeenFrame <
                    transitions_[oldest].lastSeenFrame) oldest = i;
            transitions_[oldest] = LightTransition{};
            transitions_[oldest].key = key;
            return &transitions_[oldest];
        }
        LightTransition* state = &transitions_[transitionCount_++];
        *state = LightTransition{};
        state->key = key;
        return state;
    }

    void ResetFrameTracking()
    {
        ClearCachedGeometry();
        frame_ = UINT64_MAX;
        captures_ = 0;
        actorCount_ = 0;
        highestActorId_ = 0;
        legacyActorOrdinal_ = 0;
        actorKeyCount_ = 0;
        geometryCount_ = lightCount_ = secondaryMapCount_ = 0;
        transitionCount_ = 0;
        lastCameraFrame_ = UINT64_MAX;
        std::memset(pointValid_, 0, sizeof(pointValid_));
        std::memset(pointSource_, 0, sizeof(pointSource_));
        std::memset(zeroPositionSeen_, 0, sizeof(zeroPositionSeen_));
        std::memset(actorSeen_, 0, sizeof(actorSeen_));
        std::memset(actorKeys_, 0, sizeof(actorKeys_));
    }

    template<class T> static void Drop(T*& p)
    { if (p) { p->Release(); p = nullptr; } }
    static std::mutex& NormalShaderLock() { static std::mutex lock; return lock; }
    static std::unordered_set<ID3D11VertexShader*>& NormalShaders()
    { static std::unordered_set<ID3D11VertexShader*> set; return set; }
    // Reads the DXBC output signature (OSGN, or OSG1 from newer compilers):
    // element 0 must be SV_Position in o0 and element 1 a float3 NORMAL in o1.
    static bool OutputsPositionThenNormal(const void* code, size_t length)
    {
        const auto* b = static_cast<const unsigned char*>(code);
        const auto u32 = [&](size_t at) -> uint32_t {
            uint32_t v = 0; if (at + 4 <= length) std::memcpy(&v, b + at, 4); return v; };
        if (!b || length < 32 || std::memcmp(b, "DXBC", 4) != 0) return false;
        const uint32_t chunks = u32(28);
        for (uint32_t i = 0; i < chunks && i < 64; ++i)
        {
            const size_t at = u32(32 + 4 * i);
            if (at + 8 > length) return false;
            const bool osgn = std::memcmp(b + at, "OSGN", 4) == 0;
            const bool osg1 = std::memcmp(b + at, "OSG1", 4) == 0;
            if (!osgn && !osg1) continue;
            const size_t data = at + 8, size = u32(at + 4);
            if (data + size > length || size < 8) return false;
            const uint32_t count = u32(data);
            const size_t stride = osg1 ? 32 : 24, first = osg1 ? 4 : 0;
            if (count < 2 || 8 + stride * 2 > size) return false;
            const auto name = [&](uint32_t element) -> std::string {
                const size_t e = data + 8 + stride * element + first;
                const size_t offset = data + u32(e);
                if (offset >= data + size) return std::string();
                size_t end = offset;
                while (end < data + size && b[end]) ++end;
                return std::string(reinterpret_cast<const char*>(b + offset), end - offset);
            };
            const size_t e0 = data + 8 + first, e1 = data + 8 + stride + first;
            const bool position = _stricmp(name(0).c_str(), "SV_Position") == 0 &&
                u32(e0 + 16) == 0;
            const bool normal = _stricmp(name(1).c_str(), "NORMAL") == 0 &&
                u32(e1 + 4) == 0 && u32(e1 + 12) == 3u /* float */ &&
                u32(e1 + 16) == 1 && (b[e1 + 20] & 7u) == 7u;
            return position && normal;
        }
        return false;
    }
    struct CompiledShaders
    {
        std::atomic<LONG> state{0}; // idle, compiling, ready, failed
        ID3DBlob *m = nullptr, *v = nullptr,
            *p = nullptr, *f = nullptr, *g = nullptr, *lv = nullptr,
            *t = nullptr, *rv = nullptr, *rp = nullptr, *rc = nullptr,
            *ag = nullptr, *av = nullptr, *ap = nullptr, *gp = nullptr,
            *up = nullptr, *mn = nullptr,
            *st = nullptr, *fh = nullptr, *fv = nullptr;
        std::string error;
        UINT64 compileMs = 0;
    };
    static CompiledShaders& Precompiled()
    {
        // The proxy DLL remains resident throughout the game. Retain bytecode
        // for a device reset without another six shader compilations.
        static CompiledShaders* shaders = new CompiledShaders();
        return *shaders;
    }
    static DWORD WINAPI CompileThread(LPVOID argument)
    {
        auto* shaders = static_cast<CompiledShaders*>(argument);
        MutantScreenShadows compiler;
        const UINT64 start = GetTickCount64();
        const bool ok = compiler.CompilePipelineShaders(*shaders);
        shaders->compileMs = GetTickCount64() - start;
        if (!ok) shaders->error = compiler.error_;
        shaders->state.store(ok ? 2 : 3);
        return 0;
    }
    bool Compile(const char* source, const char* entry, const char* target,
        ID3DBlob** code)
    {
        // The compiler is used for six entry points at initialization.
        // Keep the module loaded instead of loading and unloading it six times.
        static HMODULE module = LoadLibraryW(L"d3dcompiler_47.dll");
        if (!module) { error_ = "d3dcompiler_47.dll missing"; return false; }
        using Fn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR,
            const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR,
            UINT, UINT, ID3DBlob**, ID3DBlob**);
        Fn compile = reinterpret_cast<Fn>(GetProcAddress(module, "D3DCompile"));
        ID3DBlob* errors = nullptr;
        HRESULT hr = compile ? compile(source, std::strlen(source),
            "MutantScreenShadows", nullptr, nullptr, entry, target,
            D3DCOMPILE_ENABLE_STRICTNESS, 0, code, &errors) : E_FAIL;
        if (FAILED(hr))
            error_ = errors ? std::string(static_cast<const char*>(
                errors->GetBufferPointer()), errors->GetBufferSize())
                : "D3DCompile export missing";
        Drop(errors);
        return SUCCEEDED(hr) && *code;
    }
    bool Ensure(ID3D11DeviceContext* context, ID3D11Texture2D* source)
    {
        ID3D11Device* current = nullptr;
        context->GetDevice(&current);
        if (!current) return false;
        if (device_ && device_ != current) Reset();
        if (!device_) { device_ = current; current = nullptr; }
        Drop(current);
        D3D11_TEXTURE2D_DESC desc{};
        source->GetDesc(&desc);
        if (desc.SampleDesc.Count != 1)
        { error_ = "Multisampled world color unsupported"; return false; }
        if (!maskPS_)
        {
            BeginPrecompile();
            auto& shaders = Precompiled();
            const LONG state = shaders.state.load();
            if (state != 2)
            {
                error_ = state == 3 ? shaders.error :
                    "Actor shaders compiling in background";
                return false;
            }
            pipelineInitMs_ = shaders.compileMs;
            const UINT64 start = GetTickCount64();
            const bool created = CreatePipeline();
            pipelineDeviceInitMs_ = GetTickCount64() - start;
            if (!created) return false;
        }
        if (actorId_ && width_ == desc.Width && height_ == desc.Height &&
            format_ == desc.Format) return true;
        const UINT64 screenStart = GetTickCount64();
        Drop(actorIdRTV_); Drop(actorIdSRV_); Drop(actorId_);
        Drop(actorIdDepthRTV_); Drop(actorIdDepthSRV_); Drop(actorIdDepth_);
        Drop(actorNormalRTV_); Drop(actorNormalSRV_); Drop(actorNormal_);
        Drop(shadowRTV_); Drop(shadowSRV_); Drop(shadow_);
        Drop(outputRTV_); Drop(output_);
        Drop(traceRTV_); Drop(traceSRV_); Drop(trace_);
        traceWidth_ = traceHeight_ = 0;
        Drop(shadowTileUAV_); Drop(shadowTileSRV_); Drop(shadowTile_);
        shadowTileWidth_ = shadowTileHeight_ = 0;
        Drop(shadowTempRTV_); Drop(shadowTempSRV_); Drop(shadowTemp_);
        ResetFrameTracking();
        D3D11_TEXTURE2D_DESC actorIdDesc{};
        actorIdDesc.Width = desc.Width; actorIdDesc.Height = desc.Height;
        actorIdDesc.MipLevels = actorIdDesc.ArraySize = 1;
        actorIdDesc.Format = DXGI_FORMAT_R8_UINT;
        actorIdDesc.SampleDesc.Count = 1;
        actorIdDesc.Usage = D3D11_USAGE_DEFAULT;
        actorIdDesc.BindFlags = D3D11_BIND_RENDER_TARGET |
            D3D11_BIND_SHADER_RESOURCE;
        HRESULT hr = device_->CreateTexture2D(
            &actorIdDesc, nullptr, &actorId_);
        if (SUCCEEDED(hr)) hr = device_->CreateRenderTargetView(
            actorId_, nullptr, &actorIdRTV_);
        if (SUCCEEDED(hr)) hr = device_->CreateShaderResourceView(
            actorId_, nullptr, &actorIdSRV_);
        D3D11_TEXTURE2D_DESC actorIdDepthDesc = actorIdDesc;
        actorIdDepthDesc.Format = DXGI_FORMAT_R32_FLOAT;
        if (SUCCEEDED(hr)) hr = device_->CreateTexture2D(
            &actorIdDepthDesc, nullptr, &actorIdDepth_);
        if (SUCCEEDED(hr)) hr = device_->CreateRenderTargetView(
            actorIdDepth_, nullptr, &actorIdDepthRTV_);
        if (SUCCEEDED(hr)) hr = device_->CreateShaderResourceView(
            actorIdDepth_, nullptr, &actorIdDepthSRV_);
        D3D11_TEXTURE2D_DESC normalDesc = actorIdDesc;
        normalDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        if (SUCCEEDED(hr)) hr = device_->CreateTexture2D(
            &normalDesc, nullptr, &actorNormal_);
        if (SUCCEEDED(hr)) hr = device_->CreateRenderTargetView(
            actorNormal_, nullptr, &actorNormalRTV_);
        if (SUCCEEDED(hr)) hr = device_->CreateShaderResourceView(
            actorNormal_, nullptr, &actorNormalSRV_);

        D3D11_TEXTURE2D_DESC shadowDesc = actorIdDesc;
        shadowDesc.Format = DXGI_FORMAT_R16_FLOAT;
        if (SUCCEEDED(hr)) hr = device_->CreateTexture2D(
            &shadowDesc, nullptr, &shadow_);
        if (SUCCEEDED(hr)) hr = device_->CreateRenderTargetView(
            shadow_, nullptr, &shadowRTV_);
        if (SUCCEEDED(hr)) hr = device_->CreateShaderResourceView(
            shadow_, nullptr, &shadowSRV_);
        D3D11_TEXTURE2D_DESC result{};
        result.Width = desc.Width; result.Height = desc.Height;
        result.MipLevels = result.ArraySize = 1;
        result.Format = desc.Format; result.SampleDesc.Count = 1;
        result.Usage = D3D11_USAGE_DEFAULT;
        result.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (SUCCEEDED(hr)) hr = device_->CreateTexture2D(
            &result, nullptr, &output_);
        if (SUCCEEDED(hr)) hr = device_->CreateRenderTargetView(
            output_, nullptr, &outputRTV_);
        if (FAILED(hr))
        { error_ = "Actor mask/shadow/output creation failed"; return false; }
        // Half-size trace target (not fatal: the trace runs at full size
        // without it).
        {
            D3D11_TEXTURE2D_DESC traceDesc = shadowDesc;
            traceDesc.Width = (desc.Width + 1) / 2;
            traceDesc.Height = (desc.Height + 1) / 2;
            HRESULT traceHr = device_->CreateTexture2D(&traceDesc, nullptr, &trace_);
            if (SUCCEEDED(traceHr)) traceHr = device_->CreateRenderTargetView(
                trace_, nullptr, &traceRTV_);
            if (SUCCEEDED(traceHr)) traceHr = device_->CreateShaderResourceView(
                trace_, nullptr, &traceSRV_);
            if (FAILED(traceHr)) { Drop(traceRTV_); Drop(traceSRV_); Drop(trace_); }
            else { traceWidth_ = traceDesc.Width; traceHeight_ = traceDesc.Height; }
        }
        // Coarse 16x16 screen shadow tile mask and separable H/V temp buffer
        // (optional: without them Composite falls back to single-pass FilterPS).
        {
            D3D11_TEXTURE2D_DESC tileDesc{};
            tileDesc.Width = (desc.Width + 15u) / 16u;
            tileDesc.Height = (desc.Height + 15u) / 16u;
            tileDesc.MipLevels = tileDesc.ArraySize = 1;
            tileDesc.Format = DXGI_FORMAT_R16_FLOAT;
            tileDesc.SampleDesc.Count = 1;
            tileDesc.Usage = D3D11_USAGE_DEFAULT;
            tileDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
            HRESULT fastHr = device_->CreateTexture2D(&tileDesc, nullptr, &shadowTile_);
            if (SUCCEEDED(fastHr)) fastHr = device_->CreateShaderResourceView(
                shadowTile_, nullptr, &shadowTileSRV_);
            if (SUCCEEDED(fastHr)) fastHr = device_->CreateUnorderedAccessView(
                shadowTile_, nullptr, &shadowTileUAV_);
            D3D11_TEXTURE2D_DESC tempDesc = shadowDesc;
            tempDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            if (SUCCEEDED(fastHr)) fastHr = device_->CreateTexture2D(
                &tempDesc, nullptr, &shadowTemp_);
            if (SUCCEEDED(fastHr)) fastHr = device_->CreateRenderTargetView(
                shadowTemp_, nullptr, &shadowTempRTV_);
            if (SUCCEEDED(fastHr)) fastHr = device_->CreateShaderResourceView(
                shadowTemp_, nullptr, &shadowTempSRV_);
            if (FAILED(fastHr))
            {
                Drop(shadowTileUAV_); Drop(shadowTileSRV_); Drop(shadowTile_);
                Drop(shadowTempRTV_); Drop(shadowTempSRV_); Drop(shadowTemp_);
            }
            else
            {
                shadowTileWidth_ = tileDesc.Width;
                shadowTileHeight_ = tileDesc.Height;
            }
        }
        width_ = desc.Width; height_ = desc.Height; format_ = desc.Format;
        screenResourcesInitMs_ = GetTickCount64() - screenStart;
        return true;
    }
    bool EnsureLightCapacity(UINT required)
    {
        if (lightTexture_ && required <= lightCapacity_ &&
            allocatedMapResolution_ == mapResolution_) return true;
        if (!device_ || required > kMaxLights)
        { error_ = "Actor light map capacity invalid"; return false; }
        UINT capacity = lightCapacity_ ? lightCapacity_ : 4u;
        while (capacity < required)
            capacity = (std::min)(capacity * 2u, kMaxLights);
        const UINT64 start = GetTickCount64();
        ID3D11Texture2D* texture = nullptr;
        ID3D11ShaderResourceView* srv = nullptr;
        ID3D11DepthStencilView* views[kMaxLights * kFaces]{};
        D3D11_TEXTURE2D_DESC map{};
        map.Width = map.Height = mapResolution_;
        map.MipLevels = 1; map.ArraySize = capacity * kFaces;
        map.Format = DXGI_FORMAT_R32_TYPELESS;
        map.SampleDesc.Count = 1;
        map.BindFlags = D3D11_BIND_DEPTH_STENCIL |
            D3D11_BIND_SHADER_RESOURCE;
        HRESULT hr = device_->CreateTexture2D(&map, nullptr, &texture);
        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = DXGI_FORMAT_R32_FLOAT;
        srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        srvDesc.Texture2DArray.MipLevels = 1;
        srvDesc.Texture2DArray.ArraySize = capacity * kFaces;
        if (SUCCEEDED(hr)) hr = device_->CreateShaderResourceView(
            texture, &srvDesc, &srv);
        // Nearest depth per 16x16-texel tile of every face, so the trace can
        // skip a light where nothing in its map lies in front of a receiver.
        ID3D11Texture2D* tiles = nullptr;
        ID3D11ShaderResourceView* tileSRV = nullptr;
        ID3D11UnorderedAccessView* tileUAV = nullptr;
        D3D11_TEXTURE2D_DESC tileDesc = map;
        tileDesc.Width = tileDesc.Height = (std::max)(mapResolution_ / kTile, 1u);
        tileDesc.Format = DXGI_FORMAT_R32_FLOAT;
        tileDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE |
            D3D11_BIND_UNORDERED_ACCESS;
        if (SUCCEEDED(hr)) hr = device_->CreateTexture2D(
            &tileDesc, nullptr, &tiles);
        if (SUCCEEDED(hr)) hr = device_->CreateShaderResourceView(
            tiles, nullptr, &tileSRV);
        if (SUCCEEDED(hr)) hr = device_->CreateUnorderedAccessView(
            tiles, nullptr, &tileUAV);
        for (UINT i = 0; i < capacity * kFaces && SUCCEEDED(hr); ++i)
        {
            D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
            dsv.Format = DXGI_FORMAT_D32_FLOAT;
            dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
            dsv.Texture2DArray.FirstArraySlice = i;
            dsv.Texture2DArray.ArraySize = 1;
            hr = device_->CreateDepthStencilView(texture, &dsv, &views[i]);
        }
        if (FAILED(hr))
        {
            for (auto& view : views) Drop(view);
            Drop(srv); Drop(texture);
            Drop(tileUAV); Drop(tileSRV); Drop(tiles);
            error_ = "Actor light map creation failed at " +
                std::to_string(mapResolution_) + "x" +
                std::to_string(mapResolution_) + " faces, capacity " +
                std::to_string(capacity) + " lights";
            return false;
        }
        for (auto& view : lightDSV_) Drop(view);
        Drop(lightSRV_); Drop(lightTexture_);
        Drop(tileUAV_); Drop(tileSRV_); Drop(tileTexture_);
        lightTexture_ = texture;
        // New maps hold nothing: every slot is drawn again.
        for (auto& valid : slotSignatureValid_) valid = false;
        lightSRV_ = srv;
        tileTexture_ = tiles; tileSRV_ = tileSRV; tileUAV_ = tileUAV;
        for (UINT i = 0; i < capacity * kFaces; ++i)
            lightDSV_[i] = views[i];
        lightCapacity_ = capacity;
        allocatedMapResolution_ = mapResolution_;
        lightMapInitMs_ = GetTickCount64() - start;
        return true;
    }
    bool CompilePipelineShaders(CompiledShaders& shaders)
    {
        static const char* maskSource = R"HLSL(
cbuffer ActorIdCB : register(b0)
{
    uint ActorId;
    uint3 ActorIdPadding;
};
struct MaskOut { uint id : SV_Target0; float depth : SV_Target1; };
MaskOut PS(float4 pixel : SV_Position)
{
    MaskOut o;
    o.id = ActorId;
    o.depth = pixel.z;
    return o;
}
// For draws whose vertex shader outputs SV_Position then NORMAL: also keeps
// the interpolated (smooth) world normal, 0.5 + 0.5 * n, alpha 1 = present.
struct NormalIn { float4 pixel : SV_Position; float3 normal : NORMAL; };
struct NormalOut { uint id : SV_Target0; float4 normal : SV_Target1; float depth : SV_Target2; };
NormalOut NormalPS(NormalIn i)
{
    NormalOut o;
    o.id = ActorId;
    float len = length(i.normal);
    float3 n = len > 1.0e-6 ? i.normal / len : float3(0.0, 0.0, 0.0);
    o.normal = float4(n * 0.5 + 0.5, len > 1.0e-6 ? 1.0 : 0.0);
    o.depth = i.pixel.z;
    return o;
}
)HLSL";
        static const char* captureSource = R"HLSL(
struct Captured { float4 clip : TEXCOORD0; };
[maxvertexcount(3)]
void GS(triangle float4 position[3] : SV_Position,
    inout TriangleStream<Captured> stream)
{
    [unroll] for (uint i=0; i<3; ++i)
    { Captured v; v.clip = position[i]; stream.Append(v); }
    stream.RestartStrip();
}
)HLSL";
        // Alpha-tested casters: the capture keeps texture coordinates too
        // (second stream-output buffer), and the shadow-map pass cuts the
        // texels the game's alpha test cuts. Input matches the game's model
        // vertex shader outputs (SV_Position, NORMAL, FRAGCOORD, TEXCOORD0).
        static const char* alphaSource = R"HLSL(
struct CaptureIn
{
    float4 position : SV_Position;
    float3 normal : NORMAL;
    float3 frag : FRAGCOORD;
    float2 uv : TEXCOORD0;
};
struct CaptureOut { float4 clip : TEXCOORD0; float2 uv : TEXCOORD1; };
[maxvertexcount(3)]
void CaptureAlphaGS(triangle CaptureIn v[3], inout TriangleStream<CaptureOut> stream)
{
    [unroll] for (uint i = 0; i < 3; ++i)
    {
        CaptureOut o;
        o.clip = v[i].position;
        o.uv = v[i].uv;
        stream.Append(o);
    }
    stream.RestartStrip();
}
cbuffer AlphaCB : register(b2)
{
    row_major float4x4 AlphaLightVP;
    row_major float4x4 AlphaInverseVP;
    float AlphaRef;
    float3 AlphaPadding;
};
struct LightOut { float4 position : SV_Position; float2 uv : TEXCOORD0; };
LightOut LightAlphaVS(float4 clip : TEXCOORD0, float2 uv : TEXCOORD1)
{
    float4 world = mul(clip, AlphaInverseVP);
    LightOut o;
    o.position = mul(world / max(abs(world.w), 1.0e-6) *
        (world.w < 0.0 ? -1.0 : 1.0), AlphaLightVP);
    o.uv = uv;
    return o;
}
Texture2D BaseTexture : register(t0);
SamplerState BaseSampler : register(s0);
void LightAlphaPS(LightOut i)
{
    if (BaseTexture.Sample(BaseSampler, i.uv).a < AlphaRef) discard;
}
)HLSL";
        // Glowing surfaces: the game's own material constants decide. The
        // model shader lights a material only when Shade == 1 and adds its
        // Illumination to the lamps; unlit or strongly self-lit materials
        // write 255 (no shadow) into the actor mask.
        static const char* glowSource = R"HLSL(
cbuffer Material : register(b0)
{
    float4 MatUV0;
    float4 MatUV1;
    float4 MatUV2;
    float4 MatColor;
    float4 MatIllumination;
    int MatShade;
    float3 MatPadding;
};
cbuffer GlowCB : register(b1)
{
    float GlowThreshold;
    float3 GlowPadding;
};
struct GlowOut { uint id : SV_Target0; float depth : SV_Target1; };
GlowOut GlowPS(float4 pixel : SV_Position)
{
    float illumination = dot(MatIllumination.rgb, float3(0.2126, 0.7152, 0.0722));
    if (MatShade == 1 && illumination < GlowThreshold) discard;
    GlowOut o;
    o.id = 255u;
    o.depth = pixel.z;
    return o;
}
)HLSL";
        static const char* roomConvertSource = R"HLSL(
ByteAddressBuffer Clip : register(t0);
RWByteAddressBuffer World : register(u0);
RWByteAddressBuffer Bounds : register(u1);
cbuffer RoomConvert : register(b0)
{
    uint Count; uint Offset; uint Batch; uint ConvertPadding;
    row_major float4x4 CaptureInverseVP;
};
groupshared uint GroupBounds[6];
// Floats as unsigned keys that sort the same way.
uint BoundKey(float f)
{
    uint u = asuint(f);
    return (u & 0x80000000u) != 0 ? ~u : (u | 0x80000000u);
}
// Captured camera clip-space vertices to world space, appended to the room.
// A vertex the capture left empty becomes NaN, so its triangle is dropped.
// The batch's world bounds are gathered as well (minimums stored inverted,
// so every slot grows with InterlockedMax from a cleared zero).
[numthreads(64,1,1)]
void RoomConvertCS(uint3 id : SV_DispatchThreadID, uint index : SV_GroupIndex)
{
    if (index < 6) GroupBounds[index] = 0;
    GroupMemoryBarrierWithGroupSync();
    if (id.x < Count)
    {
        float4 c = asfloat(Clip.Load4(id.x * 16));
        float4 w = mul(c, CaptureInverseVP);
        float4 o = float4(w.xyz / w.w, 1.0);
        bool valid = !(abs(c.w) < 1.0e-6 || abs(w.w) < 1.0e-9 || any(!isfinite(o)));
        if (!valid)
            o = asfloat(uint4(0x7fc00000, 0x7fc00000, 0x7fc00000, 0x7fc00000));
        World.Store4((Offset + id.x) * 16, asuint(o));
        if (valid && Batch != 0xffffffffu)
        {
            uint ignored;
            [unroll] for (uint a = 0; a < 3; ++a)
            {
                uint key = BoundKey(o[a]);
                InterlockedMax(GroupBounds[a], ~key, ignored);
                InterlockedMax(GroupBounds[3 + a], key, ignored);
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (index < 6 && Batch != 0xffffffffu && GroupBounds[index] != 0)
    {
        uint ignored;
        Bounds.InterlockedMax(Batch * 24 + index * 4, GroupBounds[index], ignored);
    }
}
)HLSL";
        static const char* tileSource = R"HLSL(
Texture2DArray<float> Maps : register(t0);
RWTexture2DArray<float> Tiles : register(u0);
groupshared float Nearest[64];
// One group per 16x16 texels of one face: the smallest depth in it.
[numthreads(8,8,1)]
void TileCS(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID,
    uint index : SV_GroupIndex)
{
    uint2 base = group.xy * 16 + local.xy * 2;
    float m = 1.0;
    [unroll] for (uint y = 0; y < 2; ++y)
    [unroll] for (uint x = 0; x < 2; ++x)
        m = min(m, Maps.Load(int4(base + uint2(x, y), group.z, 0)));
    Nearest[index] = m;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint stride = 32; stride > 0; stride >>= 1)
    {
        if (index < stride)
            Nearest[index] = min(Nearest[index], Nearest[index + stride]);
        GroupMemoryBarrierWithGroupSync();
    }
    if (index == 0) Tiles[uint3(group.xy, group.z)] = Nearest[0];
}
)HLSL";
        static const char* shadowTileSource = R"HLSL(
Texture2D<float> ShadowIn : register(t0);
RWTexture2D<float> ShadowTiles : register(u0);
groupshared float Peak[64];
// One group per 16x16 screen pixels: maximum |shadow| in the tile.
[numthreads(8,8,1)]
void ShadowTileCS(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID,
    uint index : SV_GroupIndex)
{
    uint w, h;
    ShadowIn.GetDimensions(w, h);
    uint2 maxP = uint2(max(w, 1u) - 1u, max(h, 1u) - 1u);
    uint2 base = group.xy * 16 + local.xy * 2;
    float m = 0.0;
    [unroll] for (uint y = 0; y < 2; ++y)
    [unroll] for (uint x = 0; x < 2; ++x)
        m = max(m, abs(ShadowIn.Load(int3(min(base + uint2(x, y), maxP), 0))));
    Peak[index] = m;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint stride = 32; stride > 0; stride >>= 1)
    {
        if (index < stride)
            Peak[index] = max(Peak[index], Peak[index + stride]);
        GroupMemoryBarrierWithGroupSync();
    }
    if (index == 0) ShadowTiles[group.xy] = Peak[0];
}
)HLSL";
        static const std::string compositeSource =
            std::string(R"HLSL(
Texture2D<float4> Color : register(t0);
Texture2D<float> SceneDepth : register(t1);
Texture2D<float> DepthOrShadow : register(t2);
Texture2D<float> WeaponDepth : register(t3);
Texture2D<uint> ActorIdMask : register(t4);
Texture2D<float> ActorIdDepth : register(t5);
Texture2D<float> ShadowTile : register(t6);
Texture2DArray<float> LightDepth : register(t7);
Texture2DArray<float> LightTileMin : register(t8);
// The room itself (walls, floors) as each light sees it, same faces.
Texture2DArray<float> RoomDepth : register(t9);
// The game's fog-zone colours (cellFogZones), for FogZone below.
StructuredBuffer<float4> FogZones : register(t10);
// Characters' smooth world normals (0.5 + 0.5 * n; alpha 1 where present).
Texture2D<float4> ActorNormal : register(t11);
// Separable bilateral horizontal pass output (horiz, gapFilledCenter, blockedFrac, 0).
Texture2D<float4> ShadowTemp : register(t12);
cbuffer ShadowCB : register(b0)
{
    row_major float4x4 InverseVP;
    row_major float4x4 ViewProjection;
    // x = light diameter (world), y = max filter texels,
    // z = minimum half-extent of a surface that may block a cast (world)
    float3 SoftParams;
    float MaxDistance;
    float2 Size;
    float2 Jitter;
    float SecondaryMaxDistance;
    float Strength;
    float HasWeapon;
    float DebugMask;
    float SoftRadius;
    float DepthSigma;
    float EndFade;
    uint TraceSteps;
    float CasterExpandRadius;
    float GapFillRadius;
    float GapFillStrength;
    float ShadowPadding0;

    float ShadowGamma;
    float FilterRadius;
    float ArtifactReject;
    float ScreenStepPixels;
    row_major float4x4 LightVP[144];
    float4 PointPositions[24];
    uint4 LightOwners[6];
    float4 OtherLight[6];
    uint LightCount;
    uint CurrentMapIndex;
    float MapSize;
    float DepthBias;
    float OccluderRadius;
    float ReceiverLightRelief;
    uint OccluderSteps;
    float OccluderPadding;
    uint FloorEnabled; uint FloorSteps;
    float FloorBias; uint FloorUpAxis;
    // One bit per map owner that is a group of world props, how dark their
    // shadows are, and how far behind a prop's surface its shadow starts.
    uint PropOwnerMask;
    float PropStrength;
    float PropMinGap;
    float PropMaxDistance;
    // Light-space room occlusion: one bit per map whose room map is drawn.
    uint RoomReadyMask;
    float RoomSize;
    float RoomBias;
    uint OcclusionMode;
    float ShadowAmbient;
    uint ShadowModel;
    uint ActorSelfShadow;
    float ActorSelfGap;
    uint PropWallShadows;
    uint PropSelfShadow;
    // 1: the trace runs on every pixel. 2: on one pixel of each 2x2 block
    // (half resolution); UpsamplePS spreads it back out.
    float TraceScale;
    float PropPad;
    uint4 PropIdMask[2];
    // The game's distance fog (its shaders: lerp(zone colour, surface,
    // saturate((FogEnd - view depth) / (FogEnd - FogStart)))). FogZone:
    // index into FogZones, or -1 for no fog.
    float FogStart;
    float FogEnd;
    int FogZone;
    float FogPad;
};
cbuffer LightFaceCB : register(b1)
{
    uint FaceMapIndex;
    uint3 FacePadding;
    // The camera matrix the batch being drawn was captured under.
    row_major float4x4 FaceInverseVP;
};
float4 LightVS(float4 clip : TEXCOORD0) : SV_Position
{
    float4 world = mul(clip, FaceInverseVP);
    return mul(world / max(abs(world.w), 1.0e-6) *
        (world.w < 0.0 ? -1.0 : 1.0), LightVP[FaceMapIndex]);
}
float4 VS(uint id : SV_VertexID) : SV_Position
{
    float2 xy = float2(id == 2 ? 3.0 : -1.0,
                       id == 1 ? 3.0 : -1.0);
    return float4(xy, 0.0, 1.0);
}
float3 Unproject(float2 pixel, float z)
{
    float2 ndc = float2((pixel.x - Jitter.x) / Size.x * 2.0 - 1.0,
                        1.0 - (pixel.y - Jitter.y) / Size.y * 2.0);
    float4 h = mul(float4(ndc, z, 1.0), InverseVP);
    return h.xyz / max(abs(h.w), 1.0e-6) * (h.w < 0.0 ? -1.0 : 1.0);
}
// Check only between the actual shadow-map caster and receiver. Camera depth
// cannot reliably establish whether geometry hides a light from the actor;
// a second camera-depth ray on that segment removed valid floor casts.
bool BarrierPatch(int2 p, float3 surface, float3 normal);
float3 ReceiverNormal(int2 p, float3 receiver);
// Only trust an ActorIdMask entry whose recorded depth matches the final
// SceneDepth at that pixel. If an opaque foreground object (e.g. a desk or
// crate) drew in front of a glowing surface or character later in the frame
// without writing to ActorIdMask, the background ID must not leak onto it.
uint EffectiveActorId(int2 coord, float sceneZ)
{
    uint id = ActorIdMask.Load(int3(coord, 0));
    if (id == 0u) return 0u;
    float idZ = ActorIdDepth.Load(int3(coord, 0));
    if (idZ >= 0.999999 || abs(sceneZ - idZ) > 2.0e-6) return 0u;
    return id;
}
uint EffectiveActorIdAt(int2 coord)
{
    uint id = ActorIdMask.Load(int3(coord, 0));
    if (id == 0u) return 0u;
    float sceneZ = SceneDepth.Load(int3(coord, 0));
    float idZ = ActorIdDepth.Load(int3(coord, 0));
    if (idZ >= 0.999999 || abs(sceneZ - idZ) > 2.0e-6) return 0u;
    return id;
}
float RoomBlockerCoverage(float3 segmentStart, float3 segmentEnd,
                          float3 receiverNormal, float casterExempt)
{
    if (OccluderSteps == 0) return 0.0;
    bool receiverPlaneKnown = dot(receiverNormal, receiverNormal) > 0.5;
    float receiverPlaneTolerance = min(OccluderRadius * 0.25, 0.08);
    float3 ray = segmentEnd - segmentStart;
    float rayLength = length(ray);
    if (rayLength < OccluderRadius * 2.0 + 0.45) return 0.0;
    float3 direction = ray / rayLength;
    float coverage = 0.0;
    [loop] for (uint step=0; step<OccluderSteps; ++step)
    {
        float along = rayLength * (float(step) + 1.0) /
            (float(OccluderSteps) + 1.0);
        if (along < OccluderRadius + 0.15 ||
            rayLength - along < OccluderRadius + 0.15) continue;
        float3 sampleWorld = segmentStart + direction * along;
        float4 clip = mul(float4(sampleWorld, 1.0), ViewProjection);
        if (clip.w <= 0.0) continue;
        float2 ndc = clip.xy / clip.w;
        float2 pixel = float2((ndc.x * 0.5 + 0.5) * Size.x,
                              (0.5 - ndc.y * 0.5) * Size.y) + Jitter;
        int2 q = int2(pixel);
        if (any(q < 0) || any(q >= int2(Size))) continue;
        if (HasWeapon > 0.5 &&
            WeaponDepth.Load(int3(q, 0)) < 0.999999) continue;
        float depth = SceneDepth.Load(int3(q, 0));
        if (depth <= 0.000001 || depth >= 0.999999) continue;
        if (EffectiveActorId(q, depth) != 0) continue;
        float3 surface = Unproject(float2(q) + 0.5, depth);
        if (length(surface - segmentStart) < OccluderRadius + 0.15) continue;
        // A world prop is not in the ID mask, so its own visible faces would
        // be taken for a wall between it and its shadow. Nothing this close
        // to the caster point counts as a blocker for a prop.
        if (length(surface - segmentEnd) < casterExempt) continue;
        // The surface the shadow lies on is not a blocker. A ray that grazes
        // the receiver's own floor or wall (a low caster, a corpse) passes
        // within OccluderRadius of it and used to be cut, leaving gaps.
        if (receiverPlaneKnown &&
            abs(dot(surface - segmentStart, receiverNormal)) <
                receiverPlaneTolerance) continue;
        float error = length(surface - sampleWorld);
        float candidate = saturate(
            (OccluderRadius - error) / max(OccluderRadius * 0.5, 0.04));
        if (candidate <= coverage) continue;
        // Only a wall-sized surface separates caster and receiver. A pipe or
        // rail in between does not remove the cast: the receiver behind it
        // is still on the far side of the caster from the light.
        float3 blockerNormal = ReceiverNormal(q, surface);
        if (dot(blockerNormal, blockerNormal) > 0.5)
        {
            // Trim, ledges and rails mounted on the receiver's own wall or
            // floor are relief on that surface, not something between it
            // and the caster.
            if (receiverPlaneKnown &&
                abs(dot(blockerNormal, receiverNormal)) > 0.8 &&
                abs(dot(surface - segmentStart, receiverNormal)) <
                    max(SoftParams.z * 0.5, 0.3)) continue;
            // A barrier separates the two ends: the receiver and the caster
            // lie on opposite sides of its face. A surface the ray only
            // runs alongside (a rail top, a shelf) does not.
            float startSide = dot(segmentStart - surface, blockerNormal);
            float endSide = dot(segmentEnd - surface, blockerNormal);
            if (startSide * endSide >= 0.0 ||
                min(abs(startSide), abs(endSide)) < 0.05) continue;
        }
        if (!BarrierPatch(q, surface, blockerNormal)) continue;
        coverage = candidate;
        if (coverage >= 0.999) break;
    }
    return coverage;
}
// Reconstruct a receiver normal from the closest same-surface neighbor on
// each screen axis. Choosing the smaller difference avoids borrowing a pipe
// pixel when the wall touches it in the camera image. Zero means uncertain:
// leave that receiver alone rather than deleting a valid cast at an edge.
float3 ReceiverNormal(int2 p, float3 receiver)
{
    float3 tx = 0.0, ty = 0.0;
    float bestX = 1.0e20, bestY = 1.0e20;
    [unroll] for (int axis=0; axis<2; ++axis)
    [unroll] for (int signIndex=0; signIndex<2; ++signIndex)
    {
        int direction = signIndex == 0 ? -1 : 1;
        int2 q = p + (axis == 0 ? int2(direction, 0) :
                                   int2(0, direction));
        if (any(q < 0) || any(q >= int2(Size))) continue;
        float depth = SceneDepth.Load(int3(q, 0));
        if (depth <= 0.000001 || depth >= 0.999999) continue;
        float3 neighbor = Unproject(float2(q) + 0.5, depth);
        float3 tangent = (neighbor - receiver) * direction;
        float distance2 = dot(tangent, tangent);
        if (axis == 0 && distance2 < bestX)
        { tx = tangent; bestX = distance2; }
        if (axis == 1 && distance2 < bestY)
        { ty = tangent; bestY = distance2; }
    }
    float3 normal = cross(tx, ty);
    float magnitude = length(normal);
    if (bestX > OccluderRadius * OccluderRadius ||
        bestY > OccluderRadius * OccluderRadius ||
        magnitude < 1.0e-6) return float3(0.0, 0.0, 0.0);
    normal /= magnitude;
    float3 nearCamera = Unproject(float2(p) + 0.5, 0.0);
    return dot(normal, nearCamera - receiver) >= 0.0 ? normal : -normal;
}

)HLSL") +
            std::string(R"HLSL(
// A character pixel's smooth normal (the model's interpolated vertex
// normal, kept by the mask draw), or zero where there is none. It is used
// only if it is on the same side as the triangle's own (depth) normal: a
// normal from anything but world space then falls back to the depth one.
float3 SmoothNormal(int2 p, float3 faceNormal)
{
    float4 s = ActorNormal.Load(int3(p, 0));
    if (s.a < 0.5) return float3(0.0, 0.0, 0.0);
    float3 n = s.xyz * 2.0 - 1.0;
    float len = length(n);
    if (len < 0.5) return float3(0.0, 0.0, 0.0);
    n /= len;
    if (dot(faceNormal, faceNormal) > 0.5 && dot(n, faceNormal) < 0.0)
        return float3(0.0, 0.0, 0.0);
    return n;
}

// Reject only a locally supported horizontal plane, never a sphere around
// arbitrary foreground depth. Normals point toward the camera.
bool FloorPatch(int2 p, float3 center, out float3 normal)
{
    normal = ReceiverNormal(p, center);
    if (dot(normal, normal) < 0.5 || abs(normal[FloorUpAxis]) < 0.90) return false;
    uint support = 0;
    [unroll] for (int i = 0; i < 4; ++i)
    {
        int2 offset = i == 0 ? int2(-2,0) : i == 1 ? int2(2,0) :
                      i == 2 ? int2(0,-2) : int2(0,2);
        int2 q = p + offset;
        if (any(q < 0) || any(q >= int2(Size))) continue;
        if (HasWeapon > 0.5 && WeaponDepth.Load(int3(q,0)) < 0.999999) continue;
        float depth = SceneDepth.Load(int3(q,0));
        if (depth <= 0.000001 || depth >= 0.999999) continue;
        if (EffectiveActorId(q, depth) != 0) continue;
        float3 delta = Unproject(float2(q) + 0.5, depth) - center;
        // Do not infer a floor from an isolated pixel, silhouette, or step edge.
        if (abs(dot(delta,normal)) <= min(FloorBias * 0.25, 0.025) &&
            length(delta) <= max(OccluderRadius, 0.38) * 2.0) ++support;
    }
    return support >= 3;
}
bool ProjectFloorPoint(float3 world, out float2 pixel)
{
    float4 clip = mul(float4(world,1), ViewProjection);
    pixel = 0;
    if (clip.w <= 0.0) return false;
    float2 ndc = clip.xy / clip.w;
    pixel = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5) * Size + Jitter;
    return all(pixel >= 2.0) && all(pixel < Size - 2.0);
}
bool FloorCrossing(float receiverSide, float casterSide)
{
    return (receiverSide > FloorBias && casterSide < -FloorBias) ||
           (receiverSide < -FloorBias && casterSide > FloorBias);
}
// Is there solid floor where the receiver-to-caster segment pierces a floor
// plane? Normally the crossing point is visible and its depth answers that.
// When an actor covers that pixel (a corpse lying on the floor it should be
// separated by), the floor is hidden exactly where it matters: accept floor
// at the crossing height found around the actor's silhouette instead.
bool FloorAtCrossing(float3 hit, float3 planeNormal)
{
    float2 hitPixel;
    if (!ProjectFloorPoint(hit, hitPixel)) return false;
    int2 c = int2(hitPixel);
    if (EffectiveActorIdAt(c) == 0)
    {
        if (HasWeapon > 0.5 && WeaponDepth.Load(int3(c,0)) < 0.999999)
            return false;
        float z = SceneDepth.Load(int3(c,0));
        if (z <= 0.000001 || z >= 0.999999) return false;
        float3 surface = Unproject(float2(c) + 0.5, z);
        return abs(dot(surface - hit, planeNormal)) <= FloorBias &&
            length(surface - hit) <= max(OccluderRadius, 0.38) * 2.0 &&
            BarrierPatch(c, surface, planeNormal);
    }
    [loop] for (uint i = 0; i < 24; ++i)
    {
        float radius = i < 8 ? 8.0 : (i < 16 ? 24.0 : 64.0);
        float angle = 0.78539816 * float(i & 7u) + (i < 8 ? 0.0 : 0.39269908);
        float2 samplePixel = hitPixel + float2(cos(angle), sin(angle)) * radius;
        if (any(samplePixel < 2.0) || any(samplePixel >= Size - 2.0)) continue;
        int2 q = int2(samplePixel);
        if (HasWeapon > 0.5 && WeaponDepth.Load(int3(q,0)) < 0.999999) continue;
        float z = SceneDepth.Load(int3(q,0));
        if (z <= 0.000001 || z >= 0.999999) continue;
        if (EffectiveActorId(q, z) != 0) continue;
        float3 surface = Unproject(float2(q) + 0.5, z);
        if (abs(dot(surface - hit, planeNormal)) > FloorBias) continue;
        if (length(surface - hit) > 4.0) continue;
        return true;
    }
    return false;
}
// A blocking surface must continue as a plane for SoftParams.z world units in
// at least three of four directions around the sampled point. Narrow geometry
// falls off its own plane within that distance and is rejected.
bool BarrierPatch(int2 p, float3 surface, float3 normal)
{
    float extent = SoftParams.z;
    if (extent <= 0.0) return true;
    if (dot(normal, normal) < 0.5) return false;
    float3 helper = abs(normal.z) < 0.8 ? float3(0.0, 0.0, 1.0)
                                        : float3(1.0, 0.0, 0.0);
    float3 tangent = normalize(cross(normal, helper));
    float3 bitangent = cross(normal, tangent);
    float tolerance = max(extent * 0.12, 0.06);
    uint support = 0;
    [unroll] for (int i = 0; i < 4; ++i)
    {
        float3 direction = i < 2 ? tangent : bitangent;
        // The plane must be there half way out as well as at full reach.
        // Two parallel pipes, or a pipe and the wall behind it, line up at
        // the far point with a gap in between and used to pass as a wall.
        bool continuous = true;
        [unroll] for (int ring = 1; ring <= 2; ++ring)
        {
            float reach = extent * 0.5 * ring;
            float3 expected = surface +
                direction * ((i == 0 || i == 2) ? reach : -reach);
            float2 pixel;
            if (!ProjectFloorPoint(expected, pixel)) { continuous = false; break; }
            int2 q = int2(pixel);
            if (HasWeapon > 0.5 && WeaponDepth.Load(int3(q,0)) < 0.999999)
            { continuous = false; break; }
            float z = SceneDepth.Load(int3(q,0));
            if (z <= 0.000001 || z >= 0.999999 || EffectiveActorId(q, z) != 0)
            { continuous = false; break; }
            float3 neighbor = Unproject(float2(q) + 0.5, z);
            if (abs(dot(neighbor - surface, normal)) > tolerance * 0.5 * ring ||
                length(neighbor - expected) > reach * 0.5)
            { continuous = false; break; }
        }
        if (continuous) ++support;
    }
    return support >= 3;
}
float FloorSeparationCoverage(float3 receiver, float3 caster,
                              bool receiverIsFloor, float3 receiverFloorNormal)
{
    if (FloorEnabled == 0) return 0;
    // A ceiling can itself be the receiving barrier. This also works when the
    // retained actor is offscreen: its shadow-map tap supplies the caster point.
    if (receiverIsFloor && dot(caster - receiver, receiverFloorNormal) < -FloorBias)
        return 1;
    float3 ray = caster - receiver;
    float rayLength = length(ray);
    if (rayLength <= FloorBias * 4.0) return 0;
    [loop] for (uint i = 1; i <= FloorSteps; ++i)
    {
        float3 probe = receiver + ray * ((float)i / (FloorSteps + 1.0));
        float2 pixel;
        if (!ProjectFloorPoint(probe,pixel)) continue;
        int2 q = int2(pixel);
        if (HasWeapon > 0.5 && WeaponDepth.Load(int3(q,0)) < 0.999999) continue;
        float z = SceneDepth.Load(int3(q,0));
        if (z <= 0.000001 || z >= 0.999999) continue;
        if (EffectiveActorId(q, z) != 0) continue;
        float3 surface = Unproject(float2(q) + 0.5,z), normal;
        // Cheap horizontal test first; validate the patch only for a crossing.
        normal = ReceiverNormal(q,surface);
        if (dot(normal,normal) < 0.5 || abs(normal[FloorUpAxis]) < 0.90) continue;
        float a = dot(receiver - surface,normal);
        float b = dot(caster - surface,normal);
        if (!FloorCrossing(a, b)) continue;
        float t = a / (a - b);
        float3 hit = receiver + ray * t;
        float2 hitPixel;
        if (!ProjectFloorPoint(hit,hitPixel)) continue;
        // Inside the measured patch: accept as before.
        // A floor is a surface of some size. The flat top of a rail, pipe or
        // ledge is horizontal too, and used to cut its own outline into the
        // shadow wherever a ray passed over it.
        if (all(abs(hitPixel - (float2(q) + 0.5)) <= 1.5) &&
            FloorPatch(q,surface,normal) &&
            BarrierPatch(q,surface,normal)) return 1;
        // The probe rarely lands exactly on the crossing. Rather than giving
        // up, look at the crossing point itself. This still never extends a
        // plane through an opening: the floor must be present at the crossing
        // (or around the actor that hides it).
        if (FloorAtCrossing(hit, normal)) return 1;
    }
    // The march only sees floors that happen to lie under one of its probes.
    // A caster resting on an upper level is separated from a receiver below
    // by the floor it rests on: look for that floor around the caster.
    float2 casterPixel;
    if (!ProjectFloorPoint(caster, casterPixel)) return 0;
    uint candidates = 0;
    [loop] for (uint ring = 0; ring < 24; ++ring)
    {
        float radius = ring < 8 ? 8.0 : (ring < 16 ? 24.0 : 64.0);
        float angle = 0.78539816 * float(ring & 7u) +
            (ring < 8 ? 0.0 : 0.39269908);
        float2 samplePixel = casterPixel +
            float2(cos(angle), sin(angle)) * radius;
        if (any(samplePixel < 2.0) || any(samplePixel >= Size - 2.0)) continue;
        int2 q = int2(samplePixel);
        if (HasWeapon > 0.5 && WeaponDepth.Load(int3(q,0)) < 0.999999) continue;
        float z = SceneDepth.Load(int3(q,0));
        if (z <= 0.000001 || z >= 0.999999) continue;
        if (EffectiveActorId(q, z) != 0) continue;
        float3 surface = Unproject(float2(q) + 0.5, z);
        // Cheap height test first: a caster and receiver on the same floor
        // (the normal case) leave here without reconstructing a normal.
        if (!FloorCrossing(receiver[FloorUpAxis] - surface[FloorUpAxis],
                caster[FloorUpAxis] - surface[FloorUpAxis])) continue;
        float3 normal = ReceiverNormal(q, surface);
        if (dot(normal,normal) < 0.5 || abs(normal[FloorUpAxis]) < 0.90) continue;
        float a = dot(receiver - surface, normal);
        float b = dot(caster - surface, normal);
        if (!FloorCrossing(a, b)) continue;
        float3 hit = receiver + ray * (a / (a - b));
        if (FloorAtCrossing(hit, normal)) return 1;
        if (++candidates >= 3) break;
    }
    return 0;
}
static const float2 ShadowDisk[16] =
{
    float2(-0.94201624, -0.39906216), float2( 0.94558609, -0.76890725),
    float2(-0.09418410, -0.92938870), float2( 0.34495938,  0.29387760),
    float2(-0.91588581,  0.45771432), float2(-0.81544232, -0.87912464),
    float2(-0.38277543,  0.27676845), float2( 0.97484398,  0.75648379),
    float2( 0.44323325, -0.97511554), float2( 0.53742981, -0.47373420),
    float2(-0.26496911, -0.41893023), float2( 0.79197514,  0.19090188),
    float2(-0.24188840,  0.99706507), float2(-0.81409955,  0.91437590),
    float2( 0.19984126,  0.78641367), float2( 0.14383161, -0.14100790)
};
static const float LampHousing = 2.0;
float LightViewDepth(float mapDepth)
{
    return (0.1 * 128.0) / max(128.0 - mapDepth * (128.0 - 0.1), 0.0001);
}
)HLSL"
R"HLSL(// Is the receiver hidden from this light by the room itself? The room map
// holds the nearest wall or floor from the light; a receiver farther than
// that (by RoomBias) is behind it, already dark in the lightmap, and no
// character's shadow belongs on it. Its own surface, slightly nearer than
// the receiver after the normal offset, never counts.
// Same 12 taps as ShadowDisk[0..11], ordered with 4 well-spread probe taps
// first (all 4 quadrants, inner + outer ring) for early-out in RoomOcclusion.
static const float2 RoomDisk[12] =
{
    float2( 0.34495938,  0.29387760), float2(-0.26496911, -0.41893023),
    float2(-0.91588581,  0.45771432), float2( 0.94558609, -0.76890725),
    float2(-0.94201624, -0.39906216), float2(-0.09418410, -0.92938870),
    float2(-0.81544232, -0.87912464), float2(-0.38277543,  0.27676845),
    float2( 0.97484398,  0.75648379), float2( 0.44323325, -0.97511554),
    float2( 0.53742981, -0.47373420), float2( 0.79197514,  0.19090188)
};
float RoomOcclusion(float3 receiver, float3 normal, float3 lightPos, uint slot,
    float blockerDepth, float frontBand, float2 turn)
{
    float3 p = receiver + (dot(normal, normal) > 0.5 ? normal * 0.08 : 0.0);
    float3 delta = p - lightPos;
    float3 magnitude = abs(delta);
    uint face = (magnitude.x >= magnitude.y && magnitude.x >= magnitude.z) ?
        (delta.x > 0.0 ? 0u : 1u) :
        (magnitude.y >= magnitude.z) ? (delta.y > 0.0 ? 2u : 3u) :
        (delta.z > 0.0 ? 4u : 5u);
    uint slice = slot * 6u + face;
    float4 clip = mul(float4(p, 1.0), LightVP[slice]);
    if (clip.w <= 0.1) return 0.0;
    float2 ndc = clip.xy / clip.w;
    float2 pixel = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5) * RoomSize - 0.5;
    pixel = clamp(pixel, 0.0, RoomSize - 1.0);
    int2 last = int2(int(RoomSize) - 1, int(RoomSize) - 1);
    float2 mapPixel = clamp(float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5) *
        MapSize - 0.5, 0.0, MapSize - 1.0);
    int2 mapLast = int2(int(MapSize) - 1, int(MapSize) - 1);
    int2 mapBase = int2(floor(mapPixel));
    float band = 0.35 + RoomBias;
    bool planeKnown = dot(normal, normal) > 0.5;
    float radius = planeKnown ? clamp(RoomSize * 0.02, 2.0, 20.0) : 1.5;
    row_major float4x4 faceVP = LightVP[slice];
    float3 faceRight = float3(faceVP[0][0], faceVP[1][0], faceVP[2][0]);
    float3 faceUp = float3(faceVP[0][1], faceVP[1][1], faceVP[2][1]);
    float3 faceForward = float3(faceVP[0][3], faceVP[1][3], faceVP[2][3]);
    // Lazy caster depth range: only read the 3x3 caster map once a room tap
    // actually lies in front of the receiver. Unoccluded pixels skip all 9
    // LightDepth loads completely.
    bool casterRangeKnown = false;
    float casterNear = blockerDepth, casterFar = blockerDepth;
    float hits = 0.0;
    [loop] for (int tap = 0; tap < 12; ++tap)
    {
        if (tap == 4)
        {
            if (hits <= 0.0) return 0.0;
            if (hits >= 4.0) return 1.0;
        }
        float2 disk = RoomDisk[tap];
        float2 offset = float2(disk.x * turn.x - disk.y * turn.y,
                               disk.x * turn.y + disk.y * turn.x) * radius;
        int2 q = clamp(int2(floor(pixel + 0.5 + offset)), int2(0, 0), last);
        float z = RoomDepth.Load(int4(q, slice, 0));
        if (z >= 0.999999) continue;
        float roomZ = LightViewDepth(z);
        if (!(roomZ > LampHousing && roomZ < clip.w - RoomBias)) continue;
        if (!casterRangeKnown)
        {
            float cNear = 1.0e9, cFar = 0.0;
            [loop] for (int cy = -1; cy <= 1; ++cy)
            [loop] for (int cx = -1; cx <= 1; ++cx)
            {
                float c = LightDepth.Load(int4(clamp(mapBase + int2(cx, cy),
                    int2(0, 0), mapLast), slice, 0));
                if (c >= 0.999999) continue;
                float cz = LightViewDepth(c);
                if (cz >= clip.w - DepthBias) continue;
                cNear = min(cNear, cz);
                cFar = max(cFar, cz);
            }
            if (cFar > 0.0) { casterNear = cNear; casterFar = cFar; }
            casterRangeKnown = true;
        }
        if (!(roomZ < casterNear - frontBand || roomZ > casterFar + band)) continue;
        if (planeKnown)
        {
            float2 tapNdc = float2((float(q.x) + 0.5) / RoomSize * 2.0 - 1.0,
                1.0 - (float(q.y) + 0.5) / RoomSize * 2.0);
            float3 sampleWorld = lightPos +
                (faceRight * tapNdc.x + faceUp * tapNdc.y + faceForward) * roomZ;
            if (dot(sampleWorld - receiver, normal) < RoomBias) continue;
        }
        float2 tapMap = (float2(q) + 0.5) / RoomSize * MapSize;
        int2 mq = clamp(int2(tapMap), int2(0, 0), mapLast);
        float c = LightDepth.Load(int4(mq, slice, 0));
        if (c < 0.999999 && abs(LightViewDepth(c) - roomZ) < band) continue;
        hits += 1.0;
    }
    return smoothstep(0.05, 0.95, hits / 12.0);
}
)HLSL") +
            R"HLSL(// Whether an actor-mask ID's pixels may receive shadows: props and
// characters each have their own self-shadowing switch.
bool ReceivesOnOwnSurface(uint id)
{
    uint word = id >> 5;
    uint bits = word < 4u ? PropIdMask[0][word] : PropIdMask[1][word - 4u];
    bool prop = ((bits >> (id & 31u)) & 1u) != 0u;
    return prop ? PropSelfShadow != 0 : ActorSelfShadow != 0;
}
float TracePS(float4 raster : SV_Position) : SV_Target
{
    // At half resolution each traced pixel stands for the top-left pixel of
    // its 2x2 block; everything below reads the full-size buffers there.
    int2 p = min(int2(raster.xy) * (int)max(TraceScale, 1.0),
        int2(Size) - 1);
    float z = SceneDepth.Load(int3(p, 0));
    uint receiverActorId = EffectiveActorId(p, z);
    if (DebugMask > 0.5 && DebugMask < 1.5)
    {
        uint expandedId = receiverActorId;
        if (expandedId == 0) return 0.0;
        // Alternating values make adjacent per-frame actor slots obvious.
        return (expandedId & 1u) ? 0.35 : 1.0;
    }
    if (HasWeapon > 0.5 && WeaponDepth.Load(int3(p, 0)) < 0.999999)
        return 0.0;
    if (z <= 0.000001 || z >= 0.999999) return 0.0;
    // A character's (or prop's) own surface receives shadows only with
    // self-shadowing on.
    // A glowing surface (MarkGlow) receives no shadow.
    if (receiverActorId == 255u) return 0.0;
    if (receiverActorId != 0 && !ReceivesOnOwnSurface(receiverActorId))
        return 0.0;
    float2 receiverPixel = float2(p) + 0.5;
    float3 receiver = Unproject(receiverPixel, z);
)HLSL" R"HLSL(    float3 receiverNormal = ReceiverNormal(p, receiver);
    // How the surface faces each light. On a character this is the model's
    // smooth normal where the mask kept one: the depth-rebuilt normal is
    // flat per triangle, and a low-poly body then shaded in flat panels.
    float3 shadeNormal = receiverNormal;
    if (receiverActorId != 0)
    {
        float3 smooth = SmoothNormal(p, receiverNormal);
        if (dot(smooth, smooth) > 0.5) shadeNormal = smooth;
    }
    // On a character, look up the maps from a point pushed out along the
    // surface normal and ignore casters within ActorSelfGap of it: the
    // body's own lit surface then never shadows itself, while an arm or
    // another character in front of it still does.
    float receiverGap = 0.0;
    if (receiverActorId != 0)
    {
        receiverGap = ActorSelfGap;
        if (dot(shadeNormal, shadeNormal) > 0.5)
            receiver += shadeNormal * (ActorSelfGap * 0.35);
    }
    float3 receiverFloorNormal = 0;
    bool receiverIsFloor = false;
    // Only a receiver some caster reaches needs the floor test; most do not.
    bool floorKnown = false;
    if (DebugMask > 3.5 && DebugMask < 4.5)
    {
        if (FloorEnabled != 0)
            receiverIsFloor = FloorPatch(p,receiver,receiverFloorNormal);
        return receiverIsFloor ? 1.0 : 0.0;
    }
    float shadow = 0.0;
    float blocked = 0.0;
    // Per-pixel rotation of the filter pattern trades banding for fine grain
    // that the bilateral pass removes.
    float rotationAngle = 6.2831853 * frac(52.9829189 *
        frac(dot(float2(p) + 0.5, float2(0.06711056, 0.00583715))));
    float2 rotation = float2(cos(rotationAngle), sin(rotationAngle));
    float actorShadow[24];
    float actorWeight[24];
    [unroll] for (uint actor=0; actor<24; ++actor)
    {
        actorShadow[actor] = 0.0;
        actorWeight[actor] = OtherLight[actor >> 2][actor & 3];
    }
    // All the light reaching this receiver through each actor's sources,
    // shadowed or not, before any source's share of it is taken below.
    [loop] for (uint ws=0; ws<LightCount; ++ws)
    {
        if (OccluderPadding > 0.5 && OccluderPadding < 1.5 &&
            ws >= (uint)ShadowPadding0) continue;
        if (OccluderPadding > 1.5 && ws < (uint)ShadowPadding0) continue;
        float4 wl = PointPositions[ws];
        uint wo = LightOwners[ws >> 2][ws & 3];
        if (wl.w < 0.005 || wo >= 24) continue;
        float wf = dot(shadeNormal, shadeNormal) > 0.0 ?
            saturate(dot(shadeNormal, normalize(wl.xyz - receiver))) : 1.0;
        if (wl.w * wf >= 0.005) actorWeight[wo] += wl.w * wf;
    }

    // Each actor has its own six-face point-light depth map. Use the
    // light assigned by KEX to this actor's draw command, never a light
    // associated with a different per-frame draw slot.
    [loop] for (uint slot=0; slot<LightCount; ++slot)
    {
        if (OccluderPadding > 0.5 && OccluderPadding < 1.5 &&
            slot >= (uint)ShadowPadding0) continue;
        if (OccluderPadding > 1.5 &&
            slot < (uint)ShadowPadding0) continue;
        float castDistance = slot < (uint)ShadowPadding0 ?
            MaxDistance : SecondaryMaxDistance;
        float4 light = PointPositions[slot];
        if (light.w < 0.005) continue;
        uint owner = LightOwners[slot >> 2][slot & 3];
        if (owner >= 24) continue;
        // A prop's own lit surface is not in its shadow: its cast begins a
        // short way behind it. Characters are excluded by the ID mask.
        bool propOwner = ((PropOwnerMask >> owner) & 1u) != 0u;
        // A prop's shadow lands on floors only, unless allowed on walls.
        if (propOwner && PropWallShadows == 0 &&
            !(dot(receiverNormal, receiverNormal) > 0.5 &&
              receiverNormal[FloorUpAxis] > 0.7)) continue;
        float minGap = max(propOwner ? PropMinGap : 0.0, receiverGap);
        // A prop's shadow is a local one: it does not carry into the next
        // room the way the map's full reach would let it.
        if (propOwner) castDistance = min(castDistance, PropMaxDistance);
        float3 delta = receiver - light.xyz;
        float facing = dot(shadeNormal, shadeNormal) > 0.0 ?
            saturate(dot(shadeNormal, normalize(-delta))) : 1.0;
        float sourceWeight = light.w * facing;
        if (sourceWeight < 0.005) continue;
        float3 magnitude = abs(delta);
        uint face = (magnitude.x >= magnitude.y &&
            magnitude.x >= magnitude.z) ?
            (delta.x > 0.0 ? 0u : 1u) :
            (magnitude.y >= magnitude.z) ?
            (delta.y > 0.0 ? 2u : 3u) :
            (delta.z > 0.0 ? 4u : 5u);
        uint slice = slot * 6u + face;
        float4 clip = mul(float4(receiver, 1.0), LightVP[slice]);
        if (clip.w <= 0.1) continue;
        float3 ndc = clip.xyz / clip.w;
        if (any(abs(ndc.xy) > 1.0001) ||
            ndc.z <= 0.0 || ndc.z >= 1.0) continue;
        float2 mapPixel = float2(ndc.x * 0.5 + 0.5,
                                 0.5 - ndc.y * 0.5) * MapSize - 0.5;
        // Duplicate the nearest texel at a cube-face edge. Discarding the
        // outside taps but keeping a fixed divisor made visible seam gaps.
        mapPixel = clamp(mapPixel, 0.0, MapSize - 1.0);
        int2 maxTexel = int2(int(MapSize) - 1, int(MapSize) - 1);
        int2 basePixel = int2(floor(mapPixel));
        float receiverDepth = clip.w;
        // World width of one map texel at the receiver.
        float texelWorld = max(2.0 * receiverDepth / MapSize, 1.0e-5);
        float maxTexels = max(SoftParams.y, 1.5);
        // Every tap below lies within this reach of mapPixel (a rotated disk
        // offset is at most 1.25 radii per axis). When no texel there is in
        // front of the receiver, nothing can shadow it from this light.
        {
            float reachTexels = maxTexels * 1.25 + 2.0;
            int2 lo = clamp(int2(floor(mapPixel - reachTexels)),
                int2(0, 0), maxTexel) / 16;
            int2 hi = clamp(int2(floor(mapPixel + reachTexels)) + 1,
                int2(0, 0), maxTexel) / 16;
            float nearest = 1.0;
            [loop] for (int ty = lo.y; ty <= hi.y; ++ty)
            [loop] for (int tx = lo.x; tx <= hi.x; ++tx)
                nearest = min(nearest,
                    LightTileMin.Load(int4(tx, ty, slice, 0)));
            if (!(ndc.z > nearest + DepthBias)) continue;
        }

        // 1. Blocker search: average caster depth around the receiver. The
        // four texels of the previous bilinear lookup are always included so
        // a caster one texel wide is never skipped by the wider pattern.
        float searchRadius = clamp(SoftParams.x / texelWorld, 1.5, maxTexels);
        float blockerSum = 0.0;
        float blockerCount = 0.0;
        [unroll] for (int y=0; y<2; ++y)
        [unroll] for (int x=0; x<2; ++x)
        {
            int2 q = clamp(basePixel + int2(x, y), int2(0, 0), maxTexel);
            float caster = LightDepth.Load(int4(q, slice, 0));
            float casterZ = LightViewDepth(caster);
            if (caster < 0.999999 && ndc.z > caster + DepthBias &&
                receiverDepth - casterZ <= castDistance &&
                receiverDepth - casterZ >= minGap)
            { blockerSum += casterZ; blockerCount += 1.0; }
        }
        [unroll] for (int search=0; search<8; ++search)
        {
            float2 disk = ShadowDisk[search * 2];
            float2 offset = float2(disk.x * rotation.x - disk.y * rotation.y,
                                   disk.x * rotation.y + disk.y * rotation.x);
            int2 q = clamp(int2(floor(mapPixel + 0.5 + offset * searchRadius)),
                int2(0, 0), maxTexel);
            float caster = LightDepth.Load(int4(q, slice, 0));
            float casterZ = LightViewDepth(caster);
            if (caster < 0.999999 && ndc.z > caster + DepthBias &&
                receiverDepth - casterZ <= castDistance &&
                receiverDepth - casterZ >= minGap)
            { blockerSum += casterZ; blockerCount += 1.0; }
        }
        if (blockerCount < 0.5) continue;
        float blockerDepth = blockerSum / blockerCount;

        // 2. Penumbra width from similar triangles: zero at contact, growing
        // with the gap between caster and receiver. The lower bound of 1.25
        // texels hides the shadow-map texel grid at the contact edge.
        float penumbraWorld = SoftParams.x *
            max(receiverDepth - blockerDepth, 0.0) / max(blockerDepth, 0.1);
        float filterRadius = clamp(penumbraWorld / texelWorld, 1.25, maxTexels);

        // 3. Rotated disk PCF over that footprint.
        float coverage = 0.0;
        [unroll] for (int tap=0; tap<16; ++tap)
        {
            float2 disk = ShadowDisk[tap];
            float2 offset = float2(disk.x * rotation.x - disk.y * rotation.y,
                                   disk.x * rotation.y + disk.y * rotation.x);
            int2 q = clamp(int2(floor(mapPixel + 0.5 + offset * filterRadius)),
                int2(0, 0), maxTexel);
            float caster = LightDepth.Load(int4(q, slice, 0));
            float casterGap = receiverDepth - LightViewDepth(caster);
            if (caster < 0.999999 && ndc.z > caster + DepthBias &&
                casterGap <= castDistance && casterGap >= minGap)
                coverage += 1.0 / 16.0;
        }
        if (coverage <= 0.0) continue;

        // Avoid a visible hard edge where this source's reach ends.
        // Props fade over the last 40% of their reach instead of 12%: a
        // grate's long streaks ended in a visible line 16 units out.
        float rangeFade = saturate((castDistance -
            (receiverDepth - blockerDepth)) /
            max(castDistance * (propOwner ? 0.4 : 0.12), 0.25));
        float sourceDarkness;
        if (ShadowModel != 0)
        {
            // Light share. sourceWeight is this light's brightness at the
            // caster; at the receiver it is lower by the inverse square of
            // the extra distance (distances below 2 units count as 2, where
            // the game's light brightness saturates). The shadow removes this
            // light's share of all the light there, so with one light in a
            // room its shadow stays dark to the far wall, and next to a
            // brighter light it stays faint.
            float distanceRatio = max(blockerDepth, 2.0) /
                max(receiverDepth, 2.0);
            float lightHere = sourceWeight * saturate(distanceRatio) *
                saturate(distanceRatio);
            sourceDarkness = lightHere / max(actorWeight[owner] -
                sourceWeight + lightHere + ShadowAmbient, 1.0e-4);
        }
        else
        {
            // A shadow is only as dark as the light it takes away. That light
            // falls off with the square of distance, so past twice the caster's
            // distance from the source its shadow fades the same way. A light
            // lying against its caster (a dropped laser sword beside a corpse)
            // no longer throws that caster's shadow across the whole room,
            // while a ceiling light's shadow on the floor stays at full strength.
            // A receiver close to the light is lit strongly by it however near
            // the caster is: a laser sword held low behind a railing (crouching)
            // still throws the railing's shadow on the wall a few steps away.
            float sourceRatio = blockerDepth / max(receiverDepth, 0.001);
            float nearLight = 4.0 / max(receiverDepth, 0.001);
            float falloff = saturate(max(sourceRatio * sourceRatio * 4.0,
                nearLight * nearLight));
            sourceDarkness = sourceWeight * falloff;
        }
        if (sourceDarkness < 0.005) continue;
        // One obstruction test per source at the averaged caster point,
        // instead of one per shadow-map tap.
        float3 casterWorld = lerp(light.xyz, receiver,
            saturate(blockerDepth / max(receiverDepth, 0.001)));
        float obstruction = 0.0;
        // The narrow band applies only to whether the prop itself can see
        // the light (below). Between prop and receiver the full band stays:
        // a grate is also in the room map as a solid panel (cut-outs are not
        // kept there), and the narrow band took that panel for a wall and
        // erased parts of the grate's shadow.
        float frontBand = propOwner ? 0.1 + RoomBias * 0.5 : 0.35 + RoomBias;
        if (OcclusionMode != 0 && ((RoomReadyMask >> slot) & 1u) != 0)
            obstruction = RoomOcclusion(receiver, receiverNormal, light.xyz, slot,
                blockerDepth, 0.35 + RoomBias, rotation);
        else
        {
            // Screen-space fallback (Occlusion=0, or no room map yet).
            if (!floorKnown)
            {
                if (FloorEnabled != 0)
                    receiverIsFloor = FloorPatch(p,receiver,receiverFloorNormal);
                floorKnown = true;
            }
            obstruction = max(
                RoomBlockerCoverage(receiver, casterWorld, receiverNormal,
                    propOwner ? 3.0 : 0.0),
                FloorSeparationCoverage(receiver, casterWorld,
                    receiverIsFloor, receiverFloorNormal));
        }
        // The caster itself must be reachable by this light. Skip when the
        // receiver is already fully hidden behind a room wall (obstruction >= 1).
        if (obstruction < 0.999 && OcclusionMode != 0 && ((RoomReadyMask >> slot) & 1u) != 0)
        {
            float casterHidden = RoomOcclusion(casterWorld,
                float3(0.0, 0.0, 0.0), light.xyz, slot, blockerDepth, frontBand,
                rotation);
            // DebugMask=5 shows this removal too, in red with the rest.
            blocked = max(blocked, coverage * casterHidden);
            sourceDarkness *= 1.0 - casterHidden;
            if (sourceDarkness < 0.005) continue;
        }
        blocked = max(blocked, coverage * obstruction);
        actorShadow[owner] += sourceDarkness * coverage *
            (1.0 - obstruction) * rangeFade;
    }
    [unroll] for (uint actor=0; actor<24; ++actor)
        shadow = max(shadow, (ShadowModel != 0 ? saturate(actorShadow[actor]) :
            actorShadow[actor] / max(1.0, actorWeight[actor])) *
            (((PropOwnerMask >> actor) & 1u) != 0u ? PropStrength : 1.0));
    if (DebugMask > 4.5) return blocked;
    shadow = saturate(shadow);
    // A negative R16 value tags a fully blocked receiver so the later
    // hole-fill cannot rebuild the shadow across a confirmed barrier.
    return shadow < 0.001 && blocked > 0.5 ? -blocked : shadow;
}
)HLSL" R"HLSL(float4 FilterPS(float4 raster : SV_Position) : SV_Target
{
    int2 p = int2(raster.xy);
    float4 original = Color.Load(int3(p, 0));
    float center = DepthOrShadow.Load(int3(p, 0));
    if (DebugMask > 5.5)
    {
        // Smooth normals kept for characters (world normal as colour);
        // everything else dimmed.
        float4 kept = ActorNormal.Load(int3(p, 0));
        return kept.a > 0.5 ? float4(kept.rgb, 1.0) : float4(original.rgb * 0.25, 1.0);
    }
    if (DebugMask > 4.5)
        return float4(lerp(original.rgb * 0.25, float3(1,0.05,0.02), saturate(center)), 1);
    if (DebugMask > 3.5)
        return float4(lerp(original.rgb * 0.25, float3(1,0.8,0.05), saturate(center)), 1);
    if (DebugMask > 2.5)
    {
        // A front rail that does not write depth will vanish from this view:
        // its pixels keep the rear wall's continuous depth. Highlight depth
        // layer changes over a 16-pixel vertical span without using color.
        float zc = SceneDepth.Load(int3(p, 0));
        if (zc <= 0.000001 || zc >= 0.999999) return float4(0, 0, 0, 1);
        float edge = 0.0;
        [unroll] for (int i=0; i<2; ++i)
        {
            int2 q = clamp(p + int2(0, i == 0 ? -16 : 16),
                int2(0, 0), int2(Size) - 1);
            float zq = SceneDepth.Load(int3(q, 0));
            if (zq <= 0.000001 || zq >= 0.999999) continue;
            float3 actual = Unproject(float2(q) + 0.5, zq);
            float3 sameLayer = Unproject(float2(q) + 0.5, zc);
            edge = max(edge, saturate(length(actual - sameLayer) * 4.0));
        }
        return float4(edge, edge, edge, 1.0);
    }
    if (DebugMask > 1.5)
    {
        float raw = saturate(center);
        return float4(raw, raw, raw, 1.0);
    }
    if (DebugMask > 0.5) return float4(center, center, center, 1.0);
    if (center < 0.0) return original;
    if (HasWeapon > 0.5 && WeaponDepth.Load(int3(p, 0)) < 0.999999)
        return original;
    float z = SceneDepth.Load(int3(p, 0));
    if (z <= 0.000001 || z >= 0.999999) return original;
    uint ownActorId = EffectiveActorId(p, z);
    if (ownActorId == 255u) return original;  // glowing surface
    if (ownActorId != 0 && !ReceivesOnOwnSurface(ownActorId)) return original;
    // Most pixels have no shadow anywhere in the neighbourhoods read below,
    // and then nothing below changes them.
    {
        float nearby = abs(center);
        const float spread = max(SoftRadius, 0.5);
        [unroll] for (int ny = -2; ny <= 2; ++ny)
        [unroll] for (int nx = -2; nx <= 2; ++nx)
        {
            int2 a = clamp(p + int2(nx, ny), int2(0, 0), int2(Size) - 1);
            int2 b = clamp(p + int2(round(float2(nx, ny) * spread)),
                int2(0, 0), int2(Size) - 1);
            nearby = max(nearby, max(abs(DepthOrShadow.Load(int3(a, 0))),
                abs(DepthOrShadow.Load(int3(b, 0)))));
        }
        if (nearby <= 0.0) return original;
    }

    // V3 hole repair: require local consensus instead of copying the maximum
    // neighbor blindly.  A single false ray hit can no longer grow into a
    // visible rectangular/island artifact.
    float3 receiverWorld = Unproject(float2(p) + 0.5, z);
    float3 receiverNormal = ReceiverNormal(p, receiverWorld);
    bool receiverPlaneValid = dot(receiverNormal, receiverNormal) > 0.5;
    // A character with smooth normals is a curved surface: its flat
    // per-triangle plane would stop the blur at every triangle edge. The
    // same-character and distance tests below still bound it.
    if (ownActorId != 0 && ActorNormal.Load(int3(p, 0)).a > 0.5)
        receiverPlaneValid = false;
    // A rail face and the wall behind it can be adjacent in screen space and
    // still pass the broad world-distance test. Only borrow a neighbor's
    // shadow if it lies on the receiver's local tangent plane. Do not infer a
    // plane from an edge pixel whose normal is uncertain.
    float receiverPlaneTolerance = max(0.015,
        min(OccluderRadius * 0.12, 0.05));
    float fillSum = 0.0;
    float fillMax = center;
    float fillCount = 0.0;
    bool blockedNeighbor = false;
    const int fillRadius = clamp((int)ceil(GapFillRadius), 0, 2);

    [unroll] for (int fy = -2; fy <= 2; ++fy)
    [unroll] for (int fx = -2; fx <= 2; ++fx)
    {
        if ((fx == 0 && fy == 0) ||
            abs(fx) > fillRadius || abs(fy) > fillRadius)
            continue;

        int2 fq = p + int2(fx, fy);
        if (any(fq < int2(0, 0)) || any(fq >= int2(Size))) continue;

        float fillZ = SceneDepth.Load(int3(fq, 0));
        if (fillZ <= 0.000001 || fillZ >= 0.999999) continue;
        if (abs(fillZ - z) > max(DepthSigma * 3.0, 0.00018)) continue;
        float3 fillWorld = Unproject(float2(fq) + 0.5, fillZ);
        if (length(fillWorld - receiverWorld) > OccluderRadius) continue;
        if (receiverPlaneValid &&
            abs(dot(fillWorld - receiverWorld, receiverNormal)) >
                receiverPlaneTolerance) continue;
        // Screen-adjacent surfaces can be different planes (pipe and wall).
        // Their similar device depths alone must not bridge a shadow mask.
        if (length(fillWorld - Unproject(float2(fq) + 0.5, z)) >
            min(OccluderRadius * 0.5, 0.18)) continue;
        if (HasWeapon > 0.5 &&
            WeaponDepth.Load(int3(fq, 0)) < 0.999999) continue;
        // Never blend shadow across a character's silhouette.
        if (EffectiveActorId(fq, fillZ) != ownActorId) continue;

        float s = DepthOrShadow.Load(int3(fq, 0));
        if (s < 0.0) { blockedNeighbor = true; continue; }

        // Only established shadow neighbors vote to close a hole.
        if (s > max(ArtifactReject, 0.06))
        {
            fillSum += s;
            fillMax = max(fillMax, s);
            fillCount += 1.0;
        }
    }

    if (!blockedNeighbor && fillCount >= 2.0)
    {
        float consensus = max(fillSum / fillCount, fillMax * 0.82);
        center = lerp(center, consensus, GapFillStrength);
    }

    // 5x5 depth-aware bilateral filter.  This is smoother than the old 3x3
    // kernel while retaining receiver edges and excluding actor/viewmodel
    // pixels. FilterRadius is clamped to <= 2 pixels on the CPU.
    float weighted = center;
    float total = 1.0;
    float blockedWeight = 0.0;
    const float radius = max(FilterRadius, 0.5);
    const float radius2 = radius * radius;

    [unroll] for (int y = -2; y <= 2; ++y)
    [unroll] for (int x = -2; x <= 2; ++x)
    {
        if (x == 0 && y == 0) continue;

        float2 offset = float2(x, y);
        float d2 = dot(offset, offset);
        if (d2 > radius2 + 0.25) continue;

        int2 q = clamp(
            p + int2(round(offset * max(SoftRadius, 0.5))),
            int2(0, 0), int2(Size) - 1);

        float neighborZ = SceneDepth.Load(int3(q, 0));
        if (neighborZ <= 0.000001 || neighborZ >= 0.999999) continue;
        if (HasWeapon > 0.5 &&
            WeaponDepth.Load(int3(q, 0)) < 0.999999) continue;
        if (EffectiveActorId(q, neighborZ) != ownActorId) continue;

        float depthDelta = abs(neighborZ - z);
        if (depthDelta > DepthSigma * 3.0) continue;
        float3 neighborWorld = Unproject(float2(q) + 0.5, neighborZ);
        float worldDelta = length(neighborWorld - receiverWorld);
        if (worldDelta > OccluderRadius) continue;
        if (receiverPlaneValid &&
            abs(dot(neighborWorld - receiverWorld, receiverNormal)) >
                receiverPlaneTolerance) continue;
        if (length(neighborWorld - Unproject(float2(q) + 0.5, z)) >
            min(OccluderRadius * 0.5, 0.18)) continue;
        float depthWeight =
            exp2(-worldDelta / max(OccluderRadius, 0.08));
        float spatialWeight =
            exp2(-1.4 * d2 / max(radius2, 0.25));
        float weight = spatialWeight * depthWeight;

        float neighborShadow = DepthOrShadow.Load(int3(q, 0));
        if (neighborShadow < 0.0)
        {
            blockedWeight += weight * saturate(-neighborShadow);
            total += weight;
            continue;
        }
        weighted += neighborShadow * weight;
        total += weight;
    }

    float centerFloor = lerp(0.78, 0.40,
        saturate(blockedWeight / max(total, 0.001)));
    float shadow = max(weighted / total, center * centerFloor);

    // Reject faint isolated ray noise BEFORE contrast shaping. Then use gamma
    // to make real character shadows darker without increasing Thickness.
    shadow = saturate(
        (shadow - ArtifactReject) /
        max(1.0 - ArtifactReject, 0.001));

    shadow = pow(shadow, ShadowGamma);

    float luminance = dot(original.rgb,
        float3(0.2126, 0.7152, 0.0722));

    // An independently lit receiver retains more of its existing color.
    // KEX light color already weights the separate actor casts above; pixel
    // luminance here supplies a conservative proxy for other room lights.
    float roomLight = saturate(luminance * 3.0);
    float previousResponse = lerp(0.62, 1.0,
        saturate((luminance - 0.04) * 2.2));
    float litResponse = 0.62 * (1.0 - roomLight);
    float receiverResponse = lerp(
        previousResponse, litResponse, ReceiverLightRelief);
    // The light-share model already accounts for other light on the
    // receiver; a brightly lit receiver is lit by the shadowing light itself.
    if (ShadowModel != 0) receiverResponse = 1.0;

    // The game has already laid its fog over this pixel. Only the surface
    // under the fog is shadowed; the fog in front of it keeps its colour,
    // so a shadow fades into the fog with distance as the surface does.
    float darken = shadow * Strength * receiverResponse;
    float3 fogged = 0;
    if (FogZone >= 0)
    {
        float viewDepth = abs(mul(float4(receiverWorld, 1.0), ViewProjection).w);
        float visible = saturate((FogEnd - viewDepth) / max(FogEnd - FogStart, 1.0e-3));
        fogged = min((1.0 - visible) * FogZones[FogZone].rgb, original.rgb);
    }
    return float4(original.rgb - darken * (original.rgb - fogged), original.a);
}
// Room geometry is already in world space.
float4 RoomVS(float4 world : TEXCOORD0) : SV_Position
{
    return mul(world, LightVP[FaceMapIndex]);
}
// Geometry right around the light is its own fixture or the ceiling it is
// set into: leave it out, or it would hide the whole room from the light.
void RoomPS(float4 position : SV_Position)
{
    if (LightViewDepth(position.z) < 0.5) discard;
}
)HLSL" + std::string(R"HLSL(
// Half-resolution trace: spreads the traced values (DepthOrShadow, half
// size, one per 2x2 block, traced at the block's top-left pixel) back to
// every pixel. Each pixel blends its nearest traced pixels by distance, but
// only those on its own surface (close depth, same actor-mask ID), so a
// shadow never bleeds across a character's or a prop's edge. Negative
// values (blocked, no shadow) keep their meaning for FilterPS.
float UpsamplePS(float4 raster : SV_Position) : SV_Target
{
    int2 p = int2(raster.xy);
    int2 full = int2(Size);
    int2 halfSize = (full + 1) / 2;
    float z = SceneDepth.Load(int3(p, 0));
    uint id = EffectiveActorId(p, z);
    int2 h0 = p >> 1;
    float2 f = float2(p & 1) * 0.5;
    const float tolerance = max(DepthSigma * 3.0, 0.00018);
    float lit = 0.0, blocked = 0.0, weight = 0.0;
    float nearest = 0.0, nearestDelta = 1.0e30;
    [unroll] for (int i = 0; i < 4; ++i)
    {
        int2 o = int2(i & 1, i >> 1);
        int2 h = min(h0 + o, halfSize - 1);
        int2 s = min(h * 2, full - 1);
        float v = DepthOrShadow.Load(int3(h, 0));
        float sz = SceneDepth.Load(int3(s, 0));
        float delta = abs(sz - z);
        if (EffectiveActorId(s, sz) != id) delta += 1.0;
        float w = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y);
        if (delta < nearestDelta) { nearestDelta = delta; nearest = v; }
        if (w <= 0.0 || delta > tolerance) continue;
        w *= exp2(-delta / tolerance);
        lit += max(v, 0.0) * w;
        blocked += max(-v, 0.0) * w;
        weight += w;
    }
    // No traced pixel on this surface (a thin edge): the closest one.
    if (weight <= 0.0) return nearest;
    lit /= weight;
    blocked /= weight;
    return lit < 0.001 && blocked > 0.5 ? -blocked : lit;
}
float3 ProjectFromH(float4 h)
{
    return h.xyz / max(abs(h.w), 1.0e-6) * (h.w < 0.0 ? -1.0 : 1.0);
}
bool ShadowTileActive(int2 p, int reachX, int reachY)
{
    int2 maxP = int2(Size) - 1;
    int2 lo = clamp(p - int2(reachX, reachY), int2(0, 0), maxP) >> 4;
    int2 hi = clamp(p + int2(reachX, reachY), int2(0, 0), maxP) >> 4;
    float m = ShadowTile.Load(int3(lo.x, lo.y, 0));
    if (hi.x != lo.x) m = max(m, ShadowTile.Load(int3(hi.x, lo.y, 0)));
    if (hi.y != lo.y) m = max(m, ShadowTile.Load(int3(lo.x, hi.y, 0)));
    if (hi.x != lo.x && hi.y != lo.y) m = max(m, ShadowTile.Load(int3(hi.x, hi.y, 0)));
    return m > 0.0;
}
float3 ReceiverNormalFast(int2 p, float z, float3 receiver,
    float4 hCenter, float4 dHdx, float4 dHdy, float4 dHdz)
{
    float3 tx = 0.0, ty = 0.0;
    float bestX = 1.0e20, bestY = 1.0e20;
    [unroll] for (int axis = 0; axis < 2; ++axis)
    [unroll] for (int signIndex = 0; signIndex < 2; ++signIndex)
    {
        int direction = signIndex == 0 ? -1 : 1;
        int2 q = p + (axis == 0 ? int2(direction, 0) : int2(0, direction));
        if (any(q < 0) || any(q >= int2(Size))) continue;
        float depth = SceneDepth.Load(int3(q, 0));
        if (depth <= 0.000001 || depth >= 0.999999) continue;
        float4 hq = hCenter + (axis == 0 ? float(direction) * dHdx : float(direction) * dHdy) +
            (depth - z) * dHdz;
        float3 tangent = (ProjectFromH(hq) - receiver) * direction;
        float distance2 = dot(tangent, tangent);
        if (axis == 0 && distance2 < bestX) { tx = tangent; bestX = distance2; }
        if (axis == 1 && distance2 < bestY) { ty = tangent; bestY = distance2; }
    }
    float3 normal = cross(tx, ty);
    float magnitude = length(normal);
    if (bestX > OccluderRadius * OccluderRadius ||
        bestY > OccluderRadius * OccluderRadius ||
        magnitude < 1.0e-6) return float3(0.0, 0.0, 0.0);
    normal /= magnitude;
    float3 nearCamera = ProjectFromH(hCenter - z * dHdz);
    return dot(normal, nearCamera - receiver) >= 0.0 ? normal : -normal;
}
// Separable pass 1: coarse-tile early-out, local gap fill, and horizontal
// edge-aware bilateral blur. Outputs (horizShadow, gapFilledCenter, blockedFrac, 0).
float4 FilterHPS(float4 raster : SV_Position) : SV_Target
{
    int2 p = int2(raster.xy);
    float center = DepthOrShadow.Load(int3(p, 0));
    if (center < 0.0) return float4(center, center, 1.0, 0.0);
    const float spread = max(SoftRadius, 0.5);
    const int fillRadius = clamp((int)ceil(GapFillRadius), 0, 2);
    const int reachX = max((int)ceil(2.0 * spread), fillRadius);
    if (!ShadowTileActive(p, reachX, fillRadius)) return float4(0.0, 0.0, 0.0, 0.0);
    if (HasWeapon > 0.5 && WeaponDepth.Load(int3(p, 0)) < 0.999999)
        return float4(0.0, 0.0, 0.0, 0.0);
    float z = SceneDepth.Load(int3(p, 0));
    if (z <= 0.000001 || z >= 0.999999) return float4(0.0, 0.0, 0.0, 0.0);
    uint ownActorId = EffectiveActorId(p, z);
    if (ownActorId == 255u) return float4(0.0, 0.0, 0.0, 0.0);
    if (ownActorId != 0 && !ReceivesOnOwnSurface(ownActorId))
        return float4(0.0, 0.0, 0.0, 0.0);

    float2 centerNdc = float2((float(p.x) + 0.5 - Jitter.x) / Size.x * 2.0 - 1.0,
                              1.0 - (float(p.y) + 0.5 - Jitter.y) / Size.y * 2.0);
    float4 hCenter = mul(float4(centerNdc, z, 1.0), InverseVP);
    float4 dHdx = InverseVP[0] * (2.0 / Size.x);
    float4 dHdy = InverseVP[1] * (-2.0 / Size.y);
    float4 dHdz = InverseVP[2];
    float3 receiverWorld = ProjectFromH(hCenter);
    float3 receiverNormal = ReceiverNormalFast(p, z, receiverWorld,
        hCenter, dHdx, dHdy, dHdz);
    bool receiverPlaneValid = dot(receiverNormal, receiverNormal) > 0.5;
    if (ownActorId != 0 && ActorNormal.Load(int3(p, 0)).a > 0.5)
        receiverPlaneValid = false;
    float receiverPlaneTolerance = max(0.015, min(OccluderRadius * 0.12, 0.05));
    float sameLayerLimit = min(OccluderRadius * 0.5, 0.18);
    float gapDepthLimit = max(DepthSigma * 3.0, 0.00018);

    if (fillRadius > 0 && GapFillStrength > 0.0)
    {
        float fillSum = 0.0;
        float fillMax = center;
        float fillCount = 0.0;
        bool blockedNeighbor = false;
        [loop] for (int fy = -fillRadius; fy <= fillRadius; ++fy)
        [loop] for (int fx = -fillRadius; fx <= fillRadius; ++fx)
        {
            if (fx == 0 && fy == 0) continue;
            int2 fq = p + int2(fx, fy);
            if (any(fq < int2(0, 0)) || any(fq >= int2(Size))) continue;
            float fillZ = SceneDepth.Load(int3(fq, 0));
            if (fillZ <= 0.000001 || fillZ >= 0.999999) continue;
            if (abs(fillZ - z) > gapDepthLimit) continue;
            float4 hSame = hCenter + float(fx) * dHdx + float(fy) * dHdy;
            float3 fillWorld = ProjectFromH(hSame + (fillZ - z) * dHdz);
            if (length(fillWorld - receiverWorld) > OccluderRadius) continue;
            if (receiverPlaneValid &&
                abs(dot(fillWorld - receiverWorld, receiverNormal)) >
                    receiverPlaneTolerance) continue;
            if (length(fillWorld - ProjectFromH(hSame)) > sameLayerLimit) continue;
            if (HasWeapon > 0.5 && WeaponDepth.Load(int3(fq, 0)) < 0.999999) continue;
            if (EffectiveActorId(fq, fillZ) != ownActorId) continue;
            float s = DepthOrShadow.Load(int3(fq, 0));
            if (s < 0.0) { blockedNeighbor = true; continue; }
            if (s > max(ArtifactReject, 0.06))
            {
                fillSum += s;
                fillMax = max(fillMax, s);
                fillCount += 1.0;
            }
        }
        if (!blockedNeighbor && fillCount >= 2.0)
        {
            float consensus = max(fillSum / fillCount, fillMax * 0.82);
            center = lerp(center, consensus, GapFillStrength);
        }
    }

    float weighted = center;
    float total = 1.0;
    float blockedWeight = 0.0;
    const float radius = max(FilterRadius, 0.5);
    const float radius2 = radius * radius;
    int2 maxP = int2(Size) - 1;
    [unroll] for (int x = -2; x <= 2; ++x)
    {
        if (x == 0) continue;
        float d2 = float(x * x);
        if (d2 > radius2 + 0.25) continue;
        int2 q = clamp(p + int2(int(round(float(x) * spread)), 0), int2(0, 0), maxP);
        float neighborZ = SceneDepth.Load(int3(q, 0));
        if (neighborZ <= 0.000001 || neighborZ >= 0.999999) continue;
        if (HasWeapon > 0.5 && WeaponDepth.Load(int3(q, 0)) < 0.999999) continue;
        if (EffectiveActorId(q, neighborZ) != ownActorId) continue;
        if (abs(neighborZ - z) > DepthSigma * 3.0) continue;
        float4 hSame = hCenter + float(q.x - p.x) * dHdx;
        float3 neighborWorld = ProjectFromH(hSame + (neighborZ - z) * dHdz);
        float worldDelta = length(neighborWorld - receiverWorld);
        if (worldDelta > OccluderRadius) continue;
        if (receiverPlaneValid &&
            abs(dot(neighborWorld - receiverWorld, receiverNormal)) >
                receiverPlaneTolerance) continue;
        if (length(neighborWorld - ProjectFromH(hSame)) > sameLayerLimit) continue;
        float depthWeight = exp2(-worldDelta / max(OccluderRadius, 0.08));
        float spatialWeight = exp2(-1.4 * d2 / max(radius2, 0.25));
        float weight = spatialWeight * depthWeight;
        float neighborShadow = DepthOrShadow.Load(int3(q, 0));
        if (neighborShadow < 0.0)
        {
            blockedWeight += weight * saturate(-neighborShadow);
            total += weight;
            continue;
        }
        weighted += neighborShadow * weight;
        total += weight;
    }
    return float4(weighted / total, center,
        saturate(blockedWeight / max(total, 0.001)), 0.0);
}
// Separable pass 2: coarse-tile early-out, vertical edge-aware bilateral blur,
// gamma/contrast shaping, and fog-aware shadow composite.
float4 FilterVPS(float4 raster : SV_Position) : SV_Target
{
    int2 p = int2(raster.xy);
    float4 original = Color.Load(int3(p, 0));
    const float spread = max(SoftRadius, 0.5);
    const int reach = max((int)ceil(2.0 * spread), 2);
    if (!ShadowTileActive(p, reach, reach)) return original;
    float4 hVal = ShadowTemp.Load(int3(p, 0));
    if (hVal.y < 0.0) return original;
    if (HasWeapon > 0.5 && WeaponDepth.Load(int3(p, 0)) < 0.999999)
        return original;
    float z = SceneDepth.Load(int3(p, 0));
    if (z <= 0.000001 || z >= 0.999999) return original;
    uint ownActorId = EffectiveActorId(p, z);
    if (ownActorId == 255u) return original;
    if (ownActorId != 0 && !ReceivesOnOwnSurface(ownActorId)) return original;

    float2 centerNdc = float2((float(p.x) + 0.5 - Jitter.x) / Size.x * 2.0 - 1.0,
                              1.0 - (float(p.y) + 0.5 - Jitter.y) / Size.y * 2.0);
    float4 hCenter = mul(float4(centerNdc, z, 1.0), InverseVP);
    float4 dHdx = InverseVP[0] * (2.0 / Size.x);
    float4 dHdy = InverseVP[1] * (-2.0 / Size.y);
    float4 dHdz = InverseVP[2];
    float3 receiverWorld = ProjectFromH(hCenter);
    float3 receiverNormal = ReceiverNormalFast(p, z, receiverWorld,
        hCenter, dHdx, dHdy, dHdz);
    bool receiverPlaneValid = dot(receiverNormal, receiverNormal) > 0.5;
    if (ownActorId != 0 && ActorNormal.Load(int3(p, 0)).a > 0.5)
        receiverPlaneValid = false;
    float receiverPlaneTolerance = max(0.015, min(OccluderRadius * 0.12, 0.05));
    float sameLayerLimit = min(OccluderRadius * 0.5, 0.18);

    float weighted = hVal.x;
    float total = 1.0;
    float blockedWeight = hVal.z;
    const float radius = max(FilterRadius, 0.5);
    const float radius2 = radius * radius;
    int2 maxP = int2(Size) - 1;
    [unroll] for (int y = -2; y <= 2; ++y)
    {
        if (y == 0) continue;
        float d2 = float(y * y);
        if (d2 > radius2 + 0.25) continue;
        int2 q = clamp(p + int2(0, int(round(float(y) * spread))), int2(0, 0), maxP);
        float neighborZ = SceneDepth.Load(int3(q, 0));
        if (neighborZ <= 0.000001 || neighborZ >= 0.999999) continue;
        if (HasWeapon > 0.5 && WeaponDepth.Load(int3(q, 0)) < 0.999999) continue;
        if (EffectiveActorId(q, neighborZ) != ownActorId) continue;
        if (abs(neighborZ - z) > DepthSigma * 3.0) continue;
        float4 hSame = hCenter + float(q.y - p.y) * dHdy;
        float3 neighborWorld = ProjectFromH(hSame + (neighborZ - z) * dHdz);
        float worldDelta = length(neighborWorld - receiverWorld);
        if (worldDelta > OccluderRadius) continue;
        if (receiverPlaneValid &&
            abs(dot(neighborWorld - receiverWorld, receiverNormal)) >
                receiverPlaneTolerance) continue;
        if (length(neighborWorld - ProjectFromH(hSame)) > sameLayerLimit) continue;
        float depthWeight = exp2(-worldDelta / max(OccluderRadius, 0.08));
        float spatialWeight = exp2(-1.4 * d2 / max(radius2, 0.25));
        float weight = spatialWeight * depthWeight;
        float4 hN = ShadowTemp.Load(int3(q, 0));
        if (hN.y < 0.0)
        {
            blockedWeight += weight * saturate(-hN.y);
            total += weight;
            continue;
        }
        weighted += hN.x * weight;
        blockedWeight += weight * hN.z;
        total += weight;
    }

    float centerFloor = lerp(0.78, 0.40,
        saturate(blockedWeight / max(total, 0.001)));
    float shadow = max(weighted / total, hVal.y * centerFloor);
    shadow = saturate(
        (shadow - ArtifactReject) /
        max(1.0 - ArtifactReject, 0.001));
    shadow = pow(shadow, ShadowGamma);

    float luminance = dot(original.rgb, float3(0.2126, 0.7152, 0.0722));
    float roomLight = saturate(luminance * 3.0);
    float previousResponse = lerp(0.62, 1.0,
        saturate((luminance - 0.04) * 2.2));
    float litResponse = 0.62 * (1.0 - roomLight);
    float receiverResponse = lerp(
        previousResponse, litResponse, ReceiverLightRelief);
    if (ShadowModel != 0) receiverResponse = 1.0;

    float darken = shadow * Strength * receiverResponse;
    float3 fogged = 0;
    if (FogZone >= 0)
    {
        float viewDepth = abs(mul(float4(receiverWorld, 1.0), ViewProjection).w);
        float visible = saturate((FogEnd - viewDepth) / max(FogEnd - FogStart, 1.0e-3));
        fogged = min((1.0 - visible) * FogZones[FogZone].rgb, original.rgb);
    }
    return float4(original.rgb - darken * (original.rgb - fogged), original.a);
}
)HLSL");
        // Ten entry points, each compiled on its own thread and kept on
        // disk: the shadow trace alone took over half a minute to compile,
        // and nothing cast a shadow until it was done, at every game start.
        struct Job { const char* source; const char* entry; const char* target;
            ID3DBlob** out; std::string error; bool ok = false; };
        Job jobs[] = {
            { maskSource, "PS", "ps_5_0", &shaders.m },
            { compositeSource.c_str(), "VS", "vs_5_0", &shaders.v },
            { compositeSource.c_str(), "TracePS", "ps_5_0", &shaders.p },
            { compositeSource.c_str(), "FilterPS", "ps_5_0", &shaders.f },
            { captureSource, "GS", "gs_5_0", &shaders.g },
            { compositeSource.c_str(), "LightVS", "vs_5_0", &shaders.lv },
            { tileSource, "TileCS", "cs_5_0", &shaders.t },
            { compositeSource.c_str(), "RoomVS", "vs_5_0", &shaders.rv },
            { compositeSource.c_str(), "RoomPS", "ps_5_0", &shaders.rp },
            { roomConvertSource, "RoomConvertCS", "cs_5_0", &shaders.rc },
            // Optional: without them alpha-tested casters stay solid and
            // glowing surfaces receive shadows, as before.
            { alphaSource, "CaptureAlphaGS", "gs_5_0", &shaders.ag },
            { alphaSource, "LightAlphaVS", "vs_5_0", &shaders.av },
            { alphaSource, "LightAlphaPS", "ps_5_0", &shaders.ap },
            { glowSource, "GlowPS", "ps_5_0", &shaders.gp },
            // Optional: without it the trace runs at full resolution.
            { compositeSource.c_str(), "UpsamplePS", "ps_5_0", &shaders.up },
            // Optional: without it characters use depth-rebuilt normals.
            { maskSource, "NormalPS", "ps_5_0", &shaders.mn },
            // Optional: coarse shadow tile early-out + separable H/V bilateral filter.
            { shadowTileSource, "ShadowTileCS", "cs_5_0", &shaders.st },
            { compositeSource.c_str(), "FilterHPS", "ps_5_0", &shaders.fh },
            { compositeSource.c_str(), "FilterVPS", "ps_5_0", &shaders.fv } };
        const size_t requiredJobs = 10;
        std::vector<std::thread> workers;
        for (Job& job : jobs)
            workers.emplace_back([&job]() {
                job.ok = CompileCached(job.source, job.entry, job.target,
                    job.out, &job.error); });
        for (auto& worker : workers) worker.join();
        for (size_t i = 0; i < requiredJobs; ++i)
            if (!jobs[i].ok)
            { error_ = std::string(jobs[i].entry) + ": " + jobs[i].error; return false; }
        for (size_t i = requiredJobs; i < sizeof(jobs) / sizeof(jobs[0]); ++i)
            if (!jobs[i].ok)
                shaders.error += std::string(jobs[i].entry) + ": " + jobs[i].error + " ";
        return true;
    }
    static uint64_t ShaderKey(const char* source, const char* entry,
        const char* target)
    {
        uint64_t hash = 1469598103934665603ull;
        const auto mix = [&](const char* text) {
            for (const char* q = text; *q; ++q)
            { hash ^= static_cast<unsigned char>(*q); hash *= 1099511628211ull; }
            hash ^= 0xffu; hash *= 1099511628211ull;
        };
        mix("SS2 actor shadows v1 strict"); mix(source); mix(entry); mix(target);
        return hash;
    }
    // Thread-safe: one compile per worker thread. Reads the bytecode from
    // the disk cache when its source is unchanged, else compiles and saves it.
    static bool CompileCached(const char* source, const char* entry,
        const char* target, ID3DBlob** code, std::string* error)
    {
        *code = nullptr;
        static HMODULE module = LoadLibraryW(L"d3dcompiler_47.dll");
        if (!module) { *error = "d3dcompiler_47.dll missing"; return false; }
        using Fn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR,
            const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR,
            UINT, UINT, ID3DBlob**, ID3DBlob**);
        using BlobFn = HRESULT(WINAPI*)(SIZE_T, ID3DBlob**);
        const Fn compile = reinterpret_cast<Fn>(
            GetProcAddress(module, "D3DCompile"));
        const BlobFn createBlob = reinterpret_cast<BlobFn>(
            GetProcAddress(module, "D3DCreateBlob"));
        std::wstring path;
        if (!ShaderCacheFolder().empty())
        {
            wchar_t name[48]{};
            swprintf_s(name, _countof(name), L"\\actor_%016llx.dxbc",
                static_cast<unsigned long long>(ShaderKey(source, entry, target)));
            path = ShaderCacheFolder() + name;
            FILE* file = nullptr;
            if (createBlob && _wfopen_s(&file, path.c_str(), L"rb") == 0 && file)
            {
                std::fseek(file, 0, SEEK_END);
                const long size = std::ftell(file);
                std::fseek(file, 0, SEEK_SET);
                ID3DBlob* blob = nullptr;
                if (size > 32 && size < 16 * 1024 * 1024 &&
                    SUCCEEDED(createBlob(static_cast<SIZE_T>(size), &blob)) &&
                    blob && std::fread(blob->GetBufferPointer(), 1,
                        static_cast<size_t>(size), file) ==
                        static_cast<size_t>(size) &&
                    std::memcmp(blob->GetBufferPointer(), "DXBC", 4) == 0 &&
                    // The container's own size field must match the file: a
                    // file cut short (the game closed while writing it) is
                    // compiled again rather than used.
                    *reinterpret_cast<const uint32_t*>(
                        static_cast<const char*>(blob->GetBufferPointer()) + 24) ==
                        static_cast<uint32_t>(size))
                { *code = blob; blob = nullptr; }
                Drop(blob);
                std::fclose(file);
                if (*code) return true;
            }
        }
        ID3DBlob* errors = nullptr;
        const HRESULT hr = compile ? compile(source, std::strlen(source),
            "MutantScreenShadows", nullptr, nullptr, entry, target,
            D3DCOMPILE_ENABLE_STRICTNESS, 0, code, &errors) : E_FAIL;
        if (FAILED(hr) || !*code)
        {
            *error = errors ? std::string(static_cast<const char*>(
                errors->GetBufferPointer()), errors->GetBufferSize())
                : "D3DCompile export missing";
            Drop(errors);
            Drop(*code);
            return false;
        }
        Drop(errors);
        if (!path.empty())
        {
            // Written under a temporary name and renamed, so a game closed
            // mid-write never leaves a truncated file behind.
            const std::wstring temp = path + L".tmp";
            FILE* file = nullptr;
            if (_wfopen_s(&file, temp.c_str(), L"wb") == 0 && file)
            {
                const size_t size = (*code)->GetBufferSize();
                const bool written = std::fwrite((*code)->GetBufferPointer(),
                    1, size, file) == size;
                std::fclose(file);
                if (!written || !MoveFileExW(temp.c_str(), path.c_str(),
                        MOVEFILE_REPLACE_EXISTING))
                    DeleteFileW(temp.c_str());
            }
        }
        return true;
    }
    // Alpha-tested casters and the glow mask. Any failure leaves that
    // feature off and the rest of the shadows working.
    void CreateOptionalPipeline(CompiledShaders& shaders)
    {
        if (shaders.ag && shaders.av && shaders.ap)
        {
            D3D11_SO_DECLARATION_ENTRY so[2]{};
            so[0].Stream = 0; so[0].SemanticName = "TEXCOORD";
            so[0].SemanticIndex = 0; so[0].StartComponent = 0;
            so[0].ComponentCount = 4; so[0].OutputSlot = 0;
            so[1].Stream = 0; so[1].SemanticName = "TEXCOORD";
            so[1].SemanticIndex = 1; so[1].StartComponent = 0;
            so[1].ComponentCount = 2; so[1].OutputSlot = 1;
            UINT strides[2] = { sizeof(float) * 4, sizeof(float) * 2 };
            HRESULT hr = device_->CreateGeometryShaderWithStreamOutput(
                shaders.ag->GetBufferPointer(), shaders.ag->GetBufferSize(),
                so, 2, strides, 2, D3D11_SO_NO_RASTERIZED_STREAM, nullptr,
                &captureAlphaGS_);
            if (SUCCEEDED(hr)) hr = device_->CreateVertexShader(
                shaders.av->GetBufferPointer(), shaders.av->GetBufferSize(),
                nullptr, &lightAlphaVS_);
            if (SUCCEEDED(hr)) hr = device_->CreatePixelShader(
                shaders.ap->GetBufferPointer(), shaders.ap->GetBufferSize(),
                nullptr, &lightAlphaPS_);
            if (SUCCEEDED(hr))
            {
                D3D11_INPUT_ELEMENT_DESC elements[2]{};
                elements[0].SemanticName = "TEXCOORD";
                elements[0].SemanticIndex = 0;
                elements[0].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
                elements[0].InputSlot = 0;
                elements[0].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
                elements[1].SemanticName = "TEXCOORD";
                elements[1].SemanticIndex = 1;
                elements[1].Format = DXGI_FORMAT_R32G32_FLOAT;
                elements[1].InputSlot = 1;
                elements[1].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
                hr = device_->CreateInputLayout(elements, 2,
                    shaders.av->GetBufferPointer(), shaders.av->GetBufferSize(),
                    &lightAlphaLayout_);
            }
            if (SUCCEEDED(hr))
            {
                D3D11_BUFFER_DESC cb{};
                cb.ByteWidth = sizeof(AlphaConstants);
                cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
                cb.Usage = D3D11_USAGE_DYNAMIC;
                cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                hr = device_->CreateBuffer(&cb, nullptr, &alphaCB_);
            }
            if (FAILED(hr))
            {
                Drop(captureAlphaGS_); Drop(lightAlphaVS_); Drop(lightAlphaPS_);
                Drop(lightAlphaLayout_); Drop(alphaCB_);
            }
        }
        if (shaders.gp)
        {
            HRESULT hr = device_->CreatePixelShader(shaders.gp->GetBufferPointer(),
                shaders.gp->GetBufferSize(), nullptr, &glowPS_);
            if (SUCCEEDED(hr))
            {
                D3D11_BUFFER_DESC cb{};
                cb.ByteWidth = 16;
                cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
                cb.Usage = D3D11_USAGE_DYNAMIC;
                cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                hr = device_->CreateBuffer(&cb, nullptr, &glowCB_);
            }
            if (FAILED(hr)) { Drop(glowPS_); Drop(glowCB_); }
            glowCBValue_ = -1.0f;
        }
        if (shaders.up && FAILED(device_->CreatePixelShader(
                shaders.up->GetBufferPointer(), shaders.up->GetBufferSize(),
                nullptr, &upsamplePS_)))
            Drop(upsamplePS_);
        if (shaders.mn && FAILED(device_->CreatePixelShader(
                shaders.mn->GetBufferPointer(), shaders.mn->GetBufferSize(),
                nullptr, &maskNormalPS_)))
            Drop(maskNormalPS_);
        if (shaders.st && FAILED(device_->CreateComputeShader(
                shaders.st->GetBufferPointer(), shaders.st->GetBufferSize(),
                nullptr, &shadowTileCS_)))
            Drop(shadowTileCS_);
        if (shaders.fh && FAILED(device_->CreatePixelShader(
                shaders.fh->GetBufferPointer(), shaders.fh->GetBufferSize(),
                nullptr, &filterHPS_)))
            Drop(filterHPS_);
        if (shaders.fv && FAILED(device_->CreatePixelShader(
                shaders.fv->GetBufferPointer(), shaders.fv->GetBufferSize(),
                nullptr, &filterVPS_)))
            Drop(filterVPS_);
    }
    bool CreatePipeline()
    {
        auto& shaders = Precompiled();
        if (shaders.state.load() != 2)
        { error_ = "Actor shader bytecode unavailable"; return false; }
        ID3DBlob *m = shaders.m, *v = shaders.v,
            *p = shaders.p, *f = shaders.f, *g = shaders.g, *lv = shaders.lv;
        HRESULT hr = S_OK;
        hr = device_->CreatePixelShader(m->GetBufferPointer(),
            m->GetBufferSize(), nullptr, &maskPS_);
        if (SUCCEEDED(hr)) hr = device_->CreateVertexShader(v->GetBufferPointer(),
            v->GetBufferSize(), nullptr, &fullVS_);
        if (SUCCEEDED(hr)) hr = device_->CreatePixelShader(p->GetBufferPointer(),
            p->GetBufferSize(), nullptr, &tracePS_);
        if (SUCCEEDED(hr)) hr = device_->CreatePixelShader(f->GetBufferPointer(),
            f->GetBufferSize(), nullptr, &filterPS_);
        if (SUCCEEDED(hr))
        {
            D3D11_SO_DECLARATION_ENTRY so{};
            so.Stream = 0; so.SemanticName = "TEXCOORD";
            so.SemanticIndex = 0; so.StartComponent = 0;
            so.ComponentCount = 4; so.OutputSlot = 0;
            UINT stride = sizeof(float) * 4;
            hr = device_->CreateGeometryShaderWithStreamOutput(
                g->GetBufferPointer(), g->GetBufferSize(), &so, 1,
                &stride, 1, D3D11_SO_NO_RASTERIZED_STREAM,
                nullptr, &captureGS_);
        }
        if (SUCCEEDED(hr)) hr = device_->CreateVertexShader(
            lv->GetBufferPointer(), lv->GetBufferSize(), nullptr, &lightVS_);
        if (SUCCEEDED(hr)) hr = device_->CreateComputeShader(
            shaders.t->GetBufferPointer(), shaders.t->GetBufferSize(),
            nullptr, &tileCS_);
        if (SUCCEEDED(hr)) hr = device_->CreateVertexShader(
            shaders.rv->GetBufferPointer(), shaders.rv->GetBufferSize(),
            nullptr, &roomVS_);
        if (SUCCEEDED(hr)) hr = device_->CreatePixelShader(
            shaders.rp->GetBufferPointer(), shaders.rp->GetBufferSize(),
            nullptr, &roomPS_);
        if (SUCCEEDED(hr)) hr = device_->CreateComputeShader(
            shaders.rc->GetBufferPointer(), shaders.rc->GetBufferSize(),
            nullptr, &roomConvertCS_);
        if (SUCCEEDED(hr))
        {
            D3D11_BUFFER_DESC cb{};
            cb.ByteWidth = sizeof(RoomConvertConstants);
            cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cb.Usage = D3D11_USAGE_DYNAMIC;
            cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            hr = device_->CreateBuffer(&cb, nullptr, &roomConvertCB_);
        }
        if (SUCCEEDED(hr))
        {
            D3D11_INPUT_ELEMENT_DESC element{};
            element.SemanticName = "TEXCOORD";
            element.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            element.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            hr = device_->CreateInputLayout(&element, 1,
                lv->GetBufferPointer(), lv->GetBufferSize(), &lightLayout_);
        }
        if (SUCCEEDED(hr)) CreateOptionalPipeline(shaders);
        D3D11_DEPTH_STENCIL_DESC depth{};
        depth.DepthEnable = TRUE;
        depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        depth.DepthFunc = D3D11_COMPARISON_EQUAL;
        if (SUCCEEDED(hr)) hr = device_->CreateDepthStencilState(
            &depth, &equalDepth_);
        depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        depth.DepthFunc = D3D11_COMPARISON_LESS;
        if (SUCCEEDED(hr)) hr = device_->CreateDepthStencilState(
            &depth, &lightDSVState_);
        depth.DepthEnable = FALSE;
        if (SUCCEEDED(hr)) hr = device_->CreateDepthStencilState(
            &depth, &depthOff_);
        D3D11_RASTERIZER_DESC raster{};
        raster.FillMode = D3D11_FILL_SOLID;
        raster.CullMode = D3D11_CULL_NONE;
        raster.DepthClipEnable = TRUE;
        if (SUCCEEDED(hr)) hr = device_->CreateRasterizerState(
            &raster, &noCull_);
        raster.DepthBias = 0;
        if (SUCCEEDED(hr)) hr = device_->CreateRasterizerState(
            &raster, &lightRaster_);
        D3D11_BLEND_DESC blend{};
        blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (SUCCEEDED(hr)) hr = device_->CreateBlendState(&blend, &opaqueBlend_);
        D3D11_BUFFER_DESC buffer{};
        buffer.ByteWidth = sizeof(ShadowConstants);
        buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        buffer.Usage = D3D11_USAGE_DYNAMIC;
        buffer.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (SUCCEEDED(hr)) hr = device_->CreateBuffer(
            &buffer, nullptr, &constantBuffer_);
        buffer.ByteWidth = sizeof(FaceConstants);
        if (SUCCEEDED(hr)) hr = device_->CreateBuffer(
            &buffer, nullptr, &faceBuffer_);
        D3D11_BUFFER_DESC actorBuffer{};
        actorBuffer.ByteWidth = sizeof(ActorIdConstants);
        actorBuffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        actorBuffer.Usage = D3D11_USAGE_DYNAMIC;
        actorBuffer.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (SUCCEEDED(hr)) hr = device_->CreateBuffer(
            &actorBuffer, nullptr, &actorIdBuffer_);
        if (SUCCEEDED(hr)) hr = device_->CreateDeferredContext(0, &deferred_);
        if (FAILED(hr))
        { error_ = "Mutant shadow pipeline creation failed"; return false; }
        return true;
    }

    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* deferred_ = nullptr;
    ID3D11Texture2D *actorId_ = nullptr,
        *actorIdDepth_ = nullptr,
        *shadow_ = nullptr, *output_ = nullptr;
    ID3D11Texture2D* actorNormal_ = nullptr;
    ID3D11RenderTargetView* actorNormalRTV_ = nullptr;
    ID3D11ShaderResourceView* actorNormalSRV_ = nullptr;
    ID3D11PixelShader* maskNormalPS_ = nullptr;
    bool smoothNormals_ = true;
    uint64_t normalMarks_ = 0;
    ID3D11RenderTargetView *actorIdRTV_ = nullptr,
        *actorIdDepthRTV_ = nullptr,
        *shadowRTV_ = nullptr, *outputRTV_ = nullptr;
    ID3D11ShaderResourceView *actorIdSRV_ = nullptr,
        *actorIdDepthSRV_ = nullptr,
        *shadowSRV_ = nullptr;
    ID3D11Texture2D* lightTexture_ = nullptr;
    UINT lightCapacity_ = 0;
    UINT mapResolution_ = kDefaultMapResolution;
    UINT allocatedMapResolution_ = 0;
    UINT64 pipelineInitMs_ = 0, pipelineDeviceInitMs_ = 0,
        screenResourcesInitMs_ = 0, lightMapInitMs_ = 0;
    ID3D11ShaderResourceView* lightSRV_ = nullptr;
    ID3D11DepthStencilView* lightDSV_[kMaxLights * kFaces]{};
    static constexpr UINT kTile = 16;
    // ---- Volumetric light exports and room cubes ----
    static constexpr UINT kVolumeLights = 8;
    uint64_t exportFrame_ = UINT64_MAX;
    UINT exportCount_ = 0;
    bool exportValid_[kMaxLights]{};
    float exportPositions_[kMaxLights][4]{};
    ID3D11Texture2D* volumeTexture_ = nullptr;
    ID3D11ShaderResourceView* volumeSRV_ = nullptr;
    ID3D11DepthStencilView* volumeDSV_[kVolumeLights * kFaces]{};
    ID3D11Buffer* volumeCB_ = nullptr;
    UINT volumeResolution_ = 0, volumeRendered_ = 0;
    uint64_t volumeStamp_[kVolumeLights]{};
    UINT volumeReadyMask_ = 0;
    static constexpr UINT kRoomRedrawsPerFrame = 3;
    float volumeLight_[kVolumeLights][3]{};
    bool volumeDirty_[kVolumeLights]{};
    float volumeCullRadius_ = 32.0f;
    bool EnsureVolumeMaps(UINT resolution)
    {
        if (!device_) return false;
        if (!volumeCB_)
        {
            D3D11_BUFFER_DESC cb{};
            cb.ByteWidth = sizeof(ShadowConstants);
            cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cb.Usage = D3D11_USAGE_DYNAMIC;
            cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(device_->CreateBuffer(&cb, nullptr, &volumeCB_))) return false;
        }
        if (volumeTexture_ && volumeResolution_ == resolution) return true;
        ReleaseVolumeMaps();
        D3D11_TEXTURE2D_DESC map{};
        map.Width = map.Height = resolution;
        map.MipLevels = 1; map.ArraySize = kVolumeLights * kFaces;
        map.Format = DXGI_FORMAT_R32_TYPELESS;
        map.SampleDesc.Count = 1;
        map.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        HRESULT hr = device_->CreateTexture2D(&map, nullptr, &volumeTexture_);
        D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R32_FLOAT;
        srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        srv.Texture2DArray.MipLevels = 1;
        srv.Texture2DArray.ArraySize = kVolumeLights * kFaces;
        if (SUCCEEDED(hr)) hr = device_->CreateShaderResourceView(volumeTexture_,
            &srv, &volumeSRV_);
        for (UINT i = 0; i < kVolumeLights * kFaces && SUCCEEDED(hr); ++i)
        {
            D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
            dsv.Format = DXGI_FORMAT_D32_FLOAT;
            dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
            dsv.Texture2DArray.FirstArraySlice = i;
            dsv.Texture2DArray.ArraySize = 1;
            hr = device_->CreateDepthStencilView(volumeTexture_, &dsv,
                &volumeDSV_[i]);
        }
        if (FAILED(hr)) { ReleaseVolumeMaps(); return false; }
        volumeResolution_ = resolution;
        return true;
    }
    void ReleaseVolumeMaps()
    {
        for (auto& view : volumeDSV_) Drop(view);
        Drop(volumeSRV_); Drop(volumeTexture_);
        volumeResolution_ = 0;
        std::memset(volumeStamp_, 0, sizeof(volumeStamp_));
    }
    // ---- Light-space room occlusion ----
    static constexpr UINT kRoomMaxVertices = 3000000;
    static constexpr UINT kRoomPending = 64;
    static constexpr UINT kRoomMaxCaptureIndices = 300000;
    RoomPending roomPending_[kRoomPending]{};
    std::unordered_map<uint64_t, unsigned char> roomKeys_; // 1 taken, 2 failed
    bool roomEnabled_ = true;
    UINT roomResolution_ = 512, allocatedRoomResolution_ = 0, roomCapacity_ = 0;
    float roomBias_ = 0.3f;
    UINT roomCaptureBudget_ = 32, roomCapturesNow_ = 0, roomIndicesNow_ = 0;
    static constexpr UINT kRoomIndicesPerFrame = 120000;
    uint64_t roomBudgetFrame_ = UINT64_MAX;
    UINT roomVertices_ = 0, roomBatches_ = 0, roomFailed_ = 0, roomFull_ = 0;
    uint64_t roomGeneration_ = 0;
    uint64_t roomPositionStamp_[kMaxLights]{};
    float roomSlotLight_[kMaxLights][3]{};
    bool roomDirty_[kMaxLights]{};
    float roomCullRadius_ = 64.0f;
    static constexpr UINT kRoomMaxBounds = 65536;
    static constexpr UINT kRoomBoundsBytes = 24;
    std::vector<RoomBatch> roomBatchList_;
    ID3D11Buffer* roomBounds_ = nullptr;
    ID3D11UnorderedAccessView* roomBoundsUAV_ = nullptr;
    BoundsReadback roomReadback_[4]{};
    UINT roomBoundsRequested_ = 0;
    uint64_t roomEpoch_ = 0;
    bool roomBoundsClear_ = true;
    UINT roomSlotsRendered_ = 0, roomReadyMask_ = 0;
    float roomLastCamera_[3]{};
    bool roomHaveCamera_ = false;
    ID3D11Buffer* roomWorld_ = nullptr;
    ID3D11UnorderedAccessView* roomWorldUAV_ = nullptr;
    ID3D11Buffer* roomScratch_ = nullptr;
    ID3D11ShaderResourceView* roomScratchSRV_ = nullptr;
    ID3D11Texture2D* roomTexture_ = nullptr;
    // Holds room cubes while they move between slots (see Composite).
    ID3D11Texture2D* roomCubeSpare_ = nullptr;
    ID3D11ShaderResourceView* roomSRV_ = nullptr;
    ID3D11DepthStencilView* roomDSV_[kMaxLights * kFaces]{};
    ID3D11VertexShader* roomVS_ = nullptr;
    ID3D11PixelShader* roomPS_ = nullptr;
    ID3D11ComputeShader* roomConvertCS_ = nullptr;
    ID3D11Buffer* roomConvertCB_ = nullptr;
    ID3D11Texture2D* tileTexture_ = nullptr;
    ID3D11ShaderResourceView* tileSRV_ = nullptr;
    ID3D11UnorderedAccessView* tileUAV_ = nullptr;
    ID3D11ComputeShader* tileCS_ = nullptr;
    ID3D11GeometryShader* captureGS_ = nullptr;
    // Alpha-tested casters (CaptureAlphaGS, LightAlphaVS/PS) and the glow
    // mask (GlowPS); null when those shaders are unavailable.
    ID3D11GeometryShader* captureAlphaGS_ = nullptr;
    ID3D11VertexShader* lightAlphaVS_ = nullptr;
    ID3D11PixelShader* lightAlphaPS_ = nullptr;
    ID3D11InputLayout* lightAlphaLayout_ = nullptr;
    ID3D11Buffer* alphaCB_ = nullptr;
    ID3D11PixelShader* glowPS_ = nullptr;
    // Half-resolution trace target and the pass that spreads it back out.
    ID3D11PixelShader* upsamplePS_ = nullptr;
    ID3D11Texture2D* trace_ = nullptr;
    ID3D11RenderTargetView* traceRTV_ = nullptr;
    ID3D11ShaderResourceView* traceSRV_ = nullptr;
    UINT traceWidth_ = 0, traceHeight_ = 0;
    // Coarse 16x16 shadow tile mask and separable H/V bilateral filter.
    ID3D11ComputeShader* shadowTileCS_ = nullptr;
    ID3D11PixelShader* filterHPS_ = nullptr;
    ID3D11PixelShader* filterVPS_ = nullptr;
    ID3D11Texture2D* shadowTile_ = nullptr;
    ID3D11ShaderResourceView* shadowTileSRV_ = nullptr;
    ID3D11UnorderedAccessView* shadowTileUAV_ = nullptr;
    UINT shadowTileWidth_ = 0, shadowTileHeight_ = 0;
    ID3D11Texture2D* shadowTemp_ = nullptr;
    ID3D11RenderTargetView* shadowTempRTV_ = nullptr;
    ID3D11ShaderResourceView* shadowTempSRV_ = nullptr;
    bool halfResTrace_ = true;
    // The game's fog (SetFog); fogZones_ is not held.
    bool fogOn_ = false;
    float fogStart_ = 0.0f, fogEnd_ = 0.0f;
    int fogZone_ = -1;
    ID3D11ShaderResourceView* fogZones_ = nullptr;
    ID3D11Buffer* glowCB_ = nullptr;
    float glowCBValue_ = -1.0f;
    float drawAlphaRef_ = 0.0f;
    float drawOrigin_[3]{};
    bool drawOriginValid_ = false;
    bool glowMask_ = true;
    float glowThreshold_ = 0.5f;
    uint64_t glowMarks_ = 0, alphaCasters_ = 0;
    // A map slot whose lamp and casters are unchanged since it was drawn
    // keeps last frame's six faces (props only; characters always redraw).
    uint64_t slotSignature_[kMaxLights]{};
    bool slotSignatureValid_[kMaxLights]{};
    uint64_t slotsReused_ = 0, slotsDrawn_ = 0;
    ID3D11VertexShader* lightVS_ = nullptr;
    ID3D11InputLayout* lightLayout_ = nullptr;
    ID3D11DepthStencilState* lightDSVState_ = nullptr;
    ID3D11RasterizerState* lightRaster_ = nullptr;
    GeometryBatch geometry_[kMaxBatches]{};
    // Motion-only captures (CaptureMotionOnly); never drawn into shadows.
    static constexpr UINT kMaxMotionBatches = 16;
    GeometryBatch motion_[kMaxMotionBatches]{};
    UINT motionCount_ = 0;
    CachedBatch cached_[kMaxBatches]{};
    UINT cachedCount_ = 0, cacheUsedCount_ = 0;
    UINT offscreenHoldFrames_ = 180;
    bool propEnabled_ = false;
    UINT propHoldFrames_ = 3600, propRefreshFrames_ = 30, propMaxSlots_ = 16;
    float propStrength_ = 0.8f, propMinGap_ = 0.25f, propMaxDistance_ = 16.0f;
    UINT propSliceCount_ = 0, propSeenCount_ = 0;
    UINT propCaptures_ = 0, propCaptureBudget_ = 12;
    UINT propOutcome_[8]{};
    PropSeen propSeen_[kMaxBatches]{};
    UINT geometryCount_ = 0, lightCount_ = 0, secondaryMapCount_ = 0;
    UINT lightActorIds_[kMaxLights]{};
    float pointPositions_[kMaxLights][4]{};
    bool pointValid_[kMaxLights]{};
    // 0 = no light, 1 = short unavailable-data hold, 2 = verified point.
    unsigned char pointSource_[kMaxLights]{};
    bool zeroPositionSeen_[kMaxLights]{};
    ID3D11PixelShader *maskPS_ = nullptr,
        *tracePS_ = nullptr, *filterPS_ = nullptr;
    ID3D11VertexShader* fullVS_ = nullptr;
    ID3D11DepthStencilState* equalDepth_ = nullptr;
    ID3D11DepthStencilState* depthOff_ = nullptr;
    ID3D11RasterizerState* noCull_ = nullptr;
    ID3D11BlendState* opaqueBlend_ = nullptr;
    ID3D11Buffer *constantBuffer_ = nullptr, *faceBuffer_ = nullptr;
    ID3D11Buffer* actorIdBuffer_ = nullptr;
    UINT width_ = 0, height_ = 0, captures_ = 0;

    // Per-frame generic caster identity bookkeeping.
    UINT actorCount_ = 0;
    UINT highestActorId_ = 0;
    UINT legacyActorOrdinal_ = 0;
    bool actorSeen_[256]{};
    ActorKeyEntry actorKeys_[255]{};
    UINT actorKeyCount_ = 0;
    LightTransition transitions_[255]{};
    UINT transitionCount_ = 0;
    UINT riseFrames_ = 3, fadeFrames_ = 8, holdFrames_ = 2;
    float brightnessReference_ = 4.0f;
    float secondaryMinLightRatio_ = 0.55f;
    UINT secondaryHoldFrames_ = 45;
    float lightSize_ = 0.6f;
    float maxPenumbraTexels_ = 10.0f;
    float shadowAmbient_ = 0.05f;
    UINT shadowModel_ = 1;
    bool actorSelfShadow_ = true;
    bool propWallShadows_ = false;
    bool propSelfShadow_ = true;
    float actorSelfGap_ = 0.35f;
    bool floorSeparation_ = true;
    UINT floorSteps_ = 12, floorUpAxis_ = 2;
    float floorBias_ = 0.12f;
    UINT occluderSteps_ = 0;
    float occluderBarrierExtent_ = 1.0f;
    float occluderRadius_ = 0.38f;
    float receiverLightRelief_ = 0.65f;
    UINT sourceIsolation_ = 0;
    float primaryMaxDistance_ = 64.0f;
    float secondaryMaxDistance_ = 12.0f;
    float lastCamera_[3]{};
    uint64_t lastCameraFrame_ = UINT64_MAX;

    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    uint64_t frame_ = UINT64_MAX;
    std::string error_;
};

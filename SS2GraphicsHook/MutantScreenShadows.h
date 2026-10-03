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
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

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

    ~MutantScreenShadows() { Reset(); }
    void Reset()
    {
        Drop(actorIdRTV_); Drop(actorIdSRV_); Drop(actorId_);
        Drop(shadowRTV_); Drop(shadowSRV_); Drop(shadow_);
        Drop(outputRTV_); Drop(output_);
        Drop(maskPS_); Drop(fullVS_); Drop(tracePS_); Drop(filterPS_);
        Drop(captureGS_); Drop(lightVS_); Drop(lightLayout_);
        Drop(lightDSVState_); Drop(lightRaster_);
        for (auto& d : lightDSV_) Drop(d);
        Drop(lightSRV_); Drop(lightTexture_);
        lightCapacity_ = 0;
        allocatedMapResolution_ = 0;
        for (auto& batch : geometry_)
        { Drop(batch.buffer); batch.capacity = batch.count = 0; }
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
    void ConfigureOffscreenHold(UINT frames)
    {
        offscreenHoldFrames_ = (std::min)(frames, 600u);
        if (!offscreenHoldFrames_) ClearCachedGeometry();
    }

    // Call at world handoff even if KEX culled every actor draw. The mask is
    // cleared for this frame; retained triangles can still cast on receivers.
    bool RestoreOffscreenCasters(ID3D11DeviceContext* context,
        uint64_t frame, ID3D11Texture2D* worldColor)
    {
        if (!offscreenHoldFrames_ || !cachedCount_)
            return HasActors(frame);
        if (!PrepareFrame(context, frame, worldColor, nullptr, nullptr))
            return false;
        cacheUsedCount_ = 0;
        const UINT visibleKeyCount = actorKeyCount_;
        for (UINT i = 0; i < cachedCount_;)
        {
            auto& batch = cached_[i];
            batch.active = false;
            if (frame < batch.lastVisibleFrame ||
                frame - batch.lastVisibleFrame > offscreenHoldFrames_)
            { EraseCachedAt(i); continue; }
            bool visible = false;
            for (UINT j = 0; j < visibleKeyCount; ++j)
                visible |= actorKeys_[j].key == batch.actorKey;
            if (visible) { ++i; continue; }
            if (!FindTransition(batch.actorKey)) { ++i; continue; }
            // One cached actor consumes one of the existing map slots, no
            // matter how many material batches it has.
            UINT slice = kMaxLights;
            for (UINT j = 0; j < lightCount_; ++j)
                if (ActorKeyForId(lightActorIds_[j]) == batch.actorKey)
                { slice = j; break; }
            if (slice == kMaxLights)
            {
                if (lightCount_ >= kMaxLights) { ++i; continue; }
                const UINT id = ResolveActorId(batch.actorKey);
                if (!id) { ++i; continue; }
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
                if (FindTransition(batch.actorKey)) pointSource_[slice] = 1;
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
            cacheUsedCount_ = 0;
            std::memset(pointValid_, 0, sizeof(pointValid_));
            std::memset(pointSource_, 0, sizeof(pointSource_));
            std::memset(zeroPositionSeen_, 0, sizeof(zeroPositionSeen_));

            const float clearActor[] = { 0.0f, 0.0f, 0.0f, 0.0f };
            context->ClearRenderTargetView(actorIdRTV_, clearActor);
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
        for (UINT candidate = 1; candidate <= 255; ++candidate)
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

        if (freeId == 0 || actorKeyCount_ >= 255)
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

        setTargetsOriginal(context, 1, &actorIdRTV_, originalDSV);
        context->OMSetDepthStencilState(equalDepth_, 0);
        context->OMSetBlendState(opaqueBlend_, nullptr, 0xffffffffu);
        ID3D11Buffer* originalPSCB0 = nullptr;
        context->PSGetConstantBuffers(0, 1, &originalPSCB0);
        context->PSSetShader(maskPS_, nullptr, 0);
        context->PSSetConstantBuffers(0, 1, &actorIdBuffer_);
        drawOriginal(context, indices, start, base);
        context->PSSetConstantBuffers(0, 1, &originalPSCB0);
        context->PSSetShader(originalPS, instances, instanceCount);
        context->OMSetBlendState(originalBlend, factors, sampleMask);
        context->OMSetDepthStencilState(originalDepthState, stencilRef);
        setTargetsOriginal(context, 1, &originalRTV, originalDSV);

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

    static constexpr UINT kMaxBatches = 96;
    static constexpr UINT kMaxLights = 16;
    static constexpr UINT kFaces = 6;
    static constexpr UINT kDefaultMapResolution = 512;
    struct GeometryBatch
    {
        ID3D11Buffer* buffer = nullptr;
        UINT capacity = 0, count = 0, slice = 0;
        uint64_t actorKey = 0;
    };
    struct CachedBatch
    {
        ID3D11Buffer* buffer = nullptr;
        UINT capacity = 0, count = 0, slice = kMaxLights;
        uint64_t actorKey = 0, lastVisibleFrame = UINT64_MAX;
        float inverseVP[16]{};
        bool active = false;
    };
    void EraseCachedAt(UINT index)
    {
        Drop(cached_[index].buffer);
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
        if (!offscreenHoldFrames_) return;
        // Reuse each actor/material buffer across frames. Stealing the live
        // stream-output buffer would allocate another one every visible frame.
        for (UINT i = 0; i < geometryCount_; ++i)
        {
            auto& source = geometry_[i];
            if (!source.buffer || !source.count || !source.actorKey) continue;
            UINT ordinal = 0;
            for (UINT j = 0; j < i; ++j)
                if (geometry_[j].actorKey == source.actorKey) ++ordinal;
            UINT targetIndex = cachedCount_, seen = 0;
            for (UINT j = 0; j < cachedCount_; ++j)
                if (cached_[j].actorKey == source.actorKey)
                {
                    if (seen++ == ordinal) { targetIndex = j; break; }
                }
            if (targetIndex == cachedCount_ && cachedCount_ >= kMaxBatches)
            {
                UINT oldest = 0;
                for (UINT j = 1; j < cachedCount_; ++j)
                    if (cached_[j].lastVisibleFrame <
                        cached_[oldest].lastVisibleFrame) oldest = j;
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
            if (target.capacity < source.capacity)
            {
                D3D11_BUFFER_DESC desc{};
                desc.ByteWidth = source.capacity;
                desc.Usage = D3D11_USAGE_DEFAULT;
                desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
                ID3D11Buffer* replacement = nullptr;
                if (FAILED(device_->CreateBuffer(&desc, nullptr,
                    &replacement))) continue;
                Drop(target.buffer);
                target.buffer = replacement;
                target.capacity = source.capacity;
            }
            if (!target.buffer) continue;
            D3D11_BOX sourceRange{};
            sourceRange.right = source.capacity;
            sourceRange.bottom = sourceRange.back = 1;
            context->CopySubresourceRegion(target.buffer, 0, 0, 0, 0,
                source.buffer, 0, &sourceRange);
            if (targetIndex == cachedCount_) ++cachedCount_;
            target.count = source.count;
            target.actorKey = source.actorKey;
            target.lastVisibleFrame = frame;
            std::memcpy(target.inverseVP, inverseVP, sizeof(target.inverseVP));
            target.active = false;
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
            D3D11_BUFFER_DESC desc{};
            desc.ByteWidth = bytes;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_VERTEX_BUFFER |
                D3D11_BIND_STREAM_OUTPUT;
            if (FAILED(device_->CreateBuffer(&desc, nullptr, &batch.buffer)))
            { batch.capacity = 0; Drop(oldGS); return; }
            batch.capacity = bytes;
        }
        ID3D11RenderTargetView* oldRTV[8]{};
        ID3D11DepthStencilView* oldDSV = nullptr;
        context->OMGetRenderTargets(8, oldRTV, &oldDSV);
        ID3D11PixelShader* oldPS = nullptr;
        ID3D11ClassInstance* psInstances[256]{};
        UINT psCount = 256;
        context->PSGetShader(&oldPS, psInstances, &psCount);
        context->OMSetRenderTargets(0, nullptr, nullptr);
        context->PSSetShader(nullptr, nullptr, 0);
        context->GSSetShader(captureGS_, nullptr, 0);
        UINT offset = 0;
        context->SOSetTargets(1, &batch.buffer, &offset);
        drawOriginal(context, indices, start, base);
        ID3D11Buffer* nullSO = nullptr;
        context->SOSetTargets(1, &nullSO, &offset);
        context->GSSetShader(oldGS, gsInstances, gsCount);
        context->PSSetShader(oldPS, psInstances, psCount);
        context->OMSetRenderTargets(8, oldRTV, oldDSV);
        for (auto& target : oldRTV) Drop(target);
        Drop(oldDSV); Drop(oldPS); Drop(oldGS);
        for (UINT i=0; i<gsCount; ++i) Drop(gsInstances[i]);
        for (UINT i=0; i<psCount; ++i) Drop(psInstances[i]);
        if (newSlice) lightActorIds_[lightCount_++] = actorId;
        batch.count = indices; batch.slice = slice;
        batch.actorKey = ActorKeyForId(actorId);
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
            const UINT strongest = state->sources[1].weight >
                state->sources[0].weight ? 1u : 0u;
            const auto& primary = state->sources[strongest];
            if (primary.active && primary.weight > 0.005f)
            {
                for (UINT axis=0; axis<3; ++axis)
                    pointPositions_[actor][axis] = primary.position[axis];
                pointPositions_[actor][3] = primary.weight;
                pointValid_[actor] = true;
            }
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
        // Existing LightDirection points from light to scene. Ray toward light.
        for (int i = 0; i < 3; ++i)
            data.towardLight[i] = -lightDirection[i] / length;
        const float globalDistance = (std::max)(0.25f,
            (std::min)(distance, 120.0f));
        data.maxDistance = (std::min)(globalDistance, primaryMaxDistance_);
        data.size[0] = static_cast<float>(width_);
        data.size[1] = static_cast<float>(height_);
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
        // currently unused slots of the existing 16-light texture.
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
                float gate = 1.0f;
                if (sourceIsolation_ != 2 && secondaryMinLightRatio_ > 0.0f)
                {
                    const float ratio = weaker / (std::max)(stronger, 0.005f);
                    const float t = (std::max)(0.0f, (std::min)(1.0f,
                        (ratio - secondaryMinLightRatio_) /
                        (std::min)(0.2f, 1.0f - secondaryMinLightRatio_)));
                    gate = t * t * (3.0f - 2.0f * t);
                }
                if (weaker * gate > bestWeight)
                { bestWeight = weaker * gate; bestActor = actor;
                    bestGate = gate; }
            }
            if (bestActor == kMaxLights) break;
            secondaryAdded[bestActor] = true;
            LightTransition* state = FindTransition(
                ActorKeyForId(lightActorIds_[bestActor]));
            const UINT secondary = state->sources[1].weight >
                state->sources[0].weight ? 0u : 1u;
            const auto& source = state->sources[secondary];
            mapOwner[mapCount] = bestActor;
            mapValid[mapCount] = true;
            for (UINT axis=0; axis<3; ++axis)
                data.pointPositions[mapCount][axis] = source.position[axis];
            data.pointPositions[mapCount][3] = source.weight * bestGate;
            ++mapCount;
        }
        static const float axes[6][6] = {
            { 1,0,0, 0,1,0 }, {-1,0,0, 0,1,0},
            { 0,1,0, 0,0,-1 }, { 0,-1,0, 0,0,1 },
            { 0,0,1, 0,1,0 }, { 0,0,-1, 0,1,0 }
        };
        for (UINT slot=0; slot<mapCount; ++slot)
        {
            if (!mapValid[slot]) continue;
            XMVECTOR eye = XMVectorSet(data.pointPositions[slot][0],
                data.pointPositions[slot][1], data.pointPositions[slot][2], 1);
            for (UINT face=0; face<kFaces; ++face)
            {
                XMVECTOR forward = XMVectorSet(axes[face][0],
                    axes[face][1], axes[face][2], 0);
                XMVECTOR up = XMVectorSet(axes[face][3],
                    axes[face][4], axes[face][5], 0);
                XMMATRIX matrix = XMMatrixMultiply(
                    XMMatrixLookToLH(eye, forward, up),
                    XMMatrixPerspectiveFovLH(XM_PIDIV2, 1.0f, 0.1f, 128.0f));
                XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(
                    data.lightVP[slot * kFaces + face]), matrix);
            }
        }
        for (UINT slot=0; slot<mapCount; ++slot)
            data.lightOwners[slot] = mapOwner[slot];
        for (UINT actor=0; actor<lightCount_; ++actor)
        {
            const auto* state = FindTransition(
                ActorKeyForId(lightActorIds_[actor]));
            if (state) data.otherLight[actor] = state->otherWeight;
        }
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

        ID3D11DeviceContext* dc = deferred_;
        dc->ClearState();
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
        bool cachedMatrixBound = false;
        for (UINT slot = 0; slot < mapCount; ++slot)
        {
            if (!mapValid[slot]) continue;
            for (UINT face = 0; face < kFaces; ++face)
            {
                const UINT slice = slot * kFaces + face;
                D3D11_MAPPED_SUBRESOURCE mapFace{};
                if (FAILED(dc->Map(faceBuffer_, 0,
                    D3D11_MAP_WRITE_DISCARD, 0, &mapFace)) || !mapFace.pData)
                { error_ = "Point map constant update failed"; return false; }
                FaceConstants faceData{};
                faceData.index = slice;
                std::memcpy(mapFace.pData, &faceData, sizeof(faceData));
                dc->Unmap(faceBuffer_, 0);
                dc->ClearDepthStencilView(lightDSV_[slice],
                    D3D11_CLEAR_DEPTH, 1.0f, 0);
                dc->OMSetRenderTargets(0, nullptr, lightDSV_[slice]);
                // Cached offscreen poses have a different capture VP. Restore
                // the current camera matrix only when a prior cached draw
                // replaced it; visible-only frames upload b0 once per frame.
                if (cachedMatrixBound)
                {
                    std::memcpy(data.inverseVP, currentInverseVP,
                        sizeof(currentInverseVP));
                    D3D11_MAPPED_SUBRESOURCE visibleMap{};
                    if (FAILED(dc->Map(constantBuffer_, 0,
                        D3D11_MAP_WRITE_DISCARD, 0, &visibleMap)) ||
                        !visibleMap.pData)
                    { error_ = "Visible caster matrix map failed"; return false; }
                    std::memcpy(visibleMap.pData, &data, sizeof(data));
                    dc->Unmap(constantBuffer_, 0);
                    cachedMatrixBound = false;
                }
                for (UINT i = 0; i < geometryCount_; ++i)
                {
                    if (geometry_[i].slice != mapOwner[slot] ||
                        !geometry_[i].buffer) continue;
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
                    std::memcpy(data.inverseVP, batch.inverseVP,
                        sizeof(batch.inverseVP));
                    D3D11_MAPPED_SUBRESOURCE cachedMap{};
                    if (FAILED(dc->Map(constantBuffer_, 0,
                        D3D11_MAP_WRITE_DISCARD, 0, &cachedMap)) ||
                        !cachedMap.pData)
                    { error_ = "Cached caster matrix map failed"; return false; }
                    std::memcpy(cachedMap.pData, &data, sizeof(data));
                    dc->Unmap(constantBuffer_, 0);
                    cachedMatrixBound = true;
                    UINT stride = sizeof(float) * 4, offset = 0;
                    dc->IASetVertexBuffers(0, 1, &batch.buffer,
                        &stride, &offset);
                    dc->Draw(batch.count, 0);
                }
            }
        }
        data.currentMapIndex = 0;
        std::memcpy(data.inverseVP, currentInverseVP,
            sizeof(currentInverseVP));
        D3D11_MAPPED_SUBRESOURCE mapComposite{};
        if (FAILED(dc->Map(constantBuffer_, 0,
            D3D11_MAP_WRITE_DISCARD, 0, &mapComposite)) || !mapComposite.pData)
        { error_ = "Point map composite constants failed"; return false; }
        std::memcpy(mapComposite.pData, &data, sizeof(data));
        dc->Unmap(constantBuffer_, 0);
        dc->OMSetRenderTargets(0, nullptr, nullptr);
        dc->RSSetViewports(1, &viewport);
        dc->RSSetState(noCull_);
        dc->OMSetDepthStencilState(depthOff_, 0);
        dc->IASetInputLayout(nullptr);
        ID3D11Buffer* nullVB = nullptr;
        UINT zero = 0;
        dc->IASetVertexBuffers(0, 1, &nullVB, &zero, &zero);
        dc->VSSetShader(fullVS_, nullptr, 0);
        dc->OMSetRenderTargets(1, &shadowRTV_, nullptr);
        dc->PSSetShader(tracePS_, nullptr, 0);
        ID3D11ShaderResourceView* inputs[8] =
            { nullptr, sceneDepth, nullptr, weaponDepth,
              actorIdSRV_, nullptr, nullptr, lightSRV_ };
        dc->PSSetShaderResources(0, 8, inputs);
        dc->Draw(3, 0);
        ID3D11ShaderResourceView* empty[8]{};
        dc->PSSetShaderResources(0, 8, empty);
        dc->OMSetRenderTargets(1, &outputRTV_, nullptr);
        dc->PSSetShader(filterPS_, nullptr, 0);
        ID3D11ShaderResourceView* filterInputs[5] =
            {colorSRV, sceneDepth, shadowSRV_, weaponDepth, actorIdSRV_};
        dc->PSSetShaderResources(0, 5, filterInputs);
        dc->Draw(3, 0);
        ID3D11ShaderResourceView* emptyFilter[5]{};
        dc->PSSetShaderResources(0, 5, emptyFilter);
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
    };
    static_assert(sizeof(FaceConstants) == 16, "Light face constants layout");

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
    };
    static_assert(sizeof(ShadowConstants) == 6800, "Shadow constants layout");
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
        uint64_t lastOtherObservedFrame = UINT64_MAX;
        uint64_t lastSeenFrame = UINT64_MAX;
    };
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
    struct CompiledShaders
    {
        std::atomic<LONG> state{0}; // idle, compiling, ready, failed
        ID3DBlob *m = nullptr, *v = nullptr,
            *p = nullptr, *f = nullptr, *g = nullptr, *lv = nullptr;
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
        Drop(shadowRTV_); Drop(shadowSRV_); Drop(shadow_);
        Drop(outputRTV_); Drop(output_);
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
            error_ = "Actor light map creation failed at " +
                std::to_string(mapResolution_) + "x" +
                std::to_string(mapResolution_) + " faces, capacity " +
                std::to_string(capacity) + " lights";
            return false;
        }
        for (auto& view : lightDSV_) Drop(view);
        Drop(lightSRV_); Drop(lightTexture_);
        lightTexture_ = texture;
        lightSRV_ = srv;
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
uint PS(float4 pixel : SV_Position) : SV_Target0
{
    return ActorId;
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
        static const std::string compositeSource =
            std::string(R"HLSL(
Texture2D<float4> Color : register(t0);
Texture2D<float> SceneDepth : register(t1);
Texture2D<float> DepthOrShadow : register(t2);
Texture2D<float> WeaponDepth : register(t3);
Texture2D<uint> ActorIdMask : register(t4);
Texture2D<uint> ExpandedActorIdMask : register(t5);
Texture2D<float2> ExpandedSourceOffset : register(t6);
Texture2DArray<float> LightDepth : register(t7);
cbuffer ShadowCB : register(b0)
{
    row_major float4x4 InverseVP;
    row_major float4x4 ViewProjection;
    float3 TowardLight;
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
    row_major float4x4 LightVP[96];
    float4 PointPositions[16];
    uint4 LightOwners[4];
    float4 OtherLight[4];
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
};
cbuffer LightFaceCB : register(b1)
{
    uint FaceMapIndex;
    uint3 FacePadding;
};
float4 LightVS(float4 clip : TEXCOORD0) : SV_Position
{
    float4 world = mul(clip, InverseVP);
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
float RoomBlockerCoverage(float3 segmentStart, float3 segmentEnd)
{
    if (OccluderSteps == 0) return 0.0;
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
        if (ActorIdMask.Load(int3(q, 0)) != 0) continue;
        if (HasWeapon > 0.5 &&
            WeaponDepth.Load(int3(q, 0)) < 0.999999) continue;
        float depth = SceneDepth.Load(int3(q, 0));
        if (depth <= 0.000001 || depth >= 0.999999) continue;
        float3 surface = Unproject(float2(q) + 0.5, depth);
        if (length(surface - segmentStart) < OccluderRadius + 0.15) continue;
        float error = length(surface - sampleWorld);
        coverage = max(coverage, saturate(
            (OccluderRadius - error) / max(OccluderRadius * 0.5, 0.04)));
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
        if (ActorIdMask.Load(int3(q,0)) != 0) continue;
        if (HasWeapon > 0.5 && WeaponDepth.Load(int3(q,0)) < 0.999999) continue;
        float depth = SceneDepth.Load(int3(q,0));
        if (depth <= 0.000001 || depth >= 0.999999) continue;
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
        if (ActorIdMask.Load(int3(q,0)) != 0) continue;
        if (HasWeapon > 0.5 && WeaponDepth.Load(int3(q,0)) < 0.999999) continue;
        float z = SceneDepth.Load(int3(q,0));
        if (z <= 0.000001 || z >= 0.999999) continue;
        float3 surface = Unproject(float2(q) + 0.5,z), normal;
        // Cheap horizontal test first; validate the patch only for a crossing.
        normal = ReceiverNormal(q,surface);
        if (dot(normal,normal) < 0.5 || abs(normal[FloorUpAxis]) < 0.90) continue;
        float a = dot(receiver - surface,normal);
        float b = dot(caster - surface,normal);
        if (!((a > FloorBias && b < -FloorBias) ||
              (a < -FloorBias && b > FloorBias))) continue;
        float t = a / (a - b);
        float3 hit = receiver + ray * t;
        float2 hitPixel;
        if (!ProjectFloorPoint(hit,hitPixel)) continue;
        // The intersection must stay inside the measured patch. Do not extend
        // a floor's plane through a doorway or across an unseen stair opening.
        if (any(abs(hitPixel - (float2(q) + 0.5)) > 1.5)) continue;
        if (FloorPatch(q,surface,normal)) return 1;
    }
    return 0;
}
)HLSL") +
            R"HLSL(float TracePS(float4 raster : SV_Position) : SV_Target
{
    int2 p = int2(raster.xy);
    uint receiverActorId = ActorIdMask.Load(int3(p, 0));
    if (DebugMask > 0.5 && DebugMask < 1.5)
    {
        uint expandedId = receiverActorId;
        if (expandedId == 0) return 0.0;
        // Alternating values make adjacent per-frame actor slots obvious.
        return (expandedId & 1u) ? 0.35 : 1.0;
    }
    if (HasWeapon > 0.5 && WeaponDepth.Load(int3(p, 0)) < 0.999999)
        return 0.0;
    float z = SceneDepth.Load(int3(p, 0));
    if (z <= 0.000001 || z >= 0.999999) return 0.0;
    // Never treat an actor's visible surface as a shadow receiver.
    if (receiverActorId != 0) return 0.0;
    float2 receiverPixel = float2(p) + 0.5;
    float3 receiver = Unproject(receiverPixel, z);
    float3 receiverNormal = ReceiverNormal(p, receiver);
    float3 receiverFloorNormal = 0;
    bool receiverIsFloor = false;
    if (FloorEnabled != 0)
        receiverIsFloor = FloorPatch(p,receiver,receiverFloorNormal);
    if (DebugMask > 3.5 && DebugMask < 4.5)
        return receiverIsFloor ? 1.0 : 0.0;
    float shadow = 0.0;
    float blocked = 0.0;
    float actorShadow[16];
    float actorWeight[16];
    [unroll] for (uint actor=0; actor<16; ++actor)
    {
        actorShadow[actor] = 0.0;
        actorWeight[actor] = OtherLight[actor >> 2][actor & 3];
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
        if (owner >= 16) continue;
        float3 delta = receiver - light.xyz;
        float facing = dot(receiverNormal, receiverNormal) > 0.0 ?
            saturate(dot(receiverNormal, normalize(-delta))) : 1.0;
        float sourceWeight = light.w * facing;
        if (sourceWeight < 0.005) continue;
        actorWeight[owner] += sourceWeight;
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
        int2 basePixel = int2(floor(mapPixel));
        float2 fraction = frac(mapPixel);
        float occlusion = 0.0;
        float blockedCoverage = 0.0;
        // Bilinear PCF: each of the four texels keeps its own caster depth
        // and blocker decision. One pipe hit cannot erase neighboring limbs.
        [unroll] for (int y=0; y<2; ++y)
        [unroll] for (int x=0; x<2; ++x)
        {
            int2 q = basePixel + int2(x, y);
            if (any(q<0) || any(q>=int(MapSize))) continue;
            float tapWeight = (x == 0 ? 1.0 - fraction.x : fraction.x) *
                              (y == 0 ? 1.0 - fraction.y : fraction.y);
            if (tapWeight <= 0.0) continue;
            float caster = LightDepth.Load(int4(q, slice, 0));
            float casterZ = (0.1 * 128.0) /
                max(128.0 - caster * (128.0 - 0.1), 0.0001);
            if (caster < 0.999999 &&
                ndc.z > caster + DepthBias &&
                clip.w - casterZ <= castDistance)
            {
                // Avoid a visible hard edge where this source's reach ends.
                float rangeFade = saturate((castDistance -
                    (clip.w - casterZ)) / max(castDistance * 0.12, 0.25));
                float t = saturate(casterZ / max(clip.w, 0.001));
                float3 casterWorld = lerp(light.xyz, receiver, t);
                float obstruction = max(RoomBlockerCoverage(receiver, casterWorld),
                    FloorSeparationCoverage(receiver,casterWorld,
                        receiverIsFloor,receiverFloorNormal));
                occlusion += tapWeight * (1.0 - obstruction) * rangeFade;
                blockedCoverage += tapWeight * obstruction;
            }
        }
        blocked = max(blocked, blockedCoverage);
        actorShadow[owner] += sourceWeight * occlusion;
    }
    [unroll] for (uint actor=0; actor<16; ++actor)
        shadow = max(shadow, actorShadow[actor] /
            max(1.0, actorWeight[actor]));
    if (DebugMask > 4.5) return blocked;
    shadow = saturate(shadow);
    // A negative R16 value tags a fully blocked receiver so the later
    // hole-fill cannot rebuild the shadow across a confirmed barrier.
    return shadow < 0.001 && blocked > 0.5 ? -blocked : shadow;
}
float4 FilterPS(float4 raster : SV_Position) : SV_Target
{
    int2 p = int2(raster.xy);
    float4 original = Color.Load(int3(p, 0));
    float center = DepthOrShadow.Load(int3(p, 0));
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
    uint ownActorId = ActorIdMask.Load(int3(p, 0));
    if (ownActorId != 0) return original;

    // V3 hole repair: require local consensus instead of copying the maximum
    // neighbor blindly.  A single false ray hit can no longer grow into a
    // visible rectangular/island artifact.
    float3 receiverWorld = Unproject(float2(p) + 0.5, z);
    float3 receiverNormal = ReceiverNormal(p, receiverWorld);
    bool receiverPlaneValid = dot(receiverNormal, receiverNormal) > 0.5;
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
        if (ActorIdMask.Load(int3(fq, 0)) != 0) continue;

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
        if (ActorIdMask.Load(int3(q, 0)) != 0) continue;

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

    return float4(
        original.rgb *
            (1.0 - shadow * Strength * receiverResponse),
        original.a);
}
)HLSL";
        return Compile(maskSource, "PS", "ps_5_0", &shaders.m) &&
            Compile(compositeSource.c_str(), "VS", "vs_5_0", &shaders.v) &&
            Compile(compositeSource.c_str(), "TracePS", "ps_5_0", &shaders.p) &&
            Compile(compositeSource.c_str(), "FilterPS", "ps_5_0", &shaders.f) &&
            Compile(captureSource, "GS", "gs_5_0", &shaders.g) &&
            Compile(compositeSource.c_str(), "LightVS", "vs_5_0", &shaders.lv);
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
        if (SUCCEEDED(hr))
        {
            D3D11_INPUT_ELEMENT_DESC element{};
            element.SemanticName = "TEXCOORD";
            element.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            element.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            hr = device_->CreateInputLayout(&element, 1,
                lv->GetBufferPointer(), lv->GetBufferSize(), &lightLayout_);
        }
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
        *shadow_ = nullptr, *output_ = nullptr;
    ID3D11RenderTargetView *actorIdRTV_ = nullptr,
        *shadowRTV_ = nullptr, *outputRTV_ = nullptr;
    ID3D11ShaderResourceView *actorIdSRV_ = nullptr,
        *shadowSRV_ = nullptr;
    ID3D11Texture2D* lightTexture_ = nullptr;
    UINT lightCapacity_ = 0;
    UINT mapResolution_ = kDefaultMapResolution;
    UINT allocatedMapResolution_ = 0;
    UINT64 pipelineInitMs_ = 0, pipelineDeviceInitMs_ = 0,
        screenResourcesInitMs_ = 0, lightMapInitMs_ = 0;
    ID3D11ShaderResourceView* lightSRV_ = nullptr;
    ID3D11DepthStencilView* lightDSV_[kMaxLights * kFaces]{};
    ID3D11GeometryShader* captureGS_ = nullptr;
    ID3D11VertexShader* lightVS_ = nullptr;
    ID3D11InputLayout* lightLayout_ = nullptr;
    ID3D11DepthStencilState* lightDSVState_ = nullptr;
    ID3D11RasterizerState* lightRaster_ = nullptr;
    GeometryBatch geometry_[kMaxBatches]{};
    CachedBatch cached_[kMaxBatches]{};
    UINT cachedCount_ = 0, cacheUsedCount_ = 0;
    UINT offscreenHoldFrames_ = 180;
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
    bool floorSeparation_ = true;
    UINT floorSteps_ = 12, floorUpAxis_ = 2;
    float floorBias_ = 0.12f;
    UINT occluderSteps_ = 0;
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

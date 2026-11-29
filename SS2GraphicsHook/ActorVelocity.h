#pragma once
#include <d3d11.h>
#include <d3dcompiler.h>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <DirectXMath.h>

// Per-pixel motion vectors for captured actors, written over the camera-only
// vectors handed to DLSS / FSR2.
//
// The actor shadow system already stream-captures every profiled actor's
// posed triangles each frame as clip-space positions under that frame's
// camera. Keeping last frame's capture beside this frame's gives, for every
// vertex, where it was on screen and where it is now: animation, movement
// and camera motion together. The triangles are drawn again with both
// captures bound, depth-tested against the world depth so only the visible
// actor surface is written.
//
// A second image gets the motion of the character alone, with the camera's
// part removed (last frame's position seen through this frame's camera),
// for the object motion blur.
class ActorVelocity
{
public:
    enum : UINT { MaxBatches = 96 };
    struct Batch
    {
        ID3D11Buffer* buffer = nullptr; // float4 clip position per vertex
        UINT count = 0;                 // vertices
        uint64_t actorKey = 0;
    };
    using CompileFn = bool (*)(ID3D11Device*, const char*, const char*,
        const char*, const char*, const D3D_SHADER_MACRO*, ID3DBlob**);
    using ExecuteFn = void (STDMETHODCALLTYPE *)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
private:
    struct Previous
    {
        ID3D11Buffer* buffer = nullptr;
        UINT capacity = 0, count = 0, ordinal = 0;
        uint64_t actorKey = 0;
    };
    struct alignas(16) Constants
    {
        float size[2]; float maxPixels; float objectValid;
        // Last frame's clip space to this frame's: the camera change only.
        float toCurrent[16];
    };
    static_assert(sizeof(Constants) == 80, "Velocity constants layout");
    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* deferred_ = nullptr;
    ID3D11VertexShader* vs_ = nullptr;
    ID3D11PixelShader* ps_ = nullptr;
    ID3D11InputLayout* layout_ = nullptr;
    ID3D11RasterizerState* raster_ = nullptr;
    ID3D11DepthStencilState* depthState_ = nullptr;
    ID3D11Buffer* constants_ = nullptr;
    Previous previous_[MaxBatches]{};
    UINT previousCount_ = 0;
    uint64_t previousFrame_ = UINT64_MAX;
    UINT lastDrawn_ = 0, lastUnmatched_ = 0;
    // Character-only motion: xy pixels, z = 1 where a character is visible.
    ID3D11Texture2D* object_ = nullptr;
    ID3D11RenderTargetView* objectRTV_ = nullptr;
    ID3D11ShaderResourceView* objectSRV_ = nullptr;
    UINT objectWidth_ = 0, objectHeight_ = 0;
    uint64_t objectFrame_ = UINT64_MAX;
    float previousVP_[16]{};
    uint64_t previousVPFrame_ = UINT64_MAX;
    const char* error_ = "not initialized";
    template<class T> static void Drop(T*& p) { if (p) { p->Release(); p = nullptr; } }
    static const char* Source()
    {
        return R"AVEL(
cbuffer VelocityConstants : register(b0)
{
    float2 Size; float MaxPixels; float ObjectValid;
    row_major float4x4 ToCurrent;
};
struct VIn { float4 now : TEXCOORD0; float4 before : TEXCOORD1; };
struct VOut
{
    float4 position : SV_Position;
    float4 now : TEXCOORD0;
    float4 before : TEXCOORD1;
};
VOut VS(VIn input)
{
    VOut output;
    output.position = input.now;
    output.now = input.now;
    output.before = input.before;
    return output;
}
struct POut
{
    float2 motion : SV_Target0;
    float4 object : SV_Target1;
};
POut PS(VOut input)
{
    if (input.now.w <= 1.e-5 || input.before.w <= 1.e-5) discard;
    float2 now = input.now.xy / input.now.w;
    float2 before = input.before.xy / input.before.w;
    // Same convention as the camera vectors: previous pixel minus current
    // pixel, in render-resolution pixels, without jitter.
    float2 motion = float2((before.x - now.x) * 0.5 * Size.x,
                           (now.y - before.y) * 0.5 * Size.y);
    // A jump this large is a different actor reusing the key, not motion.
    if (dot(motion, motion) > MaxPixels * MaxPixels) discard;
    POut output;
    output.motion = motion;
    // Where last frame's point would be seen by this frame's camera: the
    // difference from now is the character's own movement and animation.
    output.object = float4(0, 0, 1, 0);
    float4 seen = mul(input.before, ToCurrent);
    if (ObjectValid > 0.5 && seen.w > 1.e-5)
    {
        float2 then = seen.xy / seen.w;
        output.object.xy = float2((then.x - now.x) * 0.5 * Size.x,
                                  (now.y - then.y) * 0.5 * Size.y);
    }
    return output;
}
)AVEL";
    }
    void DropPrevious()
    {
        for (auto& entry : previous_) { Drop(entry.buffer); entry = Previous{}; }
        previousCount_ = 0;
        previousFrame_ = UINT64_MAX;
    }
public:
    ActorVelocity() = default;
    ActorVelocity(const ActorVelocity&) = delete;
    ActorVelocity& operator=(const ActorVelocity&) = delete;
    ~ActorVelocity() { if (!SS2IsProcessTerminating()) Shutdown(); }
    void DropObject()
    {
        Drop(objectSRV_); Drop(objectRTV_); Drop(object_);
        objectWidth_ = objectHeight_ = 0;
        objectFrame_ = UINT64_MAX;
    }
    bool EnsureObject(UINT width, UINT height)
    {
        if (object_ && objectWidth_ == width && objectHeight_ == height) return true;
        DropObject();
        if (!device_ || !width || !height) return false;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width; desc.Height = height;
        desc.MipLevels = desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, &object_)) ||
            FAILED(device_->CreateRenderTargetView(object_, nullptr, &objectRTV_)) ||
            FAILED(device_->CreateShaderResourceView(object_, nullptr, &objectSRV_)))
        { DropObject(); return false; }
        objectWidth_ = width; objectHeight_ = height;
        return true;
    }
    // This frame's character-only motion, or null if none was drawn.
    ID3D11ShaderResourceView* ObjectMotion(uint64_t frame) const
    { return objectFrame_ == frame ? objectSRV_ : nullptr; }
    void Shutdown()
    {
        DropPrevious();
        DropObject();
        previousVPFrame_ = UINT64_MAX;
        Drop(constants_); Drop(depthState_); Drop(raster_); Drop(layout_);
        Drop(ps_); Drop(vs_); Drop(deferred_); Drop(device_);
        error_ = "not initialized";
    }
    const char* Error() const { return error_; }
    UINT LastDrawn() const { return lastDrawn_; }
    UINT LastUnmatched() const { return lastUnmatched_; }
    // Cheap after the first call; call every frame so shaders are compiled
    // at load rather than when the first actor walks into view.
    bool Prepare(ID3D11DeviceContext* immediate, CompileFn compile)
    {
        if (!immediate || !compile) { error_ = "missing input"; return false; }
        ID3D11Device* current = nullptr;
        immediate->GetDevice(&current);
        if (!current) { error_ = "missing device"; return false; }
        if (current == device_)
        { current->Release(); return vs_ && ps_ && layout_ && deferred_; }
        Shutdown();
        device_ = current; // own the GetDevice reference
        ID3DBlob *vs = nullptr, *ps = nullptr;
        bool ok = SUCCEEDED(device_->CreateDeferredContext(0, &deferred_)) && deferred_ &&
            compile(device_, Source(), "ActorVelocity", "VS", "vs_5_0", nullptr, &vs) && vs &&
            compile(device_, Source(), "ActorVelocity", "PS", "ps_5_0", nullptr, &ps) && ps;
        if (ok) ok = SUCCEEDED(device_->CreateVertexShader(vs->GetBufferPointer(),
            vs->GetBufferSize(), nullptr, &vs_));
        if (ok) ok = SUCCEEDED(device_->CreatePixelShader(ps->GetBufferPointer(),
            ps->GetBufferSize(), nullptr, &ps_));
        if (ok)
        {
            D3D11_INPUT_ELEMENT_DESC elements[2]{};
            for (UINT i = 0; i < 2; ++i)
            {
                elements[i].SemanticName = "TEXCOORD";
                elements[i].SemanticIndex = i;
                elements[i].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
                elements[i].InputSlot = i;
                elements[i].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            }
            ok = SUCCEEDED(device_->CreateInputLayout(elements, 2,
                vs->GetBufferPointer(), vs->GetBufferSize(), &layout_));
        }
        Drop(vs); Drop(ps);
        if (ok)
        {
            D3D11_RASTERIZER_DESC raster{};
            raster.FillMode = D3D11_FILL_SOLID;
            raster.CullMode = D3D11_CULL_NONE;
            raster.DepthClipEnable = TRUE;
            // The same triangles drew this depth; a small bias absorbs any
            // rounding difference between the two rasterizations.
            raster.DepthBias = -16;
            raster.SlopeScaledDepthBias = -1.0f;
            ok = SUCCEEDED(device_->CreateRasterizerState(&raster, &raster_));
        }
        if (ok)
        {
            D3D11_DEPTH_STENCIL_DESC depth{};
            depth.DepthEnable = TRUE;
            depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
            depth.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
            ok = SUCCEEDED(device_->CreateDepthStencilState(&depth, &depthState_));
        }
        if (ok)
        {
            D3D11_BUFFER_DESC desc{};
            desc.ByteWidth = sizeof(Constants); desc.Usage = D3D11_USAGE_DYNAMIC;
            desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            ok = SUCCEEDED(device_->CreateBuffer(&desc, nullptr, &constants_));
        }
        if (!ok)
        {
            // Keep the device as a failed sentinel; do not recompile each frame.
            Drop(constants_); Drop(depthState_); Drop(raster_); Drop(layout_);
            Drop(ps_); Drop(vs_); Drop(deferred_);
            error_ = "shader/state setup failed";
            return false;
        }
        error_ = "none";
        return true;
    }
    // batches: this frame's captured actor geometry, in capture order.
    // Writes actor motion into `motion` (already holding camera motion; may
    // be null) and, with wantObject and this frame's camera (viewProjection,
    // row-major), the character-only motion. Then keeps this frame's
    // geometry as the reference for the next one.
    bool Render(ID3D11DeviceContext* immediate, uint64_t frame,
        const Batch* batches, UINT batchCount,
        ID3D11RenderTargetView* motion, ID3D11DepthStencilView* depth,
        UINT width, UINT height, float jitterX, float jitterY,
        float maxPixels, ExecuteFn executeOriginal,
        const float* viewProjection = nullptr, bool wantObject = false)
    {
        lastDrawn_ = lastUnmatched_ = 0;
        if (!immediate || !deferred_ || !vs_ || !ps_ || !layout_) return false;
        if (batchCount > MaxBatches) batchCount = MaxBatches;
        const bool consecutive = previousFrame_ != UINT64_MAX &&
            frame > previousFrame_ && frame - previousFrame_ == 1;
        // The camera change since last frame, for the character-only image.
        float toCurrent[16]{};
        bool objectValid = false;
        if (wantObject && viewProjection && previousVPFrame_ != UINT64_MAX &&
            frame > previousVPFrame_ && frame - previousVPFrame_ == 1)
        {
            using namespace DirectX;
            const XMMATRIX before = XMLoadFloat4x4(
                reinterpret_cast<const XMFLOAT4X4*>(previousVP_));
            const XMMATRIX now = XMLoadFloat4x4(
                reinterpret_cast<const XMFLOAT4X4*>(viewProjection));
            XMVECTOR determinant{};
            const XMMATRIX inverse = XMMatrixInverse(&determinant, before);
            if (std::fabs(XMVectorGetX(determinant)) > 1.0e-12f)
            {
                XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(toCurrent),
                    XMMatrixMultiply(inverse, now));
                objectValid = true;
                for (float value : toCurrent) objectValid = objectValid && std::isfinite(value);
            }
        }
        if (viewProjection)
        {
            std::memcpy(previousVP_, viewProjection, sizeof(previousVP_));
            previousVPFrame_ = frame;
        }
        if (objectValid && !EnsureObject(width, height)) objectValid = false;
        if (!batchCount && !previousCount_) { previousFrame_ = frame; return false; }
        deferred_->ClearState();
        bool recorded = false;
        UINT ordinals[MaxBatches]{};
        for (UINT i = 0; i < batchCount; ++i)
            for (UINT j = 0; j < i; ++j)
                if (batches[j].actorKey == batches[i].actorKey) ++ordinals[i];
        if (consecutive && (motion || objectValid) && depth && width && height &&
            batchCount)
        {
            Constants cb{};
            cb.size[0] = static_cast<float>(width);
            cb.size[1] = static_cast<float>(height);
            cb.maxPixels = maxPixels;
            cb.objectValid = objectValid ? 1.0f : 0.0f;
            std::memcpy(cb.toCurrent, toCurrent, sizeof(cb.toCurrent));
            if (objectValid)
            {
                const float clear[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                deferred_->ClearRenderTargetView(objectRTV_, clear);
            }
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(deferred_->Map(constants_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) &&
                mapped.pData)
            {
                std::memcpy(mapped.pData, &cb, sizeof(cb));
                deferred_->Unmap(constants_, 0);
                // The world was rasterized through this jittered viewport;
                // use it again so depth lines up pixel for pixel.
                D3D11_VIEWPORT viewport{};
                viewport.TopLeftX = jitterX; viewport.TopLeftY = jitterY;
                viewport.Width = static_cast<float>(width);
                viewport.Height = static_cast<float>(height);
                viewport.MaxDepth = 1.0f;
                deferred_->RSSetViewports(1, &viewport);
                deferred_->RSSetState(raster_);
                deferred_->OMSetDepthStencilState(depthState_, 0);
                ID3D11RenderTargetView* targets[2] = { motion,
                    objectValid ? objectRTV_ : nullptr };
                deferred_->OMSetRenderTargets(2, targets, depth);
                deferred_->IASetInputLayout(layout_);
                deferred_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                deferred_->VSSetShader(vs_, nullptr, 0);
                deferred_->PSSetShader(ps_, nullptr, 0);
                deferred_->PSSetConstantBuffers(0, 1, &constants_);
                for (UINT i = 0; i < batchCount; ++i)
                {
                    const Batch& batch = batches[i];
                    if (!batch.buffer || !batch.count || !batch.actorKey) continue;
                    const Previous* match = nullptr;
                    for (UINT j = 0; j < previousCount_; ++j)
                        if (previous_[j].actorKey == batch.actorKey &&
                            previous_[j].ordinal == ordinals[i])
                        { match = &previous_[j]; break; }
                    // A different vertex count means a different mesh or
                    // level of detail: no vertex correspondence.
                    if (!match || !match->buffer || match->count != batch.count)
                    { ++lastUnmatched_; continue; }
                    ID3D11Buffer* buffers[2] = { batch.buffer, match->buffer };
                    const UINT strides[2] = { 16u, 16u }, offsets[2] = { 0u, 0u };
                    deferred_->IASetVertexBuffers(0, 2, buffers, strides, offsets);
                    deferred_->Draw(batch.count, 0);
                    ++lastDrawn_;
                    recorded = true;
                }
                ID3D11RenderTargetView* nullRTV[2]{};
                deferred_->OMSetRenderTargets(2, nullRTV, nullptr);
                ID3D11Buffer* nullBuffers[2]{};
                const UINT zero[2]{};
                deferred_->IASetVertexBuffers(0, 2, nullBuffers, zero, zero);
            }
        }
        // Keep this frame's poses for the next frame's comparison.
        UINT kept = 0;
        for (UINT i = 0; i < batchCount; ++i)
        {
            const Batch& batch = batches[i];
            if (!batch.buffer || !batch.count || !batch.actorKey) continue;
            Previous& target = previous_[kept];
            const UINT bytes = batch.count * 16u;
            if (target.capacity < bytes)
            {
                D3D11_BUFFER_DESC desc{};
                desc.ByteWidth = bytes;
                desc.Usage = D3D11_USAGE_DEFAULT;
                desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
                ID3D11Buffer* replacement = nullptr;
                if (FAILED(device_->CreateBuffer(&desc, nullptr, &replacement)))
                    continue;
                Drop(target.buffer);
                target.buffer = replacement;
                target.capacity = bytes;
            }
            D3D11_BOX range{};
            range.right = bytes; range.bottom = range.back = 1;
            deferred_->CopySubresourceRegion(target.buffer, 0, 0, 0, 0,
                batch.buffer, 0, &range);
            target.count = batch.count;
            target.actorKey = batch.actorKey;
            target.ordinal = ordinals[i];
            ++kept;
            recorded = true;
        }
        for (UINT i = kept; i < previousCount_; ++i)
        { previous_[i].count = 0; previous_[i].actorKey = 0; }
        previousCount_ = kept;
        previousFrame_ = frame;
        ID3D11CommandList* list = nullptr;
        const HRESULT hr = deferred_->FinishCommandList(FALSE, &list);
        if (FAILED(hr) || !list) { Drop(list); error_ = "command-list creation failed"; return false; }
        if (recorded)
        {
            if (executeOriginal) executeOriginal(immediate, list, TRUE);
            else immediate->ExecuteCommandList(list, TRUE);
        }
        Drop(list);
        if (recorded && objectValid && lastDrawn_ > 0) objectFrame_ = frame;
        error_ = "none";
        return lastDrawn_ > 0;
    }
};

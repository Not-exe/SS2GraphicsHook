#pragma once
// Per-object motion blur for captured characters.
//
// The actor velocity pass writes, for every visible character pixel, how far
// that point moved on screen since last frame because the character moved
// or animated (camera motion removed). This pass blurs along that motion
// with the reconstruction filter of McGuire et al. 2012: the image is cut
// into 16-pixel tiles, each tile finds the strongest motion around it, and
// every pixel samples along that motion, weighting samples by depth so a
// moving character smears over the background behind it and the background
// shows through the character's own blurred edges, but nothing in front of
// the character is smeared.
//
// Runs on the render-resolution world image before upscaling. Only
// characters the shadow system captures are blurred; the camera's own
// motion is not.
// This header is included only by ContextHook.cpp, after CompileHookShader.
#include <d3d11.h>
#include <d3dcompiler.h>
#include <cstdint>
#include <cmath>
#include <cstring>

struct ActorMotionBlurConfig
{
    bool enabled = false;
    // Fraction of a frame's motion the blur covers (0.5 = film's 180-degree
    // shutter). Higher = longer streaks.
    float strength = 0.5f;
    float maxPixels = 32.0f; // Longest blur, render pixels (at most 32).
    UINT samples = 12;       // Taps per pixel (4-32).
    UINT debugView = 0;      // 1 = show the motion that drives the blur.
};

class ActorMotionBlur
{
public:
    using CompileFn = bool (*)(ID3D11Device*, const char*, const char*,
        const char*, const char*, const D3D_SHADER_MACRO*, ID3DBlob**);
    using ExecuteFn = void (STDMETHODCALLTYPE *)(ID3D11DeviceContext*,
        ID3D11CommandList*, BOOL);
private:
    static constexpr UINT kTile = 16;
    struct alignas(16) Constants
    {
        float size[2];
        float tileCount[2];
        float strength;
        float maxPixels;
        UINT samples;
        UINT debugView;
        // Projection terms that turn a depth-buffer value into view depth.
        float p22, p23, p32, p33;
        UINT frame;
        float padding[3];
    };
    static_assert(sizeof(Constants) == 64, "Motion blur constants layout");
    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* deferred_ = nullptr;
    ID3D11ComputeShader* tileCS_ = nullptr;
    ID3D11ComputeShader* neighborCS_ = nullptr;
    ID3D11ComputeShader* blurCS_ = nullptr;
    ID3D11Buffer* constants_ = nullptr;
    ID3D11Texture2D* tiles_[2]{};
    ID3D11ShaderResourceView* tileSRV_[2]{};
    ID3D11UnorderedAccessView* tileUAV_[2]{};
    ID3D11Texture2D* output_ = nullptr;
    ID3D11UnorderedAccessView* outputUAV_ = nullptr;
    UINT width_ = 0, height_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    const char* error_ = "not initialized";

    template<class T> static void Drop(T*& p) { if (p) { p->Release(); p = nullptr; } }
    void DropImages()
    {
        for (int i = 0; i < 2; ++i) { Drop(tileSRV_[i]); Drop(tileUAV_[i]); Drop(tiles_[i]); }
        Drop(outputUAV_); Drop(output_);
        width_ = height_ = 0;
        format_ = DXGI_FORMAT_UNKNOWN;
    }
    static const char* Source()
    {
        return R"AMB(
Texture2D<float4> SceneColor : register(t0);
Texture2D<float> SceneDepth : register(t1);
// xy: previous minus current pixel from the character's own motion;
// z: 1 where a captured character is the visible surface.
Texture2D<float4> ObjectMotion : register(t2);
Texture2D<float2> Tiles : register(t3);
RWTexture2D<float2> TileOut : register(u0);
RWTexture2D<float4> Result : register(u1);
cbuffer BlurConstants : register(b0)
{
    float2 Size;
    float2 TileCount;
    float Strength;
    float MaxPixels;
    uint Samples;
    uint DebugView;
    float P22, P23, P32, P33;
    uint Frame;
    float3 Padding;
};
static const int TileSize = 16;
// The blur a pixel's own motion asks for, limited to MaxPixels.
float2 BlurOf(float4 m)
{
    if (m.z < 0.5) return float2(0, 0);
    float2 v = m.xy * Strength;
    float len = length(v);
    return len > MaxPixels ? v * (MaxPixels / len) : v;
}
float ViewDepth(float z)
{
    float below = z * P23 - P22;
    return abs((P32 - z * P33) / (abs(below) > 1.e-7 ? below : 1.e-7));
}
// How surely the surface at depth a is in front of the one at depth b.
float Front(float a, float b)
{
    return saturate(1.0 - (a - b) / (0.25 + 0.02 * b));
}
float Cone(float dist, float len) { return saturate(1.0 - dist / len); }
float Cylinder(float dist, float len)
{
    return 1.0 - smoothstep(0.95 * len, 1.05 * len, dist);
}
// The strongest blur within each tile.
[numthreads(8, 8, 1)]
void TileMax(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= (uint2)TileCount)) return;
    int2 first = int2(id.xy) * TileSize;
    float2 best = 0;
    float bestLength = 0;
    [loop] for (int y = 0; y < TileSize; ++y)
    [loop] for (int x = 0; x < TileSize; ++x)
    {
        int2 p = first + int2(x, y);
        if (any(p >= int2(Size))) continue;
        float2 v = BlurOf(ObjectMotion.Load(int3(p, 0)));
        float len = dot(v, v);
        if (len > bestLength) { bestLength = len; best = v; }
    }
    TileOut[id.xy] = best;
}
// The strongest blur in each tile and its eight neighbours: a character
// moving across a tile edge still blurs into the next tile.
[numthreads(8, 8, 1)]
void NeighborMax(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= (uint2)TileCount)) return;
    float2 best = 0;
    float bestLength = 0;
    [unroll] for (int y = -1; y <= 1; ++y)
    [unroll] for (int x = -1; x <= 1; ++x)
    {
        int2 q = int2(id.xy) + int2(x, y);
        if (any(q < 0) || any(q >= int2(TileCount))) continue;
        float2 v = Tiles.Load(int3(q, 0));
        float len = dot(v, v);
        if (len > bestLength) { bestLength = len; best = v; }
    }
    TileOut[id.xy] = best;
}
[numthreads(8, 8, 1)]
void Blur(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= (uint2)Size)) return;
    int2 p = int2(id.xy);
    float4 color = SceneColor.Load(int3(p, 0));
    float4 own = ObjectMotion.Load(int3(p, 0));
    float2 around = Tiles.Load(int3(p / TileSize, 0));
    if (DebugView == 1)
    {
        // Red/green: this pixel's blur; blue: the blur reaching its tile.
        float2 v = BlurOf(own);
        Result[p] = float4(saturate(abs(v) / max(MaxPixels, 1.0)),
            saturate(length(around) / max(MaxPixels, 1.0)) * 0.6, 1);
        return;
    }
    float aroundLength = length(around);
    if (aroundLength < 0.5) { Result[p] = color; return; }
    float2 ownBlur = BlurOf(own);
    float ownLength = max(length(ownBlur), 0.5);
    float ownDepth = ViewDepth(SceneDepth.Load(int3(p, 0)));
    // A different offset per pixel and frame turns banding into fine grain
    // that the upscaler's accumulation removes.
    float jitter = frac(52.9829189 * frac(dot(float2(p), float2(0.06711056, 0.00583715))) +
        (float)(Frame & 1023u) * 0.61803398875);
    float weight = 1.0 / ownLength;
    float3 total = color.rgb * weight;
    uint count = clamp(Samples, 4u, 32u);
    [loop] for (uint i = 0; i < count; ++i)
    {
        float t = ((float)i + jitter) / (float)count - 0.5;
        float2 offset = around * t;
        int2 q = clamp(int2(floor(float2(p) + 0.5 + offset)), int2(0, 0), int2(Size) - 1);
        if (all(q == p)) continue;
        float dist = length(offset);
        float2 sampleBlur = BlurOf(ObjectMotion.Load(int3(q, 0)));
        float sampleLength = max(length(sampleBlur), 0.5);
        float sampleDepth = ViewDepth(SceneDepth.Load(int3(q, 0)));
        // A moving surface in front smears over this pixel; this pixel's
        // own motion lets what is behind it show through; two surfaces at
        // the same depth moving alike blend.
        float w = Front(sampleDepth, ownDepth) * Cone(dist, sampleLength) +
            Front(ownDepth, sampleDepth) * Cone(dist, ownLength) +
            Cylinder(dist, sampleLength) * Cylinder(dist, ownLength) * 2.0;
        total += SceneColor.Load(int3(q, 0)).rgb * w;
        weight += w;
    }
    Result[p] = float4(total / weight, color.a);
}
)AMB";
    }
    bool MakeShader(CompileFn compile, const char* entry, ID3D11ComputeShader** shader)
    {
        ID3DBlob* code = nullptr;
        bool ok = compile(device_, Source(), "ActorMotionBlur", entry,
            "cs_5_0", nullptr, &code) && code;
        if (ok) ok = SUCCEEDED(device_->CreateComputeShader(
            code->GetBufferPointer(), code->GetBufferSize(), nullptr, shader));
        Drop(code);
        return ok;
    }
    bool MakeImages(const D3D11_TEXTURE2D_DESC& source)
    {
        DropImages();
        if (source.SampleDesc.Count != 1 || !source.Width || !source.Height)
            return false;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = (source.Width + kTile - 1) / kTile;
        desc.Height = (source.Height + kTile - 1) / kTile;
        desc.MipLevels = desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R16G16_FLOAT;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        for (int i = 0; i < 2; ++i)
            if (FAILED(device_->CreateTexture2D(&desc, nullptr, &tiles_[i])) ||
                FAILED(device_->CreateShaderResourceView(tiles_[i], nullptr, &tileSRV_[i])) ||
                FAILED(device_->CreateUnorderedAccessView(tiles_[i], nullptr, &tileUAV_[i])))
            { DropImages(); return false; }
        desc.Width = source.Width;
        desc.Height = source.Height;
        desc.Format = source.Format;
        desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, &output_)) ||
            FAILED(device_->CreateUnorderedAccessView(output_, nullptr, &outputUAV_)))
        { DropImages(); return false; }
        width_ = source.Width; height_ = source.Height; format_ = source.Format;
        return true;
    }
    void Pass(ID3D11ComputeShader* shader, ID3D11ShaderResourceView* const inputs[4],
        ID3D11UnorderedAccessView* tileOut, ID3D11UnorderedAccessView* result,
        UINT width, UINT height)
    {
        ID3D11UnorderedAccessView* outputs[2] = { tileOut, result };
        ID3D11UnorderedAccessView* nullUAVs[2]{};
        ID3D11ShaderResourceView* nullSRVs[4]{};
        deferred_->CSSetShader(shader, nullptr, 0);
        deferred_->CSSetShaderResources(0, 4, inputs);
        deferred_->CSSetUnorderedAccessViews(0, 2, outputs, nullptr);
        deferred_->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
        deferred_->CSSetUnorderedAccessViews(0, 2, nullUAVs, nullptr);
        deferred_->CSSetShaderResources(0, 4, nullSRVs);
    }
public:
    ActorMotionBlur() = default;
    ActorMotionBlur(const ActorMotionBlur&) = delete;
    ActorMotionBlur& operator=(const ActorMotionBlur&) = delete;
    ~ActorMotionBlur() { if (!SS2IsProcessTerminating()) Shutdown(); }
    void Shutdown()
    {
        DropImages(); Drop(constants_); Drop(tileCS_); Drop(neighborCS_);
        Drop(blurCS_); Drop(deferred_); Drop(device_);
    }
    ID3D11Texture2D* Output() const { return output_; }
    const char* Error() const { return error_; }

    // objectMotion: this frame's character motion (same size as color).
    // projection: the world camera's projection (row-major), for depth.
    bool Execute(ID3D11DeviceContext* immediate, uint64_t frame,
        ID3D11Texture2D* color, ID3D11ShaderResourceView* colorSRV,
        ID3D11ShaderResourceView* depthSRV, ID3D11ShaderResourceView* objectMotion,
        const float projection[16], const ActorMotionBlurConfig& settings,
        CompileFn compile, ExecuteFn executeOriginal)
    {
        if (!immediate || !color || !colorSRV || !depthSRV || !objectMotion ||
            !projection || !compile || !settings.enabled)
        { error_ = "missing input"; return false; }
        ID3D11Device* current = nullptr;
        immediate->GetDevice(&current);
        if (!current) { error_ = "missing device"; return false; }
        if (current != device_)
        {
            Shutdown();
            device_ = current;
            device_->AddRef();
            D3D11_BUFFER_DESC cb{};
            cb.ByteWidth = sizeof(Constants);
            cb.Usage = D3D11_USAGE_DYNAMIC;
            cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(device_->CreateDeferredContext(0, &deferred_)) || !deferred_ ||
                !MakeShader(compile, "TileMax", &tileCS_) ||
                !MakeShader(compile, "NeighborMax", &neighborCS_) ||
                !MakeShader(compile, "Blur", &blurCS_) ||
                FAILED(device_->CreateBuffer(&cb, nullptr, &constants_)))
            {
                // Keep the device as a failed sentinel; do not recompile.
                Drop(constants_); Drop(tileCS_); Drop(neighborCS_);
                Drop(blurCS_); Drop(deferred_);
                current->Release();
                error_ = "shader setup failed";
                return false;
            }
        }
        current->Release();
        if (!deferred_ || !blurCS_) { error_ = "shader setup failed"; return false; }
        D3D11_TEXTURE2D_DESC desc{};
        color->GetDesc(&desc);
        // The motion must describe this very image.
        {
            ID3D11Resource* resource = nullptr;
            objectMotion->GetResource(&resource);
            D3D11_TEXTURE2D_DESC motionDesc{};
            if (resource) static_cast<ID3D11Texture2D*>(resource)->GetDesc(&motionDesc);
            if (resource) resource->Release();
            if (motionDesc.Width != desc.Width || motionDesc.Height != desc.Height)
            { error_ = "motion size differs from the image"; return false; }
        }
        if ((width_ != desc.Width || height_ != desc.Height || format_ != desc.Format) &&
            !MakeImages(desc))
        { error_ = "image setup failed"; return false; }
        Constants cb{};
        cb.size[0] = static_cast<float>(width_);
        cb.size[1] = static_cast<float>(height_);
        const UINT tilesX = (width_ + kTile - 1) / kTile;
        const UINT tilesY = (height_ + kTile - 1) / kTile;
        cb.tileCount[0] = static_cast<float>(tilesX);
        cb.tileCount[1] = static_cast<float>(tilesY);
        cb.strength = std::isfinite(settings.strength) ?
            (settings.strength < 0.0f ? 0.0f : (settings.strength > 2.0f ? 2.0f : settings.strength)) : 0.5f;
        // A tile only reaches its neighbours, so a blur longer than two
        // tiles would be cut off.
        cb.maxPixels = settings.maxPixels < 1.0f ? 1.0f :
            (settings.maxPixels > 32.0f ? 32.0f : settings.maxPixels);
        cb.samples = settings.samples < 4u ? 4u : (settings.samples > 32u ? 32u : settings.samples);
        cb.debugView = settings.debugView;
        cb.p22 = projection[10]; cb.p23 = projection[11];
        cb.p32 = projection[14]; cb.p33 = projection[15];
        cb.frame = static_cast<UINT>(frame & 0xffffffffu);

        deferred_->ClearState();
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(deferred_->Map(constants_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) ||
            !mapped.pData)
        {
            ID3D11CommandList* discarded = nullptr;
            deferred_->FinishCommandList(FALSE, &discarded);
            Drop(discarded);
            error_ = "constant upload failed";
            return false;
        }
        std::memcpy(mapped.pData, &cb, sizeof(cb));
        deferred_->Unmap(constants_, 0);
        deferred_->CSSetConstantBuffers(0, 1, &constants_);
        ID3D11ShaderResourceView* tileInputs[4] = { nullptr, nullptr, objectMotion, nullptr };
        Pass(tileCS_, tileInputs, tileUAV_[0], nullptr, tilesX, tilesY);
        ID3D11ShaderResourceView* neighborInputs[4] = { nullptr, nullptr, nullptr, tileSRV_[0] };
        Pass(neighborCS_, neighborInputs, tileUAV_[1], nullptr, tilesX, tilesY);
        ID3D11ShaderResourceView* blurInputs[4] = { colorSRV, depthSRV, objectMotion, tileSRV_[1] };
        Pass(blurCS_, blurInputs, nullptr, outputUAV_, width_, height_);
        ID3D11Buffer* nullCB = nullptr;
        deferred_->CSSetConstantBuffers(0, 1, &nullCB);
        ID3D11CommandList* list = nullptr;
        if (FAILED(deferred_->FinishCommandList(FALSE, &list)) || !list)
        { Drop(list); error_ = "command list failed"; return false; }
        if (executeOriginal) executeOriginal(immediate, list, TRUE);
        else immediate->ExecuteCommandList(list, TRUE);
        list->Release();
        error_ = "none";
        return true;
    }
};

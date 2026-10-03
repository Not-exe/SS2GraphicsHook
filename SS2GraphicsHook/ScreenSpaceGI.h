#pragma once

// Screen-space ray-traced GI with perspective-correct depth traversal.
// Additional bounces transport the previous indirect order over visible surfaces.
// This header is included only by ContextHook.cpp, after SSSCompileShader.
#include <d3d11.h>
#include <d3dcompiler.h>
#include <cstdint>
#include <cmath>
#include <cstring>

struct ScreenSpaceGIConfig
{
    bool enabled = false;
    float strength = 0.35f;
    float maxDistance = 8.0f;
    float thickness = 0.18f;
    float normalBias = 0.08f;
    float maxRadiance = 0.85f;
    UINT rays = 8;
    UINT steps = 32;
    UINT debugView = 0;
    UINT bounces = 1;       // 1-8 transport passes, including the first bounce.
    float bounceDecay = 0.5f; // 0-0.95 throughput per additional bounce.
};

class ScreenSpaceGI
{
    struct alignas(16) Constants
    {
        float size[2];
        float halfSize[2];
        float projection[16];
        float inverseProjection[16];
        float maxDistance;
        float thickness;
        float strength;
        float normalBias;
        UINT rays;
        UINT steps;
        float maxRadiance;
        UINT debugView;
        UINT bounceIndex;
        float bounceDecay;
        UINT accumulate;
        UINT padding;
        float jitter[2];
        float reserved[2];
    };
    static_assert(sizeof(Constants) == 208, "SSGI constant buffer mismatch");

    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* deferred_ = nullptr;
    ID3D11ComputeShader* traceCS_ = nullptr;
    ID3D11ComputeShader* resolveCS_ = nullptr;
    ID3D11Buffer* constants_ = nullptr;
    ID3D11Texture2D* bounce_[2]{};
    ID3D11ShaderResourceView* bounceSRV_[2]{};
    ID3D11UnorderedAccessView* bounceUAV_[2]{};
    ID3D11Texture2D* accumulated_[2]{};
    ID3D11ShaderResourceView* accumulatedSRV_[2]{};
    ID3D11UnorderedAccessView* accumulatedUAV_[2]{};
    ID3D11Texture2D* output_ = nullptr;
    ID3D11UnorderedAccessView* outputUAV_ = nullptr;
    bool multiBounceImages_ = false;
    UINT width_ = 0, height_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;

    template<class T> static void Drop(T*& p) { if (p) { p->Release(); p = nullptr; } }
    void DropImages()
    {
        for (int i = 0; i < 2; ++i)
        {
            Drop(bounceSRV_[i]); Drop(bounceUAV_[i]); Drop(bounce_[i]);
            Drop(accumulatedSRV_[i]); Drop(accumulatedUAV_[i]); Drop(accumulated_[i]);
        }
        Drop(outputUAV_); Drop(output_);
        width_ = height_ = 0;
        multiBounceImages_ = false;
        format_ = DXGI_FORMAT_UNKNOWN;
    }

    static const char* Shader()
    {
        return R"SSGI(
Texture2D<float4> SceneColor : register(t0);
Texture2D<float> SceneDepth : register(t1);
Texture2D<float4> Bounces : register(t2);
Texture2D<float4> PreviousAccumulated : register(t3);
RWTexture2D<float4> Result : register(u0);
RWTexture2D<float4> Accumulated : register(u1);
cbuffer GIConstants : register(b0)
{
    float2 Size;
    float2 HalfSize;
    row_major float4x4 Projection;
    row_major float4x4 InvProjection;
    float MaxDistance;
    float Thickness;
    float Strength;
    float NormalBias;
    uint Rays;
    uint Steps;
    float MaxRadiance;
    uint DebugView;
    uint BounceIndex;
    float BounceDecay;
    uint Accumulate;
    uint Padding;
    float2 Jitter; float2 Reserved;
};
bool ValidDepth(float z) { return z > 0.000001 && z < 0.999999; }
float3 ViewAt(int2 p)
{
    p = clamp(p, int2(0, 0), int2(Size) - 1);
    float z = SceneDepth.Load(int3(p, 0));
    float2 uv = (float2(p) + 0.5 - Jitter) / Size;
    float4 v = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, z, 1), InvProjection);
    return v.xyz / (abs(v.w) > 1.e-6 ? v.w : 1.e-6);
}
float3 NormalAt(int2 p, float3 center)
{
    int2 l = max(p - int2(1, 0), 0), r = min(p + int2(1, 0), int2(Size) - 1);
    int2 u = max(p - int2(0, 1), 0), d = min(p + int2(0, 1), int2(Size) - 1);
    float3 vl = ViewAt(l), vr = ViewAt(r), vu = ViewAt(u), vd = ViewAt(d);
    float3 dx = length(vr - center) < length(center - vl) ? vr - center : center - vl;
    float3 dy = length(vd - center) < length(center - vu) ? vd - center : center - vu;
    float3 n = cross(dx, dy);
    float n2 = dot(n, n);
    if (n2 < 1.e-9) return float3(0, 0, 0);
    n *= rsqrt(n2);
    return dot(n, -center) < 0 ? -n : n;
}
float Hash(int2 p)
{
    uint h = (uint)p.x * 1664525u + (uint)p.y * 1013904223u + 747796405u;
    h ^= h >> 16; h *= 2246822519u; h ^= h >> 13;
    return (float)(h & 65535u) / 65536.0;
}
// Transport only the previous indirect order, never the already-lit scene.
// Depth filtering prevents half-res source lookup from crossing silhouettes.
float3 PreviousIndirectAt(int2 p, float3 center)
{
    int2 base = int2(floor((float2(p) + 0.5) * 0.5 - 0.5));
    float3 total = 0;
    float totalWeight = 0;
    [unroll] for (int y = 0; y < 2; ++y)
    [unroll] for (int x = 0; x < 2; ++x)
    {
        int2 b = clamp(base + int2(x, y), 0, int2(HalfSize) - 1);
        float4 bounceSample = Bounces.Load(int3(b, 0));
        if (bounceSample.a < 0.5) continue;
        int2 q = min(b * 2 + int2(1, 1), int2(Size) - 1);
        if (!ValidDepth(SceneDepth.Load(int3(q, 0)))) continue;
        float tolerance = max(Thickness * 2.0, 0.08 + length(center) * 0.015);
        float w = saturate(1.0 - length(ViewAt(q) - center) / tolerance);
        total += bounceSample.rgb * w;
        totalWeight += w;
    }
    return totalWeight > 1.e-4 ? total / totalWeight : 0;
}
void StoreBounce(uint2 p, float4 value)
{
    Result[p] = value;
    if (Accumulate == 0) return;
    // Separate SRV/UAV accumulator images avoid requiring optional D3D11
    // typed float4 UAV loads. Bounce zero resets every pixel each frame.
    if (BounceIndex == 0) Accumulated[p] = value;
    else
    {
        float4 previous = PreviousAccumulated.Load(int3(p, 0));
        Accumulated[p] = float4(previous.rgb + value.rgb,
            max(previous.a, value.a));
    }
}

// Clip the segment in homogeneous space before perspective division.
bool ClipBoundary(float a, float b, inout float limit)
{
    if (a < 0) return false;
    if (b < 0) limit = min(limit, a / max(a - b, 1.e-8));
    return true;
}
float2 PixelOf(float4 clip)
{
    return float2(clip.x / clip.w * 0.5 + 0.5,
                  0.5 - clip.y / clip.w * 0.5) * Size + Jitter;
}
bool RayDepth(float3 rayPosition, out int2 pixel, out float gap)
{
    float4 clip = mul(float4(rayPosition,1),Projection);
    pixel = 0; gap = 0;
    if (clip.w <= 1.e-6 || clip.z < 0 || clip.z > clip.w) return false;
    float2 projected = PixelOf(clip);
    if (any(projected < 0) || any(projected >= Size)) return false;
    pixel = int2(projected);
    if (!ValidDepth(SceneDepth.Load(int3(pixel,0)))) return false;
    // Compare camera-axis depths, not radial distances from unrelated pixels.
    gap = abs(rayPosition.z) - abs(ViewAt(pixel).z);
    return true;
}
bool TraceRay(int2 originPixel, float3 start, float3 direction, out int2 hitPixel)
{
    hitPixel = 0;
    float3 end = start + direction * MaxDistance;
    float4 a = mul(float4(start,1),Projection);
    float4 b = mul(float4(end,1),Projection);
    float limit = 1;
    if (!ClipBoundary(a.w-1.e-5,b.w-1.e-5,limit) ||
        !ClipBoundary(a.z,b.z,limit) || !ClipBoundary(a.w-a.z,b.w-b.z,limit) ||
        !ClipBoundary(a.w+a.x,b.w+b.x,limit) ||
        !ClipBoundary(a.w-a.x,b.w-b.x,limit) ||
        !ClipBoundary(a.w+a.y,b.w+b.y,limit) ||
        !ClipBoundary(a.w-a.y,b.w-b.y,limit)) return false;
    end = lerp(start,end,limit * 0.9999);
    b = mul(float4(end,1),Projection);
    float2 screenDelta = PixelOf(b) - PixelOf(a);
    float span = max(abs(screenDelta.x),abs(screenDelta.y));
    if (span < 1.0) return false;
    uint count = min(Steps,(uint)ceil(span));
    float ka = 1.0/a.w, kb = 1.0/b.w;
    float3 qa = start*ka, qb = end*kb;
    float front = 0;
    [loop] for (uint j=1;j<=count;++j)
    {
        float fraction = (float)j/count;
        float3 rayPosition = lerp(qa,qb,fraction) / lerp(ka,kb,fraction);
        int2 q; float gap;
        if (!RayDepth(rayPosition,q,gap)) { front = fraction; continue; }
        if (all(q == originPixel)) { front = fraction; continue; }
        if (gap < 0) { front = fraction; continue; }
        // Refine the first crossing. Never accept an entire march-step's
        // thickness: a depth discontinuity must converge to a real thin hit.
        float back = fraction;
        [unroll] for (uint refine=0;refine<5;++refine)
        {
            float middle = (front+back)*0.5;
            float3 candidate = lerp(qa,qb,middle)/lerp(ka,kb,middle);
            int2 midPixel; float midGap;
            if (!RayDepth(candidate,midPixel,midGap)) return false;
            if (midGap >= 0) back=middle; else front=middle;
        }
        float3 refined = lerp(qa,qb,back)/lerp(ka,kb,back);
        if (!RayDepth(refined,q,gap) || gap < 0 || gap > Thickness ||
            all(q == originPixel)) return false;
        if (length(ViewAt(q)-start) < NormalBias*2.0) return false;
        hitPixel=q; return true;
    }
    return false;
}
[numthreads(8, 8, 1)]
void Trace(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= (uint2)HalfSize)) return;
    int2 p = min(int2(id.xy)*2 + int2(1,1),int2(Size)-1);
    if (!ValidDepth(SceneDepth.Load(int3(p,0))))
    { StoreBounce(id.xy,float4(0,0,0,0)); return; }
    float3 origin = ViewAt(p), normal = NormalAt(p,origin);
    if (dot(normal,normal) < 0.5)
    { StoreBounce(id.xy,float4(0,0,0,0)); return; }
    float3 helper = abs(normal.z)<0.8 ? float3(0,0,1) : float3(0,1,0);
    float3 tangent = normalize(cross(normal,helper));
    float3 bitangent = cross(normal,tangent);
    float rotation = Hash(int2(id.xy)+int2(BounceIndex*37,BounceIndex*53));
    float3 bounced=0; float hitCount=0;
    [loop] for(uint i=0;i<Rays;++i)
    {
        // Cosine-weighted hemisphere: receiver cosine is included in the PDF.
        // Golden-angle azimuth avoids coupling radial and angular strata.
        float radial = sqrt((i+0.5)/Rays);
        float angle = 6.2831853*frac(rotation+i*0.61803398875);
        float3 direction = normal*sqrt(1-radial*radial) +
            radial*(tangent*cos(angle)+bitangent*sin(angle));
        int2 q;
        if (!TraceRay(p,origin+normal*NormalBias,direction,q)) continue;
        float3 hit = ViewAt(q), hitNormal=NormalAt(q,hit);
        if (dot(hitNormal,-direction)<=0.01) continue;
        float3 light = BounceIndex==0 ? SceneColor.Load(int3(q,0)).rgb :
            PreviousIndirectAt(q,hit)*BounceDecay;
        // Radiance does not receive a second inverse-square attenuation here.
        // The angular ray distribution already accounts for source solid angle.
        bounced += min(max(light,0),MaxRadiance);
        hitCount += 1;
    }
    StoreBounce(id.xy,float4(bounced/max(Rays,1u),1.0+hitCount/max(Rays,1u)));
}
[numthreads(8, 8, 1)]
void Resolve(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= (uint2)Size)) return;
    int2 p = int2(id.xy);
    float4 color = SceneColor.Load(int3(p, 0));
    float z = SceneDepth.Load(int3(p, 0));
    if (DebugView == 2)
    {
        Result[p] = ValidDepth(z) ? float4(0, 0.75, 0, 1) : float4(0.75, 0, 0, 1);
        return;
    }
    if (!ValidDepth(z)) { Result[p] = color; return; }
    float3 center = ViewAt(p);
    float3 total = 0;
    float totalWeight = 0;
    float totalHits = 0;
    int2 base = int2(floor((float2(p) + 0.5) * 0.5 - 0.5));
    [unroll] for (int y = 0; y < 2; ++y)
    [unroll] for (int x = 0; x < 2; ++x)
    {
        int2 b = clamp(base + int2(x, y), 0, int2(HalfSize) - 1);
        float4 bounceSample = Bounces.Load(int3(b, 0));
        if (bounceSample.a < 0.5) continue;
        int2 q = min(b * 2 + int2(1, 1), int2(Size) - 1);
        float qz = SceneDepth.Load(int3(q, 0));
        if (!ValidDepth(qz)) continue;
        float delta = length(ViewAt(q) - center);
        float tolerance = max(Thickness * 2.0, 0.08 + length(center) * 0.015);
        float w = saturate(1.0 - delta / tolerance);
        total += bounceSample.rgb * w;
        totalHits += (bounceSample.a - 1.0) * w;
        totalWeight += w;
    }
    float3 gi = totalWeight > 1.e-4 ? total / totalWeight : 0;
    float hitFraction = totalWeight > 1.e-4 ? totalHits / totalWeight : 0;
    if (DebugView == 1)
    {
        // Magenta identifies valid depth with no nearby bounce. Green
        // identifies accepted rays even when the source color is dark.
        Result[p] = float4(saturate(gi * 8.0 +
            float3(0.18 * (1.0 - hitFraction), 0.35 * hitFraction,
                   0.18 * (1.0 - hitFraction))), 1);
        return;
    }
    if (DebugView == 3)
    {
        Result[p] = float4(0.75 * (1.0 - hitFraction),
            saturate(hitFraction * 2.0), 0, 1);
        return;
    }
    if (DebugView == 4)
    {
        Result[p] = float4(saturate(gi * Strength),1);
        return;
    }
    Result[p] = float4(saturate(color.rgb + gi * Strength), color.a);
}
)SSGI";
    }

    using CompileFn = bool (*)(ID3D11Device*, const char*, const char*,
        const char*, const char*, const D3D_SHADER_MACRO*, ID3DBlob**);
    bool MakeShaders(CompileFn compile)
    {
        ID3DBlob* trace = nullptr;
        ID3DBlob* resolve = nullptr;
        const bool ok = compile(device_, Shader(), "ScreenSpaceGI", "Trace",
                "cs_5_0", nullptr, &trace) &&
            compile(device_, Shader(), "ScreenSpaceGI", "Resolve",
                "cs_5_0", nullptr, &resolve);
        HRESULT hr = E_FAIL;
        if (ok)
        {
            hr = device_->CreateComputeShader(trace->GetBufferPointer(),
                trace->GetBufferSize(), nullptr, &traceCS_);
            if (SUCCEEDED(hr))
                hr = device_->CreateComputeShader(resolve->GetBufferPointer(),
                    resolve->GetBufferSize(), nullptr, &resolveCS_);
        }
        Drop(trace); Drop(resolve);
        if (FAILED(hr)) return false;
        D3D11_BUFFER_DESC cb{};
        cb.ByteWidth = sizeof(Constants);
        cb.Usage = D3D11_USAGE_DYNAMIC;
        cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        return SUCCEEDED(device_->CreateBuffer(&cb, nullptr, &constants_));
    }
    bool MakeImages(const D3D11_TEXTURE2D_DESC& source, bool multiBounce)
    {
        DropImages();
        if (source.Format != DXGI_FORMAT_R8G8B8A8_UNORM ||
            source.SampleDesc.Count != 1 || !source.Width || !source.Height)
            return false;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = (source.Width + 1) / 2;
        desc.Height = (source.Height + 1) / 2;
        desc.MipLevels = desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        for (int i = 0; i < (multiBounce ? 2 : 1); ++i)
        {
            if (FAILED(device_->CreateTexture2D(&desc, nullptr, &bounce_[i])) ||
                FAILED(device_->CreateShaderResourceView(bounce_[i], nullptr, &bounceSRV_[i])) ||
                FAILED(device_->CreateUnorderedAccessView(bounce_[i], nullptr, &bounceUAV_[i])))
            { DropImages(); return false; }
            if (multiBounce && (FAILED(device_->CreateTexture2D(&desc, nullptr, &accumulated_[i])) ||
                FAILED(device_->CreateShaderResourceView(accumulated_[i], nullptr, &accumulatedSRV_[i])) ||
                FAILED(device_->CreateUnorderedAccessView(accumulated_[i], nullptr, &accumulatedUAV_[i]))))
            { DropImages(); return false; }
        }
        desc.Width = source.Width;
        desc.Height = source.Height;
        desc.Format = source.Format;
        desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, &output_)) ||
            FAILED(device_->CreateUnorderedAccessView(output_, nullptr, &outputUAV_)))
        { DropImages(); return false; }
        multiBounceImages_ = multiBounce;
        width_ = source.Width; height_ = source.Height; format_ = source.Format;
        return true;
    }

public:
    ScreenSpaceGI() = default;
    ScreenSpaceGI(const ScreenSpaceGI&) = delete;
    ScreenSpaceGI& operator=(const ScreenSpaceGI&) = delete;
    ~ScreenSpaceGI() { Shutdown(); }
    void Shutdown()
    {
        DropImages(); Drop(constants_); Drop(traceCS_); Drop(resolveCS_);
        Drop(deferred_); Drop(device_);
    }
    ID3D11Texture2D* Output() const { return output_; }

    bool Execute(ID3D11DeviceContext* immediate, ID3D11Texture2D* color,
        ID3D11ShaderResourceView* colorSRV, ID3D11ShaderResourceView* depthSRV,
        const float projection[16], const float inverseProjection[16],
        const ScreenSpaceGIConfig& settings, CompileFn compile,
        void (STDMETHODCALLTYPE *executeOriginal)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL),
        float jitterX = 0.0f, float jitterY = 0.0f)
    {
        if (!immediate || !color || !colorSRV || !depthSRV || !projection ||
            !inverseProjection || !compile || !settings.enabled) return false;
        ID3D11Device* current = nullptr;
        immediate->GetDevice(&current);
        if (!current) return false;
        if (current != device_)
        {
            Shutdown();
            device_ = current;
            device_->AddRef();
            if (FAILED(device_->CreateDeferredContext(0, &deferred_)) ||
                !deferred_ || !MakeShaders(compile))
            {
                // Retain this device as a failed sentinel to avoid compiling
                // both shaders again on every frame after an unsupported path.
                Drop(constants_); Drop(traceCS_); Drop(resolveCS_); Drop(deferred_);
                current->Release(); return false;
            }
        }
        if (!deferred_) { current->Release(); return false; }
        current->Release();
        D3D11_TEXTURE2D_DESC desc{};
        color->GetDesc(&desc);
        const UINT bounceCount = settings.bounces < 1u ? 1u :
            (settings.bounces > 8u ? 8u : settings.bounces);
        const float decay = std::isfinite(settings.bounceDecay)
            ? (settings.bounceDecay < 0.0f ? 0.0f :
                (settings.bounceDecay > 0.95f ? 0.95f : settings.bounceDecay)) : 0.5f;
        const UINT passCount = decay == 0.0f ? 1u : bounceCount;
        const bool multiBounce = passCount > 1u;
        if ((width_ != desc.Width || height_ != desc.Height || format_ != desc.Format ||
             multiBounceImages_ != multiBounce) && !MakeImages(desc, multiBounce)) return false;
        Constants cb{};
        cb.size[0] = static_cast<float>(width_); cb.size[1] = static_cast<float>(height_);
        cb.halfSize[0] = static_cast<float>((width_ + 1) / 2);
        cb.halfSize[1] = static_cast<float>((height_ + 1) / 2);
        for (int i = 0; i < 16; ++i)
        { cb.projection[i] = projection[i]; cb.inverseProjection[i] = inverseProjection[i]; }
        cb.maxDistance = settings.maxDistance;
        cb.thickness = settings.thickness;
        cb.strength = settings.strength;
        cb.normalBias = settings.normalBias;
        cb.rays = settings.rays < 1u ? 1u : (settings.rays > 64u ? 64u : settings.rays);
        cb.steps = settings.steps < 4u ? 4u : (settings.steps > 128u ? 128u : settings.steps);
        cb.jitter[0] = std::isfinite(jitterX) ? jitterX : 0.0f;
        cb.jitter[1] = std::isfinite(jitterY) ? jitterY : 0.0f;
        cb.maxRadiance = settings.maxRadiance; cb.debugView = settings.debugView;
        cb.bounceDecay = decay;
        cb.accumulate = multiBounce ? 1u : 0u;
        deferred_->ClearState();
        ID3D11UnorderedAccessView* nullUAVs[2]{};
        ID3D11ShaderResourceView* nullSRVs[4]{};
        for (UINT bounce = 0; bounce < passCount; ++bounce)
        {
            cb.bounceIndex = bounce;
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(deferred_->Map(constants_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) ||
                !mapped.pData)
            {
                // Discard partially recorded work on failure.
                deferred_->ClearState();
                ID3D11CommandList* discarded = nullptr;
                deferred_->FinishCommandList(FALSE, &discarded);
                Drop(discarded);
                return false;
            }
            std::memcpy(mapped.pData, &cb, sizeof(cb));
            deferred_->Unmap(constants_, 0);
            deferred_->CSSetConstantBuffers(0, 1, &constants_);
            // Depth visualization reads no indirect lighting. Upload constants
            // once, then resolve directly without recording any trace dispatch.
            if (cb.debugView == 2) break;
            const UINT target = bounce & 1u;
            ID3D11ShaderResourceView* traceInputs[4] = {
                colorSRV, depthSRV, bounce == 0 ? nullptr : bounceSRV_[target ^ 1u],
                bounce == 0 ? nullptr : accumulatedSRV_[target ^ 1u] };
            ID3D11UnorderedAccessView* traceOutputs[2] = {
                bounceUAV_[target], accumulatedUAV_[target] };
            deferred_->CSSetShader(traceCS_, nullptr, 0);
            deferred_->CSSetShaderResources(0, 4, traceInputs);
            deferred_->CSSetUnorderedAccessViews(0, 2, traceOutputs, nullptr);
            deferred_->Dispatch(((width_ + 1) / 2 + 7) / 8,
                ((height_ + 1) / 2 + 7) / 8, 1);
            // Explicitly remove UAV/SRV bindings before swapping bounce images.
            deferred_->CSSetUnorderedAccessViews(0, 2, nullUAVs, nullptr);
            deferred_->CSSetShaderResources(0, 4, nullSRVs);
        }
        ID3D11UnorderedAccessView* nullUAV = nullptr;
        ID3D11ShaderResourceView* resolveInputs[3] = {
            colorSRV, depthSRV, cb.debugView == 2 ? nullptr :
                (multiBounce ? accumulatedSRV_[(passCount - 1u) & 1u] : bounceSRV_[0]) };
        deferred_->CSSetShader(resolveCS_, nullptr, 0);
        deferred_->CSSetShaderResources(0, 3, resolveInputs);
        deferred_->CSSetUnorderedAccessViews(0, 1, &outputUAV_, nullptr);
        deferred_->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);
        deferred_->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
        deferred_->CSSetShaderResources(0, 4, nullSRVs);
        ID3D11Buffer* nullCB = nullptr;
        deferred_->CSSetConstantBuffers(0, 1, &nullCB);
        ID3D11CommandList* list = nullptr;
        const HRESULT hr = deferred_->FinishCommandList(FALSE, &list);
        if (FAILED(hr) || !list) { Drop(list); return false; }
        if (executeOriginal) executeOriginal(immediate, list, TRUE);
        else immediate->ExecuteCommandList(list, TRUE);
        list->Release();
        return true;
    }
};

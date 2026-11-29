#pragma once
#include <d3d11.h>
#include <d3dcompiler.h>
#include <cmath>
#include <cstring>

struct MuzzleFlashShadowConfig
{
    bool enabled = false;
    // 1 = fire key, 2 = constant test light, 3 = detect the weapon's own
    // additive flash draw (no input polling).
    unsigned triggerMode = 3, fireKey = 1, durationMs = 90, repeatMs = 120;
    // Mode 3: an additive viewmodel draw present for longer than this is a
    // steady glow, not a shot, and stops retriggering the flash.
    unsigned sustainMs = 250;
    // Mode 3: the weapon model must jump at least this far toward the
    // camera in one frame (world units) to count as recoil from a shot.
    float kickThreshold = 0.008f;
    // Mode 1: only flash while the first-person weapon was drawn this frame.
    bool requireWeapon = true;
    float right = 0.20f, up = -0.12f, forward = 0.60f;
    float radius = 16.0f, thickness = 0.0f, normalBias = 0.02f;
    // Added light. The flash illuminates receivers; where the ray to the
    // muzzle is blocked no light is added, which is what forms the shadow.
    float intensity = 1.5f, color[3] = { 1.0f, 0.72f, 0.38f };
    float albedoFloor = 0.05f;
    // Optional extra darkening of blocked receivers, for builds where the
    // game already adds its own unshadowed muzzle light. 0 = off.
    float strength = 0.0f;
    unsigned steps = 32, debugView = 0;
};

// Reads current visible world depth. No history, CPU readback, or actor-map dependency.
// The flash is an added point light at the muzzle with screen-space shadows.
class MuzzleFlashShadows
{
public:
    using CompileFn = bool (*)(ID3D11Device*, const char*, const char*,
        const char*, const char*, const D3D_SHADER_MACRO*, ID3DBlob**);
    using ExecuteFn = void (STDMETHODCALLTYPE *)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
private:
    struct alignas(16) Constants
    {
        float size[2], jitter[2];
        float projection[16], inverseProjection[16];
        float light[3], radius;
        float strength, thickness, normalBias, pulse;
        UINT steps, debugView, maskWeapon, padding;
        float color[3], intensity;
        float albedoFloor, reserved[3];
    };
    static_assert(sizeof(Constants) == 224, "MuzzleFlashShadows CB layout");
    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* deferred_ = nullptr;
    ID3D11ComputeShader* shader_ = nullptr;
    ID3D11Buffer* constants_ = nullptr;
    ID3D11Texture2D* output_ = nullptr;
    ID3D11UnorderedAccessView* outputUAV_ = nullptr;
    UINT width_ = 0, height_ = 0;
    const char* error_ = "not initialized";
    template<class T> static void Drop(T*& p) { if (p) { p->Release(); p = nullptr; } }
    void DropImages()
    { Drop(outputUAV_); Drop(output_); width_ = height_ = 0; }
    static const char* Source()
    {
        return R"MFLASH(
Texture2D<float4> Scene : register(t0);
Texture2D<float> Depth : register(t1);
Texture2D<float> WeaponDepth : register(t2);
RWTexture2D<float4> Result : register(u0);
cbuffer FlashConstants : register(b0)
{
    float2 Size; float2 Jitter;
    row_major float4x4 Projection;
    row_major float4x4 InverseProjection;
    float3 Light; float Radius;
    float Strength; float Thickness; float NormalBias; float Pulse;
    uint Steps; uint DebugView; uint MaskWeapon; uint Padding;
    float3 FlashColor; float Intensity;
    float AlbedoFloor; float3 Reserved;
};
bool ValidDepth(float d) { return d > 0.000001 && d < 0.999999; }
float3 Reconstruct(int2 p, float d)
{
    float2 uv = (float2(p) + 0.5 - Jitter) / Size;
    float4 v = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, d, 1), InverseProjection);
    return v.xyz / (abs(v.w) > 1.e-6 ? v.w : 1.e-6);
}
float3 Neighbor(int2 p)
{
    p = clamp(p, int2(0,0), int2(Size) - 1);
    return Reconstruct(p, Depth.Load(int3(p,0)));
}
float3 NormalAt(int2 p, float3 center)
{
    float3 a = Neighbor(p + int2(1,0)) - center;
    float3 b = center - Neighbor(p - int2(1,0));
    float3 c = Neighbor(p + int2(0,1)) - center;
    float3 d = center - Neighbor(p - int2(0,1));
    float3 n = cross(dot(a,a) < dot(b,b) ? a : b, dot(c,c) < dot(d,d) ? c : d);
    float n2 = dot(n,n);
    if (n2 < 1.e-20) return 0;
    n *= rsqrt(n2);
    return dot(n,-center) < 0 ? -n : n;
}
float Occlusion(int2 pixel, float3 origin)
{
    float3 delta = Light - origin;
    [loop] for (uint i = 1; i <= Steps; ++i)
    {
        float3 ray = origin + delta * ((float)i / (Steps + 1.0));
        float4 clip = mul(float4(ray,1), Projection);
        if (clip.w <= 1.e-6) break;
        float2 uv = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
        float2 samplePixel = uv * Size + Jitter;
        if (any(samplePixel < 0) || any(samplePixel >= Size)) break;
        int2 q = int2(samplePixel);
        int2 offset = q - pixel;
        if (dot(float2(offset), float2(offset)) < 2.0) continue;
        float z = Depth.Load(int3(q,0));
        if (!ValidDepth(z)) continue;
        float3 surface = Reconstruct(q,z);
        float gap = abs(ray.z) - abs(surface.z);
        // The muzzle sits close to the eye, so geometry that hides a ray
        // point from the camera hides it from the flash as well: treat a
        // visible surface in front of the ray as a blocker of any depth.
        // The old thin-slab limit rejected exactly the useful case, a wall
        // several units behind an enemy. Thickness > 0 restores a limit.
        // The bias grows with distance to absorb per-pixel depth slope.
        float bias = NormalBias + abs(ray.z) * 0.004;
        if (gap > bias && (Thickness <= 0.0 || gap < Thickness)) return 1;
    }
    return 0;
}
[numthreads(8,8,1)]
void Main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= (uint2)Size)) return;
    int2 p = int2(id.xy);
    float4 color = Scene.Load(int3(p,0));
    float depth = Depth.Load(int3(p,0));
    if (!ValidDepth(depth)) { Result[p] = color; return; }
    if (MaskWeapon != 0 && ValidDepth(WeaponDepth.Load(int3(p,0))))
    { Result[p] = color; return; }
    float3 receiver = Reconstruct(p,depth);
    float distanceToLight = length(Light - receiver);
    float falloff = saturate(1.0 - distanceToLight / Radius);
    falloff *= falloff;
    if (DebugView == 2)
    { Result[p] = float4(lerp(color.rgb * 0.2, float3(1,0.5,0.05), falloff), color.a); return; }
    if (falloff <= 0 || Pulse <= 0)
    { Result[p] = DebugView == 1 ? float4(1,1,1,color.a) : color; return; }
    float3 normal = NormalAt(p,receiver);
    float blocked = Occlusion(p, receiver + normal * NormalBias);
    if (DebugView == 1)
    { Result[p] = float4(1.0 - blocked, 1.0 - blocked, 1.0 - blocked, color.a); return; }
    // Surfaces facing away from the muzzle receive nothing. An unknown
    // normal (silhouette pixel) is treated as facing the light.
    float facing = dot(normal,normal) > 0.5 ?
        saturate(dot(normal, normalize(Light - receiver))) : 1.0;
    // Preserve bright emissive surfaces, including any scene-space flash sprites.
    float peak = max(color.r, max(color.g,color.b));
    float protect = smoothstep(0.85,1.0,peak);
    float lit = falloff * Pulse * facing * (1.0 - blocked) * (1 - protect);
    // Scene color stands in for surface albedo; the floor keeps a flash
    // visible on surfaces that are nearly black under the room lighting.
    float3 added = FlashColor * Intensity * lit * (color.rgb + AlbedoFloor);
    float shadow = blocked * falloff * Pulse * Strength * (1 - protect);
    Result[p] = float4(saturate(color.rgb * (1 - shadow) + added), color.a);
}
)MFLASH";
    }
public:
    MuzzleFlashShadows() = default;
    MuzzleFlashShadows(const MuzzleFlashShadows&) = delete;
    MuzzleFlashShadows& operator=(const MuzzleFlashShadows&) = delete;
    ~MuzzleFlashShadows() { if (!SS2IsProcessTerminating()) Shutdown(); }
    void Shutdown()
    {
        DropImages(); Drop(constants_); Drop(shader_); Drop(deferred_); Drop(device_);
        error_ = "not initialized";
    }
    const char* Error() const { return error_; }
    ID3D11Texture2D* Output() const { return output_; }
    // Prewarm at the first valid world handoff, so the first shot doesn't compile shaders.
    bool Prepare(ID3D11DeviceContext* immediate, ID3D11Texture2D* color, CompileFn compile)
    {
        if (!immediate || !color || !compile) { error_ = "missing input"; return false; }
        ID3D11Device* current = nullptr;
        immediate->GetDevice(&current);
        if (!current) { error_ = "missing device"; return false; }
        if (current != device_)
        {
            Shutdown(); device_ = current; current = nullptr; // own GetDevice reference
            ID3DBlob* code = nullptr;
            bool ok = SUCCEEDED(device_->CreateDeferredContext(0,&deferred_)) && deferred_ &&
                compile(device_,Source(),"MuzzleFlashShadows","Main","cs_5_0",nullptr,&code);
            if (ok) ok = code && SUCCEEDED(device_->CreateComputeShader(
                code->GetBufferPointer(),code->GetBufferSize(),nullptr,&shader_));
            Drop(code);
            D3D11_BUFFER_DESC desc{};
            desc.ByteWidth = sizeof(Constants); desc.Usage = D3D11_USAGE_DYNAMIC;
            desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER; desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (ok) ok = SUCCEEDED(device_->CreateBuffer(&desc,nullptr,&constants_));
            if (!ok)
            {
                // Retain device identity; retry only after reset or device change.
                Drop(constants_); Drop(shader_); Drop(deferred_);
                error_ = "shader/context/constant-buffer setup failed";
                return false;
            }
        }
        Drop(current);
        if (!shader_ || !deferred_ || !constants_) return false;
        D3D11_TEXTURE2D_DESC desc{}; color->GetDesc(&desc);
        if (desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM || desc.SampleDesc.Count != 1 ||
            desc.ArraySize != 1 || desc.MipLevels != 1 || !desc.Width || !desc.Height)
        { error_ = "requires single-sample RGBA8 world color"; return false; }
        if (width_ != desc.Width || height_ != desc.Height || !outputUAV_)
        {
            DropImages();
            desc.Usage = D3D11_USAGE_DEFAULT; desc.CPUAccessFlags = 0; desc.MiscFlags = 0;
            desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
            if (FAILED(device_->CreateTexture2D(&desc,nullptr,&output_)) ||
                FAILED(device_->CreateUnorderedAccessView(output_,nullptr,&outputUAV_)))
            { DropImages(); error_ = "output allocation failed"; return false; }
            width_ = desc.Width; height_ = desc.Height;
        }
        error_ = "none"; return true;
    }
    bool Execute(ID3D11DeviceContext* immediate, ID3D11ShaderResourceView* color,
        ID3D11ShaderResourceView* depth, ID3D11ShaderResourceView* weapon,
        const float projection[16], const float inverseProjection[16], const float jitter[2],
        const MuzzleFlashShadowConfig& cfg, float pulse, ExecuteFn executeOriginal)
    {
        if (!immediate || !color || !depth || !projection || !inverseProjection || !jitter ||
            !outputUAV_ || !deferred_ || !constants_ || !shader_) return false;
        if (!std::isfinite(pulse) || pulse <= 0) return false;
        Constants cb{};
        cb.size[0] = static_cast<float>(width_); cb.size[1] = static_cast<float>(height_);
        std::memcpy(cb.jitter,jitter,sizeof(cb.jitter));
        std::memcpy(cb.projection,projection,sizeof(cb.projection));
        std::memcpy(cb.inverseProjection,inverseProjection,sizeof(cb.inverseProjection));
        // Determine forward handedness from a point on the center viewing ray.
        const float z = 0.5f * inverseProjection[10] + inverseProjection[14];
        const float w = 0.5f * inverseProjection[11] + inverseProjection[15];
        const float forwardSign = w != 0.0f && z / w < 0.0f ? -1.0f : 1.0f;
        cb.light[0] = cfg.right; cb.light[1] = cfg.up; cb.light[2] = cfg.forward * forwardSign;
        cb.radius = cfg.radius; cb.strength = cfg.strength; cb.thickness = cfg.thickness;
        cb.normalBias = cfg.normalBias; cb.pulse = pulse > 1.0f ? 1.0f : pulse;
        cb.steps = cfg.steps; cb.debugView = cfg.debugView; cb.maskWeapon = weapon ? 1u : 0u;
        std::memcpy(cb.color,cfg.color,sizeof(cb.color));
        cb.intensity = cfg.intensity; cb.albedoFloor = cfg.albedoFloor;
        deferred_->ClearState();
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(deferred_->Map(constants_,0,D3D11_MAP_WRITE_DISCARD,0,&mapped)) || !mapped.pData)
        { error_ = "constant-buffer map failed"; return false; }
        std::memcpy(mapped.pData,&cb,sizeof(cb)); deferred_->Unmap(constants_,0);
        ID3D11ShaderResourceView* inputs[3] = {color,depth,weapon};
        deferred_->CSSetShader(shader_,nullptr,0);
        deferred_->CSSetConstantBuffers(0,1,&constants_);
        deferred_->CSSetShaderResources(0,3,inputs);
        deferred_->CSSetUnorderedAccessViews(0,1,&outputUAV_,nullptr);
        deferred_->Dispatch((width_+7)/8,(height_+7)/8,1);
        ID3D11UnorderedAccessView* nullUAV = nullptr;
        ID3D11ShaderResourceView* nullSRVs[3]{};
        deferred_->CSSetUnorderedAccessViews(0,1,&nullUAV,nullptr);
        deferred_->CSSetShaderResources(0,3,nullSRVs);
        ID3D11CommandList* list = nullptr;
        HRESULT hr = deferred_->FinishCommandList(FALSE,&list);
        if (FAILED(hr) || !list)
        { Drop(list); error_ = "command-list creation failed"; return false; }
        if (executeOriginal) executeOriginal(immediate,list,TRUE);
        else immediate->ExecuteCommandList(list,TRUE);
        Drop(list); error_ = "none"; return true;
    }
};

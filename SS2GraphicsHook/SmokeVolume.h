#pragma once
// Volumetric smoke with shadowing.
//
// The game draws smoke and mist as flat alpha-blended particle sprites. Each
// such draw is drawn once more, with the game's own shaders and its own depth
// test, into a private image that keeps what the smoke added to each pixel
// and how much of the scene still shows through it. Only smoke the game
// itself shows is used, so nothing can appear through walls.
// The full pass then
//  - recovers the scene behind the smoke (colour = smoke + seen-through *
//    behind), so the smoke can be redrawn over it;
//  - softens the smoke: it is blurred a little, never across a change in
//    the scene's depth, which smooths the straight seams where the game's
//    flat sprites cut into walls and floors;
//  - gives it body: an animated noise in world space thickens and thins it;
//  - shadows it: the smoke is taken to fill a layer of given thickness in
//    front of whatever is behind it. From each pixel a ray is stepped toward
//    the strongest nearby engine lights (or straight up when none is known),
//    adding up the smoke it passes through: smoke away from the light
//    darkens, and dense smoke casts a soft shadow on the scene.
// Every input is the game's own image and depth for this frame, so the
// result is as steady as the game's smoke.
// Runs on the render-resolution world image before upscaling.
// This header is included only by ContextHook.cpp, after CompileHookShader.
#include <d3d11.h>
#include <d3dcompiler.h>
#include <cstdint>
#include <cmath>
#include <cstring>

struct SmokeVolumeConfig
{
    bool enabled = false;
    UINT particleStride = 24;     // Vertex size of the game's particle sprites.
    UINT particleTexture = 64;    // Their texture width (0 = any).
    float minCoverage = 0.15f;    // Least average opacity of a smoke texture (flakes are less).
    float thickness = 2.0f;       // Depth of the smoke layer in front of the scene (world units).
    float softness = 6.0f;        // Blur radius for the sprite seams (render pixels).
    float shadow = 1.0f;          // How strongly smoke blocks light.
    float selfShadow = 0.8f;      // How much of that darkens the smoke itself.
    float sceneShadow = 0.4f;     // How much of that darkens the scene behind.
    float ambient = 0.4f;         // Light that reaches shadowed places anyway.
    float reach = 8.0f;           // How far toward the light to look (world units).
    float noise = 0.7f;           // Strength of the smoke's wisps (0-1).
    float noiseScale = 0.8f;      // Size of that pattern: larger = finer.
    float density = 1.5f;         // Thickness of the smoke against the game's (1 = same).
    float brightness = 1.1f;      // Brightness of the smoke against the game's (1 = same).
    float stretch = 0.3f;         // Wisps: height of the pattern against its width (lower = longer).
    float rise = 0.6f;            // How fast the wisps travel upward (world units a second).
    float sharpness = 2.0f;       // How thin and distinct the wisps are.
    float warp = 0.8f;            // How much the wisps twist and curl.
    float wispDistance = 3.0f;    // Farthest the wisp pattern is placed from the camera (world units).
    UINT steps = 12;              // Steps per shadow ray (4-32).
    UINT upAxis = 2;              // World up axis (light from above when no lights).
    UINT debugView = 0;           // 1 = smoke, 2 = smoke light, 3 = scene shadow, 4 = behind, 5 = untouched.
};

class SmokeVolume
{
public:
    using CompileFn = bool (*)(ID3D11Device*, const char*, const char*,
        const char*, const char*, const D3D_SHADER_MACRO*, ID3DBlob**);
    using ExecuteFn = void (STDMETHODCALLTYPE *)(ID3D11DeviceContext*,
        ID3D11CommandList*, BOOL);
    using SetTargetsFn = void (STDMETHODCALLTYPE *)(ID3D11DeviceContext*,
        UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*,
        UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*);
    static constexpr UINT kLights = 8;
private:
    struct alignas(16) Constants
    {
        float inverseProjection[16];
        float projection[16];
        float inverseView[16];
        float lights[kLights][4]; // View-space position; w: strength.
        float up[4];              // World up in view space; w: light count.
        float size[2];
        float time;
        float thickness;
        float softness;
        float shadow;
        float selfShadow;
        float sceneShadow;
        float ambient;
        float reach;
        float noise;
        float noiseScale;
        UINT steps;
        UINT debugView;
        UINT reversed;
        float padding;
        float density;
        float brightness;
        float stretch;
        float rise;
        float sharpness;
        float warp;
        UINT upIndex;
        float wispDistance;
    };
    static_assert(sizeof(Constants) == 432, "Smoke constants layout");

    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* deferred_ = nullptr;
    ID3D11ComputeShader* shader_ = nullptr;
    ID3D11ComputeShader* softenShader_ = nullptr;
    ID3D11Buffer* constants_ = nullptr;
    ID3D11BlendState* accumulate_ = nullptr;
    ID3D11Texture2D* smoke_ = nullptr;
    ID3D11RenderTargetView* smokeRTV_ = nullptr;
    ID3D11ShaderResourceView* smokeSRV_ = nullptr;
    ID3D11Texture2D* soft_ = nullptr;
    ID3D11ShaderResourceView* softSRV_ = nullptr;
    ID3D11UnorderedAccessView* softUAV_ = nullptr;
    ID3D11Texture2D* output_ = nullptr;
    ID3D11UnorderedAccessView* outputUAV_ = nullptr;
    UINT width_ = 0, height_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    uint64_t frame_ = UINT64_MAX;
    bool reversed_ = false;
    UINT draws_ = 0;
    bool setupFailed_ = false;
    const char* error_ = "not initialized";

    template<class T> static void Drop(T*& p) { if (p) { p->Release(); p = nullptr; } }
    void DropImages()
    {
        Drop(smokeSRV_); Drop(smokeRTV_); Drop(smoke_);
        Drop(softSRV_); Drop(softUAV_); Drop(soft_);
        Drop(outputUAV_); Drop(output_);
        width_ = height_ = 0;
        format_ = DXGI_FORMAT_UNKNOWN;
        frame_ = UINT64_MAX;
    }
    static const char* Source()
    {
        return R"SMK(
Texture2D<float4> SceneColor : register(t0);
Texture2D<float> SceneDepth : register(t1);
// rgb: what the smoke added; a: how much of the scene still shows through.
Texture2D<float4> Smoke : register(t2);
Texture2D<float4> SmokeSoft : register(t3); // The same, softened.
RWTexture2D<float4> Result : register(u0);
RWTexture2D<float4> SoftOut : register(u1);
cbuffer SmokeConstants : register(b0)
{
    row_major float4x4 InverseProjection;
    row_major float4x4 Projection;
    row_major float4x4 InverseView;
    float4 Lights[8];
    float4 Up;
    float2 Size;
    float Time;
    float Thickness;
    float Softness;
    float Shadow;
    float SelfShadow;
    float SceneShadow;
    float Ambient;
    float Reach;
    float NoiseAmount;
    float NoiseScale;
    uint Steps;
    uint DebugView;
    uint Reversed;
    float Padding;
    float Density;
    float Brightness;
    float Stretch;
    float Rise;
    float Sharpness;
    float Warp;
    uint UpIndex;
    float WispDistance;
};
float3 ViewPosition(int2 p, float z)
{
    float2 uv = (float2(p) + 0.5) / Size;
    float4 v = mul(float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, z, 1.0), InverseProjection);
    return v.xyz / v.w;
}
float3 ScenePoint(int2 q) { return ViewPosition(q, SceneDepth.Load(int3(q, 0))); }
float2 ScreenOf(float3 v)
{
    float4 c = mul(float4(v, 1.0), Projection);
    float2 ndc = c.xy / (abs(c.w) > 1.e-6 ? c.w : 1.e-6);
    return float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5) * Size;
}
float Hash(float3 p)
{
    p = frac(p * 0.3183099 + 0.1);
    p *= 17.0;
    return frac(p.x * p.y * p.z * (p.x + p.y + p.z));
}
float ValueNoise(float3 x)
{
    float3 i = floor(x), f = frac(x);
    f = f * f * (3.0 - 2.0 * f);
    return lerp(lerp(lerp(Hash(i), Hash(i + float3(1, 0, 0)), f.x),
                     lerp(Hash(i + float3(0, 1, 0)), Hash(i + float3(1, 1, 0)), f.x), f.y),
                lerp(lerp(Hash(i + float3(0, 0, 1)), Hash(i + float3(1, 0, 1)), f.x),
                     lerp(Hash(i + float3(0, 1, 1)), Hash(i + float3(1, 1, 1)), f.x), f.y), f.z);
}
// Billowing pattern in world space, drifting slowly; about 1 on average.
// Rising wisps: long thin strands of smoke with gaps between them. The
// pattern is stretched along the world's up axis and drifts upward; a
// second noise bends it (domain warping) so strands twist and curl, and
// "ridged" noise (bright where the noise crosses its middle) draws the
// strands as thin lines rather than round blobs. About 1 on average.
float Ridge(float3 x)
{
    float r = 1.0 - abs(ValueNoise(x) * 2.0 - 1.0);
    return pow(saturate(r), max(Sharpness, 0.1));
}
float Body(float3 world)
{
    float up = UpIndex == 0 ? world.x : (UpIndex == 1 ? world.y : world.z);
    float2 across = UpIndex == 0 ? world.yz : (UpIndex == 1 ? world.xz : world.xy);
    float3 x = float3(across * NoiseScale,
        (up - Rise * Time) * NoiseScale * max(Stretch, 0.02));
    // Bend the strands; the bend itself drifts slowly.
    float3 bend = float3(ValueNoise(x * 0.5 + float3(3.1, 7.7, 0.13 * Time)),
                         ValueNoise(x * 0.5 + float3(9.2, 1.3, 0.11 * Time)), 0.0) - 0.5;
    x += bend * (Warp * 2.0);
    // Two octaves: a finer third one shimmered as the camera moved.
    float n = Ridge(x) * 0.65 + Ridge(x * 2.07 + 5.3) * 0.35;
    // Ridges of this kind average about 1/(Sharpness+1).
    return n * (max(Sharpness, 0.1) + 1.0);
}
// The smoke layer softened, never across a jump in the scene's depth (so it
// does not spill over the edges of objects in front).
[numthreads(8, 8, 1)]
void Soften(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= (uint2)Size)) return;
    int2 p = int2(id.xy);
    float centre = length(ScenePoint(p));
    float tolerance = 0.3 + 0.04 * centre;
    float4 sum = 0;
    float weight = 0.0;
    float stride = max(Softness, 0.0) / 3.0;
    [loop] for (int y = -3; y <= 3; ++y)
    [loop] for (int x = -3; x <= 3; ++x)
    {
        int2 q = clamp(p + int2(round(float2(x, y) * stride)), int2(0, 0), int2(Size) - 1);
        float d = length(ScenePoint(q));
        float w = exp(-0.11 * (float)(x * x + y * y)) * exp(-abs(d - centre) / tolerance);
        sum += Smoke.Load(int3(q, 0)) * w;
        weight += w;
    }
    SoftOut[p] = weight > 1.e-5 ? sum / weight : Smoke.Load(int3(p, 0));
}
// The light reaching `from` past the smoke: a ray stepped toward the light
// (or straight up), adding up the smoke it passes through. At each step the
// smoke seen on screen there is taken to fill a layer Thickness deep in
// front of the scene surface behind it.
float LightThrough(float3 from, float3 light, bool isPoint, float jitter, bool onSurface)
{
    float3 dir = isPoint ? light - from : Up.xyz;
    float len = isPoint ? min(length(dir), Reach) : Reach;
    dir = normalize(dir);
    uint n = clamp(Steps, 4u, 32u);
    float stepLen = len / (float)n;
    float amount = 0.0;
    [loop] for (uint i = 0; i < n; ++i)
    {
        float3 s = from + dir * (((float)i + jitter) * stepLen);
        if (s.z > -0.05) break;
        float2 px = ScreenOf(s);
        if (any(px < 1.0) || any(px > Size - 2.0)) break;
        int2 q = int2(px);
        float density = 1.0 - SmokeSoft.Load(int3(q, 0)).a;
        if (density < 0.01) continue;
        // The smoke seen on screen along the way, with no test against the
        // room's surfaces: any such test (smoke counted only near walls, or
        // only clear of them) shaded corners and edges like ambient
        // occlusion when standing inside the smoke.
        float inside = 1.0;
        amount += density * inside * stepLen / max(Thickness, 0.05);
    }
    return exp(-amount * Shadow);
}
[numthreads(8, 8, 1)]
void Main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= (uint2)Size)) return;
    int2 p = int2(id.xy);
    float4 color = SceneColor.Load(int3(p, 0));
    // 5 = pass the game's image through untouched (the smoke is still
    // captured): to tell flicker of the game's own smoke from this pass.
    if (DebugView == 5) { Result[p] = color; return; }
    float3 scene = ScenePoint(p);
    float4 raw = Smoke.Load(int3(p, 0));
    float4 soft = SmokeSoft.Load(int3(p, 0));
    float density = saturate(1.0 - soft.a);
    bool hasSmoke = density > 0.003;
    // A fixed per-pixel offset for the shadow steps. It used to change every
    // frame, which the upscaler cannot settle while the camera moves, and the
    // shadows shimmered when turning or strafing.
    float jitter = frac(52.9829189 * frac(dot(float2(p), float2(0.06711056, 0.00583715))));
    float sceneDistance = length(scene);
    // Middle of the smoke layer in front of the surface.
    float3 middle = scene * max(0.05, 1.0 - 0.5 * Thickness / max(sceneDistance, 1.e-3));
    // The two strongest lights for this place, blended by strength.
    float3 light = 0, light2 = 0;
    float best = 0.0, second = 0.0;
    uint count = (uint)Up.w;
    [loop] for (uint l = 0; l < count && l < 8u; ++l)
    {
        float3 d = Lights[l].xyz - scene;
        float score = Lights[l].w / (1.0 + dot(d, d));
        if (score > best) { second = best; light2 = light; best = score; light = Lights[l].xyz; }
        else if (score > second) { second = score; light2 = Lights[l].xyz; }
    }
    bool isPoint = best > 0.0;
    float share = second > 0.0 ? second / (best + second) : 0.0;
    float sceneLit = 1.0;
    [branch] if (SceneShadow > 0.0)
    {
        sceneLit = LightThrough(scene, light, isPoint, jitter, true);
        [branch] if (share > 0.02)
            sceneLit = lerp(sceneLit, LightThrough(scene, light2, true, jitter, true), share);
    }
    float sceneLight = lerp(1.0, Ambient + (1.0 - Ambient) * sceneLit, SceneShadow);
    if (DebugView == 3) { Result[p] = float4(sceneLight.xxx, color.a); return; }
    if (!hasSmoke)
    {
        Result[p] = DebugView ? float4(color.rgb * 0.25, color.a)
            : float4(color.rgb * sceneLight, color.a);
        return;
    }
    if (DebugView == 1) { Result[p] = float4(density, density * 0.5, 0.0, color.a); return; }
    // The scene behind the smoke, without it (from the smoke exactly as the
    // game drew it here).
    float3 behind = raw.a >= 0.04 ? max(color.rgb - raw.rgb, 0.0) / raw.a : color.rgb;
    if (DebugView == 4) { Result[p] = float4(behind, color.a); return; }
    // The wisps are placed along the view ray no farther than WispDistance.
    // Placed on whatever lies behind the smoke, they were painted onto the
    // far walls and the ceiling, as a texture on those surfaces.
    // Taken at one point at a fixed distance, the pattern slid through the
    // world with the camera and flickered when walking toward or away from
    // the smoke. It is instead averaged along the view ray, like light
    // passing through a volume: moving only changes the ends of the ray, so
    // the pattern changes smoothly. The average is flatter than a single
    // sample, so its contrast is restored.
    // The same length for every pixel: tied to what lies behind, it jumped
    // at the edges of objects as they moved across the view.
    float reachOut = max(WispDistance, 0.1) * 2.0;
    float3 dirView = scene / max(sceneDistance, 1.e-3);
    float sum = 0.0;
    [unroll] for (int k = 0; k < 5; ++k)
    {
        float t = reachOut * ((float)k + 0.5) / 5.0;
        sum += Body(mul(float4(dirView * t, 1.0), InverseView).xyz);
    }
    float averaged = max(1.0 + (sum / 5.0 - 1.0) * 1.8, 0.0);
    float body = lerp(1.0, averaged, saturate(NoiseAmount));
    // Thicken in optical depth, so thin wisps and dense cores keep their
    // look: the game's own opacity becomes 1 - (1 - opacity)^(Density*body).
    float depthIn = -log(max(1.0 - density, 1.e-4));
    float shaped = 1.0 - exp(-depthIn * max(Density, 0.0) * body);
    float3 added = soft.rgb * (shaped / max(density, 1.e-4)) * Brightness;
    float smokeLit = 1.0;
    [branch] if (SelfShadow > 0.0)
    {
        // The smoke's own shading: the smoke seen on screen toward the light,
        // not tied to the room's surfaces.
        smokeLit = LightThrough(middle, light, isPoint, jitter, false);
        [branch] if (share > 0.02)
            smokeLit = lerp(smokeLit, LightThrough(middle, light2, true, jitter, false), share);
    }
    // Shading around the smoke's own brightness: the side toward the light
    // brightens as the far side darkens, instead of all of it dimming.
    float smokeLight = lerp(1.0, (Ambient + (1.0 - Ambient) * smokeLit) /
        (Ambient + (1.0 - Ambient) * 0.75), SelfShadow);
    if (DebugView == 2) { Result[p] = float4(smokeLight.xxx, color.a); return; }
    // Applied as a change to the game's own image rather than rebuilding
    // the pixel: the game's smoke reaches the final image slightly altered
    // (the ambient-occlusion transfer runs after it), so the rebuilt pixel
    // never quite matched, and the mismatch flickered as the view moved.
    // As a change, it is exactly nothing when nothing is changed, and any
    // error in the scene recovered behind the smoke is scaled by how much
    // the see-through amount changes.
    float3 behindEstimate = raw.a > 0.1 ? max(color.rgb - raw.rgb, 0.0) / raw.a : color.rgb;
    float throughChange = saturate(1.0 - shaped) * sceneLight - raw.a;
    float3 changed = color.rgb + (added * smokeLight - raw.rgb) + throughChange * behindEstimate;
    Result[p] = float4(max(changed, 0.0), color.a);
}
)SMK";
    }
    bool MakeShader(CompileFn compile, const char* entry, ID3D11ComputeShader** shader)
    {
        ID3DBlob* code = nullptr;
        const bool ok = compile(device_, Source(), "SmokeVolume", entry, "cs_5_0", nullptr, &code) &&
            code && SUCCEEDED(device_->CreateComputeShader(code->GetBufferPointer(),
                code->GetBufferSize(), nullptr, shader));
        Drop(code);
        return ok;
    }
    bool Device(ID3D11DeviceContext* context, CompileFn compile)
    {
        ID3D11Device* current = nullptr;
        context->GetDevice(&current);
        if (!current) { error_ = "missing device"; return false; }
        if (current == device_) { current->Release(); return !setupFailed_; }
        Shutdown();
        device_ = current;
        D3D11_BLEND_DESC blend{};
        auto& rt = blend.RenderTarget[0];
        rt.BlendEnable = TRUE;
        rt.SrcBlend = D3D11_BLEND_SRC_ALPHA;
        rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        rt.BlendOp = D3D11_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D11_BLEND_ZERO;
        rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        D3D11_BUFFER_DESC cb{};
        cb.ByteWidth = sizeof(Constants);
        cb.Usage = D3D11_USAGE_DYNAMIC;
        cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        bool ok = SUCCEEDED(device_->CreateBlendState(&blend, &accumulate_)) &&
            SUCCEEDED(device_->CreateBuffer(&cb, nullptr, &constants_)) &&
            SUCCEEDED(device_->CreateDeferredContext(0, &deferred_)) && deferred_ &&
            compile && MakeShader(compile, "Main", &shader_) &&
            MakeShader(compile, "Soften", &softenShader_);
        setupFailed_ = !ok;
        if (!ok) error_ = "shader setup failed";
        return ok;
    }
    bool Images(ID3D11Texture2D* color)
    {
        D3D11_TEXTURE2D_DESC source{};
        color->GetDesc(&source);
        if (smoke_ && width_ == source.Width && height_ == source.Height &&
            format_ == source.Format)
            return true;
        DropImages();
        if (source.SampleDesc.Count != 1 || !source.Width || !source.Height) return false;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = source.Width;
        desc.Height = source.Height;
        desc.MipLevels = desc.ArraySize = 1;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        bool ok = SUCCEEDED(device_->CreateTexture2D(&desc, nullptr, &smoke_)) &&
            SUCCEEDED(device_->CreateRenderTargetView(smoke_, nullptr, &smokeRTV_)) &&
            SUCCEEDED(device_->CreateShaderResourceView(smoke_, nullptr, &smokeSRV_));
        if (ok)
        {
            desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
            ok = SUCCEEDED(device_->CreateTexture2D(&desc, nullptr, &soft_)) &&
                SUCCEEDED(device_->CreateShaderResourceView(soft_, nullptr, &softSRV_)) &&
                SUCCEEDED(device_->CreateUnorderedAccessView(soft_, nullptr, &softUAV_));
        }
        if (ok)
        {
            desc.Format = source.Format;
            desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
            ok = SUCCEEDED(device_->CreateTexture2D(&desc, nullptr, &output_)) &&
                SUCCEEDED(device_->CreateUnorderedAccessView(output_, nullptr, &outputUAV_));
        }
        if (!ok) { DropImages(); return false; }
        width_ = source.Width; height_ = source.Height; format_ = source.Format;
        return true;
    }
    static bool InverseOf(const float m[16], float out[16])
    {
        float inv[16];
        inv[0] = m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
        inv[4] = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
        inv[8] = m[4]*m[9]*m[15] - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
        inv[12] = -m[4]*m[9]*m[14] + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];
        inv[1] = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
        inv[5] = m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
        inv[9] = -m[0]*m[9]*m[15] + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
        inv[13] = m[0]*m[9]*m[14] - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];
        inv[2] = m[1]*m[6]*m[15] - m[1]*m[7]*m[14] - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[7] - m[13]*m[3]*m[6];
        inv[6] = -m[0]*m[6]*m[15] + m[0]*m[7]*m[14] + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[7] + m[12]*m[3]*m[6];
        inv[10] = m[0]*m[5]*m[15] - m[0]*m[7]*m[13] - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[7] - m[12]*m[3]*m[5];
        inv[14] = -m[0]*m[5]*m[14] + m[0]*m[6]*m[13] + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[6] + m[12]*m[2]*m[5];
        inv[3] = -m[1]*m[6]*m[11] + m[1]*m[7]*m[10] + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[9]*m[2]*m[7] + m[9]*m[3]*m[6];
        inv[7] = m[0]*m[6]*m[11] - m[0]*m[7]*m[10] - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[8]*m[2]*m[7] - m[8]*m[3]*m[6];
        inv[11] = -m[0]*m[5]*m[11] + m[0]*m[7]*m[9] + m[4]*m[1]*m[11] - m[4]*m[3]*m[9] - m[8]*m[1]*m[7] + m[8]*m[3]*m[5];
        inv[15] = m[0]*m[5]*m[10] - m[0]*m[6]*m[9] - m[4]*m[1]*m[10] + m[4]*m[2]*m[9] + m[8]*m[1]*m[6] - m[8]*m[2]*m[5];
        const float det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
        if (!std::isfinite(det) || std::fabs(det) < 1.0e-20f) return false;
        for (int i = 0; i < 16; ++i) out[i] = inv[i] / det;
        return true;
    }
public:
    SmokeVolume() = default;
    SmokeVolume(const SmokeVolume&) = delete;
    SmokeVolume& operator=(const SmokeVolume&) = delete;
    ~SmokeVolume() { if (!SS2IsProcessTerminating()) Shutdown(); }
    void Shutdown()
    {
        DropImages();
        Drop(constants_); Drop(shader_); Drop(softenShader_); Drop(accumulate_);
        Drop(deferred_); Drop(device_);
        setupFailed_ = false;
    }
    ID3D11Texture2D* Output() const { return output_; }
    const char* Error() const { return error_; }
    UINT DrawsForFrame(uint64_t frame) const { return frame_ == frame ? draws_ : 0; }

    // Call right after the game drew a smoke draw onto `color` (the
    // render-resolution world image), before its targets change. `draw`
    // repeats that exact draw. Returns true if it was captured.
    template<class DrawFn>
    bool ObserveDraw(ID3D11DeviceContext* context, uint64_t frame,
        ID3D11Texture2D* color, CompileFn compile, SetTargetsFn setTargets, DrawFn draw)
    {
        if (!context || !color || !setTargets) return false;
        ID3D11RenderTargetView* oldRTVs[8]{};
        ID3D11DepthStencilView* oldDSV = nullptr;
        context->OMGetRenderTargets(8, oldRTVs, &oldDSV);
        auto releaseTargets = [&]() { for (auto& v : oldRTVs) Drop(v); Drop(oldDSV); };
        bool onWorld = false;
        if (oldRTVs[0])
        {
            ID3D11Resource* resource = nullptr;
            oldRTVs[0]->GetResource(&resource);
            onWorld = resource == color;
            Drop(resource);
        }
        if (!onWorld) { releaseTargets(); return false; }
        ID3D11BlendState* blend = nullptr;
        FLOAT factors[4]{};
        UINT sampleMask = 0;
        context->OMGetBlendState(&blend, factors, &sampleMask);
        auto releaseAll = [&]() { releaseTargets(); Drop(blend); };
        bool unsafe = false;
        {
            ID3D11GeometryShader* gs = nullptr;
            context->GSGetShader(&gs, nullptr, nullptr);
            unsafe |= gs != nullptr; Drop(gs);
            ID3D11Buffer* so[4]{};
            context->SOGetTargets(4, so);
            for (auto& b : so) { unsafe |= b != nullptr; Drop(b); }
            ID3D11UnorderedAccessView* uavs[8]{};
            context->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, 8, uavs);
            for (auto& u : uavs) { unsafe |= u != nullptr; Drop(u); }
        }
        if (unsafe || !Device(context, compile) || !Images(color))
        { releaseAll(); return false; }
        if (frame_ != frame)
        {
            frame_ = frame;
            draws_ = 0;
            const FLOAT clear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
            context->ClearRenderTargetView(smokeRTV_, clear);
        }
        // What the smoke adds and lets through, hidden by the scene exactly
        // as the game hides it (its own depth buffer and depth test).
        setTargets(context, 1, &smokeRTV_, oldDSV, 0,
            D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
        context->OMSetBlendState(accumulate_, nullptr, 0xffffffffu);
        draw();
        context->OMSetBlendState(blend, factors, sampleMask);
        UINT rtvCount = 0;
        for (UINT i = 0; i < 8; ++i) if (oldRTVs[i]) rtvCount = i + 1;
        setTargets(context, rtvCount, oldRTVs, oldDSV, 0,
            D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
        ++draws_;
        releaseAll();
        return true;
    }

    // lightPositions: world-space engine lights (xyz) with strength (w).
    bool Execute(ID3D11DeviceContext* immediate, uint64_t frame,
        ID3D11ShaderResourceView* colorSRV, ID3D11ShaderResourceView* sceneDepthSRV,
        const float projection[16], const float view[16],
        const float (*lightPositions)[4], UINT lightCount,
        const SmokeVolumeConfig& settings, ExecuteFn executeOriginal)
    {
        if (frame_ != frame || !draws_) { error_ = "no smoke"; return false; }
        if (!immediate || !colorSRV || !sceneDepthSRV || !projection || !view ||
            !deferred_ || !shader_ || !softenShader_ || !output_ || !soft_)
        { error_ = "missing input"; return false; }
        Constants cb{};
        if (!InverseOf(projection, cb.inverseProjection) || !InverseOf(view, cb.inverseView))
        { error_ = "camera not invertible"; return false; }
        std::memcpy(cb.projection, projection, sizeof(cb.projection));
        UINT count = 0;
        for (UINT i = 0; i < lightCount && count < kLights && lightPositions; ++i)
        {
            const float* w = lightPositions[i];
            if (!(w[3] > 0.0f)) continue;
            for (int j = 0; j < 3; ++j)
                cb.lights[count][j] = w[0] * view[0 * 4 + j] + w[1] * view[1 * 4 + j] +
                    w[2] * view[2 * 4 + j] + view[12 + j];
            cb.lights[count][3] = w[3];
            ++count;
        }
        const UINT up = settings.upAxis < 3u ? settings.upAxis : 2u;
        float ux = view[up * 4 + 0], uy = view[up * 4 + 1], uz = view[up * 4 + 2];
        const float ul = std::sqrt(ux * ux + uy * uy + uz * uz);
        if (ul > 1.0e-6f) { ux /= ul; uy /= ul; uz /= ul; }
        cb.up[0] = ux; cb.up[1] = uy; cb.up[2] = uz;
        cb.up[3] = static_cast<float>(count);
        cb.size[0] = static_cast<float>(width_);
        cb.size[1] = static_cast<float>(height_);
        cb.time = static_cast<float>(static_cast<double>(GetTickCount64() % 3600000ull) * 0.001);
        cb.thickness = settings.thickness;
        cb.softness = settings.softness;
        cb.shadow = settings.shadow;
        cb.selfShadow = settings.selfShadow;
        cb.sceneShadow = settings.sceneShadow;
        cb.ambient = settings.ambient;
        cb.reach = settings.reach;
        cb.noise = settings.noise;
        cb.noiseScale = settings.noiseScale;
        cb.steps = settings.steps;
        cb.debugView = settings.debugView;
        cb.reversed = reversed_ ? 1u : 0u;
        cb.density = settings.density;
        cb.brightness = settings.brightness;
        cb.stretch = settings.stretch;
        cb.rise = settings.rise;
        cb.sharpness = settings.sharpness;
        cb.warp = settings.warp;
        cb.upIndex = up;
        cb.wispDistance = settings.wispDistance;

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
        ID3D11UnorderedAccessView* nullUAVs[2]{};
        ID3D11ShaderResourceView* nullSRVs[4]{};
        ID3D11ShaderResourceView* softenInputs[4] = { nullptr, sceneDepthSRV, smokeSRV_, nullptr };
        ID3D11UnorderedAccessView* softenOutputs[2] = { nullptr, softUAV_ };
        deferred_->CSSetShader(softenShader_, nullptr, 0);
        deferred_->CSSetShaderResources(0, 4, softenInputs);
        deferred_->CSSetUnorderedAccessViews(0, 2, softenOutputs, nullptr);
        deferred_->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);
        deferred_->CSSetUnorderedAccessViews(0, 2, nullUAVs, nullptr);
        deferred_->CSSetShaderResources(0, 4, nullSRVs);
        ID3D11ShaderResourceView* inputs[4] = { colorSRV, sceneDepthSRV, smokeSRV_, softSRV_ };
        deferred_->CSSetShader(shader_, nullptr, 0);
        deferred_->CSSetShaderResources(0, 4, inputs);
        deferred_->CSSetUnorderedAccessViews(0, 1, &outputUAV_, nullptr);
        deferred_->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);
        deferred_->CSSetShaderResources(0, 4, nullSRVs);
        deferred_->CSSetUnorderedAccessViews(0, 2, nullUAVs, nullptr);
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

#pragma once
#include <d3d11.h>
#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

// Volumetric light. Mode 1 (the default): light beams only in the game's own
// heavy smoke, haze and fog. The air is lit only where the game draws thick
// smoke or haze sprites (from how much they cover each pixel, starting at
// the nearest sprite's depth; TranslucentLayer.h) or where its distance fog
// is heavy, and the level's own lamps (with their spotlight cones and live
// brightness) shine through it. Mode 0: the older thin haze everywhere that
// the engine's own lights shine through. Each view ray is marched through the air (at a reduced
// resolution); at every step the light from each chosen source is added
// where that source can reach the point: the room's walls and floors (the
// light-space room cubes) and the characters and props (their shadow maps)
// block it. The result is smoothed over frames and added to the world image
// before upscaling, so light shafts, beams through doorways and the shadows
// characters throw through the haze come out of the same lights and the
// same occluders as the surface shadows.
struct VolumetricLightConfig
{
    bool enabled = false;
    float density = 0.01f;      // Haze extinction per world unit.
    float intensity = 1.0f;     // Brightness of the lit haze.
    float forward = 0.35f;      // Henyey-Greenstein g: >0 glows toward lights.
    float maxDistance = 40.0f;  // How far each ray is marched.
    float falloff = 1.5f;       // Light falls to a half at this distance.
    float range = 24.0f;        // Light stops reaching past this.
    float noise = 0.55f;        // Drifting unevenness of the haze (0 = even).
    float bias = 0.15f;         // Occlusion tolerance (world units).
    float extinction = 1.0f;    // How much the haze dims what is behind it.
    unsigned steps = 32;
    unsigned maxLights = 8;
    unsigned roomMapResolution = 256;
    bool halfResolution = true; // March at half instead of quarter size.
    unsigned debugView = 0;     // 1 = scattered light, 2 = light count, 3 = world shadows.
    bool haze = true;           // The lit air itself (off: world shadows only).
    unsigned mode = 1;          // 1 = beams in the game's heavy haze/fog only; 0 = even haze everywhere.
    float heavyFog = 0.35f;     // Mode 1: haze coverage where beams start (full at +0.3).
    float hazeThickness = 8.0f; // Mode 1: how deep the lit haze reaches behind its front (world units).
    float fogHeavyEnd = 80.0f;  // Mode 1: distance fog lights up when it ends within this.
    float worldShadows = 0.5f;  // How far walls and floors darken what they hide.
    float surfaceFalloff = 2.0f;// A light's weight on a surface halves at this distance.
    float worldSoftness = 1.0f; // Shadow edge blur, in map texels.
    float worldBias = 0.05f;    // Surface shadow tolerance (world units).
};

class VolumetricLight
{
public:
    static constexpr unsigned kLights = 8;
    using CompileFn = bool (*)(ID3D11Device*, const char*, const char*,
        const char*, const char*, const D3D_SHADER_MACRO*, ID3DBlob**);
    using ExecuteFn = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*,
        ID3D11CommandList*, BOOL);

    struct Light
    {
        float position[3]{};
        float color[3]{};
        int actorSlot = -1;   // Index of the character/prop map at this light.
        float direction[3]{}; // Spotlight axis (unit), when spot.
        float coneInner = -1.0f, coneOuter = 0.0f; // Cosines; a spot when inner > outer.
        float fade = 1.0f;    // Rises as a light is taken on, falls as it leaves.
        bool active = false;
    };

    ~VolumetricLight() { if (!SS2IsProcessTerminating()) Release(); }
    void Shutdown() { Release(); }
    const char* Error() const { return error_; }
    ID3D11Texture2D* Output() const { return output_; }

    bool Prepare(ID3D11DeviceContext* immediate, ID3D11Texture2D* color,
        CompileFn compile)
    {
        if (!immediate || !color || !compile) { error_ = "missing input"; return false; }
        ID3D11Device* device = nullptr;
        immediate->GetDevice(&device);
        if (!device) { error_ = "no device"; return false; }
        if (device != device_)
        {
            Release();
            device_ = device;
            device = nullptr;
            ID3DBlob* code = nullptr;
            bool ok = SUCCEEDED(device_->CreateDeferredContext(0, &deferred_));
            const char* entries[3] = { "March", "Accumulate", "Composite" };
            ID3D11ComputeShader** targets[3] = { &march_, &accumulate_, &composite_ };
            for (int i = 0; ok && i < 3; ++i)
            {
                ok = compile(device_, Source(), "VolumetricLight", entries[i],
                    "cs_5_0", nullptr, &code) && code &&
                    SUCCEEDED(device_->CreateComputeShader(code->GetBufferPointer(),
                        code->GetBufferSize(), nullptr, targets[i]));
                Drop(code);
            }
            D3D11_BUFFER_DESC cb{};
            cb.ByteWidth = sizeof(Constants);
            cb.Usage = D3D11_USAGE_DYNAMIC;
            cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (ok) ok = SUCCEEDED(device_->CreateBuffer(&cb, nullptr, &constants_));
            D3D11_SAMPLER_DESC sd{};
            sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
            sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
            sd.MaxLOD = D3D11_FLOAT32_MAX;
            if (ok) ok = SUCCEEDED(device_->CreateSamplerState(&sd, &linear_));
            sd.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
            sd.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
            if (ok) ok = SUCCEEDED(device_->CreateSamplerState(&sd, &compare_));
            if (!ok) { error_ = "shader/context setup failed"; Release(); return false; }
        }
        Drop(device);
        D3D11_TEXTURE2D_DESC desc{};
        color->GetDesc(&desc);
        if (desc.SampleDesc.Count != 1 || desc.ArraySize != 1)
        { error_ = "unsupported world color"; return false; }
        if (desc.Width != width_ || desc.Height != height_ ||
            desc.Format != format_ || !output_)
        {
            DropImages();
            D3D11_TEXTURE2D_DESC out = desc;
            out.MipLevels = 1; out.Usage = D3D11_USAGE_DEFAULT;
            out.CPUAccessFlags = 0; out.MiscFlags = 0;
            out.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
            if (FAILED(device_->CreateTexture2D(&out, nullptr, &output_)) ||
                FAILED(device_->CreateUnorderedAccessView(output_, nullptr, &outputUAV_)))
            { DropImages(); error_ = "output allocation failed (format)"; return false; }
            width_ = desc.Width; height_ = desc.Height; format_ = desc.Format;
        }
        return true;
    }

    // lights: up to kLights, slot-stable. roomCubes: room-only depth cubes
    // matching lights (slice = light * 6 + face); actorCubes: the character
    // and prop maps (slice = actorSlot * 6 + face). faceVP: row-major
    // matrices, [light * 6 + face].
    bool Execute(ID3D11DeviceContext* immediate, uint64_t frame,
        ID3D11ShaderResourceView* colorSRV, ID3D11ShaderResourceView* depthSRV,
        ID3D11ShaderResourceView* motionSRV, ID3D11ShaderResourceView* weaponSRV,
        ID3D11ShaderResourceView* translucentSRV,
        const float projection[16], const float view[16], const float jitter[2],
        const Light lights[kLights], const float faceVP[kLights * 6][16],
        ID3D11ShaderResourceView* roomCubes, UINT roomResolution,
        ID3D11ShaderResourceView* actorCubes, UINT actorResolution,
        const VolumetricLightConfig& cfg, ExecuteFn execute,
        ID3D11ShaderResourceView* hazeLayerSRV = nullptr,
        ID3D11ShaderResourceView* hazeDepthSRV = nullptr, float fogDensity = 0.0f)
    {
        if (!immediate || !colorSRV || !depthSRV || !projection || !view ||
            !deferred_ || !outputUAV_) { error_ = "not ready"; return false; }
        const UINT scale = cfg.halfResolution ? 2u : 4u;
        const UINT qw = (width_ + scale - 1) / scale, qh = (height_ + scale - 1) / scale;
        if (!EnsureMarchImages(qw, qh)) return false;
        Constants cb{};
        if (!Invert(projection, cb.inverseProjection) || !Invert(view, cb.inverseView))
        { error_ = "camera not invertible"; return false; }
        // Camera position: the translation of the inverse view.
        cb.camera[0] = cb.inverseView[12];
        cb.camera[1] = cb.inverseView[13];
        cb.camera[2] = cb.inverseView[14];
        cb.size[0] = float(width_); cb.size[1] = float(height_);
        cb.jitter[0] = jitter ? jitter[0] : 0.0f;
        cb.jitter[1] = jitter ? jitter[1] : 0.0f;
        cb.marchSize[0] = float(qw); cb.marchSize[1] = float(qh);
        cb.scale = scale;
        const bool continuous = lastFrame_ != UINT64_MAX && frame == lastFrame_ + 1 &&
            lastScale_ == scale && motionSRV != nullptr;
        cb.frame = static_cast<UINT>(frame & 0xffffffu);
        cb.density = cfg.density;
        cb.intensity = cfg.intensity;
        cb.forward = (std::max)(-0.9f, (std::min)(cfg.forward, 0.9f));
        cb.maxDistance = cfg.maxDistance;
        cb.falloff = (std::max)(0.25f, cfg.falloff);
        cb.range = (std::max)(1.0f, cfg.range);
        cb.noise = cfg.noise;
        cb.bias = cfg.bias;
        cb.steps = (std::max)(4u, (std::min)(cfg.steps, 96u));
        cb.debugView = cfg.debugView;
        cb.roomValid = roomCubes ? 1u : 0u;
        cb.history = continuous ? 1u : 0u;
        cb.time = float(double(GetTickCount64() % 3600000ull) * 0.001);
        cb.roomSize = float(roomResolution);
        cb.actorSize = float(actorResolution);
        cb.extinction = cfg.extinction;
        const bool gameHaze = cfg.mode == 1u;
        const bool hasHazeLayer = gameHaze && hazeLayerSRV && hazeDepthSRV;
        const bool haze = cfg.haze && cfg.intensity > 0.0f && (gameHaze ?
            (hasHazeLayer || fogDensity > 0.0f) : cfg.density > 0.0f);
        cb.hazeParams[0] = gameHaze ? 1.0f : 0.0f;
        cb.hazeParams[1] = (std::max)(0.0f, (std::min)(cfg.heavyFog, 0.95f));
        cb.hazeParams[2] = (std::max)(0.5f, cfg.hazeThickness);
        cb.hazeParams[3] = gameHaze ? (std::max)(0.0f, fogDensity) : 0.0f;
        cb.hazeParams2[0] = hasHazeLayer ? 1.0f : 0.0f;
        const bool world = cfg.worldShadows > 0.0f && roomCubes != nullptr;
        cb.hazeOn = haze ? 1u : 0u;
        cb.worldStrength = world ? (std::min)(cfg.worldShadows, 1.0f) : 0.0f;
        cb.surfaceFalloff = (std::max)(0.25f, cfg.surfaceFalloff);
        cb.worldSoftness = (std::max)(0.0f, (std::min)(cfg.worldSoftness, 4.0f));
        cb.worldBias = cfg.worldBias;
        cb.hasWeapon = weaponSRV ? 1u : 0u;
        cb.hasTranslucent = translucentSRV ? 1u : 0u;
        if (!haze && !world) { error_ = "nothing to do"; return false; }
        UINT count = 0;
        for (UINT i = 0; i < kLights; ++i)
        {
            const Light& l = lights[i];
            cb.lightPosition[i][3] = 0.0f;
            const float fade = (std::max)(0.0f, (std::min)(l.fade, 1.0f));
            if (!l.active || fade < 0.01f) continue;
            std::memcpy(cb.lightPosition[i], l.position, sizeof(float) * 3);
            cb.lightPosition[i][3] = 1.0f;
            for (int ch = 0; ch < 3; ++ch) cb.lightColor[i][ch] = l.color[ch] * fade;
            cb.lightColor[i][3] = actorCubes ? float(l.actorSlot) : -1.0f;
            std::memcpy(cb.lightDir[i], l.direction, sizeof(float) * 3);
            const bool spot = l.coneInner > l.coneOuter;
            cb.lightCone[i][0] = l.coneInner;
            cb.lightCone[i][1] = l.coneOuter;
            cb.lightCone[i][2] = spot ? 1.0f : 0.0f;
            ++count;
        }
        cb.lightCount = count;
        std::memcpy(cb.faceVP, faceVP, sizeof(cb.faceVP));
        if (!count) { error_ = "no lights"; return false; }

        ID3D11DeviceContext* dc = deferred_;
        dc->ClearState();
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(dc->Map(constants_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) ||
            !mapped.pData) { error_ = "constant map failed"; return false; }
        std::memcpy(mapped.pData, &cb, sizeof(cb));
        dc->Unmap(constants_, 0);
        dc->CSSetConstantBuffers(0, 1, &constants_);
        ID3D11SamplerState* samplers[2] = { linear_, compare_ };
        dc->CSSetSamplers(0, 2, samplers);
        ID3D11ShaderResourceView* noSRV[12]{};
        ID3D11UnorderedAccessView* noUAV[2]{};
        // 1. March each reduced-resolution ray.
        const UINT read = historyIndex_, write = historyIndex_ ^ 1u;
        if (haze)
        {
            ID3D11ShaderResourceView* srv[3] = { depthSRV, roomCubes, actorCubes };
            ID3D11ShaderResourceView* hazeSRV[2] = {
                hasHazeLayer ? hazeLayerSRV : nullptr,
                hasHazeLayer ? hazeDepthSRV : nullptr };
            ID3D11UnorderedAccessView* uav[2] = { currentUAV_, distanceUAV_ };
            dc->CSSetShader(march_, nullptr, 0);
            dc->CSSetShaderResources(0, 3, srv);
            dc->CSSetShaderResources(10, 2, hazeSRV);
            dc->CSSetUnorderedAccessViews(0, 2, uav, nullptr);
            dc->Dispatch((qw + 7) / 8, (qh + 7) / 8, 1);
            dc->CSSetUnorderedAccessViews(0, 2, noUAV, nullptr);
            dc->CSSetShaderResources(0, 12, noSRV);
        }
        // 2. Blend with last frame's result, reprojected by camera motion.
        if (haze)
        {
            ID3D11ShaderResourceView* srv[6] = { nullptr, nullptr, nullptr,
                currentSRV_, historySRV_[read], motionSRV };
            dc->CSSetShader(accumulate_, nullptr, 0);
            dc->CSSetShaderResources(0, 6, srv);
            dc->CSSetUnorderedAccessViews(0, 1, &historyUAV_[write], nullptr);
            dc->Dispatch((qw + 7) / 8, (qh + 7) / 8, 1);
            dc->CSSetUnorderedAccessViews(0, 1, noUAV, nullptr);
            dc->CSSetShaderResources(0, 8, noSRV);
        }
        // 3. Upsample by depth and apply to the world image, after
        // darkening what the room hides from the lights.
        {
            ID3D11ShaderResourceView* srv[10] = { depthSRV, roomCubes, nullptr,
                nullptr, haze ? historySRV_[write] : nullptr, nullptr, colorSRV,
                haze ? distanceSRV_ : nullptr, weaponSRV, translucentSRV };
            dc->CSSetShader(composite_, nullptr, 0);
            dc->CSSetShaderResources(0, 10, srv);
            dc->CSSetUnorderedAccessViews(0, 1, &outputUAV_, nullptr);
            dc->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);
            dc->CSSetUnorderedAccessViews(0, 1, noUAV, nullptr);
            dc->CSSetShaderResources(0, 10, noSRV);
        }
        ID3D11CommandList* list = nullptr;
        if (FAILED(dc->FinishCommandList(FALSE, &list)) || !list)
        { Drop(list); error_ = "command list failed"; return false; }
        if (execute) execute(immediate, list, TRUE);
        else immediate->ExecuteCommandList(list, TRUE);
        list->Release();
        if (haze) historyIndex_ = write;
        lastFrame_ = haze ? frame : UINT64_MAX;
        lastScale_ = scale;
        error_ = "none";
        return true;
    }

private:
    struct alignas(16) Constants
    {
        float inverseProjection[16];
        float inverseView[16];
        float camera[4];
        float size[2], jitter[2];
        float marchSize[2]; UINT scale, frame;
        float density, intensity, forward, maxDistance;
        float falloff, range, noise, bias;
        UINT steps, lightCount, debugView, roomValid;
        float time, roomSize, actorSize, extinction;
        UINT history; float worldStrength, surfaceFalloff, worldSoftness;
        float worldBias; UINT hazeOn, hasWeapon, hasTranslucent;
        float lightPosition[8][4];
        float lightColor[8][4];
        float lightDir[8][4];     // spotlight axis
        float lightCone[8][4];    // inner cos, outer cos, spot (1/0)
        float hazeParams[4];      // mode, heavy coverage, thickness, fog density
        float hazeParams2[4];     // has haze layer
        float faceVP[48][16];
    };
    static_assert(sizeof(Constants) == 3888, "Volumetric constants layout");

    static bool Invert(const float m[16], float out[16])
    {
        float inv[16];
        inv[0] = m[5]*m[10]*m[15]-m[5]*m[11]*m[14]-m[9]*m[6]*m[15]+m[9]*m[7]*m[14]+m[13]*m[6]*m[11]-m[13]*m[7]*m[10];
        inv[4] = -m[4]*m[10]*m[15]+m[4]*m[11]*m[14]+m[8]*m[6]*m[15]-m[8]*m[7]*m[14]-m[12]*m[6]*m[11]+m[12]*m[7]*m[10];
        inv[8] = m[4]*m[9]*m[15]-m[4]*m[11]*m[13]-m[8]*m[5]*m[15]+m[8]*m[7]*m[13]+m[12]*m[5]*m[11]-m[12]*m[7]*m[9];
        inv[12] = -m[4]*m[9]*m[14]+m[4]*m[10]*m[13]+m[8]*m[5]*m[14]-m[8]*m[6]*m[13]-m[12]*m[5]*m[10]+m[12]*m[6]*m[9];
        inv[1] = -m[1]*m[10]*m[15]+m[1]*m[11]*m[14]+m[9]*m[2]*m[15]-m[9]*m[3]*m[14]-m[13]*m[2]*m[11]+m[13]*m[3]*m[10];
        inv[5] = m[0]*m[10]*m[15]-m[0]*m[11]*m[14]-m[8]*m[2]*m[15]+m[8]*m[3]*m[14]+m[12]*m[2]*m[11]-m[12]*m[3]*m[10];
        inv[9] = -m[0]*m[9]*m[15]+m[0]*m[11]*m[13]+m[8]*m[1]*m[15]-m[8]*m[3]*m[13]-m[12]*m[1]*m[11]+m[12]*m[3]*m[9];
        inv[13] = m[0]*m[9]*m[14]-m[0]*m[10]*m[13]-m[8]*m[1]*m[14]+m[8]*m[2]*m[13]+m[12]*m[1]*m[10]-m[12]*m[2]*m[9];
        inv[2] = m[1]*m[6]*m[15]-m[1]*m[7]*m[14]-m[5]*m[2]*m[15]+m[5]*m[3]*m[14]+m[13]*m[2]*m[7]-m[13]*m[3]*m[6];
        inv[6] = -m[0]*m[6]*m[15]+m[0]*m[7]*m[14]+m[4]*m[2]*m[15]-m[4]*m[3]*m[14]-m[12]*m[2]*m[7]+m[12]*m[3]*m[6];
        inv[10] = m[0]*m[5]*m[15]-m[0]*m[7]*m[13]-m[4]*m[1]*m[15]+m[4]*m[3]*m[13]+m[12]*m[1]*m[7]-m[12]*m[3]*m[5];
        inv[14] = -m[0]*m[5]*m[14]+m[0]*m[6]*m[13]+m[4]*m[1]*m[14]-m[4]*m[2]*m[13]-m[12]*m[1]*m[6]+m[12]*m[2]*m[5];
        inv[3] = -m[1]*m[6]*m[11]+m[1]*m[7]*m[10]+m[5]*m[2]*m[11]-m[5]*m[3]*m[10]-m[9]*m[2]*m[7]+m[9]*m[3]*m[6];
        inv[7] = m[0]*m[6]*m[11]-m[0]*m[7]*m[10]-m[4]*m[2]*m[11]+m[4]*m[3]*m[10]+m[8]*m[2]*m[7]-m[8]*m[3]*m[6];
        inv[11] = -m[0]*m[5]*m[11]+m[0]*m[7]*m[9]+m[4]*m[1]*m[11]-m[4]*m[3]*m[9]-m[8]*m[1]*m[7]+m[8]*m[3]*m[5];
        inv[15] = m[0]*m[5]*m[10]-m[0]*m[6]*m[9]-m[4]*m[1]*m[10]+m[4]*m[2]*m[9]+m[8]*m[1]*m[6]-m[8]*m[2]*m[5];
        const float det = m[0]*inv[0]+m[1]*inv[4]+m[2]*inv[8]+m[3]*inv[12];
        if (std::fabs(det) < 1.0e-12f) return false;
        for (int i = 0; i < 16; ++i) out[i] = inv[i] / det;
        return true;
    }

    static const char* Source()
    {
        return R"VOL(
Texture2D<float> Depth : register(t0);
Texture2DArray<float> RoomCubes : register(t1);
Texture2DArray<float> ActorCubes : register(t2);
Texture2D<float4> Current : register(t3);
Texture2D<float4> History : register(t4);
Texture2D<float2> Motion : register(t5);
Texture2D<float4> Scene : register(t6);
Texture2D<float> MarchDistance : register(t7);
Texture2D<float> WeaponDepth : register(t8);
// What the game's fog, glows and glass added (see TranslucentLayer.h).
Texture2D<float4> Translucent : register(t9);
// Mode 1: the game's see-through layer as drawn (rgb added, a = what still
// shows) and the nearest smoke/haze sprite's depth (1 = none).
Texture2D<float4> HazeLayer : register(t10);
Texture2D<float> HazeDepth : register(t11);
RWTexture2D<float4> Out : register(u0);
RWTexture2D<float> DistanceOut : register(u1);
SamplerState Linear : register(s0);
SamplerComparisonState Shadow : register(s1);
cbuffer VolumeConstants : register(b0)
{
    row_major float4x4 InverseProjection;
    row_major float4x4 InverseView;
    float4 Camera;
    float2 Size; float2 Jitter;
    float2 MarchSize; uint Scale; uint Frame;
    float Density; float Intensity; float Forward; float MaxDistance;
    float Falloff; float Range; float Noise; float Bias;
    uint Steps; uint LightCount; uint DebugView; uint RoomValid;
    float Time; float RoomSize; float ActorSize; float Extinction;
    uint HasHistory; float WorldStrength; float SurfaceFalloff; float WorldSoftness;
    float WorldBias; uint HazeOn; uint HasWeapon; uint HasTranslucent;
    float4 LightPosition[8];
    float4 LightColor[8];   // rgb, w = character/prop map slot (-1: none)
    float4 LightDir[8];     // spotlight axis
    float4 LightCone[8];    // inner cos, outer cos, spot (1/0)
    float4 HazeParams;      // mode, heavy coverage, thickness, fog density
    float4 HazeParams2;     // has haze layer
    row_major float4x4 FaceVP[48];
};
bool ValidDepth(float d) { return d > 0.000001 && d < 0.999999; }
float3 ViewAt(float2 pixel, float d)
{
    float2 uv = (pixel - Jitter) / Size;
    float4 v = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, d, 1), InverseProjection);
    return v.xyz / (abs(v.w) > 1.e-6 ? v.w : 1.e-6);
}
float LightViewDepth(float mapDepth)
{
    return (0.1 * 128.0) / max(128.0 - mapDepth * (128.0 - 0.1), 0.0001);
}
// Can light l reach world point x? The room's walls and floors, then the
// characters and props drawn from the same light, may block it.
float Visible(uint l, float3 x)
{
    float3 delta = x - LightPosition[l].xyz;
    float3 m = abs(delta);
    uint face = (m.x >= m.y && m.x >= m.z) ? (delta.x > 0 ? 0u : 1u) :
        (m.y >= m.z) ? (delta.y > 0 ? 2u : 3u) : (delta.z > 0 ? 4u : 5u);
    float4 clip = mul(float4(x, 1), FaceVP[l * 6 + face]);
    if (clip.w <= 0.1) return 1.0;
    float2 ndc = clip.xy / clip.w;
    float2 uv = saturate(float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5));
    if (RoomValid != 0)
    {
        int2 t = min(int2(uv * RoomSize), int(RoomSize) - 1);
        float z = RoomCubes.Load(int4(t, l * 6 + face, 0));
        if (z < 0.999999 && LightViewDepth(z) < clip.w - Bias) return 0.0;
    }
    float slot = LightColor[l].w;
    if (slot >= 0.0)
    {
        int2 t = min(int2(uv * ActorSize), int(ActorSize) - 1);
        float z = ActorCubes.Load(int4(t, uint(slot) * 6 + face, 0));
        if (z < 0.999999 && LightViewDepth(z) < clip.w - 0.05) return 0.0;
    }
    return 1.0;
}
float Hash(float3 p)
{
    p = frac(p * 0.3183099 + 0.1);
    p *= 17.0;
    return frac(p.x * p.y * p.z * (p.x + p.y + p.z));
}
float ValueNoise(float3 x)
{
    float3 i = floor(x);
    float3 f = frac(x);
    f = f * f * (3.0 - 2.0 * f);
    return lerp(lerp(lerp(Hash(i), Hash(i + float3(1,0,0)), f.x),
                     lerp(Hash(i + float3(0,1,0)), Hash(i + float3(1,1,0)), f.x), f.y),
                lerp(lerp(Hash(i + float3(0,0,1)), Hash(i + float3(1,0,1)), f.x),
                     lerp(Hash(i + float3(0,1,1)), Hash(i + float3(1,1,1)), f.x), f.y), f.z);
}
// The haze is uneven and slowly drifting, so beams have texture.
float HazeDensity(float3 x)
{
    float3 drift = float3(Time * 0.06, Time * 0.02, Time * 0.04);
    float n = 0.65 * ValueNoise(x * 0.3 + drift) + 0.35 * ValueNoise(x * 0.85 - drift * 1.7);
    return Density * lerp(1.0, 0.25 + 1.5 * n, Noise);
}
// Drifting unevenness alone (about 1 on average), for mode 1.
float Unevenness(float3 x)
{
    float3 drift = float3(Time * 0.06, Time * 0.02, Time * 0.04);
    float n = 0.65 * ValueNoise(x * 0.3 + drift) + 0.35 * ValueNoise(x * 0.85 - drift * 1.7);
    return lerp(1.0, 0.25 + 1.5 * n, Noise);
}
// A spotlight's cone: full inside the inner angle, none past the outer.
float Cone(uint l, float3 fromLight)
{
    if (LightCone[l].z <= 0.0) return 1.0;
    return smoothstep(LightCone[l].y, LightCone[l].x, dot(fromLight, LightDir[l].xyz));
}
float Phase(float cosine)
{
    // Henyey-Greenstein, scaled so that even scattering is 1.
    float g = Forward;
    float denom = 1.0 + g * g - 2.0 * g * cosine;
    return (1.0 - g * g) / max(pow(max(denom, 1.e-4), 1.5), 1.e-4);
}
)VOL"
        R"VOL([numthreads(8,8,1)]
void March(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= (uint2)MarchSize)) return;
    int2 q = int2(id.xy);
    int2 p = min(q * int(Scale) + int(Scale / 2), int2(Size) - 1);
    float d = Depth.Load(int3(p, 0));
    bool solid = ValidDepth(d);
    float3 viewPoint = ViewAt(float2(p) + 0.5, solid ? d : 0.5);
    float3 viewDir = normalize(viewPoint);
    float distance = solid ? length(viewPoint) : MaxDistance;
    distance = min(distance, MaxDistance);
    float3 direction = normalize(mul(float4(viewDir, 0), InverseView).xyz);
    float3 origin = Camera.xyz;
    // Interleaved gradient noise, rotated every frame: the history smooths it.
    float jitter = frac(52.9829189 * frac(dot(float2(q) + float(Frame % 64u) * 5.588238,
        float2(0.06711056, 0.00583715))));
    // What the upsampling compares against: the surface, not the haze.
    float surfaceDistance = distance;
    // Mode 1: where the game's own heavy haze or fog is along this ray.
    bool gameHaze = HazeParams.x > 0.5;
    float segmentStart = 0.0, segmentEnd = distance, hazeDensity = 0.0;
    float3 tint = 1.0;
    float fogDensity = gameHaze ? HazeParams.w : 0.0;
    if (gameHaze)
    {
        if (HazeParams2.x > 0.5)
        {
            float4 layer = HazeLayer.Load(int3(p, 0));
            float front = HazeDepth.Load(int3(p, 0));
            float cover = saturate(1.0 - layer.a);
            bool here = front < 0.999999 && (!solid || front <= d + 1.0e-6);
            float heavy = here ? smoothstep(HazeParams.y, HazeParams.y + 0.3, cover) : 0.0;
            if (heavy > 0.0)
            {
                segmentStart = min(length(ViewAt(float2(p) + 0.5, front)), distance);
                segmentEnd = min(distance, segmentStart + HazeParams.z);
                // As thick as the game's haze looks here.
                hazeDensity = heavy * -log(max(layer.a, 0.05)) /
                    max(segmentEnd - segmentStart, 0.5);
                // The haze's own colour tints the light it scatters.
                float3 c = max(layer.rgb, 0.0) / max(cover, 1.0e-3);
                float peak = max(max(c.r, c.g), max(c.b, 1.0e-3));
                tint = lerp(1.0, c / peak, 0.5);
            }
        }
        if (hazeDensity <= 0.0 && fogDensity <= 0.0)
        {
            Out[q] = float4(0, 0, 0, 1);
            DistanceOut[q] = surfaceDistance;
            return;
        }
        // Only the hazy stretch needs marching when there is no fog.
        if (fogDensity <= 0.0) { distance = segmentEnd; }
        else { segmentStart = min(segmentStart, distance); }
    }
    float marchStart = gameHaze && fogDensity <= 0.0 ? segmentStart : 0.0;
    float stepLength = max(distance - marchStart, 0.0) / float(Steps);
    float3 scattered = 0;
    float transmittance = 1.0;
    float reaching = 0;
    float range2 = Range * Range;
    [loop] for (uint i = 0; i < Steps; ++i)
    {
        float t = marchStart + (float(i) + jitter) * stepLength;
        float3 x = origin + direction * t;
        float density;
        if (gameHaze)
            density = (fogDensity + ((t >= segmentStart && t <= segmentEnd) ?
                hazeDensity : 0.0)) * Unevenness(x);
        else
            density = HazeDensity(x);
        float3 light = 0;
        [loop] for (uint l = 0; l < 8; ++l)
        {
            if (LightPosition[l].w <= 0.0) continue;
            float3 toLight = LightPosition[l].xyz - x;
            float d2 = dot(toLight, toLight);
            if (d2 >= range2) continue;
            float dist = sqrt(d2);
            float window = saturate(1.0 - (d2 * d2) / (range2 * range2));
            float attenuation = window * window / (1.0 + d2 / (Falloff * Falloff));
            if (attenuation < 0.002) continue;
            float visible = Visible(l, x);
            if (visible <= 0.0) continue;
            float cone = Cone(l, -toLight / dist);
            if (cone <= 0.0) continue;
            reaching += 1.0;
            light += LightColor[l].rgb * attenuation * visible * cone *
                Phase(dot(direction, toLight / dist));
        }
        scattered += transmittance * density * stepLength * light * tint;
        transmittance *= exp(-density * stepLength * Extinction);
    }
    if (DebugView == 2)
        scattered = float3(reaching / float(Steps * 4u), 0.05, 0.0);
    // Mode 1: the game already dims what is behind its own haze.
    Out[q] = float4(scattered * Intensity, gameHaze ? 1.0 : transmittance);
    DistanceOut[q] = surfaceDistance;
}
// Temporal smoothing: last frame's result, moved with the camera and kept
// within the range of this frame's neighbours so moving light never smears.
[numthreads(8,8,1)]
void Accumulate(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= (uint2)MarchSize)) return;
    int2 q = int2(id.xy);
    float4 current = Current.Load(int3(q, 0));
    float4 low = current, high = current;
    [unroll] for (int y = -1; y <= 1; ++y)
    [unroll] for (int x = -1; x <= 1; ++x)
    {
        float4 n = Current.Load(int3(clamp(q + int2(x, y), int2(0, 0),
            int2(MarchSize) - 1), 0));
        low = min(low, n); high = max(high, n);
    }
    float4 result = current;
    if (HasHistory != 0)
    {
        int2 p = min(q * int(Scale) + int(Scale / 2), int2(Size) - 1);
        float2 motion = Motion.Load(int3(p, 0));
        float2 previous = (float2(p) + 0.5 + motion) / float(Scale);
        if (all(previous >= 0.0) && all(previous <= MarchSize))
        {
            float4 history = History.SampleLevel(Linear, previous / MarchSize, 0);
            history = clamp(history, low, high);
            result = lerp(current, history, 0.88);
        }
    }
    Out[q] = result;
}
// The room's walls and floors, seen from each light, darken the surfaces
// they hide from it: hard-edged shadows from the same lights and the same
// room maps as the shafts. A surface's darkening is the share of its
// expected light (each light's reach and angle) that is blocked, so what an
// unchosen light shines on is darkened only as far as chosen lights matter.
float3 ViewAtPixel(int2 p, float3 fallback)
{
    p = clamp(p, int2(0, 0), int2(Size) - 1);
    float d = Depth.Load(int3(p, 0));
    return ValidDepth(d) ? ViewAt(float2(p) + 0.5, d) : fallback;
}
float RoomLit(uint l, float3 x)
{
    float3 delta = x - LightPosition[l].xyz;
    float3 m = abs(delta);
    uint face = (m.x >= m.y && m.x >= m.z) ? (delta.x > 0 ? 0u : 1u) :
        (m.y >= m.z) ? (delta.y > 0 ? 2u : 3u) : (delta.z > 0 ? 4u : 5u);
    float4 clip = mul(float4(x, 1), FaceVP[l * 6 + face]);
    if (clip.w <= 0.5) return 1.0;
    float2 uv = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
    float w = max(clip.w - WorldBias, 0.1);
    float ref = (128.0 - 12.8 / w) / 127.9;
    float slice = float(l * 6 + face);
    float o = WorldSoftness / RoomSize;
    float lit = RoomCubes.SampleCmpLevelZero(Shadow, float3(uv, slice), ref);
    if (o > 0.0)
    {
        lit += RoomCubes.SampleCmpLevelZero(Shadow, float3(uv + float2(-o, -o), slice), ref);
        lit += RoomCubes.SampleCmpLevelZero(Shadow, float3(uv + float2(o, -o), slice), ref);
        lit += RoomCubes.SampleCmpLevelZero(Shadow, float3(uv + float2(-o, o), slice), ref);
        lit += RoomCubes.SampleCmpLevelZero(Shadow, float3(uv + float2(o, o), slice), ref);
        lit *= 0.2;
    }
    return lit;
}
float WorldShadow(int2 p, float d)
{
    if (WorldStrength <= 0.0 || RoomValid == 0 || !ValidDepth(d)) return 1.0;
    if (HasWeapon != 0 && WeaponDepth.Load(int3(p, 0)) < 0.999999) return 1.0;
    float3 c = ViewAt(float2(p) + 0.5, d);
    if (length(c) < 0.75) return 1.0;
    float3 r = ViewAtPixel(p + int2(1, 0), c), l = ViewAtPixel(p - int2(1, 0), c);
    float3 b = ViewAtPixel(p + int2(0, 1), c), t = ViewAtPixel(p - int2(0, 1), c);
    float3 dx = abs(r.z - c.z) < abs(c.z - l.z) ? r - c : c - l;
    float3 dy = abs(b.z - c.z) < abs(c.z - t.z) ? b - c : c - t;
    float3 n = cross(dy, dx);
    if (dot(n, n) < 1.e-12) return 1.0;
    n = normalize(n);
    if (dot(n, c) > 0.0) n = -n;
    n = normalize(mul(float4(n, 0), InverseView).xyz);
    float3 x = mul(float4(c, 1), InverseView).xyz;
    float range2 = Range * Range;
    float expected = 0, reached = 0, nearest = 1.e9;
    [loop] for (uint i = 0; i < 8; ++i)
    {
        if (LightPosition[i].w <= 0.0) continue;
        float3 toLight = LightPosition[i].xyz - x;
        float d2 = dot(toLight, toLight);
        if (d2 >= range2) continue;
        float dist = sqrt(d2);
        // A light level with the surface (a ceiling lamp beside the ceiling
        // round it) still counts for much of what lights it.
        float facing = dot(n, toLight / dist);
        if (facing <= 0.0) continue;
        facing = 0.35 + 0.65 * facing;
        nearest = min(nearest, dist);
        float window = saturate(1.0 - (d2 * d2) / (range2 * range2));
        float weight = window * window * facing *
            dot(LightColor[i].rgb, float3(0.2126, 0.7152, 0.0722)) /
            (1.0 + d2 / (SurfaceFalloff * SurfaceFalloff));
        if (weight < 0.001) continue;
        // Off the surface by about a map texel, so it does not shadow itself.
        float texel = 2.0 * dist / RoomSize;
        float lit = RoomLit(i, x + n * (texel * 1.5 + 0.02));
        expected += weight;
        reached += weight * lit;
    }
    if (expected < 1.e-4) return 1.0;
    // Dimly reached by the chosen lights: other light dominates there.
    float confidence = saturate(expected * 4.0);
    // Right beside a lamp its own glow is what lights the surface, whatever
    // the room hides from the lights farther off.
    confidence *= saturate((nearest - 0.75) / 1.5);
    return 1.0 - WorldStrength * confidence * (1.0 - reached / expected);
}
// Upsample by depth and apply: what is behind the haze is dimmed by it and
// the light it scatters is added.
[numthreads(8,8,1)]
void Composite(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= (uint2)Size)) return;
    int2 p = int2(id.xy);
    float4 color = Scene.Load(int3(p, 0));
    float d = Depth.Load(int3(p, 0));
    float shadow = WorldShadow(p, d);
    if (DebugView == 3) { Out[p] = float4(shadow.xxx, color.a); return; }
    // Shadow the surfaces under the game's fog and glass, not the fog.
    float3 over = HasTranslucent != 0 ? min(Translucent.Load(int3(p, 0)).rgb, color.rgb) : 0;
    color.rgb = (color.rgb - over) * shadow + over;
    if (HazeOn == 0) { Out[p] = color; return; }
    float distance = ValidDepth(d) ? min(length(ViewAt(float2(p) + 0.5, d)), MaxDistance)
        : MaxDistance;
    float2 at = (float2(p) + 0.5) / float(Scale) - 0.5;
    int2 base = int2(floor(at));
    float2 f = at - float2(base);
    float4 sum = 0;
    float weightSum = 0;
    float4 nearest = 0;
    float nearestError = 1.e9;
    [unroll] for (int y = 0; y < 2; ++y)
    [unroll] for (int x = 0; x < 2; ++x)
    {
        int2 q = clamp(base + int2(x, y), int2(0, 0), int2(MarchSize) - 1);
        float4 v = History.Load(int3(q, 0));
        float qd = MarchDistance.Load(int3(q, 0));
        float error = abs(qd - distance);
        float w = (x ? f.x : 1.0 - f.x) * (y ? f.y : 1.0 - f.y) *
            exp2(-error / (0.04 * distance + 0.15));
        sum += v * w;
        weightSum += w;
        if (error < nearestError) { nearestError = error; nearest = v; }
    }
    float4 haze = weightSum > 1.e-4 ? sum / weightSum : nearest;
    // Roll off instead of clipping: a lot of scattered light approaches
    // white gradually, so the air round a lamp glows rather than blowing out.
    haze.rgb = 1.0 - exp(-haze.rgb);
    if (DebugView != 0) { Out[p] = float4(haze.rgb, color.a); return; }
    Out[p] = float4(color.rgb * haze.a + haze.rgb, color.a);
}
)VOL";
    }

    bool EnsureMarchImages(UINT w, UINT h)
    {
        if (current_ && marchWidth_ == w && marchHeight_ == h) return true;
        DropMarch();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w; td.Height = h; td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        bool ok = SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &current_)) &&
            SUCCEEDED(device_->CreateShaderResourceView(current_, nullptr, &currentSRV_)) &&
            SUCCEEDED(device_->CreateUnorderedAccessView(current_, nullptr, &currentUAV_));
        for (int i = 0; ok && i < 2; ++i)
            ok = SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &history_[i])) &&
                SUCCEEDED(device_->CreateShaderResourceView(history_[i], nullptr, &historySRV_[i])) &&
                SUCCEEDED(device_->CreateUnorderedAccessView(history_[i], nullptr, &historyUAV_[i]));
        td.Format = DXGI_FORMAT_R32_FLOAT;
        if (ok) ok = SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &distance_)) &&
            SUCCEEDED(device_->CreateShaderResourceView(distance_, nullptr, &distanceSRV_)) &&
            SUCCEEDED(device_->CreateUnorderedAccessView(distance_, nullptr, &distanceUAV_));
        if (!ok) { DropMarch(); error_ = "march image allocation failed"; return false; }
        marchWidth_ = w; marchHeight_ = h;
        lastFrame_ = UINT64_MAX;
        return true;
    }
    template<class T> static void Drop(T*& p) { if (p) { p->Release(); p = nullptr; } }
    void DropMarch()
    {
        Drop(currentUAV_); Drop(currentSRV_); Drop(current_);
        for (int i = 0; i < 2; ++i)
        { Drop(historyUAV_[i]); Drop(historySRV_[i]); Drop(history_[i]); }
        Drop(distanceUAV_); Drop(distanceSRV_); Drop(distance_);
        marchWidth_ = marchHeight_ = 0;
    }
    void DropImages()
    {
        Drop(outputUAV_); Drop(output_);
        width_ = height_ = 0;
        DropMarch();
    }
    void Release()
    {
        DropImages();
        Drop(march_); Drop(accumulate_); Drop(composite_);
        Drop(constants_); Drop(linear_); Drop(compare_); Drop(deferred_); Drop(device_);
    }

    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* deferred_ = nullptr;
    ID3D11ComputeShader *march_ = nullptr, *accumulate_ = nullptr, *composite_ = nullptr;
    ID3D11Buffer* constants_ = nullptr;
    ID3D11SamplerState* linear_ = nullptr;
    ID3D11SamplerState* compare_ = nullptr;
    ID3D11Texture2D* output_ = nullptr;
    ID3D11UnorderedAccessView* outputUAV_ = nullptr;
    ID3D11Texture2D* current_ = nullptr;
    ID3D11ShaderResourceView* currentSRV_ = nullptr;
    ID3D11UnorderedAccessView* currentUAV_ = nullptr;
    ID3D11Texture2D* history_[2]{};
    ID3D11ShaderResourceView* historySRV_[2]{};
    ID3D11UnorderedAccessView* historyUAV_[2]{};
    ID3D11Texture2D* distance_ = nullptr;
    ID3D11ShaderResourceView* distanceSRV_ = nullptr;
    ID3D11UnorderedAccessView* distanceUAV_ = nullptr;
    UINT width_ = 0, height_ = 0, marchWidth_ = 0, marchHeight_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    UINT historyIndex_ = 0, lastScale_ = 0;
    uint64_t lastFrame_ = UINT64_MAX;
    const char* error_ = "not initialized";
};

#pragma once
// Refraction for water surfaces.
//
// Finding the water: KEX draws water, like glass and other see-through
// surfaces, late in the frame with alpha blending, testing but not writing
// depth. Each such draw is drawn a second time, with the game's own shaders,
// into two private images: one keeps what the surface added to the pixel
// (its colour times its opacity, and the opacity), the other its depth.
// The full pass then works out each covered pixel's surface direction from
// that depth. Surfaces that face up (or down) are water; walls of glass,
// sprites and the like are left alone.
//
// With the level's own data (the mission file's cells: their medium is air
// or water, and the portals between a water cell and the air above it are
// the water's surface), those surface polygons are drawn into a depth image
// instead: a see-through pixel is water exactly where the level has water,
// at the level's own surface height, and the guessing above is not used.
// Without level data (no mission matched) the guessing is the fallback.
//
// Refraction: from the covered pixel's colour and what the water added, the
// scene seen through the water can be recovered: colour = added + (1 - opacity)
// * behind. Each view ray is bent at the wavy surface by Snell's law (water's
// index of refraction), followed down to the depth of the floor, and the
// recovered scene is read where the waves move it (the calm-water shift is
// left out: the image has nothing to fill the strip it would uncover); red, green and blue bend slightly
// differently. The surface also reflects, by Fresnel (more at shallow
// angles), what a reflected ray finds in the image. The floor is dimmed by the length of the path through water
// (red fades first), lit by caustics -- light from above, bent by the same
// waves, gathering into bright lines -- and put back under the water's colour.
//
// Runs on the render-resolution world image before upscaling.
// This header is included only by ContextHook.cpp, after CompileHookShader.
#include <d3d11.h>
#include <d3dcompiler.h>
#include <cstdint>
#include <cmath>
#include <cstring>
#include <vector>

struct WaterRefractionConfig
{
    bool enabled = false;
    float strength = 0.12f;       // Wave steepness.
    float waveScale = 1.0f;       // Wave size: larger = smaller, busier waves.
    float speed = 1.0f;           // Wave speed.
    float ior = 1.333f;           // Index of refraction (water 1.333).
    float dispersion = 0.005f;     // Spread of the index between red and blue.
    float caustics = 0.6f;        // Caustic light on the floor (0 = off).
    float causticFocus = 4.0f;    // How sharply the waves gather the light.
    float causticFade = 8.0f;     // Water depth (world units) where caustics fade.
    float reflection = 0.5f;      // Reflection strength on top of Fresnel (0 = off).
    float reflectDistance = 40.0f;// How far reflections reach (world units).
    UINT reflectSteps = 24;       // Search steps per reflected ray (8-64).
    float edgeSoftness = 1.0f;    // Water depth (world units) over which the shore blends in.
    float edgeClear = 0.6f;       // How clear the water turns at the shore (0-1).
    float absorb = 0.08f;         // Dimming per world unit of water.
    float absorbColor[3] = { 1.0f, 0.45f, 0.3f }; // Relative loss of R, G, B.
    float horizontal = 0.85f;     // How level a surface must be to count as water.
    UINT upAxis = 2;              // World axis pointing up (0 = X, 1 = Y, 2 = Z).
    UINT debugView = 0;           // 1 = detection, 2 = scene behind, 3 = depth, 4 = caustics, 5 = reflection, 6 = shore blend.
    bool logSurfaces = false;      // Log each kind of see-through surface once.
    // Surfaces whose texture is see-through in more than this share of its
    // texels are cut-out decals (alien growths, grime), never water: water
    // gets its transparency from the material, not from holes in the texture.
    float maxCutout = 0.05f;
    // Water is see-through. A surface this opaque or more, averaged around
    // each pixel, is a solid blended mesh (alien growth) and is left alone:
    // recovering the scene behind it would divide by almost nothing.
    float maxOpacity = 0.85f;
    // Water is level geometry. Objects placed in the level (window panes,
    // decals) are drawn with their own model transform and are skipped.
    bool skipObjects = true;
    // Reuse TranslucentLayer's SurfaceLayer + SurfaceDepth (when translucency
    // is enabled) instead of replaying every alpha-blended surface draw a
    // second time for water.
    bool sharedCapture = true;
    // Under water: the camera below a pool's surface (remembered from when
    // the surface was seen). Caustic light on what is under the surface,
    // and a gentle wobble of the view (applied after upscaling).
    bool underwater = true;
    // Find water from the level data (water cells and their surfaces) when
    // the mission is known; 0 = always the screen-space guess.
    bool levelData = true;
    float underwaterCaustics = 0.5f;   // 0 = off.
    float underwaterDistortion = 3.0f; // Pixels at 1080p; 0 = off.
};

class WaterRefraction
{
public:
    using CompileFn = bool (*)(ID3D11Device*, const char*, const char*,
        const char*, const char*, const D3D_SHADER_MACRO*, ID3DBlob**);
    using ExecuteFn = void (STDMETHODCALLTYPE *)(ID3D11DeviceContext*,
        ID3D11CommandList*, BOOL);
    using SetTargetsFn = void (STDMETHODCALLTYPE *)(ID3D11DeviceContext*,
        UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*,
        UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*);

    // What a captured see-through draw looked like, for the log.
    struct Surface
    {
        const void* vs = nullptr;
        const void* ps = nullptr;
        UINT vertexBytes = 0, stride = 0, count = 0, start = 0;
        UINT textureWidth = 0, textureHeight = 0, textureFormat = 0;
        UINT srcBlend = 0, depthFunc = 0;
    };
private:
    struct alignas(16) Constants
    {
        float inverseProjection[16];
        float inverseView[16];
        float projection[16];
        float up[4];      // World up in view space; w: level threshold.
        float axisA[4];   // First level world axis in view space; w: strength.
        float axisB[4];   // Second level axis; w: wave scale.
        float absorb[4];  // rgb: relative loss; w: loss per unit.
        float size[2];
        float time;
        float speed;
        float ior;
        float dispersion;
        UINT debugView;
        UINT reversed;    // Depth 0 is far.
        UINT levelA, levelB, upIndex;
        float caustics;
        float causticFocus;
        float causticFade;
        UINT hasWeapon;
        float edgeClear;
        float reflection;
        float reflectDistance;
        UINT reflectSteps;
        float edgeSoftness;
        float maxOpacity;
        float underPlane;     // Under water: height of the surface above.
        float underCaustics;  // Under water: caustic strength.
        float sharedLayer;    // 1: WaterAdded is the translucent layer (rgb added, a = what still shows).
        UINT levelOn;         // 1: LevelDepth holds the level's water surfaces.
        UINT levelPad[3];
    };
    static_assert(sizeof(Constants) == 368, "Water constants layout");

    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* deferred_ = nullptr;
    ID3D11ComputeShader* shader_ = nullptr;
    ID3D11ComputeShader* underShader_ = nullptr;
    // Where this frame's level water lay (see Refract), read back a few
    // frames later without waiting, and the pools remembered from it.
    ID3D11Buffer* stats_ = nullptr;
    ID3D11UnorderedAccessView* statsUAV_ = nullptr;
    ID3D11Buffer* statsStaging_[3]{};
    uint64_t statsFrame_[3]{ UINT64_MAX, UINT64_MAX, UINT64_MAX };
    UINT statsNext_ = 0;
    struct Pool
    {
        float plane = 0.0f, minA = 0.0f, maxA = 0.0f, minB = 0.0f, maxB = 0.0f;
        uint64_t lastSeen = 0;
        bool used = false;
    };
    Pool pools_[8]{};
    float lastCamera_[3]{};
    bool haveLastCamera_ = false;
    ID3D11Buffer* constants_ = nullptr;
    ID3D11BlendState* straightBlend_ = nullptr; // Game used SRC_ALPHA.
    ID3D11BlendState* premulBlend_ = nullptr;   // Game used ONE.
    ID3D11DepthStencilState* depthStates_[9]{};
    ID3D11Texture2D* mask_ = nullptr;
    ID3D11RenderTargetView* maskRTV_ = nullptr;
    ID3D11ShaderResourceView* maskSRV_ = nullptr;
    ID3D11Texture2D* depth_ = nullptr;
    ID3D11DepthStencilView* depthDSV_ = nullptr;
    ID3D11ShaderResourceView* depthSRV_ = nullptr;
    ID3D11Texture2D* output_ = nullptr;
    ID3D11UnorderedAccessView* outputUAV_ = nullptr;
    // The level's water surfaces (world-space triangles) and the depth
    // image they are drawn into each frame.
    std::vector<float> levelVertices_;
    uint64_t levelKey_ = 0, levelBuiltKey_ = UINT64_MAX;
    bool levelDirty_ = false, levelKnown_ = false;
    ID3D11Buffer* levelVB_ = nullptr;
    UINT levelVertexCount_ = 0;
    ID3D11VertexShader* levelVS_ = nullptr;
    ID3D11InputLayout* levelLayout_ = nullptr;
    ID3D11Buffer* levelCB_ = nullptr;
    ID3D11RasterizerState* noCull_ = nullptr;
    ID3D11Texture2D* levelDepth_ = nullptr;
    ID3D11DepthStencilView* levelDSV_ = nullptr;
    ID3D11ShaderResourceView* levelSRV_ = nullptr;
    UINT width_ = 0, height_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    uint64_t frame_ = UINT64_MAX;
    bool reversed_ = false;
    UINT draws_ = 0;
    UINT depthOnlyDraws_ = 0;   // of draws_: depth only (colour from the shared layer)
    bool setupFailed_ = false;
    const char* error_ = "not initialized";

    template<class T> static void Drop(T*& p) { if (p) { p->Release(); p = nullptr; } }
    void DropImages()
    {
        Drop(maskSRV_); Drop(maskRTV_); Drop(mask_);
        Drop(depthSRV_); Drop(depthDSV_); Drop(depth_);
        Drop(outputUAV_); Drop(output_);
        Drop(levelSRV_); Drop(levelDSV_); Drop(levelDepth_);
        width_ = height_ = 0;
        format_ = DXGI_FORMAT_UNKNOWN;
        frame_ = UINT64_MAX;
    }
    static const char* Source()
    {
        return R"WRF(
Texture2D<float4> SceneColor : register(t0);
Texture2D<float> SceneDepth : register(t1);
Texture2D<float> WaterDepth : register(t2);
// rgb: what the surface added to the pixel; a: its opacity.
Texture2D<float4> WaterAdded : register(t3);
// The first-person weapon's own depth (1 = no weapon).
Texture2D<float> WeaponDepth : register(t4);
// The level's water surfaces, drawn with the scene's camera (LevelOn).
Texture2D<float> LevelDepth : register(t5);
RWTexture2D<float4> Result : register(u0);
// Bounds and height of the level water seen this frame (ordered uints):
// 0 minA, 4 maxA, 8 minB, 12 maxB, 16 minUp, 20 maxUp, 24 sum of up * 8,
// 28 samples.
RWByteAddressBuffer Stats : register(u1);
cbuffer WaterConstants : register(b0)
{
    row_major float4x4 InverseProjection;
    row_major float4x4 InverseView;
    row_major float4x4 Projection;
    float4 Up;
    float4 AxisA;
    float4 AxisB;
    float4 Absorb;
    float2 Size;
    float Time;
    float Speed;
    float IOR;
    float Dispersion;
    uint DebugView;
    uint Reversed;
    uint LevelA, LevelB, UpIndex;
    float Caustics;
    float CausticFocus;
    float CausticFade;
    uint HasWeapon;
    float EdgeClear;
    float Reflection;
    float ReflectDistance;
    uint ReflectSteps;
    float EdgeSoftness;
    float MaxOpacity;
    float UnderPlane;
    float UnderCaustics;
    float SharedLayer;
    uint LevelOn;
    uint3 LevelPad;
};
float3 ViewPosition(int2 p, float z)
{
    float2 uv = (float2(p) + 0.5) / Size;
    float4 v = mul(float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, z, 1.0), InverseProjection);
    return v.xyz / v.w;
}
float2 ScreenOf(float3 v)
{
    float4 c = mul(float4(v, 1.0), Projection);
    float2 ndc = c.xy / (abs(c.w) > 1.e-6 ? c.w : 1.e-6);
    return float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5) * Size;
}
bool Written(float z) { return Reversed ? z > 0.0 : z < 1.0; }
uint Ordered(float f)
{
    uint u = asuint(f);
    return (u & 0x80000000u) != 0u ? ~u : (u | 0x80000000u);
}
// The water at depth w is not hidden behind the scene at depth s.
bool Visible(float w, float s) { return Reversed ? w >= s - 1.e-6 : w <= s + 1.e-6; }
// The surface really shows at q: a decal's quad writes depth over its
// transparent margins as well, where it adds nothing.
// What see-through surfaces added at q (rgb) and how opaque they are (a).
// From the hook's translucent layer when shared (its alpha is what still
// shows through), or from water's own capture.
float4 Added(int2 q)
{
    float4 a = WaterAdded.Load(int3(q, 0));
    return SharedLayer > 0.5 ? float4(a.rgb, saturate(1.0 - a.a)) : a;
}
bool Shows(int2 q) { return Added(q).a > 0.03; }
// The level has water at q, in front of the scene there.
bool LevelWater(int2 q)
{
    float l = LevelDepth.Load(int3(q, 0));
    return Written(l) && Visible(l, SceneDepth.Load(int3(q, 0)));
}
// A see-through surface that is water covers q: with level data, where the
// level has water and the game drew something see-through; otherwise
// wherever a see-through surface was captured.
bool Covered(int2 q)
{
    if (LevelOn != 0) return LevelWater(q) && Shows(q);
    float w = WaterDepth.Load(int3(q, 0));
    return Written(w) && Visible(w, SceneDepth.Load(int3(q, 0))) && Shows(q);
}
// The scene behind the see-through surface at q, without the surface.
float3 Behind(int2 q)
{
    float3 c = SceneColor.Load(int3(q, 0)).rgb;
    if (!Covered(q)) return c;
    float4 added = Added(q);
    // At most a fivefold recovery: anything drawn over the surface later
    // (fog, sparks) is in c too and must not be blown up into a glow.
    return max(c - added.rgb, 0.0) / max(1.0 - added.a, 0.2);
}
// Surface direction from the water depth around p (view space).
float3 SurfaceNormal(int2 p, float3 centre)
{
    int2 last = int2(Size) - 1;
    int2 r = min(p + int2(1, 0), last), l = max(p - int2(1, 0), 0);
    int2 d = min(p + int2(0, 1), last), u = max(p - int2(0, 1), 0);
    float zr = WaterDepth.Load(int3(r, 0)), zl = WaterDepth.Load(int3(l, 0));
    float zd = WaterDepth.Load(int3(d, 0)), zu = WaterDepth.Load(int3(u, 0));
    float3 pr = Written(zr) ? ViewPosition(r, zr) : centre;
    float3 pl = Written(zl) ? ViewPosition(l, zl) : centre;
    float3 pd = Written(zd) ? ViewPosition(d, zd) : centre;
    float3 pu = Written(zu) ? ViewPosition(u, zu) : centre;
    // The shorter side on each axis, so edges against other surfaces hold.
    float3 dx = (Written(zr) && (!Written(zl) || abs(pr.z - centre.z) < abs(centre.z - pl.z))) ?
        pr - centre : centre - pl;
    float3 dy = (Written(zd) && (!Written(zu) || abs(pd.z - centre.z) < abs(centre.z - pu.z))) ?
        pd - centre : centre - pu;
    float3 n = cross(dy, dx);
    float len = length(n);
    return len > 1.e-12 ? n / len : float3(0, 0, 0);
}
)WRF"
R"WRF(// Animated waves on the level plane: the slope of the surface height and
// its curvature (xx, xy, yy), both scaled by Strength.
void Waves(float2 at, out float2 slope, out float3 curve)
{
    float t = Time * Speed;
    slope = 0;
    curve = 0;
    const float2 dirs[4] = { float2(0.8, 0.6), float2(-0.55, 0.83),
        float2(0.2, -0.98), float2(-0.93, -0.37) };
    const float freqs[4] = { 1.3, 2.1, 3.7, 5.3 };
    const float rates[4] = { 0.9, 1.3, 1.9, 2.6 };
    const float amps[4] = { 0.5, 0.3, 0.15, 0.08 };
    [unroll] for (int i = 0; i < 4; ++i)
    {
        float f = freqs[i] * AxisB.w;
        float phase = dot(dirs[i], at) * f + t * rates[i] + (float)i * 1.7;
        float2 d = dirs[i];
        slope += d * cos(phase) * amps[i];
        float k = -sin(phase) * amps[i] * f;
        curve += float3(d.x * d.x, d.x * d.y, d.y * d.y) * k;
    }
    slope *= AxisA.w;
    curve *= AxisA.w;
}
// How far, in pixels, the waves move where a view ray through `surface`
// meets the floor `through` units on: the ray bent by the wavy surface
// against the same ray bent by calm water. Only the waves' part of the bend
// is used. The calm-water part shifts the whole pool floor toward the
// surface by a large amount at shallow viewing angles, and the image has
// nothing to show for the strip it uncovers along the pool's edges: there
// steps and walls came out twice. The waves' part is small and smooth, and
// fades to nothing where the water thins out against an edge.
float2 Bent(float3 view, float3 normal, float3 calm, float eta, float3 surface,
    float through)
{
    float3 r = refract(view, normal, 1.0 / eta);
    if (dot(r, r) < 1.e-8) r = view; // Total internal reflection: keep straight.
    float3 r0 = refract(view, calm, 1.0 / eta);
    if (dot(r0, r0) < 1.e-8) r0 = view;
    float2 shift = ScreenOf(surface + r * through) - ScreenOf(surface + r0 * through);
    float most = Size.x * 0.02;
    float len = length(shift);
    return len > most ? shift * (most / len) : shift;
}
// Light from straight above, bent by the waves, as it reaches a floor point
// `depth` units under the surface: 1 = unchanged, above 1 = gathered.
float Caustic(float2 at, float depth)
{
    float2 slope;
    float3 curve;
    Waves(at, slope, curve);
    float k = (1.0 - 1.0 / max(IOR, 1.0)) * depth * CausticFocus;
    float det = (1.0 + k * curve.x) * (1.0 + k * curve.z) - k * k * curve.y * curve.y;
    float light = 1.0 / max(abs(det), 0.2);
    return clamp(light, 0.0, 4.0);
}
bool Weapon(int2 q)
{
    return HasWeapon != 0 && WeaponDepth.Load(int3(q, 0)) < 0.999999;
}
// Where the bent ray lands. It must stay on the image (the outermost pixels
// of the jittered render image are not always drawn) and on scene that lies
// under this water; otherwise the bend is shortened, then dropped.
// The first-person weapon is in this image on some setups, so a ray that
// lands on it would show a bent copy of the weapon in the water. Such a ray
// is walked back toward its start until it leaves the weapon: the floor just
// past the weapon's edge stands in for the floor hidden under it. (Simply
// not bending those rays left an unbent outline of the weapon instead.)
bool Usable(int2 q)
{
    return all(q >= 2) && all(q <= int2(Size) - 3) && Covered(q);
}
int2 Land(int2 p, float2 offset)
{
    const float scales[3] = { 1.0, 0.5, 0.25 };
    [unroll] for (int i = 0; i < 3; ++i)
    {
        float2 reach = offset * scales[i];
        int2 q = int2(floor(float2(p) + 0.5 + reach));
        if (!Usable(q)) continue;
        if (!Weapon(q)) return q;
        [loop] for (int j = 1; j < 12; ++j)
        {
            int2 r = int2(floor(float2(p) + 0.5 + reach * (1.0 - (float)j / 12.0)));
            if (!Weapon(r) && Usable(r)) return r;
        }
        return p;
    }
    return p;
}
)WRF"
R"WRF(// Screen-space reflection: the ray is stepped across the image (steps grow
// with distance) until it passes behind the scene, then narrowed down.
// Returns the reflected colour and, in w, how much to trust it (0 = missed;
// fades toward the image's edges and the end of the search).
float4 Reflect(float3 origin, float3 dir)
{
    uint steps = clamp(ReflectSteps, 8u, 64u);
    float lastT = 0.0;
    [loop] for (uint i = 1; i <= steps; ++i)
    {
        float f = (float)i / (float)steps;
        float t = ReflectDistance * f * f;
        float3 at = origin + dir * t;
        if (at.z > -0.05) break; // Behind the camera.
        float2 px = ScreenOf(at);
        if (any(px < 2.0) || any(px > Size - 3.0)) break;
        int2 q = int2(px);
        float3 scene = ViewPosition(q, SceneDepth.Load(int3(q, 0)));
        float gap = scene.z - at.z; // > 0: the ray is behind the scene.
        if (gap <= 0.0) { lastT = t; continue; }
        // Passed behind something: find where it was crossed.
        float lo = lastT, hi = t;
        [unroll] for (int k = 0; k < 5; ++k)
        {
            float mid = 0.5 * (lo + hi);
            float3 m = origin + dir * mid;
            int2 mq = int2(ScreenOf(m));
            float3 ms = ViewPosition(mq, SceneDepth.Load(int3(mq, 0)));
            if (ms.z - m.z > 0.0) hi = mid; else lo = mid;
        }
        float3 hitAt = origin + dir * hi;
        float2 hitPx = ScreenOf(hitAt);
        int2 h = clamp(int2(hitPx), int2(2, 2), int2(Size) - 3);
        float3 hitScene = ViewPosition(h, SceneDepth.Load(int3(h, 0)));
        // Too far behind the surface found: the ray went behind an object
        // rather than hitting it.
        if (abs(hitScene.z - hitAt.z) > 0.5 + 0.05 * hi) return 0;
        if (Weapon(h)) return 0;
        float2 edge = min(hitPx, Size - hitPx) / (Size * 0.08);
        float trust = saturate(min(edge.x, edge.y)) * saturate((1.0 - f) * 4.0);
        return float4(SceneColor.Load(int3(h, 0)).rgb, trust);
    }
    return 0;
}
// Water stands above what is under it. Decals (blood, floor signs) are drawn
// the same way as water and lie level too, but flat on the floor: found by
// there being no depth of water anywhere around the pixel. (Looking at the
// pixel alone would also drop the water's own shoreline.)
bool Pooled(int2 p)
{
    const int2 offsets[12] = { int2(0, 0), int2(8, 0), int2(-8, 0), int2(0, 8), int2(0, -8),
        int2(24, 0), int2(-24, 0), int2(0, 24), int2(0, -24), int2(48, 0), int2(-48, 0),
        int2(0, 48) };
    [unroll] for (int i = 0; i < 12; ++i)
    {
        int2 q = clamp(p + offsets[i], int2(0, 0), int2(Size) - 1);
        float w = WaterDepth.Load(int3(q, 0));
        float s = SceneDepth.Load(int3(q, 0));
        if (!Written(w) || !Visible(w, s) || !Shows(q)) continue;
        // Height above the floor, not distance along the view: decals sit a
        // hair above the floor, and seen at a shallow angle that small lift
        // became a long distance along the view, so they counted as water.
        float top = mul(float4(ViewPosition(q, w), 1.0), InverseView)[UpIndex];
        float bottom = mul(float4(ViewPosition(q, s), 1.0), InverseView)[UpIndex];
        if (top - bottom > 0.15) return true;
    }
    return false;
}
// Water's opacity comes from its material and is the same all over it. A
// decal or growth is solid somewhere, so its most opaque point nearby
// gives it away, edges and thin veins included.
bool SeeThrough(int2 p)
{
    const int2 offsets[13] = { int2(0, 0), int2(8, 0), int2(-8, 0), int2(0, 8), int2(0, -8),
        int2(24, 0), int2(-24, 0), int2(0, 24), int2(0, -24), int2(48, 0), int2(-48, 0),
        int2(0, 48), int2(0, -48) };
    float peak = 0.0;
    [unroll] for (int i = 0; i < 13; ++i)
    {
        int2 q = clamp(p + offsets[i], int2(0, 0), int2(Size) - 1);
        if (!Covered(q)) continue;
        peak = max(peak, Added(q).a);
    }
    return peak > 0.0 && peak < MaxOpacity;
}
)WRF"
R"WRF([numthreads(8, 8, 1)]
void Refract(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= (uint2)Size)) return;
    int2 p = int2(id.xy);
    float4 color = SceneColor.Load(int3(p, 0));
    float waterZ = WaterDepth.Load(int3(p, 0));
    float sceneZ = SceneDepth.Load(int3(p, 0));
    float levelZ = LevelDepth.Load(int3(p, 0));
    bool levelHere = LevelOn != 0 && LevelWater(p);
    bool captured = Written(waterZ) && Visible(waterZ, sceneZ) && Shows(p);
    // Level data: blue = water (the level's surface, drawn see-through by
    // the game), purple = the level's water where nothing see-through was
    // drawn (left alone), red = see-through but not water.
    if (DebugView == 1 && LevelOn != 0)
    {
        float3 tint = levelHere && Shows(p) ? float3(0.1, 0.35, 1.0) :
            levelHere ? float3(0.6, 0.2, 0.9) : captured ? float3(1.0, 0.15, 0.1) :
            color.rgb * 0.35;
        Result[p] = float4(tint, color.a);
        return;
    }
    bool covered = (LevelOn != 0 ? levelHere && Shows(p) : captured) && !Weapon(p);
    if (!covered)
    {
        Result[p] = DebugView == 1 ? float4(color.rgb * 0.35, color.a) : color;
        return;
    }
    float3 surface = ViewPosition(p, LevelOn != 0 ? levelZ : waterZ);
    float3 floorAt = ViewPosition(p, sceneZ);
    // The level's surface is water by definition; the screen-space guess
    // tests that the surface lies level, stands above a floor, and is
    // evenly see-through.
    bool level = LevelOn != 0;
    if (!level)
    {
        float3 normal = SurfaceNormal(p, surface);
        level = abs(dot(normal, Up.xyz)) >= Up.w && Pooled(p) && SeeThrough(p);
    }
    float through = length(floorAt - surface);
    float4 added = Added(p);
    if (DebugView == 1)
    {
        Result[p] = level ? float4(0.1, 0.35, 1.0, color.a) : float4(1.0, 0.15, 0.1, color.a);
        return;
    }
    if (!level) { Result[p] = DebugView ? float4(color.rgb * 0.35, color.a) : color; return; }
    if (DebugView == 3)
    {
        Result[p] = float4(saturate(through / 16.0).xxx, color.a);
        return;
    }
    // The wavy surface normal, in view space, facing the camera.
    float3 world = mul(float4(surface, 1.0), InverseView).xyz;
    // Note where the water lies, for telling later whether the camera has
    // gone under it (every 4th pixel each way is plenty).
    if (((p.x | p.y) & 3) == 0)
    {
        uint old;
        Stats.InterlockedMin(0, Ordered(world[LevelA]), old);
        Stats.InterlockedMax(4, Ordered(world[LevelA]), old);
        Stats.InterlockedMin(8, Ordered(world[LevelB]), old);
        Stats.InterlockedMax(12, Ordered(world[LevelB]), old);
        Stats.InterlockedMin(16, Ordered(world[UpIndex]), old);
        Stats.InterlockedMax(20, Ordered(world[UpIndex]), old);
        Stats.InterlockedAdd(24, (uint)(int)round(world[UpIndex] * 8.0), old);
        Stats.InterlockedAdd(28, 1u, old);
    }
    float2 slope;
    float3 curve;
    Waves(float2(world[LevelA], world[LevelB]), slope, curve);
    float3 view = normalize(surface);
    float3 n = normalize(Up.xyz - AxisA.xyz * slope.x - AxisB.xyz * slope.y);
    float3 calm = Up.xyz;
    if (dot(n, view) > 0.0) n = -n;
    if (dot(calm, view) > 0.0) calm = -calm;
    // The shore: how deep the water is right here, straight down. Every
    // effect, and the water's own colour, eases in over EdgeSoftness of
    // depth, so the water meets steps and walls without a hard line.
    float3 floorStraight = mul(float4(floorAt, 1.0), InverseView).xyz;
    float shallow = max(world[UpIndex] - floorStraight[UpIndex], 0.0);
    float shore = smoothstep(0.0, max(EdgeSoftness, 1.e-3), shallow);
    if (DebugView == 6) { Result[p] = float4(shore.xxx, color.a); return; }
    // Green carries the scene; red bends least and blue most.
    int2 qg = Land(p, Bent(view, n, calm, IOR, surface, through) * shore);
    float3 behind = Behind(qg);
    [branch] if (Dispersion > 0.0)
    {
        int2 qr = Land(p, Bent(view, n, calm, IOR * (1.0 - Dispersion), surface, through) * shore);
        int2 qb = Land(p, Bent(view, n, calm, IOR * (1.0 + Dispersion), surface, through) * shore);
        behind.r = Behind(qr).r;
        behind.b = Behind(qb).b;
    }
    // The floor actually seen, for its depth below the surface.
    float3 seenFloor = ViewPosition(qg, SceneDepth.Load(int3(qg, 0)));
    float3 floorWorld = mul(float4(seenFloor, 1.0), InverseView).xyz;
    float below = max(world[UpIndex] - floorWorld[UpIndex], 0.0);
    float light = 1.0;
    [branch] if (Caustics > 0.0)
    {
        float c = Caustic(float2(floorWorld[LevelA], floorWorld[LevelB]), below);
        // Shallow water barely focuses; deep water spreads the pattern out.
        light = lerp(1.0, c, shore * Caustics * exp(-below / max(CausticFade, 1.e-3)) *
            saturate(below * 2.0));
    }
    if (DebugView == 4) { Result[p] = float4((light * 0.5).xxx, color.a); return; }
    // Reflection off the wavy surface, by Fresnel: weak looking straight
    // down, stronger at shallow angles.
    float4 mirror = 0;
    float fresnel = 0;
    [branch] if (Reflection > 0.0)
    {
        float facing = saturate(dot(-view, n));
        float r0 = (IOR - 1.0) / (IOR + 1.0);
        r0 *= r0;
        fresnel = r0 + (1.0 - r0) * pow(1.0 - facing, 5.0);
        mirror = Reflect(surface, reflect(view, n));
    }
    if (DebugView == 5) { Result[p] = float4(mirror.rgb * mirror.w, color.a); return; }
    if (DebugView == 2) { Result[p] = float4(behind * light, color.a); return; }
    float path = length(seenFloor - surface);
    behind *= light * exp(-Absorb.rgb * Absorb.w * path);
    float3 straight = Behind(p);
    float keep = 1.0 - saturate(added.a);
    float3 refracted = max(color.rgb + keep * (behind - straight), 0.0);
    float amount = saturate(fresnel * Reflection * mirror.w) * shore;
    float3 water = lerp(refracted, mirror.rgb, amount);
    // At the shore the water thins to clear: show more of the floor itself.
    float mix = 1.0 - saturate(EdgeClear) * (1.0 - shore);
    Result[p] = float4(lerp(straight, water, mix), color.a);
}
)WRF"
R"WRF(// Under water: everything below the surface (UnderPlane) catches the
// caustic light of the waves above, strongest on what faces up and
// fading with depth. The game's own underwater tint is left as it is.
[numthreads(8, 8, 1)]
void Underwater(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= (uint2)Size)) return;
    int2 p = int2(id.xy);
    float4 color = SceneColor.Load(int3(p, 0));
    float z = SceneDepth.Load(int3(p, 0));
    if (!Written(z) || Weapon(p)) { Result[p] = color; return; }
    float3 v = ViewPosition(p, z);
    float3 w = mul(float4(v, 1.0), InverseView).xyz;
    float below = UnderPlane - w[UpIndex];
    if (below <= 0.0) { Result[p] = color; return; }
    int2 last = int2(Size) - 1;
    int2 r = min(p + int2(1, 0), last), d = min(p + int2(0, 1), last);
    float3 vr = ViewPosition(r, SceneDepth.Load(int3(r, 0)));
    float3 vd = ViewPosition(d, SceneDepth.Load(int3(d, 0)));
    float3 n = cross(vd - v, vr - v);
    float len = length(n);
    n = len > 1.e-9 ? n / len : float3(0, 0, 0);
    if (dot(n, v) > 0.0) n = -n;
    float facing = saturate(dot(n, Up.xyz));
    float c = Caustic(float2(w[LevelA], w[LevelB]), below);
    float amount = UnderCaustics * exp(-below / max(CausticFade, 1.e-3)) *
        saturate(below * 2.0) * lerp(0.35, 1.0, facing);
    Result[p] = float4(color.rgb * lerp(1.0, c, amount), color.a);
}
)WRF";
    }
    static const char* LevelSource()
    {
        return R"WLS(
cbuffer LevelCamera : register(b0) { row_major float4x4 ViewProjection; };
float4 VS(float3 world : POSITION) : SV_Position
{
    return mul(float4(world, 1.0), ViewProjection);
}
)WLS";
    }
    bool Device(ID3D11DeviceContext* context, CompileFn compile)
    {
        ID3D11Device* current = nullptr;
        context->GetDevice(&current);
        if (!current) { error_ = "missing device"; return false; }
        if (current == device_)
        {
            current->Release();
            return !setupFailed_;
        }
        Shutdown();
        device_ = current; // Keeps the reference.
        D3D11_BLEND_DESC blend{};
        auto& rt = blend.RenderTarget[0];
        rt.BlendEnable = TRUE;
        rt.SrcBlend = D3D11_BLEND_SRC_ALPHA;
        rt.DestBlend = D3D11_BLEND_ZERO;
        rt.BlendOp = D3D11_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D11_BLEND_ONE;
        rt.DestBlendAlpha = D3D11_BLEND_ZERO;
        rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        D3D11_BLEND_DESC premul = blend;
        premul.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        D3D11_BUFFER_DESC cb{};
        cb.ByteWidth = sizeof(Constants);
        cb.Usage = D3D11_USAGE_DYNAMIC;
        cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        bool ok = SUCCEEDED(device_->CreateBlendState(&blend, &straightBlend_)) &&
            SUCCEEDED(device_->CreateBlendState(&premul, &premulBlend_)) &&
            SUCCEEDED(device_->CreateBuffer(&cb, nullptr, &constants_)) &&
            SUCCEEDED(device_->CreateDeferredContext(0, &deferred_)) && deferred_;
        if (ok && compile)
        {
            ID3DBlob* code = nullptr;
            ok = compile(device_, Source(), "WaterRefraction", "Refract",
                "cs_5_0", nullptr, &code) && code &&
                SUCCEEDED(device_->CreateComputeShader(code->GetBufferPointer(),
                    code->GetBufferSize(), nullptr, &shader_));
            Drop(code);
            if (ok)
            {
                ok = compile(device_, Source(), "WaterRefraction", "Underwater",
                    "cs_5_0", nullptr, &code) && code &&
                    SUCCEEDED(device_->CreateComputeShader(code->GetBufferPointer(),
                        code->GetBufferSize(), nullptr, &underShader_));
                Drop(code);
            }
            // Optional: without it the level's water is not used.
            if (ok && compile(device_, LevelSource(), "WaterLevelSurfaces", "VS",
                    "vs_5_0", nullptr, &code) && code)
            {
                const D3D11_INPUT_ELEMENT_DESC element = { "POSITION", 0,
                    DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 };
                D3D11_BUFFER_DESC lcb{};
                lcb.ByteWidth = 64;
                lcb.Usage = D3D11_USAGE_DYNAMIC;
                lcb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
                lcb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                D3D11_RASTERIZER_DESC rd{};
                rd.FillMode = D3D11_FILL_SOLID;
                rd.CullMode = D3D11_CULL_NONE;
                rd.DepthClipEnable = TRUE;
                if (FAILED(device_->CreateVertexShader(code->GetBufferPointer(),
                        code->GetBufferSize(), nullptr, &levelVS_)) ||
                    FAILED(device_->CreateInputLayout(&element, 1, code->GetBufferPointer(),
                        code->GetBufferSize(), &levelLayout_)) ||
                    FAILED(device_->CreateBuffer(&lcb, nullptr, &levelCB_)) ||
                    FAILED(device_->CreateRasterizerState(&rd, &noCull_)))
                { Drop(levelVS_); Drop(levelLayout_); Drop(levelCB_); Drop(noCull_); }
            }
            Drop(code);
        }
        if (ok)
        {
            D3D11_BUFFER_DESC stats{};
            stats.ByteWidth = 32;
            stats.Usage = D3D11_USAGE_DEFAULT;
            stats.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
            stats.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
            D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.Format = DXGI_FORMAT_R32_TYPELESS;
            uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
            uav.Buffer.NumElements = 8;
            uav.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
            ok = SUCCEEDED(device_->CreateBuffer(&stats, nullptr, &stats_)) &&
                SUCCEEDED(device_->CreateUnorderedAccessView(stats_, &uav, &statsUAV_));
            D3D11_BUFFER_DESC staging{};
            staging.ByteWidth = 32;
            staging.Usage = D3D11_USAGE_STAGING;
            staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            for (UINT i = 0; i < 3 && ok; ++i)
                ok = SUCCEEDED(device_->CreateBuffer(&staging, nullptr, &statsStaging_[i]));
        }
        else ok = false;
        setupFailed_ = !ok;
        if (!ok) error_ = "shader setup failed";
        return ok;
    }
    ID3D11DepthStencilState* DepthState(D3D11_COMPARISON_FUNC func)
    {
        const UINT slot = static_cast<UINT>(func) < 9u ? static_cast<UINT>(func) : 4u;
        if (!depthStates_[slot] && device_)
        {
            D3D11_DEPTH_STENCIL_DESC desc{};
            desc.DepthEnable = TRUE;
            desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
            desc.DepthFunc = static_cast<D3D11_COMPARISON_FUNC>(slot ? slot : 4u);
            device_->CreateDepthStencilState(&desc, &depthStates_[slot]);
        }
        return depthStates_[slot];
    }
    bool EnsurePassImages(ID3D11Texture2D* color)
    {
        D3D11_TEXTURE2D_DESC source{};
        color->GetDesc(&source);
        if (output_ && levelDepth_ && width_ == source.Width &&
            height_ == source.Height && format_ == source.Format)
            return true;
        DropImages();
        if (source.SampleDesc.Count != 1 || !source.Width || !source.Height)
            return false;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = source.Width;
        desc.Height = source.Height;
        desc.MipLevels = desc.ArraySize = 1;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.Format = DXGI_FORMAT_R32_TYPELESS;
        desc.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
        dsv.Format = DXGI_FORMAT_D32_FLOAT;
        dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R32_FLOAT;
        srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srv.Texture2D.MipLevels = 1;
        bool ok = SUCCEEDED(device_->CreateTexture2D(&desc, nullptr, &levelDepth_)) &&
            SUCCEEDED(device_->CreateDepthStencilView(levelDepth_, &dsv, &levelDSV_)) &&
            SUCCEEDED(device_->CreateShaderResourceView(levelDepth_, &srv, &levelSRV_));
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
    bool EnsureCaptureImages(ID3D11Texture2D* color)
    {
        if (!EnsurePassImages(color)) return false;
        if (mask_ && depth_) return true;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width_;
        desc.Height = height_;
        desc.MipLevels = desc.ArraySize = 1;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        bool ok = SUCCEEDED(device_->CreateTexture2D(&desc, nullptr, &mask_)) &&
            SUCCEEDED(device_->CreateRenderTargetView(mask_, nullptr, &maskRTV_)) &&
            SUCCEEDED(device_->CreateShaderResourceView(mask_, nullptr, &maskSRV_));
        if (ok)
        {
            desc.Format = DXGI_FORMAT_R32_TYPELESS;
            desc.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
            D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
            dsv.Format = DXGI_FORMAT_D32_FLOAT;
            dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
            D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = DXGI_FORMAT_R32_FLOAT;
            srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srv.Texture2D.MipLevels = 1;
            ok = SUCCEEDED(device_->CreateTexture2D(&desc, nullptr, &depth_)) &&
                SUCCEEDED(device_->CreateDepthStencilView(depth_, &dsv, &depthDSV_)) &&
                SUCCEEDED(device_->CreateShaderResourceView(depth_, &srv, &depthSRV_));
        }
        if (!ok)
        {
            Drop(maskSRV_); Drop(maskRTV_); Drop(mask_);
            Drop(depthSRV_); Drop(depthDSV_); Drop(depth_);
            return false;
        }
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
    WaterRefraction() = default;
    WaterRefraction(const WaterRefraction&) = delete;
    WaterRefraction& operator=(const WaterRefraction&) = delete;
    ~WaterRefraction() { if (!SS2IsProcessTerminating()) Shutdown(); }
    void Shutdown()
    {
        DropImages();
        Drop(constants_); Drop(shader_); Drop(underShader_);
        Drop(levelVB_); Drop(levelVS_); Drop(levelLayout_); Drop(levelCB_); Drop(noCull_);
        levelVertexCount_ = 0; levelBuiltKey_ = UINT64_MAX; levelDirty_ = !levelVertices_.empty();
        Drop(statsUAV_); Drop(stats_);
        for (UINT i = 0; i < 3; ++i) { Drop(statsStaging_[i]); statsFrame_[i] = UINT64_MAX; }
        Drop(straightBlend_); Drop(premulBlend_);
        for (auto*& s : depthStates_) Drop(s);
        Drop(deferred_); Drop(device_);
        setupFailed_ = false;
    }
    ID3D11Texture2D* Output() const { return output_; }
    const char* Error() const { return error_; }
    UINT DrawsForFrame(uint64_t frame) const { return frame_ == frame ? draws_ : 0; }
    UINT DepthOnlyForFrame(uint64_t frame) const { return frame_ == frame ? depthOnlyDraws_ : 0; }
    // The level's water surfaces as world-space triangles (xyz per corner),
    // identified by key; empty: none known (the screen-space guess is used).
    // known = false: no level matched. A known level with no water has none
    // anywhere (no guessing then either).
    void SetLevelWater(const std::vector<float>* vertices, uint64_t key, bool known)
    {
        levelKnown_ = known && vertices;
        if (!levelKnown_ || key == levelKey_) return;
        levelKey_ = key;
        levelVertices_ = *vertices;
        levelDirty_ = true;
    }
    // Whether this frame can use the level's water (surfaces uploaded, or
    // a known level without water).
    bool LevelWaterActive() const
    {
        return levelKnown_ && levelDSV_ && levelSRV_ && !levelDirty_ &&
            (levelVertices_.empty() || (levelVB_ && levelVertexCount_ && levelVS_ &&
                levelLayout_ && levelCB_ && noCull_));
    }
    UINT LevelWaterTriangles() const { return levelVertexCount_ / 3; }

    // Call right after the game drew a see-through surface onto `color`
    // (the render-resolution world image) and before its targets change.
    // `draw` repeats that exact draw. Returns true if it was captured.
    template<class DrawFn>
    // depthOnly: the hook's translucent layer records this draw's colour
    // already (TranslucentLayer); only its depth is needed here, drawn with
    // no pixel shader (much cheaper than shading it a second time).
    bool ObserveDraw(ID3D11DeviceContext* context, uint64_t frame,
        ID3D11Texture2D* color, CompileFn compile, SetTargetsFn setTargets,
        DrawFn draw, Surface* surface, bool depthOnly = false)
    {
        if (!context || !color || !setTargets) return false;
        ID3D11RenderTargetView* oldRTVs[8]{};
        ID3D11DepthStencilView* oldDSV = nullptr;
        context->OMGetRenderTargets(8, oldRTVs, &oldDSV);
        auto releaseTargets = [&]() {
            for (auto& v : oldRTVs) Drop(v);
            Drop(oldDSV);
        };
        bool onWorld = false;
        if (oldRTVs[0] && oldDSV)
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
        D3D11_BLEND_DESC blendDesc{};
        if (blend) blend->GetDesc(&blendDesc);
        const auto& rt = blendDesc.RenderTarget[0];
        const bool alphaOver = blend && rt.BlendEnable &&
            rt.BlendOp == D3D11_BLEND_OP_ADD &&
            rt.DestBlend == D3D11_BLEND_INV_SRC_ALPHA &&
            (rt.SrcBlend == D3D11_BLEND_SRC_ALPHA || rt.SrcBlend == D3D11_BLEND_ONE);
        ID3D11DepthStencilState* depthState = nullptr;
        UINT stencilRef = 0;
        context->OMGetDepthStencilState(&depthState, &stencilRef);
        D3D11_DEPTH_STENCIL_DESC depthDesc{};
        if (depthState) depthState->GetDesc(&depthDesc);
        else { depthDesc.DepthEnable = TRUE; depthDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
               depthDesc.DepthFunc = D3D11_COMPARISON_LESS; }
        const bool readOnlyDepth = depthDesc.DepthEnable &&
            depthDesc.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ZERO &&
            depthDesc.DepthFunc != D3D11_COMPARISON_ALWAYS &&
            depthDesc.DepthFunc != D3D11_COMPARISON_NEVER &&
            depthDesc.DepthFunc != D3D11_COMPARISON_EQUAL &&
            depthDesc.DepthFunc != D3D11_COMPARISON_NOT_EQUAL;
        auto releaseAll = [&]() { releaseTargets(); Drop(blend); Drop(depthState); };
        if (!alphaOver || !readOnlyDepth) { releaseAll(); return false; }
        // A geometry shader, stream output or pixel-shader UAVs would be
        // run twice; leave such draws alone.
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
        if (unsafe || !Device(context, compile) || !EnsureCaptureImages(color))
        { releaseAll(); return false; }
        if (frame_ != frame)
        {
            frame_ = frame;
            draws_ = 0;
            depthOnlyDraws_ = 0;
            reversed_ = depthDesc.DepthFunc == D3D11_COMPARISON_GREATER ||
                depthDesc.DepthFunc == D3D11_COMPARISON_GREATER_EQUAL;
            const FLOAT clear[4]{};
            context->ClearRenderTargetView(maskRTV_, clear);
            context->ClearDepthStencilView(depthDSV_, D3D11_CLEAR_DEPTH,
                reversed_ ? 0.0f : 1.0f, 0);
        }
        if (surface)
        {
            *surface = Surface{};
            ID3D11VertexShader* vs = nullptr;
            ID3D11PixelShader* ps = nullptr;
            context->VSGetShader(&vs, nullptr, nullptr);
            context->PSGetShader(&ps, nullptr, nullptr);
            surface->vs = vs; surface->ps = ps;
            Drop(vs); Drop(ps);
            ID3D11Buffer* vb = nullptr;
            UINT stride = 0, offset = 0;
            context->IAGetVertexBuffers(0, 1, &vb, &stride, &offset);
            if (vb) { D3D11_BUFFER_DESC d{}; vb->GetDesc(&d); surface->vertexBytes = d.ByteWidth; }
            surface->stride = stride;
            Drop(vb);
            ID3D11ShaderResourceView* t0 = nullptr;
            context->PSGetShaderResources(0, 1, &t0);
            if (t0)
            {
                ID3D11Resource* r = nullptr;
                t0->GetResource(&r);
                D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
                if (r) r->GetType(&dim);
                if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D)
                {
                    D3D11_TEXTURE2D_DESC d{};
                    static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
                    surface->textureWidth = d.Width;
                    surface->textureHeight = d.Height;
                    surface->textureFormat = static_cast<UINT>(d.Format);
                }
                Drop(r); Drop(t0);
            }
            surface->srcBlend = static_cast<UINT>(rt.SrcBlend);
            surface->depthFunc = static_cast<UINT>(depthDesc.DepthFunc);
        }
        if (depthOnly)
        {
            ID3D11PixelShader* gamePS = nullptr;
            ID3D11ClassInstance* instances[256]{};
            UINT instanceCount = 256;
            context->PSGetShader(&gamePS, instances, &instanceCount);
            setTargets(context, 0, nullptr, depthDSV_, 0,
                D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
            context->PSSetShader(nullptr, nullptr, 0);
            context->OMSetDepthStencilState(DepthState(depthDesc.DepthFunc), 0);
            draw();
            context->PSSetShader(gamePS, instanceCount ? instances : nullptr,
                instanceCount);
            Drop(gamePS);
            for (UINT i = 0; i < instanceCount; ++i) Drop(instances[i]);
            ++depthOnlyDraws_;
        }
        else
        {
            setTargets(context, 1, &maskRTV_, depthDSV_, 0,
                D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
            context->OMSetBlendState(rt.SrcBlend == D3D11_BLEND_ONE ? premulBlend_ : straightBlend_,
                nullptr, 0xffffffffu);
            context->OMSetDepthStencilState(DepthState(depthDesc.DepthFunc), 0);
            draw();
        }
        context->OMSetDepthStencilState(depthState, stencilRef);
        context->OMSetBlendState(blend, factors, sampleMask);
        UINT rtvCount = 0;
        for (UINT i = 0; i < 8; ++i) if (oldRTVs[i]) rtvCount = i + 1;
        setTargets(context, rtvCount, oldRTVs, oldDSV, 0,
            D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
        ++draws_;
        releaseAll();
        return true;
    }

private:
    // The shared constants of both passes.
    bool BuildConstants(Constants& cb, const float projection[16],
        const float view[16], const WaterRefractionConfig& settings,
        bool hasWeapon)
    {
        float inverseView[16];
        if (!InverseOf(projection, cb.inverseProjection) || !InverseOf(view, inverseView))
        { error_ = "camera not invertible"; return false; }
        std::memcpy(cb.inverseView, inverseView, sizeof(inverseView));
        std::memcpy(cb.projection, projection, sizeof(cb.projection));
        // Row vectors: a world axis e maps to row e of the view rotation.
        auto axis = [&](UINT a, float out[4]) {
            float x = view[a * 4 + 0], y = view[a * 4 + 1], z = view[a * 4 + 2];
            const float len = std::sqrt(x * x + y * y + z * z);
            if (len > 1.0e-6f) { x /= len; y /= len; z /= len; }
            out[0] = x; out[1] = y; out[2] = z;
        };
        const UINT up = settings.upAxis < 3u ? settings.upAxis : 2u;
        const UINT a = up == 0u ? 1u : 0u;
        const UINT b = up == 2u ? 1u : 2u;
        axis(up, cb.up);
        axis(a, cb.axisA);
        axis(b, cb.axisB);
        cb.up[3] = settings.horizontal;
        cb.axisA[3] = settings.strength;
        cb.axisB[3] = settings.waveScale;
        cb.absorb[0] = settings.absorbColor[0];
        cb.absorb[1] = settings.absorbColor[1];
        cb.absorb[2] = settings.absorbColor[2];
        cb.absorb[3] = settings.absorb;
        cb.size[0] = static_cast<float>(width_);
        cb.size[1] = static_cast<float>(height_);
        cb.time = static_cast<float>(static_cast<double>(GetTickCount64() % 3600000ull) * 0.001);
        cb.speed = settings.speed;
        cb.ior = settings.ior;
        cb.dispersion = settings.dispersion;
        cb.caustics = settings.caustics;
        cb.causticFocus = settings.causticFocus;
        cb.causticFade = settings.causticFade;
        cb.upIndex = up;
        cb.hasWeapon = hasWeapon ? 1u : 0u;
        cb.reflection = settings.reflection;
        cb.reflectDistance = settings.reflectDistance;
        cb.reflectSteps = settings.reflectSteps;
        cb.edgeSoftness = settings.edgeSoftness;
        cb.maxOpacity = settings.maxOpacity;
        cb.edgeClear = settings.edgeClear;
        cb.debugView = settings.debugView;
        cb.reversed = reversed_ ? 1u : 0u;
        cb.levelA = a;
        cb.levelB = b;
        return true;
    }
    bool Upload(const Constants& cb)
    {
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
        return true;
    }
    static float Unordered(uint32_t u)
    {
        u = (u & 0x80000000u) ? (u & 0x7FFFFFFFu) : ~u;
        float f;
        std::memcpy(&f, &u, sizeof(f));
        return f;
    }
    // One frame's water, as seen by Refract: merged into the remembered
    // pool at the same height that it overlaps or adjoins, else a new one.
    void RememberPool(uint64_t frame, const uint32_t raw[8])
    {
        const UINT samples = raw[7];
        if (samples < 8u) return;
        const float minUp = Unordered(raw[4]), maxUp = Unordered(raw[5]);
        // Water at more than one height in view: ambiguous, skip it.
        if (!(maxUp - minUp < 1.0f)) return;
        const float plane = float(int32_t(raw[6])) / 8.0f / float(samples);
        Pool seen{};
        seen.plane = plane;
        seen.minA = Unordered(raw[0]); seen.maxA = Unordered(raw[1]);
        seen.minB = Unordered(raw[2]); seen.maxB = Unordered(raw[3]);
        seen.lastSeen = frame;
        seen.used = true;
        if (!std::isfinite(plane) || seen.maxA < seen.minA || seen.maxB < seen.minB) return;
        const float join = 4.0f;
        for (auto& pool : pools_)
        {
            if (!pool.used || std::fabs(pool.plane - plane) > 0.5f) continue;
            if (seen.minA > pool.maxA + join || seen.maxA < pool.minA - join ||
                seen.minB > pool.maxB + join || seen.maxB < pool.minB - join) continue;
            pool.minA = (std::min)(pool.minA, seen.minA);
            pool.maxA = (std::max)(pool.maxA, seen.maxA);
            pool.minB = (std::min)(pool.minB, seen.minB);
            pool.maxB = (std::max)(pool.maxB, seen.maxB);
            pool.plane = pool.plane * 0.9f + plane * 0.1f;
            pool.lastSeen = frame;
            return;
        }
        Pool* slot = &pools_[0];
        for (auto& pool : pools_)
        {
            if (!pool.used) { slot = &pool; break; }
            if (pool.lastSeen < slot->lastSeen) slot = &pool;
        }
        *slot = seen;
    }
public:
    // Reads back, without waiting, the water seen a few frames ago.
    void Poll(ID3D11DeviceContext* immediate, uint64_t frame)
    {
        if (!immediate) return;
        for (UINT i = 0; i < 3; ++i)
        {
            if (!statsStaging_[i] || statsFrame_[i] == UINT64_MAX ||
                frame < statsFrame_[i] + 2) continue;
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(immediate->Map(statsStaging_[i], 0, D3D11_MAP_READ,
                    D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)) || !mapped.pData) continue;
            uint32_t raw[8];
            std::memcpy(raw, mapped.pData, sizeof(raw));
            immediate->Unmap(statsStaging_[i], 0);
            RememberPool(statsFrame_[i], raw);
            statsFrame_[i] = UINT64_MAX;
        }
    }
    // Whether the camera is below a remembered pool's surface and over its
    // extent; `plane` gets that surface's height. A jump of the camera (a
    // level change, a teleport) forgets the pools.
    bool CameraUnderwater(const float camera[3], UINT up, float* plane)
    {
        up = up < 3u ? up : 2u;
        const UINT a = up == 0u ? 1u : 0u;
        const UINT b = up == 2u ? 1u : 2u;
        if (haveLastCamera_)
        {
            const float dx = camera[0] - lastCamera_[0];
            const float dy = camera[1] - lastCamera_[1];
            const float dz = camera[2] - lastCamera_[2];
            if (dx * dx + dy * dy + dz * dz > 400.0f)
                for (auto& pool : pools_) pool.used = false;
        }
        std::memcpy(lastCamera_, camera, sizeof(lastCamera_));
        haveLastCamera_ = true;
        const float margin = 1.0f;
        for (const auto& pool : pools_)
        {
            if (!pool.used || camera[up] > pool.plane - 0.05f ||
                camera[up] < pool.plane - 64.0f) continue;
            if (camera[a] < pool.minA - margin || camera[a] > pool.maxA + margin ||
                camera[b] < pool.minB - margin || camera[b] > pool.maxB + margin) continue;
            if (plane) *plane = pool.plane;
            return true;
        }
        return false;
    }
    // Under water: caustic light on everything below `plane` into Output().
    bool ExecuteUnderwater(ID3D11DeviceContext* immediate, CompileFn compile,
        ID3D11Texture2D* color, ID3D11ShaderResourceView* colorSRV,
        ID3D11ShaderResourceView* sceneDepthSRV,
        ID3D11ShaderResourceView* weaponDepthSRV, const float projection[16],
        const float view[16], float plane, bool reversedDepth,
        const WaterRefractionConfig& settings, ExecuteFn executeOriginal)
    {
        if (!immediate || !color || !colorSRV || !sceneDepthSRV || !projection || !view)
        { error_ = "missing input"; return false; }
        if (!Device(immediate, compile) || !EnsurePassImages(color) || !underShader_)
        { error_ = "underwater setup failed"; return false; }
        Constants cb{};
        if (!BuildConstants(cb, projection, view, settings, weaponDepthSRV != nullptr))
            return false;
        cb.reversed = reversedDepth ? 1u : 0u;
        cb.underPlane = plane;
        cb.underCaustics = settings.underwaterCaustics;
        deferred_->ClearState();
        if (!Upload(cb)) return false;
        ID3D11ShaderResourceView* inputs[5] = { colorSRV, sceneDepthSRV, nullptr, nullptr,
            weaponDepthSRV };
        deferred_->CSSetShader(underShader_, nullptr, 0);
        deferred_->CSSetConstantBuffers(0, 1, &constants_);
        deferred_->CSSetShaderResources(0, 5, inputs);
        deferred_->CSSetUnorderedAccessViews(0, 1, &outputUAV_, nullptr);
        deferred_->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);
        ID3D11CommandList* list = nullptr;
        if (FAILED(deferred_->FinishCommandList(FALSE, &list)) || !list)
        { Drop(list); error_ = "command list failed"; return false; }
        if (executeOriginal) executeOriginal(immediate, list, TRUE);
        else immediate->ExecuteCommandList(list, TRUE);
        list->Release();
        error_ = "none";
        return true;
    }
    // Depth direction of the last captured frame (0 = far when reversed).
    bool ReversedDepth() const { return reversed_; }

    // Applies refraction to `color` (via its SRV) into Output().
    bool Execute(ID3D11DeviceContext* immediate, uint64_t frame,
        ID3D11Texture2D* color,
        ID3D11ShaderResourceView* colorSRV, ID3D11ShaderResourceView* sceneDepthSRV,
        ID3D11ShaderResourceView* weaponDepthSRV,
        const float projection[16], const float view[16],
        const WaterRefractionConfig& settings, CompileFn compile,
        ExecuteFn executeOriginal,
        ID3D11ShaderResourceView* sharedSurfaceSRV = nullptr,
        ID3D11ShaderResourceView* sharedDepthSRV = nullptr)
    {
        const bool hasIndependent = frame_ == frame && draws_ > 0;
        const bool useSharedSurface = sharedSurfaceSRV != nullptr &&
            (!hasIndependent || depthOnlyDraws_ > 0);
        const bool useSharedDepth = useSharedSurface && !hasIndependent;
        if (!hasIndependent && (!useSharedSurface || !sharedDepthSRV))
        { error_ = "no see-through surfaces"; return false; }
        if (hasIndependent && depthOnlyDraws_ > 0 && !sharedSurfaceSRV)
        { error_ = "shared layer missing"; return false; }
        if (!immediate || !color || !colorSRV || !sceneDepthSRV || !projection || !view)
        { error_ = "missing input"; return false; }
        if (!Device(immediate, compile) || !EnsurePassImages(color) ||
            !deferred_ || !shader_ || !output_)
        { error_ = "water setup failed"; return false; }
        if (useSharedDepth) reversed_ = false;
        Constants cb{};
        if (!BuildConstants(cb, projection, view, settings, weaponDepthSRV != nullptr))
            return false;
        cb.reversed = reversed_ ? 1u : 0u;
        cb.sharedLayer = useSharedSurface ? 1.0f : 0.0f;
        // The level's water surfaces (rebuilt when the level changes).
        if (levelDirty_ && device_)
        {
            Drop(levelVB_);
            levelVertexCount_ = 0;
            if (!levelVertices_.empty())
            {
                D3D11_BUFFER_DESC vb{};
                vb.ByteWidth = static_cast<UINT>(levelVertices_.size() * sizeof(float));
                vb.Usage = D3D11_USAGE_IMMUTABLE;
                vb.BindFlags = D3D11_BIND_VERTEX_BUFFER;
                D3D11_SUBRESOURCE_DATA init{ levelVertices_.data(), 0, 0 };
                if (SUCCEEDED(device_->CreateBuffer(&vb, &init, &levelVB_)))
                    levelVertexCount_ = static_cast<UINT>(levelVertices_.size() / 3);
            }
            levelBuiltKey_ = levelKey_;
            levelDirty_ = false;
        }
        const bool useLevel = settings.levelData && LevelWaterActive();
        cb.levelOn = useLevel ? 1u : 0u;

        deferred_->ClearState();
        if (useLevel && !levelVertexCount_)
            deferred_->ClearDepthStencilView(levelDSV_, D3D11_CLEAR_DEPTH,
                reversed_ ? 0.0f : 1.0f, 0);
        else if (useLevel)
        {
            // view * projection (row vectors).
            float vp[16];
            for (int r = 0; r < 4; ++r)
                for (int c = 0; c < 4; ++c)
                {
                    float sum = 0.0f;
                    for (int k = 0; k < 4; ++k) sum += view[r * 4 + k] * projection[k * 4 + c];
                    vp[r * 4 + c] = sum;
                }
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(deferred_->Map(levelCB_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) &&
                mapped.pData)
            {
                std::memcpy(mapped.pData, vp, sizeof(vp));
                deferred_->Unmap(levelCB_, 0);
                deferred_->ClearDepthStencilView(levelDSV_, D3D11_CLEAR_DEPTH,
                    reversed_ ? 0.0f : 1.0f, 0);
                const UINT stride = 12, offset = 0;
                D3D11_VIEWPORT viewport{ 0.0f, 0.0f, float(width_), float(height_), 0.0f, 1.0f };
                deferred_->IASetInputLayout(levelLayout_);
                deferred_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                deferred_->IASetVertexBuffers(0, 1, &levelVB_, &stride, &offset);
                deferred_->VSSetShader(levelVS_, nullptr, 0);
                deferred_->VSSetConstantBuffers(0, 1, &levelCB_);
                deferred_->PSSetShader(nullptr, nullptr, 0);
                deferred_->RSSetState(noCull_);
                deferred_->RSSetViewports(1, &viewport);
                deferred_->OMSetDepthStencilState(DepthState(reversed_ ?
                    D3D11_COMPARISON_GREATER : D3D11_COMPARISON_LESS), 0);
                deferred_->OMSetRenderTargets(0, nullptr, levelDSV_);
                deferred_->Draw(levelVertexCount_, 0);
                deferred_->OMSetRenderTargets(0, nullptr, nullptr);
                deferred_->ClearState();
            }
            else cb.levelOn = 0u;
        }
        if (!Upload(cb)) return false;
        // Reset the water statistics: minimums high, maximums low.
        if (statsUAV_)
        {
            const uint32_t init[8] = { 0xFFFFFFFFu, 0u, 0xFFFFFFFFu, 0u,
                0xFFFFFFFFu, 0u, 0u, 0u };
            deferred_->UpdateSubresource(stats_, 0, nullptr, init, 0, 0);
        }
        ID3D11ShaderResourceView* inputs[6] = { colorSRV, sceneDepthSRV,
            useSharedDepth ? sharedDepthSRV : depthSRV_,
            useSharedSurface ? sharedSurfaceSRV : maskSRV_, weaponDepthSRV,
            cb.levelOn ? levelSRV_ : nullptr };
        ID3D11UnorderedAccessView* outputs[2] = { outputUAV_, statsUAV_ };
        deferred_->CSSetShader(shader_, nullptr, 0);
        deferred_->CSSetConstantBuffers(0, 1, &constants_);
        deferred_->CSSetShaderResources(0, 6, inputs);
        deferred_->CSSetUnorderedAccessViews(0, 2, outputs, nullptr);
        deferred_->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);
        ID3D11ShaderResourceView* nullSRVs[6]{};
        ID3D11UnorderedAccessView* nullUAVs[2]{};
        deferred_->CSSetShaderResources(0, 6, nullSRVs);
        deferred_->CSSetUnorderedAccessViews(0, 2, nullUAVs, nullptr);
        // Read back later (see Poll), into the next free staging copy.
        if (stats_)
            for (UINT i = 0; i < 3; ++i)
            {
                const UINT slot = (statsNext_ + i) % 3;
                if (statsFrame_[slot] != UINT64_MAX) continue;
                deferred_->CopyResource(statsStaging_[slot], stats_);
                statsFrame_[slot] = frame;
                statsNext_ = (slot + 1) % 3;
                break;
            }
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

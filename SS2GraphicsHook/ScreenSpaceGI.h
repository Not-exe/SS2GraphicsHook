#pragma once

// Ray-traced diffuse global illumination from what the engine exposes: the
// lit world colour, world depth, and the current and previous camera.
//
// Each frame a few stochastic cosine-weighted rays per half-resolution pixel
// are marched through the depth buffer (perspective-correct, refined to a
// thin hit). The radiance found is the lit scene colour plus last frame's
// accumulated indirect light at the hit, which gives further bounces for
// free. The noisy result is then denoised the way hardware ray tracing is:
// temporal accumulation with reprojection and depth rejection, followed by
// an edge-aware a-trous wavelet filter guided by depth and normals, and a
// depth-aware upsample to full resolution.
//
// Light from outside the view: the depth buffer only knows what is on
// screen, so bright surfaces are also remembered in world space as the
// camera sees them (a small list of patches with position, facing, area and
// light). Those that are off screen light each pixel directly, with one
// shadow ray per pixel per frame toward a patch chosen by importance. The
// engine's own point lights stand in for places not yet looked at.
// This header is included only by ContextHook.cpp, after CompileHookShader.
#include <d3d11.h>
#include <vector>
#include <d3dcompiler.h>
#include <cstdint>
#include <cmath>
#include <cstring>

struct ScreenSpaceGIConfig
{
    bool enabled = false;
    // Rays the depth buffer cannot answer are followed through the level's
    // real walls (decoded from its mission file; SetLevel).
    bool levelTrace = true;
    float levelAlbedo = 0.5f;   // Light map average x this = a wall's colour off screen.
    float levelReach = 32.0f;   // How far a ray is followed through the level.
    UINT levelMaxCells = 16;    // Cells a ray may cross.
    bool halfDepthTrace = true; // Screen rays march a half-resolution depth copy.
    UINT levelRays = 1;         // Level rays per pixel per frame (the rest stay on screen).
    float strength = 0.35f;
    float maxDistance = 16.0f;
    float thickness = 0.18f;
    float normalBias = 0.08f;
    float maxRadiance = 8.0f;
    // The image is 8-bit: a lamp and a well-lit wall are both "nearly
    // white" even though the lamp is many times brighter. Sources near
    // white are treated as this many times brighter when they bounce.
    float sourceBoost = 6.0f;
    UINT rays = 2;          // Rays per half-res pixel per frame (1-16).
    UINT steps = 32;
    // 0 normal, 1 denoised indirect only, 2 depth validity,
    // 3 raw one-frame rays, 4 history length, 5 occlusion only,
    // 6 light from outside the view only.
    UINT debugView = 0;
    // Ray-traced occlusion: how much a surface is darkened where its rays
    // are blocked nearby, and how near "nearby" is (world units). This is
    // what gives corners, undersides and gaps their depth.
    float occlusion = 1.5f;
    float occlusionRadius = 3.0f;
    // Only light brighter than this bounces. The scene already contains its
    // own flat ambient; re-adding every dim wall just washes the image out.
    float bounceThreshold = 0.2f;
    UINT bounces = 2;       // 1 = single bounce; more feeds indirect back in.
    float bounceDecay = 0.5f; // Throughput of each further bounce.
    UINT maxHistory = 32;   // Frames blended by temporal accumulation.
    UINT denoisePasses = 3; // A-trous iterations (0-5).
    // How much the receiving surface's own colour tints the light it gets.
    float albedoTint = 0.5f;
    // Light from outside the view. Bright surfaces the camera has seen are
    // remembered in world space and keep lighting the scene after they
    // leave the screen; the engine's own point lights fill in for places
    // that have not been looked at yet.
    bool offscreen = true;
    float offscreenStrength = 1.0f;
    float offscreenRange = 24.0f; // World units a remembered light reaches.
    float engineLights = 0.5f;    // 0 = remembered surfaces only.
};

class ScreenSpaceGI
{
    struct alignas(16) Constants
    {
        float size[2];
        float halfSize[2];
        float projection[16];
        float inverseProjection[16];
        float toPreviousView[16];
        float previousProjection[16];
        float maxDistance;
        float thickness;
        float strength;
        float normalBias;
        UINT rays;
        UINT steps;
        float maxRadiance;
        UINT debugView;
        float jitter[2];
        float previousJitter[2];
        UINT frame;
        UINT historyValid;
        float maxHistory;
        float feedback;
        int filterStep;
        float albedoTint;
        UINT useMotion;
        float occlusion;
        float occlusionRadius;
        float bounceThreshold;
        float sourceBoost;
        float padding;
    };
    static_assert(sizeof(Constants) == 368, "SSGI constant buffer mismatch");
    // Lights outside the view, in view space, strongest first.
    static constexpr UINT kLights = 24;
    struct alignas(16) LightConstants
    {
        float inverseView[16];
        UINT count;
        float range;
        float padding[2];
        float position[kLights][4]; // xyz, w = emitting area
        float power[kLights][4];    // rgb radiance, w = weight
        float normal[kLights][4];   // facing; zero = shines all round
    };
    static_assert(sizeof(LightConstants) == 80 + kLights * 48,
        "SSGI light buffer mismatch");
    // A remembered bright surface patch, in world space.
    struct Surfel
    {
        bool used = false;
        float position[3]{}, normal[3]{}, light[3]{};
        float area = 0.0f;
        UINT missed = 0;
        // Sightings in the readback being processed.
        float sumPosition[3]{}, sumNormal[3]{}, sumLight[3]{};
        float sumArea = 0.0f;
    };
    static constexpr UINT kSurfels = 256;
    static constexpr UINT kEngineLights = 32;
    static constexpr UINT kGridX = 64, kGridY = 36;
    enum { Noisy, GuideA, GuideB, AccumA, AccumB, FilterA, FilterB,
        CountA, CountB, ImageCount };

    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* deferred_ = nullptr;
    ID3D11ComputeShader* traceCS_ = nullptr;
    ID3D11ComputeShader* temporalCS_ = nullptr;
    ID3D11ComputeShader* filterCS_ = nullptr;
    ID3D11ComputeShader* resolveCS_ = nullptr;
    ID3D11Buffer* constants_ = nullptr;
    ID3D11ComputeShader* gatherCS_ = nullptr;
    ID3D11ComputeShader* prepareCS_ = nullptr;
    ID3D11Texture2D* halfDepth_ = nullptr;
    ID3D11ShaderResourceView* halfDepthSRV_ = nullptr;
    ID3D11UnorderedAccessView* halfDepthUAV_ = nullptr;
    ID3D11Buffer* lightConstants_ = nullptr;
    // The level for tracing (SetLevel): views owned by the caller, valid for
    // the frame they were set in.
public:
    static constexpr int kLevelViews = 9;
private:
    ID3D11ShaderResourceView* levelSRV_[kLevelViews]{};
    // GPU timing between passes ([Logging] GpuProfile): the trace, the
    // denoise and the final upsample are timed separately.
    void (*marker_)(ID3D11DeviceContext*, const char*) = nullptr;
    ID3D11Buffer* levelConstants_ = nullptr;
    UINT levelCell_ = 0xffffffffu;
    uint64_t levelFrame_ = UINT64_MAX;
    struct alignas(16) LevelConstants
    {
        UINT cameraCell, on, maxCells, rays;
        float albedo, reach, halfDepth, pad2;
    };
    static_assert(sizeof(LevelConstants) == 32, "SSGI level buffer mismatch");
    // Bright surfaces found on screen this frame, and CPU-readable copies.
    ID3D11Texture2D* gather_ = nullptr;
    ID3D11UnorderedAccessView* gatherUAV_ = nullptr;
    ID3D11Texture2D* readback_[3]{};
    bool readbackFilled_[3]{};
    UINT readbackIndex_ = 0;
    Surfel surfels_[kSurfels]{};
    float enginePosition_[kEngineLights][3]{}, engineColor_[kEngineLights][3]{};
    UINT engineCount_ = 0;
    uint64_t engineFrame_ = UINT64_MAX, lastRunFrame_ = UINT64_MAX;
    UINT activeLights_ = 0;
    ID3D11Texture2D* image_[ImageCount]{};
    ID3D11ShaderResourceView* imageSRV_[ImageCount]{};
    ID3D11UnorderedAccessView* imageUAV_[ImageCount]{};
    ID3D11Texture2D* output_ = nullptr;
    ID3D11UnorderedAccessView* outputUAV_ = nullptr;
    UINT width_ = 0, height_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    // Temporal state: last frame's camera and which image pair holds it.
    bool historyValid_ = false;
    uint64_t historyFrame_ = UINT64_MAX;
    UINT flip_ = 0;
    float previousView_[16]{}, previousProjection_[16]{}, previousJitter_[2]{};

    template<class T> static void Drop(T*& p) { if (p) { p->Release(); p = nullptr; } }
    void DropImages()
    {
        for (int i = 0; i < ImageCount; ++i)
        { Drop(imageSRV_[i]); Drop(imageUAV_[i]); Drop(image_[i]); }
        Drop(outputUAV_); Drop(output_);
        Drop(halfDepthSRV_); Drop(halfDepthUAV_); Drop(halfDepth_);
        width_ = height_ = 0;
        format_ = DXGI_FORMAT_UNKNOWN;
        historyValid_ = false;
    }
    static void Multiply(const float a[16], const float b[16], float out[16])
    {
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c)
            {
                float sum = 0.0f;
                for (int k = 0; k < 4; ++k) sum += a[r * 4 + k] * b[k * 4 + c];
                out[r * 4 + c] = sum;
            }
    }

    static const char* Shader()
    {
        // Split into several literals: MSVC limits a single string literal to
        // about 16 KB (C2026); adjacent literals are joined by the compiler.
        return R"SSGI(
Texture2D<float4> SceneColor : register(t0);
Texture2D<float> SceneDepth : register(t1);
Texture2D<float4> Input : register(t2);        // Half-res radiance for this pass.
Texture2D<float4> Guide : register(t3);        // Half-res normal.xyz, view depth.
Texture2D<float4> History : register(t4);      // Last frame's accumulation.
Texture2D<float4> HistoryGuide : register(t5); // Last frame's guide.
// The upscaler's motion vectors (previous minus current pixel, render
// pixels, unjittered): camera motion plus captured actor motion.
Texture2D<float2> Motion : register(t6);
// Frames of history behind each half-res pixel (x).
Texture2D<float4> Count : register(t7);
// Half-resolution view depth for marching screen rays (Prepare): a quarter
// of the memory per step of the full depth buffer. <= 0: no surface.
Texture2D<float> HalfDepth : register(t20);
RWTexture2D<float> HalfDepthOut : register(u2);
cbuffer GILevel : register(b2)
{
    uint CameraCell;
    uint LevelOn;
    uint LevelMaxCells;
    uint LevelRays;
    float LevelAlbedo;
    float LevelReach;
    float HalfDepthOn;
    float LevelPad2;
};
RWTexture2D<float4> Result : register(u0);
RWTexture2D<float4> GuideOut : register(u1);
cbuffer GIConstants : register(b0)
{
    float2 Size;
    float2 HalfSize;
    row_major float4x4 Projection;
    row_major float4x4 InvProjection;
    row_major float4x4 ToPreviousView;
    row_major float4x4 PreviousProjection;
    float MaxDistance;
    float Thickness;
    float Strength;
    float NormalBias;
    uint Rays;
    uint Steps;
    float MaxRadiance;
    uint DebugView;
    float2 Jitter;
    float2 PreviousJitter;
    uint Frame;
    uint HistoryValid;
    float MaxHistory;
    float Feedback;
    int FilterStep;
    float AlbedoTint;
    uint UseMotion;
    float Occlusion;
    float OcclusionRadius;
    float BounceThreshold;
    float SourceBoost;
    float Padding;
};
// Lights outside the view (view space), and the matrix that takes view
// space back to world space for remembering what is on screen.
cbuffer GILights : register(b1)
{
    row_major float4x4 InvView;
    uint LightCount;
    float LightRange;
    float2 LightPadding;
    float4 LightPosition[24];
    float4 LightPower[24];
    float4 LightNormal[24];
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
// The view-space point on pixel p's ray at the given distance along -z
// (the guide's stored depth), without reading the depth buffer again.
float3 ViewFromDistance(int2 p, float distance)
{
    float2 uv = (float2(p) + 0.5 - Jitter) / Size;
    float4 v = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, 0.5, 1), InvProjection);
    float3 ray = v.xyz / (abs(v.w) > 1.e-6 ? v.w : 1.e-6);
    return ray * (distance / max(abs(ray.z), 1.e-6));
}
// Full-resolution pixel a half-resolution texel stands for.
int2 FullPixel(int2 h) { return min(h * 2 + int2(1, 1), int2(Size) - 1); }
float3 NormalAt(int2 p, float3 center)
{
    int2 l = max(p - int2(1, 0), 0), r = min(p + int2(1, 0), int2(Size) - 1);
    int2 u = max(p - int2(0, 1), 0), d = min(p + int2(0, 1), int2(Size) - 1);
    float3 vl = ViewAt(l), vr = ViewAt(r), vu = ViewAt(u), vd = ViewAt(d);
    float3 dx = length(vr - center) < length(center - vl) ? vr - center : center - vl;
    float3 dy = length(vd - center) < length(center - vu) ? vd - center : center - vu;
    float3 n = cross(dx, dy);
    float n2 = dot(n, n);
    if (n2 < 1.e-20) return float3(0, 0, 0);
    n *= rsqrt(n2);
    return dot(n, -center) < 0 ? -n : n;
}
float Hash(int2 p)
{
    uint h = (uint)p.x * 1664525u + (uint)p.y * 1013904223u + 747796405u;
    h ^= h >> 16; h *= 2246822519u; h ^= h >> 13;
    return (float)(h & 65535u) / 65536.0;
}
// A surface's own colour with its brightness divided out: a stand-in for
// albedo, which the engine does not expose.
float3 Tint(float3 color)
{
    float peak = max(color.r, max(color.g, color.b));
    return lerp(1.0, (color + 0.02) / (peak + 0.02), AlbedoTint);
}
// The light a lit surface sends on: only what is above the scene's own
// ambient level (lamps, lit patches, bright objects), with some of the
// range the 8-bit image clipped off restored near white.
float3 SourceLight(float3 surface)
{
    float peak = max(surface.r, max(surface.g, surface.b));
    float3 light = surface * saturate((peak - BounceThreshold) /
        max(peak, 1.e-4));
    // Only what the 8-bit image actually clipped (lamps, light panels) gets
    // its lost range back. Starting at 0.45 boosted every lit white wall of
    // the station up to five times over and washed whole rooms out.
    float hot = saturate((peak - 0.88) / 0.12);
    return light * (1.0 + SourceBoost * hot * hot);
}
// What a wall sends on from its baked light map: light maps hold the light
// arriving (not what the surface reflects), so it is scaled by a reflectance
// (LevelAlbedo) and only the part above the scene's ambient level bounces,
// like on screen, but without the clipped-highlight boost.
float3 BakedSourceLight(float3 baked)
{
    float3 reflected = baked * LevelAlbedo;
    float peak = max(reflected.r, max(reflected.g, reflected.b));
    return reflected * saturate((peak - BounceThreshold) / max(peak, 1.e-4));
}
// What light k outside the view sends to a surface point, before asking
// whether anything stands in the way.
float3 OutsideLight(uint k, float3 origin, float3 normal)
{
    float3 toLight = LightPosition[k].xyz - origin;
    float distance2 = max(dot(toLight, toLight), 1.e-4);
    float dist = sqrt(distance2);
    toLight /= dist;
    float receive = saturate(dot(normal, toLight));
    float3 facing = LightNormal[k].xyz;
    float emit = dot(facing, facing) > 0.5 ? saturate(dot(facing, -toLight)) : 1.0;
    float area = LightPosition[k].w;
    // Solid angle of the patch, kept finite right beside it.
    float solid = area * emit / (distance2 + area);
    float fade = saturate((LightRange - dist) / max(LightRange * 0.25, 0.01));
    return LightPower[k].rgb *
        (LightPower[k].w * solid * receive * fade * 0.31830989);
}

)SSGI"
        R"SSGI(// Clip the segment in homogeneous space before perspective division.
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
    if (HalfDepthOn > 0.5)
    {
        int2 h = min(int2(projected * 0.5), int2(HalfSize) - 1);
        float d = HalfDepth.Load(int3(h, 0));
        if (d <= 0) return false;
        pixel = FullPixel(h);
        gap = abs(rayPosition.z) - d;
        return true;
    }
    pixel = int2(projected);
    if (!ValidDepth(SceneDepth.Load(int3(pixel,0)))) return false;
    // Compare camera-axis depths, not radial distances from unrelated pixels.
    gap = abs(rayPosition.z) - abs(ViewAt(pixel).z);
    return true;
}
// What a ray found. Only the depth buffer is known, so a ray can also end
// without an answer, and that has to be kept apart from "nothing there".
//   0 open: stayed on screen for its whole length and hit nothing
//   1 hit:  hitPixel is the surface
//   2 left the screen sideways still unobstructed: hitPixel is the last
//     pixel it passed over, the best guess at what lies in that direction
//   3 unknown: went behind something, toward the camera, or off the image
static const int RayOpen = 0, RayHit = 1, RayEdge = 2, RayUnknown = 3;
int TraceRay(int2 originPixel, float3 start, float3 direction, float reach,
    float stagger, uint maxSteps, out int2 hitPixel)
{
    hitPixel = 0;
    float3 end = start + direction * reach;
    float4 a = mul(float4(start,1),Projection);
    float4 b = mul(float4(end,1),Projection);
    float limit = 1;
    if (!ClipBoundary(a.w-1.e-5,b.w-1.e-5,limit) ||
        !ClipBoundary(a.z,b.z,limit) || !ClipBoundary(a.w-a.z,b.w-b.z,limit))
        return RayUnknown;
    float depthLimit = limit;
    if (!ClipBoundary(a.w+a.x,b.w+b.x,limit) ||
        !ClipBoundary(a.w-a.x,b.w-b.x,limit) ||
        !ClipBoundary(a.w+a.y,b.w+b.y,limit) ||
        !ClipBoundary(a.w-a.y,b.w-b.y,limit)) return RayUnknown;
    // Cut short by a side of the image rather than by the near or far plane.
    bool leavesSideways = limit < depthLimit - 1.e-5;
    bool cutShort = limit < 0.999;
    end = lerp(start,end,limit * 0.9999);
    b = mul(float4(end,1),Projection);
    float2 screenDelta = PixelOf(b) - PixelOf(a);
    float span = max(abs(screenDelta.x),abs(screenDelta.y));
    if (span < 1.0) return RayUnknown;
    uint count = min(maxSteps,(uint)ceil(span));
    float ka = 1.0/a.w, kb = 1.0/b.w;
    float3 qa = start*ka, qb = end*kb;
    float front = 0;
    bool sawSurface = false;
    float lastGap = -1.e9;
    [loop] for (uint j=1;j<=count;++j)
    {
        // Staggering the samples per pixel and per frame turns the banding
        // of a fixed step into noise the denoiser removes.
        float fraction = min(((float)j - 1.0 + stagger)/count, 1.0);
        float3 rayPosition = lerp(qa,qb,fraction) / lerp(ka,kb,fraction);
        int2 q; float gap;
        if (!RayDepth(rayPosition,q,gap)) { front = fraction; continue; }
        if (all(q == originPixel)) { front = fraction; continue; }
        if (gap < 0)
        { front = fraction; hitPixel = q; sawSurface = true; lastGap = gap; continue; }
        // Refine the first crossing. Never accept an entire march-step's
        // thickness: a depth discontinuity must converge to a real thin hit.
        float back = fraction;
        [unroll] for (uint refine=0;refine<5;++refine)
        {
            float middle = (front+back)*0.5;
            float3 candidate = lerp(qa,qb,middle)/lerp(ka,kb,middle);
            int2 midPixel; float midGap;
            if (!RayDepth(candidate,midPixel,midGap)) return RayUnknown;
            if (midGap >= 0) back=middle; else front=middle;
        }
        float3 refined = lerp(qa,qb,back)/lerp(ka,kb,back);
        // Passed behind something without touching its visible face.
        if (!RayDepth(refined,q,gap) || gap < 0 || gap > Thickness ||
            all(q == originPixel)) return RayUnknown;
        if (length(ViewAt(q)-start) < NormalBias*2.0) return RayUnknown;
        hitPixel=q; return RayHit;
    }
    // Only a ray that was closing on the surface it last passed over can
    // be said to be heading for it. One merely crossing in front of a
    // bright panel at the edge of the image is not, and treating it so
    // threw hard-edged wedges of that panel's colour across the floor.
    if (leavesSideways && sawSurface && lastGap > -1.0) return RayEdge;
    return cutShort ? RayUnknown : RayOpen;
}
)SSGI"
        R"SSGI(// The level itself, decoded from its mission file: every room cell's
// planes and polygons (DarkMissionLights.h). Cells are convex and joined by
// portal polygons, so a ray is followed from cell to cell: it leaves a cell
// through the nearest of its planes, and the polygon it crosses there is
// either a portal (go on into the cell beyond) or a wall (the hit). This
// sees the real walls off screen and behind what is in view.
StructuredBuffer<uint4> LevelCells : register(t8);   // planeStart, planeCount, polyStart, polyCount
StructuredBuffer<float4> LevelPlanes : register(t9); // inward normal, d (inside: dot + d >= 0)
StructuredBuffer<uint4> LevelPolys : register(t10);  // vertexStart, vertexCount, plane, cell beyond (~0: wall)
StructuredBuffer<float4> LevelLight : register(t11); // light map average rgb, w = drawn
StructuredBuffer<float4> LevelVerts : register(t12);
// For each plane, the run of polygons lying on it (polygons are sorted by
// plane within their cell): first, count.
StructuredBuffer<uint2> LevelPlanePolys : register(t13);
// Each drawn polygon's static light map: two rows per polygon giving the
// texel coordinate of a world point (dot(x, row.xyz) + row.w, texel centres
// at +0.5), the map's first texel, width, height, and whether it is known;
// the texels themselves, R | G << 8 | B << 16.
StructuredBuffer<float4> LevelMapAxes : register(t14);
StructuredBuffer<uint4> LevelMapInfo : register(t15);
StructuredBuffer<uint> LevelTexels : register(t16);
float3 LevelTexel(uint start, uint width, int2 at)
{
    uint t = LevelTexels[start + at.y * width + at.x];
    return float3(t & 255u, (t >> 8) & 255u, (t >> 16) & 255u) / 255.0;
}
// The baked light at world point x on polygon `poly`, filtered like the
// game draws it; the polygon's average where its map is not known.
float3 LevelBaked(uint poly, float3 x)
{
    uint4 info = LevelMapInfo[poly];
    if (info.w == 0) return LevelLight[poly].rgb;
    float4 au = LevelMapAxes[poly * 2], av = LevelMapAxes[poly * 2 + 1];
    float2 limit = float2(info.yz) - 1.0;
    float2 c = clamp(float2(dot(x, au.xyz) + au.w, dot(x, av.xyz) + av.w) - 0.5,
        0.0, limit);
    int2 a = int2(c);
    int2 b = min(a + 1, int2(limit));
    float2 f = c - float2(a);
    return lerp(lerp(LevelTexel(info.x, info.y, a), LevelTexel(info.x, info.y, int2(b.x, a.y)), f.x),
                lerp(LevelTexel(info.x, info.y, int2(a.x, b.y)), LevelTexel(info.x, info.y, b), f.x), f.y);
}
static const uint NoCell = 0xffffffffu;
bool InsidePolygon(uint4 poly, float3 n, float3 x)
{
    bool pos = false, neg = false;
    float3 a = LevelVerts[poly.x + poly.y - 1].xyz;
    [loop] for (uint i = 0; i < poly.y; ++i)
    {
        float3 b = LevelVerts[poly.x + i].xyz;
        float3 e = b - a;
        float side = dot(cross(e, x - a), n) * rsqrt(max(dot(e, e), 1.e-8));
        if (side > 0.01) pos = true; else if (side < -0.01) neg = true;
        a = b;
    }
    return !(pos && neg);
}
// Follows o + d t (world space, d unit) from inside `cell`. 1: a wall at
// hitT (hitPoly). 0: nothing before maxT; cell is then the one holding the
// end point. -1: lost (left the level or too many cells).
int LevelWalk(inout uint cell, float3 o, float3 d, float maxT,
    out float hitT, out uint hitPoly)
{
    hitT = maxT; hitPoly = 0;
    uint previous = NoCell;
    [loop] for (uint step = 0; step < LevelMaxCells; ++step)
    {
        uint4 c = LevelCells[cell];
        float exitT = 1.e30;
        uint exitPlane = NoCell;
        [loop] for (uint k = 0; k < c.y; ++k)
        {
            float4 pl = LevelPlanes[c.x + k];
            float dn = dot(pl.xyz, d);
            if (dn >= -1.e-6) continue;
            float t = max(-(dot(pl.xyz, o) + pl.w) / dn, 0.0);
            if (t < exitT) { exitT = t; exitPlane = c.x + k; }
        }
        if (exitPlane == NoCell) return -1;
        if (exitT >= maxT) return 0;
        // Only the polygons on the exit plane. One alone is the answer
        // without testing it; with several, the one the ray crosses.
        uint2 run = LevelPlanePolys[exitPlane];
        if (run.y == 0) return -1;
        uint found = run.x;
        if (run.y > 1)
        {
            float3 x = o + d * exitT;
            float3 n = LevelPlanes[exitPlane].xyz;
            uint inside = NoCell;
            [loop] for (uint j = 0; j < run.y; ++j)
            {
                uint4 poly = LevelPolys[run.x + j];
                if (!InsidePolygon(poly, n, x)) continue;
                inside = run.x + j;
                if (poly.w != NoCell) break;   // a portal wins over a wall at its edge
            }
            if (inside != NoCell) found = inside;
        }
        uint beyond = LevelPolys[found].w;
        if (beyond != NoCell && beyond != previous)
        { previous = cell; cell = beyond; continue; }
        hitT = exitT; hitPoly = found;
        return 1;
    }
    return -1;
}
// A ray through the level from a surface point. 1: it met a wall within
// reach; light is what that wall sends back (the colour drawn there when it
// is on screen and visible, else its light map times LevelAlbedo). 0:
// nothing within reach. -1: unknown.
int LevelRay(uint cell, float3 worldStart, float3 worldDir, float3 viewStart,
    float3 viewDir, float reach, out float3 light, out float dist)
{
    light = 0; dist = reach;
    float t; uint poly;
    int r = LevelWalk(cell, worldStart, worldDir, reach, t, poly);
    if (r <= 0) return r;
    dist = t;
    float3 hit = viewStart + viewDir * t;
    int2 q; float gap;
    if (RayDepth(hit, q, gap) && abs(gap) < 0.25 + 0.02 * t)
    {
        float3 surface = SceneColor.Load(int3(q, 0)).rgb;
        light = SourceLight(surface);
        if (Feedback > 0 && HistoryValid != 0)
            light += History.Load(int3(clamp(q / 2, 0, int2(HalfSize) - 1), 0)).rgb *
                Feedback * Tint(surface);
    }
    else
    {
        if (LevelLight[poly].w < 0.5) return 1;   // never drawn: no light of its own
        float3 baked = LevelBaked(poly, worldStart + worldDir * t);
        light = BakedSourceLight(saturate(baked));
    }
    // Fade toward the end of the reach so its limit never shows.
    light *= saturate((1.0 - t / reach) * 4.0);
    return 1;
}
)SSGI"
        R"SSGI([numthreads(8, 8, 1)]
void Prepare(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= (uint2)HalfSize)) return;
    int2 p = FullPixel(int2(id.xy));
    HalfDepthOut[id.xy] = ValidDepth(SceneDepth.Load(int3(p, 0))) ?
        max(abs(ViewAt(p).z), 1.e-4) : -1.0;
}
groupshared uint TileKey;
groupshared uint TileCell;
groupshared float3 TileStart;
// The room cell holding `to`, walked to in a straight line from `from`
// (inside `cell`), or NoCell when a wall is in the way.
uint CellAlong(uint cell, float3 from, float3 to)
{
    float3 step = to - from;
    float distance = length(step);
    if (distance < 1.e-3) return cell;
    float t; uint poly;
    return LevelWalk(cell, from, step / distance, distance, t, poly) == 0 ? cell : NoCell;
}
[numthreads(8, 8, 1)]
void Trace(uint3 id : SV_DispatchThreadID, uint3 lane : SV_GroupThreadID,
    uint laneIndex : SV_GroupIndex)
{
    // Every thread reaches the group barriers below, so nothing returns early.
    int2 h = int2(id.xy);
    int2 p = FullPixel(h);
    bool valid = all(id.xy < (uint2)HalfSize) && ValidDepth(SceneDepth.Load(int3(p,0)));
    float3 origin = 0, normal = 0;
    if (valid)
    {
        origin = ViewAt(p); normal = NormalAt(p,origin);
        valid = dot(normal,normal) >= 0.5;
    }
    float3 levelStartView = origin + normal * NormalBias;
    float3 levelStart = mul(float4(levelStartView, 1), InvView).xyz;
    // Which room cell this point is in. One pixel near the middle of the
    // tile walks there from the camera's cell along its view ray; the rest
    // take the short step across from that pixel. Without a cell the level
    // is not used for this pixel.
    uint pixelCell = NoCell;
    if (LevelOn != 0)
    {
        if (laneIndex == 0) { TileKey = 0xffffffffu; TileCell = NoCell; }
        GroupMemoryBarrierWithGroupSync();
        if (valid)
        {
            uint2 offset = uint2(abs(int2(lane.xy) * 2 - 7));
            InterlockedMin(TileKey, (offset.x + offset.y) * 64u + laneIndex);
        }
        GroupMemoryBarrierWithGroupSync();
        if (valid && (TileKey & 63u) == laneIndex)
        {
            TileCell = CellAlong(CameraCell, InvView[3].xyz, levelStart);
            TileStart = levelStart;
        }
        GroupMemoryBarrierWithGroupSync();
        if (valid)
        {
            if (TileCell != NoCell)
                pixelCell = CellAlong(TileCell, TileStart, levelStart);
            // Across a corner or a ledge: walk from the camera after all.
            if (pixelCell == NoCell)
                pixelCell = CellAlong(CameraCell, InvView[3].xyz, levelStart);
        }
    }
    if (!valid)
    {
        if (all(id.xy < (uint2)HalfSize)) { Result[h] = 0; GuideOut[h] = 0; }
        return;
    }
    GuideOut[h] = float4(normal, abs(origin.z));
    uint levelRaysLeft = LevelRays;
    float3 levelBounced = 0;
    float3 helper = abs(normal.z)<0.8 ? float3(0,0,1) : float3(0,1,0);
    float3 tangent = normalize(cross(normal,helper));
    float3 bitangent = cross(normal,tangent);
    // A different sample set every frame; the accumulation averages them.
    float r0 = frac(Hash(h) + (float)(Frame & 1023u) * 0.61803398875);
    float r1 = frac(Hash(h.yx + int2(113, 71)) + (float)(Frame & 1023u) * 0.75487766625);
    float r2 = frac(52.9829189 * frac(dot(float2(h), float2(0.06711056, 0.00583715))) +
        (float)(Frame & 1023u) * 0.56984029099);
    float3 bounced=0; float occluded=0; float known=0;
    [loop] for(uint i=0;i<Rays;++i)
    {
        // Cosine-weighted hemisphere: receiver cosine is included in the PDF.
        float radial = sqrt(frac(r1 + (i+0.5)/Rays));
        float angle = 6.2831853*frac(r0+i*0.61803398875);
        float3 direction = normal*sqrt(saturate(1-radial*radial)) +
            radial*(tangent*cos(angle)+bitangent*sin(angle));
        int2 q;
        int found = TraceRay(p,origin+normal*NormalBias,direction,MaxDistance,
            frac(r2 + i*0.38196601125),Steps,q);
        // The depth buffer could not say what this ray meets (it went off
        // screen, behind something, or out of reach): follow it through
        // the level's own walls instead.
        if (found != RayHit && pixelCell != NoCell && levelRaysLeft > 0)
        {
            --levelRaysLeft;
            float3 levelLight; float levelDistance;
            int answer = LevelRay(pixelCell, levelStart,
                mul(float4(direction, 0), InvView).xyz, levelStartView,
                direction, LevelReach, levelLight, levelDistance);
            if (answer >= 0)
            {
                known += 1;
                if (answer == 1)
                {
                    occluded += saturate(1.0 - levelDistance / OcclusionRadius);
                    float3 add = min(max(levelLight, 0), MaxRadiance);
                    bounced += add;
                    levelBounced += add;
                }
                continue;
            }
        }
        // Rays with no answer are left out of the average instead of being
        // counted as darkness. Counting them is what made surfaces near the
        // camera and the screen edges go unlit, as if the view were smaller.
        if (found == RayUnknown) continue;
        float edgeWeight = 1.0;
        if (found == RayHit)
        {
            float3 hit = ViewAt(q), hitNormal=NormalAt(q,hit);
            if (dot(hitNormal,-direction)<=0.01) continue;
            // A blocked ray shuts out the ambient light from that
            // direction, more so the nearer the blocker.
            occluded += saturate(1.0 - length(hit - origin) / OcclusionRadius);
        }
        known += 1;
        if (found == RayOpen) continue;
        // Off the side of the image: assume what was last seen that way
        // carries on, at reduced weight since it is a guess.
        if (found == RayEdge) edgeWeight = 0.35;
        // Light does not stop dead at the end of a ray's reach: fade the
        // last quarter so the limit never shows as an edge on the floor.
        if (found == RayHit)
            edgeWeight *= saturate((1.0 - length(ViewAt(q) - origin) / MaxDistance) * 4.0);
        float3 surface = SceneColor.Load(int3(q,0)).rgb;
        float3 light = SourceLight(surface);
        // Further bounces: the indirect light that reached the hit last
        // frame leaves it again, coloured by that surface.
        if (Feedback > 0 && HistoryValid != 0)
            light += History.Load(int3(clamp(q / 2, 0, int2(HalfSize) - 1), 0)).rgb *
                Feedback * Tint(surface);
        // Radiance does not receive a second inverse-square attenuation here.
        // The angular ray distribution already accounts for source solid angle.
        bounced += min(max(light,0),MaxRadiance) * edgeWeight;
    }
    // Light from outside the view. Its sources are known in advance, so
    // instead of hoping a random ray finds one, pick one in proportion to
    // what it would give this point and send a single shadow ray toward it.
    // Over frames every source gets its turn and the denoiser evens it out.
    float3 outside = 0;
    if (LightCount > 0 && known > 0)
    {
        float total = 0;
        [loop] for (uint k=0;k<LightCount;++k)
        {
            float3 c = OutsideLight(k,origin,normal);
            total += c.r + c.g + c.b;
        }
        if (total > 1.e-5)
        {
            float pick = frac(r0 * 5.13 + r2 * 3.71) * total, running = 0;
            uint chosen = 0; float3 chosenLight = 0;
            [loop] for (uint m=0;m<LightCount;++m)
            {
                float3 c = OutsideLight(m,origin,normal);
                float share = c.r + c.g + c.b;
                if (share <= 0) continue;
                running += share; chosen = m; chosenLight = c;
                if (running >= pick) break;
            }
            float chosenShare = chosenLight.r + chosenLight.g + chosenLight.b;
            if (chosenShare > 1.e-6)
            {
                float3 toLight = LightPosition[chosen].xyz - origin;
                float dist = max(length(toLight), 1.e-3);
                int2 q;
                int found = TraceRay(p,origin+normal*NormalBias,toLight/dist,
                    min(dist,LightRange),frac(r2 + 0.5),max(Steps / 2u, 8u),q);
                // Blocked on screen: dark. Passed behind something the depth
                // buffer cannot see around: probably partly blocked.
                float visible = found == RayHit ? 0.0 :
                    (found == RayUnknown ? 0.6 : 1.0);
                // The level's walls decide what the depth buffer could not.
                if (found == RayUnknown && pixelCell != NoCell)
                {
                    uint cell = pixelCell; float t; uint poly;
                    int answer = LevelWalk(cell, levelStart,
                        normalize(mul(float4(toLight / dist, 0), InvView).xyz),
                        max(min(dist, LightRange) - 0.25, 0.0), t, poly);
                    if (answer >= 0) visible = answer == 1 ? 0.0 : 1.0;
                }
                outside = min(chosenLight * (total / chosenShare) * visible,
                    MaxRadiance);
            }
        }
    }
    if (DebugView == 6) bounced = 0;
    // 7: only the light found by rays followed through the level.
    if (DebugView == 7) { bounced = levelBounced; outside = 0; }
    // No ray had an answer this frame: say so (negative alpha) and let the
    // accumulation keep what it already has.
    Result[h] = known > 0 ? float4(bounced/known + outside, occluded/known) :
        float4(0, 0, 0, -1);
}
)SSGI"
        R"SSGI(// Finds the bright surfaces on screen so they can be remembered after the
// camera turns away. The image is divided into a 64x36 grid; each cell
// reports its brightest spot and the light, area and facing of the bright
// surface within half a unit of it, in world space. Output rows: position
// and area, then light, then facing.
static const int2 GatherGrid = int2(64, 36);
[numthreads(8, 8, 1)]
void Gather(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= (uint2)GatherGrid)) return;
    int2 cell = int2(id.xy);
    int2 lightCell = cell + int2(0, GatherGrid.y);
    int2 facingCell = cell + int2(0, GatherGrid.y * 2);
    int2 span = int2(ceil(HalfSize / float2(GatherGrid)));
    int2 first = cell * span;
    float best = 0.02;
    int2 bestPixel = int2(-1, -1);
    [loop] for (int y = 0; y < span.y; ++y)
    [loop] for (int x = 0; x < span.x; ++x)
    {
        int2 h = first + int2(x, y);
        if (any(h >= int2(HalfSize))) continue;
        if (Guide.Load(int3(h, 0)).a <= 0) continue;
        float3 light = SourceLight(SceneColor.Load(int3(FullPixel(h), 0)).rgb);
        float level = max(light.r, max(light.g, light.b));
        if (level > best) { best = level; bestPixel = h; }
    }
    Result[cell] = 0; Result[lightCell] = 0; Result[facingCell] = 0;
    if (bestPixel.x < 0) return;
    float3 anchor = ViewAt(FullPixel(bestPixel));
    // World size of one half-resolution pixel at unit depth.
    float2 unit = 4.0 / (Size * float2(abs(Projection[0][0]), abs(Projection[1][1])));
    float3 power = 0, facing = 0;
    float area = 0;
    [loop] for (int v = 0; v < span.y; ++v)
    [loop] for (int u = 0; u < span.x; ++u)
    {
        int2 h = first + int2(u, v);
        if (any(h >= int2(HalfSize))) continue;
        float4 guide = Guide.Load(int3(h, 0));
        if (guide.a <= 0) continue;
        float3 position = ViewAt(FullPixel(h));
        if (length(position - anchor) > 0.5) continue;
        float3 light = SourceLight(SceneColor.Load(int3(FullPixel(h), 0)).rgb);
        if (max(light.r, max(light.g, light.b)) <= 0) continue;
        // A surface seen at a slant covers more ground than its pixel.
        float tilt = max(abs(dot(guide.xyz, normalize(position))), 0.2);
        float patch = guide.a * guide.a * unit.x * unit.y / tilt;
        power += light * patch; facing += guide.xyz * patch; area += patch;
    }
    if (area <= 0 || dot(facing, facing) < 1.e-20) return;
    Result[cell] = float4(mul(float4(anchor, 1), InvView).xyz, area);
    Result[lightCell] = float4(power / area, 1);
    Result[facingCell] = float4(mul(float4(normalize(facing), 0), InvView).xyz, 0);
}
)SSGI"
        R"SSGI(// Blend this frame's rays into the history seen at the same surface point
// last frame. History is rejected where the depth found there disagrees.
[numthreads(8, 8, 1)]
void Temporal(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= (uint2)HalfSize)) return;
    int2 h = int2(id.xy);
    float4 guide = Guide.Load(int3(h, 0));
    if (guide.a <= 0) { Result[h] = 0; GuideOut[h] = 0; return; }
    float4 current = Input.Load(int3(h, 0));
    float4 history = 0;
    float count = 0;
    if (HistoryValid != 0)
    {
        float3 previousView = mul(float4(ViewAt(FullPixel(h)), 1), ToPreviousView).xyz;
        float4 clip = mul(float4(previousView, 1), PreviousProjection);
        if (clip.w > 1.e-4)
        {
            float2 full = float2(clip.x / clip.w * 0.5 + 0.5,
                0.5 - clip.y / clip.w * 0.5) * Size + PreviousJitter;
            // Where motion vectors exist, follow them instead: they know
            // that a character moved, which the camera alone does not, so
            // its bounce light travels with it rather than trailing behind.
            // The depth expected there still comes from the camera path; a
            // character's own movement in depth over one frame is within
            // the tolerance below.
            if (UseMotion != 0)
            {
                int2 fullPixel = FullPixel(h);
                float2 motion = Motion.Load(int3(fullPixel, 0));
                if (dot(motion, motion) < 1.e8)
                    full = float2(fullPixel) + 0.5 - Jitter + motion + PreviousJitter;
            }
            float2 position = (full - 1.5) * 0.5;
            int2 base = int2(floor(position));
            float2 f = position - float2(base);
            float expected = abs(previousView.z);
            float tolerance = 0.08 + expected * 0.03;
            float weight = 0;
            [unroll] for (int y = 0; y < 2; ++y)
            [unroll] for (int x = 0; x < 2; ++x)
            {
                int2 q = base + int2(x, y);
                if (any(q < 0) || any(q >= int2(HalfSize))) continue;
                float4 old = HistoryGuide.Load(int3(q, 0));
                if (old.a <= 0 || abs(old.a - expected) > tolerance) continue;
                float w = (x == 0 ? 1 - f.x : f.x) * (y == 0 ? 1 - f.y : f.y);
                history += History.Load(int3(q, 0)) * w;
                count += Count.Load(int3(q, 0)).x * w;
                weight += w;
            }
            if (weight > 0.05) { history /= weight; count /= weight; }
            else { history = 0; count = 0; }
        }
    }
    if (current.a < 0)
    {
        // Nothing learned this frame; carry the history forward unchanged.
        Result[h] = count > 0 ? history : float4(0, 0, 0, 0);
        GuideOut[h] = float4(count, 0, 0, 0);
        return;
    }
    count = min(count + 1.0, MaxHistory);
    Result[h] = lerp(history, current, 1.0 / count);
    GuideOut[h] = float4(count, 0, 0, 0);
}
)SSGI"
        R"SSGI(// Edge-aware a-trous wavelet pass. Neighbours on another plane or facing
// another way contribute nothing, so light does not leak across edges.
[numthreads(8, 8, 1)]
void Filter(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= (uint2)HalfSize)) return;
    int2 h = int2(id.xy);
    float4 guide = Guide.Load(int3(h, 0));
    if (guide.a <= 0) { Result[h] = 0; return; }
    float4 center = Input.Load(int3(h, 0));
    float3 position = ViewFromDistance(FullPixel(h), guide.a);
    static const float kernel[3] = { 0.375, 0.25, 0.0625 };
    // Pixels with little history are still noisy: let them borrow more.
    float ownCount = Count.Load(int3(h, 0)).x;
    float planeScale = (0.03 + guide.a * 0.02) *
        (1.0 + 2.0 * saturate(1.0 - ownCount / 8.0));
    // A pixel that has never had an answer contributes nothing and is
    // filled in from neighbours on the same surface that have.
    float ownWeight = ownCount > 0 ? kernel[0] * kernel[0] : 0.0;
    float4 total = center * ownWeight;
    float totalWeight = ownWeight;
    [loop] for (int y = -2; y <= 2; ++y)
    [loop] for (int x = -2; x <= 2; ++x)
    {
        if (x == 0 && y == 0) continue;
        int2 q = h + int2(x, y) * FilterStep;
        if (any(q < 0) || any(q >= int2(HalfSize))) continue;
        float4 other = Guide.Load(int3(q, 0));
        if (other.a <= 0) continue;
        if (Count.Load(int3(q, 0)).x <= 0) continue;
        float plane = abs(dot(guide.xyz, ViewFromDistance(FullPixel(q), other.a) - position));
        float facing = saturate(dot(guide.xyz, other.xyz));
        facing *= facing; facing *= facing; facing *= facing; facing *= facing;
        float w = kernel[abs(x)] * kernel[abs(y)] *
            exp(-plane / planeScale) * facing;
        total += Input.Load(int3(q, 0)) * w;
        totalWeight += w;
    }
    Result[h] = totalWeight > 1.e-5 ? total / totalWeight : float4(0, 0, 0, 0);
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
    float4 total = 0;
    float totalWeight = 0;
    int2 base = int2(floor((float2(p) + 0.5) * 0.5 - 0.5));
    float2 f = (float2(p) + 0.5) * 0.5 - 0.5 - float2(base);
    [unroll] for (int y = 0; y < 2; ++y)
    [unroll] for (int x = 0; x < 2; ++x)
    {
        int2 b = clamp(base + int2(x, y), 0, int2(HalfSize) - 1);
        float distance = Guide.Load(int3(b, 0)).a;
        if (distance <= 0) continue;
        float delta = length(ViewFromDistance(FullPixel(b), distance) - center);
        float tolerance = max(Thickness * 2.0, 0.08 + length(center) * 0.015);
        float w = saturate(1.0 - delta / tolerance) *
            (0.05 + (x == 0 ? 1 - f.x : f.x) * (y == 0 ? 1 - f.y : f.y));
        total += Input.Load(int3(b, 0)) * w;
        totalWeight += w;
    }
    float4 gi = totalWeight > 1.e-4 ? total / totalWeight : 0;
    if (DebugView == 1 || DebugView == 3 || DebugView == 6 || DebugView == 7)
    {
        Result[p] = float4(saturate(gi.rgb * Strength * 4.0), 1);
        return;
    }
    if (DebugView == 4)
    {
        float age = saturate(Count.Load(int3(clamp(p / 2, 0, int2(HalfSize) - 1), 0)).x /
            max(MaxHistory, 1.0));
        Result[p] = float4(1.0 - age, age, 0, 1);
        return;
    }
    // Emissive surfaces are their own light; occlusion does not dim them.
    float peak = max(color.r, max(color.g, color.b));
    float shade = min(gi.a * Occlusion, 0.85) * (1.0 - smoothstep(0.80, 0.97, peak));
    if (DebugView == 5)
    {
        Result[p] = float4(1.0 - shade, 1.0 - shade, 1.0 - shade, 1);
        return;
    }
    // Blocked directions lose ambient light; lit ones gain what bounced.
    Result[p] = float4(saturate(color.rgb * (1.0 - shade) +
        gi.rgb * Strength * Tint(color.rgb)), color.a);
}
)SSGI";
    }

    using CompileFn = bool (*)(ID3D11Device*, const char*, const char*,
        const char*, const char*, const D3D_SHADER_MACRO*, ID3DBlob**);
    bool MakeShader(CompileFn compile, const char* entry, ID3D11ComputeShader** shader)
    {
        ID3DBlob* code = nullptr;
        bool ok = compile(device_, Shader(), "ScreenSpaceGI", entry,
            "cs_5_0", nullptr, &code) && code;
        if (ok) ok = SUCCEEDED(device_->CreateComputeShader(
            code->GetBufferPointer(), code->GetBufferSize(), nullptr, shader));
        Drop(code);
        return ok;
    }
    bool MakeShaders(CompileFn compile)
    {
        if (!MakeShader(compile, "Trace", &traceCS_) ||
            !MakeShader(compile, "Temporal", &temporalCS_) ||
            !MakeShader(compile, "Filter", &filterCS_) ||
            !MakeShader(compile, "Resolve", &resolveCS_)) return false;
        D3D11_BUFFER_DESC cb{};
        cb.ByteWidth = sizeof(Constants);
        cb.Usage = D3D11_USAGE_DYNAMIC;
        cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device_->CreateBuffer(&cb, nullptr, &constants_)))
            return false;
        cb.ByteWidth = sizeof(LightConstants);
        if (FAILED(device_->CreateBuffer(&cb, nullptr, &lightConstants_)))
            return false;
        // Remembering what is on screen is optional: without these the
        // rest still runs, lit by the engine's lights only.
        MakeShader(compile, "Prepare", &prepareCS_);
        if (MakeShader(compile, "Gather", &gatherCS_))
        {
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = kGridX; desc.Height = kGridY * 3;
            desc.MipLevels = desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
            bool ok = SUCCEEDED(device_->CreateTexture2D(&desc, nullptr, &gather_)) &&
                SUCCEEDED(device_->CreateUnorderedAccessView(gather_, nullptr, &gatherUAV_));
            desc.Usage = D3D11_USAGE_STAGING;
            desc.BindFlags = 0;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            for (auto& copy : readback_)
                ok = ok && SUCCEEDED(device_->CreateTexture2D(&desc, nullptr, &copy));
            if (!ok) DropGather();
        }
        return true;
    }
    void DropGather()
    {
        Drop(gatherUAV_); Drop(gather_); Drop(gatherCS_);
        for (auto& copy : readback_) Drop(copy);
        for (bool& filled : readbackFilled_) filled = false;
        readbackIndex_ = 0;
    }
    void ForgetLights()
    {
        for (auto& surfel : surfels_) surfel = Surfel{};
        for (bool& filled : readbackFilled_) filled = false;
    }
    static void ToView(const float world[3], const float view[16], float out[3])
    {
        for (int axis = 0; axis < 3; ++axis)
            out[axis] = world[0] * view[axis] + world[1] * view[4 + axis] +
                world[2] * view[8 + axis] + view[12 + axis];
    }
    // 0 = on screen, 1 = well outside it (or behind the camera).
    static float Outside(const float viewPosition[3], const float projection[16],
        float inner, float band)
    {
        float clip[4];
        for (int c = 0; c < 4; ++c)
            clip[c] = viewPosition[0] * projection[c] +
                viewPosition[1] * projection[4 + c] +
                viewPosition[2] * projection[8 + c] + projection[12 + c];
        if (clip[3] <= 0.05f) return 1.0f;
        const float x = std::fabs(clip[0]) / clip[3];
        const float y = std::fabs(clip[1]) / clip[3];
        const float value = ((x > y ? x : y) - inner) / band;
        return value < 0.0f ? 0.0f : (value > 1.0f ? 1.0f : value);
    }
    static float Luminance(const float rgb[3])
    { return rgb[0] * 0.2126f + rgb[1] * 0.7152f + rgb[2] * 0.0722f; }
    // Folds the bright surfaces found on screen a few frames ago into the
    // remembered set. Never waits for the GPU: a copy that is not ready is
    // simply read on a later frame.
    void ReadGathered(ID3D11DeviceContext* immediate, const float view[16],
        const float projection[16])
    {
        const UINT slot = readbackIndex_;
        if (!readbackFilled_[slot] || !readback_[slot]) return;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(immediate->Map(readback_[slot], 0, D3D11_MAP_READ,
                D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)) || !mapped.pData) return;
        readbackFilled_[slot] = false;
        for (auto& surfel : surfels_)
        {
            surfel.sumArea = 0.0f;
            for (int axis = 0; axis < 3; ++axis)
                surfel.sumPosition[axis] = surfel.sumNormal[axis] =
                    surfel.sumLight[axis] = 0.0f;
        }
        const auto* bytes = static_cast<const unsigned char*>(mapped.pData);
        for (UINT y = 0; y < kGridY; ++y)
        {
            const float* positions = reinterpret_cast<const float*>(
                bytes + size_t(mapped.RowPitch) * y);
            const float* lights = reinterpret_cast<const float*>(
                bytes + size_t(mapped.RowPitch) * (y + kGridY));
            const float* normals = reinterpret_cast<const float*>(
                bytes + size_t(mapped.RowPitch) * (y + kGridY * 2));
            for (UINT x = 0; x < kGridX; ++x)
            {
                const float* position = positions + x * 4;
                const float* light = lights + x * 4;
                const float* normal = normals + x * 4;
                if (!(light[3] > 0.5f) || !(position[3] > 0.0f)) continue;
                bool finite = std::isfinite(position[3]);
                for (int axis = 0; axis < 3; ++axis)
                    finite = finite && std::isfinite(position[axis]) &&
                        std::isfinite(light[axis]) && std::isfinite(normal[axis]);
                if (!finite) continue;
                const float area = position[3] > 4.0f ? 4.0f : position[3];
                // The remembered patch this sighting belongs to, if any.
                Surfel* target = nullptr;
                float nearest = 0.75f * 0.75f;
                for (auto& surfel : surfels_)
                {
                    if (!surfel.used) continue;
                    float d2 = 0.0f;
                    for (int axis = 0; axis < 3; ++axis)
                    {
                        const float d = surfel.position[axis] - position[axis];
                        d2 += d * d;
                    }
                    if (d2 < nearest) { nearest = d2; target = &surfel; }
                }
                if (!target)
                {
                    // New: take a free place, or the weakest one's if this
                    // is clearly stronger.
                    Surfel* weakest = nullptr;
                    float weakestPower = 0.0f;
                    for (auto& surfel : surfels_)
                    {
                        if (!surfel.used) { target = &surfel; break; }
                        const float power = Luminance(surfel.light) * surfel.area;
                        if (!weakest || power < weakestPower)
                        { weakest = &surfel; weakestPower = power; }
                    }
                    if (!target && weakest &&
                        Luminance(light) * area > weakestPower * 1.5f)
                        target = weakest;
                    if (!target) continue;
                    *target = Surfel{};
                    target->used = true;
                    target->area = area;
                    for (int axis = 0; axis < 3; ++axis)
                    {
                        target->position[axis] = position[axis];
                        target->normal[axis] = normal[axis];
                        target->light[axis] = light[axis];
                    }
                }
                target->sumArea += area;
                for (int axis = 0; axis < 3; ++axis)
                {
                    target->sumPosition[axis] += position[axis] * area;
                    target->sumNormal[axis] += normal[axis] * area;
                    target->sumLight[axis] += light[axis] * area;
                }
            }
        }
        immediate->Unmap(readback_[slot], 0);
        for (auto& surfel : surfels_)
        {
            if (!surfel.used) continue;
            float viewPosition[3];
            ToView(surfel.position, view, viewPosition);
            if (surfel.sumArea > 0.0f)
            {
                const float scale = 1.0f / surfel.sumArea, blend = 0.3f;
                float length2 = 0.0f;
                for (int axis = 0; axis < 3; ++axis)
                {
                    surfel.position[axis] += (surfel.sumPosition[axis] * scale -
                        surfel.position[axis]) * blend;
                    surfel.light[axis] += (surfel.sumLight[axis] * scale -
                        surfel.light[axis]) * blend;
                    surfel.normal[axis] += (surfel.sumNormal[axis] * scale -
                        surfel.normal[axis]) * blend;
                    length2 += surfel.normal[axis] * surfel.normal[axis];
                }
                if (length2 > 1.0e-8f)
                {
                    const float inverse = 1.0f / std::sqrt(length2);
                    for (float& value : surfel.normal) value *= inverse;
                }
                // A patch only partly in view reports part of its area:
                // let the estimate shrink slowly, grow at once.
                const float seen = surfel.sumArea > 4.0f ? 4.0f : surfel.sumArea;
                surfel.area = surfel.area * 0.98f > seen ? surfel.area * 0.98f : seen;
                surfel.missed = 0;
                continue;
            }
            // Not found this time. If the spot is well inside the view, the
            // light has gone out or something now hides it: forget it after
            // half a second. Off screen it is kept.
            const float distance2 = viewPosition[0] * viewPosition[0] +
                viewPosition[1] * viewPosition[1] + viewPosition[2] * viewPosition[2];
            if (distance2 > 120.0f * 120.0f) { surfel.used = false; continue; }
            if (Outside(viewPosition, projection, 0.8f, 0.01f) > 0.0f)
            { surfel.missed = 0; continue; }
            if (++surfel.missed > 30u) surfel.used = false;
        }
    }
    // The strongest lights that are outside the view, for the shader.
    void SelectLights(uint64_t frame, const float view[16],
        const float projection[16], const ScreenSpaceGIConfig& settings,
        bool remembered, LightConstants& out)
    {
        float score[kLights]{};
        UINT count = 0;
        const auto consider = [&](const float world[3], const float* worldNormal,
            const float light[3], float area)
        {
            float viewPosition[3];
            ToView(world, view, viewPosition);
            // On screen the rays find it themselves. Fade in just before
            // the edge, where rays start to lose it, so nothing dips or
            // pops as it leaves the view.
            const float outside = Outside(viewPosition, projection, 0.92f, 0.1f);
            if (outside <= 0.0f) return;
            const float distance2 = viewPosition[0] * viewPosition[0] +
                viewPosition[1] * viewPosition[1] + viewPosition[2] * viewPosition[2];
            const float value = Luminance(light) * area * outside / (distance2 + 16.0f);
            if (!(value > 1.0e-6f)) return;
            UINT place = count;
            if (count >= kLights)
            {
                place = 0;
                for (UINT i = 1; i < kLights; ++i)
                    if (score[i] < score[place]) place = i;
                if (score[place] >= value) return;
            }
            else ++count;
            score[place] = value;
            for (int axis = 0; axis < 3; ++axis)
            {
                out.position[place][axis] = viewPosition[axis];
                out.power[place][axis] = light[axis];
                out.normal[place][axis] = worldNormal ?
                    worldNormal[0] * view[axis] + worldNormal[1] * view[4 + axis] +
                    worldNormal[2] * view[8 + axis] : 0.0f;
            }
            out.position[place][3] = area;
            out.power[place][3] = outside * settings.offscreenStrength;
            out.normal[place][3] = 0.0f;
        };
        if (remembered)
            for (const auto& surfel : surfels_)
                if (surfel.used)
                    consider(surfel.position, surfel.normal, surfel.light, surfel.area);
        // The engine's point lights stand in for bright surfaces that have
        // not been seen yet. They are positions only, so each is treated as
        // a few square units of lit surface around the light, and dropped
        // once a remembered surface near it takes over.
        const bool engineCurrent = engineFrame_ != UINT64_MAX &&
            frame >= engineFrame_ && frame - engineFrame_ <= 2;
        for (UINT i = 0; settings.engineLights > 0.0f && engineCurrent &&
            i < engineCount_; ++i)
        {
            bool represented = false;
            for (const auto& surfel : surfels_)
            {
                if (!remembered || !surfel.used) continue;
                float d2 = 0.0f;
                for (int axis = 0; axis < 3; ++axis)
                {
                    const float d = surfel.position[axis] - enginePosition_[i][axis];
                    d2 += d * d;
                }
                if (d2 < 9.0f) { represented = true; break; }
            }
            if (represented) continue;
            float peak = 1.0f;
            for (float value : engineColor_[i]) if (value > peak) peak = value;
            float light[3];
            for (int axis = 0; axis < 3; ++axis)
                light[axis] = (engineColor_[i][axis] > 0.0f ?
                    engineColor_[i][axis] : 0.0f) / peak * settings.engineLights;
            consider(enginePosition_[i], nullptr, light, 4.0f);
        }
        out.count = count;
        activeLights_ = count;
    }
    bool UploadLights(const LightConstants& lights)
    {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(deferred_->Map(lightConstants_, 0, D3D11_MAP_WRITE_DISCARD, 0,
                &mapped)) || !mapped.pData) return false;
        std::memcpy(mapped.pData, &lights, sizeof(lights));
        deferred_->Unmap(lightConstants_, 0);
        deferred_->CSSetConstantBuffers(1, 1, &lightConstants_);
        return true;
    }
    bool MakeImages(const D3D11_TEXTURE2D_DESC& source)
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
        for (int i = 0; i < ImageCount; ++i)
        {
            if (FAILED(device_->CreateTexture2D(&desc, nullptr, &image_[i])) ||
                FAILED(device_->CreateShaderResourceView(image_[i], nullptr, &imageSRV_[i])) ||
                FAILED(device_->CreateUnorderedAccessView(image_[i], nullptr, &imageUAV_[i])))
            { DropImages(); return false; }
        }
        // Optional: without it rays march the full depth buffer.
        desc.Format = DXGI_FORMAT_R32_FLOAT;
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, &halfDepth_)) ||
            FAILED(device_->CreateShaderResourceView(halfDepth_, nullptr, &halfDepthSRV_)) ||
            FAILED(device_->CreateUnorderedAccessView(halfDepth_, nullptr, &halfDepthUAV_)))
        { Drop(halfDepthSRV_); Drop(halfDepthUAV_); Drop(halfDepth_); }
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
    bool Upload(const Constants& cb)
    {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(deferred_->Map(constants_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) ||
            !mapped.pData) return false;
        std::memcpy(mapped.pData, &cb, sizeof(cb));
        deferred_->Unmap(constants_, 0);
        deferred_->CSSetConstantBuffers(0, 1, &constants_);
        return true;
    }
    void Pass(ID3D11ComputeShader* shader, ID3D11ShaderResourceView* const inputs[6],
        ID3D11UnorderedAccessView* out0, ID3D11UnorderedAccessView* out1,
        UINT width, UINT height, ID3D11ShaderResourceView* motion,
        ID3D11ShaderResourceView* count)
    {
        ID3D11ShaderResourceView* extra[2] = { motion, count };
        deferred_->CSSetShaderResources(6, 2, extra);
        Pass(shader, inputs, out0, out1, width, height);
        ID3D11ShaderResourceView* nullSRVs[2]{};
        deferred_->CSSetShaderResources(6, 2, nullSRVs);
    }
    void Pass(ID3D11ComputeShader* shader, ID3D11ShaderResourceView* const inputs[6],
        ID3D11UnorderedAccessView* out0, ID3D11UnorderedAccessView* out1,
        UINT width, UINT height)
    {
        ID3D11UnorderedAccessView* outputs[2] = { out0, out1 };
        ID3D11UnorderedAccessView* nullUAVs[2]{};
        ID3D11ShaderResourceView* nullSRVs[6]{};
        deferred_->CSSetShader(shader, nullptr, 0);
        deferred_->CSSetShaderResources(0, 6, inputs);
        deferred_->CSSetUnorderedAccessViews(0, 2, outputs, nullptr);
        deferred_->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
        // Unbind before the next pass reads what this one wrote.
        deferred_->CSSetUnorderedAccessViews(0, 2, nullUAVs, nullptr);
        deferred_->CSSetShaderResources(0, 6, nullSRVs);
    }
    // Profiling only: send what is recorded so far and mark the next stage
    // (the deferred context keeps its bindings).
    void Split(ID3D11DeviceContext* immediate,
        void (STDMETHODCALLTYPE *executeOriginal)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL),
        const char* label)
    {
        if (!marker_) return;
        ID3D11CommandList* list = nullptr;
        if (FAILED(deferred_->FinishCommandList(TRUE, &list)) || !list) return;
        if (executeOriginal) executeOriginal(immediate, list, TRUE);
        else immediate->ExecuteCommandList(list, TRUE);
        list->Release();
        marker_(immediate, label);
    }
    void Discard()
    {
        deferred_->ClearState();
        ID3D11CommandList* discarded = nullptr;
        deferred_->FinishCommandList(FALSE, &discarded);
        Drop(discarded);
        historyValid_ = false;
    }

public:
    ScreenSpaceGI() = default;
    ScreenSpaceGI(const ScreenSpaceGI&) = delete;
    ScreenSpaceGI& operator=(const ScreenSpaceGI&) = delete;
    ~ScreenSpaceGI() { if (!SS2IsProcessTerminating()) Shutdown(); }
    void Shutdown()
    {
        DropImages(); Drop(constants_); Drop(traceCS_); Drop(temporalCS_);
        Drop(filterCS_); Drop(resolveCS_); Drop(lightConstants_); DropGather();
        Drop(levelConstants_); Drop(prepareCS_);
        Drop(deferred_); Drop(device_);
        ForgetLights();
    }
    ID3D11Texture2D* Output() const { return output_; }
    void SetMarker(void (*marker)(ID3D11DeviceContext*, const char*)) { marker_ = marker; }
    // This frame's level: cells, planes, polygons, light map colours and
    // polygon corners (structured buffers; see the shader's Level*), and
    // the cell the camera is in. Null views or a negative cell: none.
    void SetLevel(uint64_t frame, ID3D11ShaderResourceView* const views[kLevelViews], int cameraCell)
    {
        bool all = views != nullptr && cameraCell >= 0;
        for (int i = 0; all && i < kLevelViews; ++i) all = views[i] != nullptr;
        for (int i = 0; i < kLevelViews; ++i) levelSRV_[i] = all ? views[i] : nullptr;
        levelCell_ = all ? static_cast<UINT>(cameraCell) : 0xffffffffu;
        levelFrame_ = all ? frame : UINT64_MAX;
    }
    // The engine's point lights seen this frame (world positions, colours).
    void SetEngineLights(uint64_t frame, const float (*positions)[3],
        const float (*colors)[3], UINT count)
    {
        engineFrame_ = frame;
        engineCount_ = count < kEngineLights ? count : kEngineLights;
        for (UINT i = 0; positions && colors && i < engineCount_; ++i)
        {
            std::memcpy(enginePosition_[i], positions[i], sizeof(enginePosition_[i]));
            std::memcpy(engineColor_[i], colors[i], sizeof(engineColor_[i]));
        }
        if (!positions || !colors) engineCount_ = 0;
    }
    UINT RememberedLights() const
    {
        UINT count = 0;
        for (const auto& surfel : surfels_) if (surfel.used) ++count;
        return count;
    }
    UINT ActiveLights() const { return activeLights_; }
    UINT EngineLights() const { return engineCount_; }

    // view / inverseView: current world-to-view matrix and its inverse, used
    // to find where each surface point was on screen last frame.
    bool Execute(ID3D11DeviceContext* immediate, uint64_t frame,
        ID3D11Texture2D* color,
        ID3D11ShaderResourceView* colorSRV, ID3D11ShaderResourceView* depthSRV,
        const float projection[16], const float inverseProjection[16],
        const float view[16], const float inverseView[16],
        const ScreenSpaceGIConfig& settings, CompileFn compile,
        void (STDMETHODCALLTYPE *executeOriginal)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL),
        float jitterX = 0.0f, float jitterY = 0.0f,
        ID3D11ShaderResourceView* motionSRV = nullptr)
    {
        if (!immediate || !color || !colorSRV || !depthSRV || !projection ||
            !inverseProjection || !view || !inverseView || !compile ||
            !settings.enabled) return false;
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
                // the shaders again on every frame after an unsupported path.
                Drop(constants_); Drop(traceCS_); Drop(temporalCS_);
                Drop(filterCS_); Drop(resolveCS_); Drop(lightConstants_);
                DropGather(); Drop(deferred_);
                current->Release(); return false;
            }
        }
        if (!deferred_) { current->Release(); return false; }
        current->Release();
        D3D11_TEXTURE2D_DESC desc{};
        color->GetDesc(&desc);
        if ((width_ != desc.Width || height_ != desc.Height || format_ != desc.Format) &&
            !MakeImages(desc)) return false;
        // History is only meaningful from the immediately preceding frame.
        if (historyFrame_ == UINT64_MAX || frame <= historyFrame_ ||
            frame - historyFrame_ > 2) historyValid_ = false;
        const UINT halfWidth = (width_ + 1) / 2, halfHeight = (height_ + 1) / 2;
        const float decay = std::isfinite(settings.bounceDecay)
            ? (settings.bounceDecay < 0.0f ? 0.0f :
                (settings.bounceDecay > 0.95f ? 0.95f : settings.bounceDecay)) : 0.5f;
        Constants cb{};
        cb.size[0] = static_cast<float>(width_); cb.size[1] = static_cast<float>(height_);
        cb.halfSize[0] = static_cast<float>(halfWidth);
        cb.halfSize[1] = static_cast<float>(halfHeight);
        std::memcpy(cb.projection, projection, sizeof(cb.projection));
        std::memcpy(cb.inverseProjection, inverseProjection, sizeof(cb.inverseProjection));
        if (historyValid_)
        {
            Multiply(inverseView, previousView_, cb.toPreviousView);
            std::memcpy(cb.previousProjection, previousProjection_,
                sizeof(cb.previousProjection));
            for (float value : cb.toPreviousView)
                if (!std::isfinite(value)) historyValid_ = false;
        }
        cb.maxDistance = settings.maxDistance;
        cb.thickness = settings.thickness;
        cb.strength = settings.strength;
        cb.normalBias = settings.normalBias;
        cb.rays = settings.rays < 1u ? 1u : (settings.rays > 16u ? 16u : settings.rays);
        cb.steps = settings.steps < 4u ? 4u : (settings.steps > 128u ? 128u : settings.steps);
        cb.maxRadiance = settings.maxRadiance; cb.debugView = settings.debugView;
        cb.jitter[0] = std::isfinite(jitterX) ? jitterX : 0.0f;
        cb.jitter[1] = std::isfinite(jitterY) ? jitterY : 0.0f;
        cb.previousJitter[0] = previousJitter_[0];
        cb.previousJitter[1] = previousJitter_[1];
        cb.frame = static_cast<UINT>(frame & 0xffffffffu);
        cb.historyValid = historyValid_ ? 1u : 0u;
        cb.maxHistory = static_cast<float>(settings.maxHistory < 1u ? 1u :
            (settings.maxHistory > 128u ? 128u : settings.maxHistory));
        // The indirect light fed back was stored before Strength was applied.
        cb.feedback = settings.bounces > 1u ? decay * settings.strength : 0.0f;
        // Kept below one so repeated bounces settle instead of building up.
        if (cb.feedback > 0.6f) cb.feedback = 0.6f;
        cb.filterStep = 1;
        cb.useMotion = motionSRV && historyValid_ ? 1u : 0u;
        cb.occlusion = settings.occlusion;
        cb.occlusionRadius = settings.occlusionRadius > 0.1f ?
            settings.occlusionRadius : 0.1f;
        cb.bounceThreshold = settings.bounceThreshold;
        cb.sourceBoost = settings.sourceBoost;
        cb.albedoTint = settings.albedoTint;
        // Light from outside the view. What was remembered belongs to the
        // place it was seen in: after a long gap (loading, a menu) it is
        // dropped rather than carried into another level.
        if (lastRunFrame_ == UINT64_MAX || frame < lastRunFrame_ ||
            frame - lastRunFrame_ > 120) ForgetLights();
        lastRunFrame_ = frame;
        const bool remember = settings.offscreen && gatherCS_ && gather_ &&
            gatherUAV_ && cb.debugView != 2;
        if (!settings.offscreen) ForgetLights();
        // Bright surfaces change slowly: look for them every fourth frame.
        const bool gatherNow = remember && (frame & 3u) == 0u;
        LightConstants lights{};
        std::memcpy(lights.inverseView, inverseView, sizeof(lights.inverseView));
        lights.range = settings.offscreenRange > 1.0f ? settings.offscreenRange : 1.0f;
        activeLights_ = 0;
        if (lightConstants_ && cb.debugView != 2 &&
            (remember || settings.engineLights > 0.0f))
        {
            if (gatherNow) ReadGathered(immediate, view, projection);
            SelectLights(frame, view, projection, settings, remember, lights);
        }
        const UINT passes = settings.denoisePasses > 5u ? 5u : settings.denoisePasses;
        const int guideNow = flip_ ? GuideB : GuideA;
        const int guideOld = flip_ ? GuideA : GuideB;
        const int accumNow = flip_ ? AccumB : AccumA;
        const int accumOld = flip_ ? AccumA : AccumB;
        const int countNow = flip_ ? CountB : CountA;
        const int countOld = flip_ ? CountA : CountB;

        deferred_->ClearState();
        if (!Upload(cb) || !UploadLights(lights)) { Discard(); return false; }
        int final = Noisy;
        if (cb.debugView != 2)
        {
            ID3D11ShaderResourceView* traceInputs[6] = { colorSRV, depthSRV,
                nullptr, nullptr, historyValid_ ? imageSRV_[accumOld] : nullptr, nullptr };
            // Half-resolution depth for the screen rays.
            const bool halfDepth = settings.halfDepthTrace && prepareCS_ &&
                halfDepthUAV_ && halfDepthSRV_;
            if (halfDepth)
            {
                ID3D11ShaderResourceView* prepareInputs[2] = { colorSRV, depthSRV };
                deferred_->CSSetShader(prepareCS_, nullptr, 0);
                deferred_->CSSetShaderResources(0, 2, prepareInputs);
                deferred_->CSSetUnorderedAccessViews(2, 1, &halfDepthUAV_, nullptr);
                deferred_->Dispatch((halfWidth + 7) / 8, (halfHeight + 7) / 8, 1);
                ID3D11UnorderedAccessView* noUAV = nullptr;
                ID3D11ShaderResourceView* noInputs[2]{};
                deferred_->CSSetUnorderedAccessViews(2, 1, &noUAV, nullptr);
                deferred_->CSSetShaderResources(0, 2, noInputs);
                deferred_->CSSetShaderResources(20, 1, &halfDepthSRV_);
            }
            // The level, when one is set for this frame.
            const bool level = settings.levelTrace && levelFrame_ == frame &&
                levelSRV_[0] != nullptr;
            if (!levelConstants_)
            {
                D3D11_BUFFER_DESC lcd{};
                lcd.ByteWidth = sizeof(LevelConstants);
                lcd.Usage = D3D11_USAGE_DEFAULT;
                lcd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
                device_->CreateBuffer(&lcd, nullptr, &levelConstants_);
            }
            if (levelConstants_)
            {
                LevelConstants lc{};
                lc.cameraCell = level ? levelCell_ : 0u;
                lc.on = level ? 1u : 0u;
                lc.maxCells = settings.levelMaxCells < 4u ? 4u :
                    (settings.levelMaxCells > 128u ? 128u : settings.levelMaxCells);
                lc.rays = settings.levelRays > 16u ? 16u : settings.levelRays;
                lc.albedo = settings.levelAlbedo;
                lc.reach = settings.levelReach > 1.0f ? settings.levelReach : 1.0f;
                lc.halfDepth = halfDepth ? 1.0f : 0.0f;
                deferred_->UpdateSubresource(levelConstants_, 0, nullptr, &lc, 0, 0);
                deferred_->CSSetConstantBuffers(2, 1, &levelConstants_);
            }
            ID3D11ShaderResourceView* levelViews[kLevelViews]{};
            if (level) for (int i = 0; i < kLevelViews; ++i) levelViews[i] = levelSRV_[i];
            deferred_->CSSetShaderResources(8, kLevelViews, levelViews);
            Pass(traceCS_, traceInputs, imageUAV_[Noisy], imageUAV_[guideNow],
                halfWidth, halfHeight);
            ID3D11ShaderResourceView* noLevel[kLevelViews]{};
            deferred_->CSSetShaderResources(8, kLevelViews, noLevel);
            ID3D11ShaderResourceView* noHalfDepth = nullptr;
            deferred_->CSSetShaderResources(20, 1, &noHalfDepth);
            Split(immediate, executeOriginal, "GITemporal");
            ID3D11ShaderResourceView* temporalInputs[6] = { nullptr, depthSRV,
                imageSRV_[Noisy], imageSRV_[guideNow],
                historyValid_ ? imageSRV_[accumOld] : nullptr,
                historyValid_ ? imageSRV_[guideOld] : nullptr };
            Pass(temporalCS_, temporalInputs, imageUAV_[accumNow],
                imageUAV_[countNow], halfWidth, halfHeight,
                cb.useMotion ? motionSRV : nullptr,
                historyValid_ ? imageSRV_[countOld] : nullptr);
            final = accumNow;
            if (gatherNow)
            {
                Split(immediate, executeOriginal, "GIGather");
                // Note the bright surfaces on screen and queue a copy the
                // CPU can read a couple of frames from now.
                ID3D11ShaderResourceView* gatherInputs[6] = { colorSRV, depthSRV,
                    nullptr, imageSRV_[guideNow], nullptr, nullptr };
                Pass(gatherCS_, gatherInputs, gatherUAV_, nullptr, kGridX, kGridY);
                deferred_->CopyResource(readback_[readbackIndex_], gather_);
            }
            if (cb.debugView != 3)
            {
                Split(immediate, executeOriginal, "GIFilter");
                for (UINT i = 0; i < passes; ++i)
                {
                    cb.filterStep = 1 << i;
                    if (!Upload(cb)) { Discard(); return false; }
                    const int target = (i & 1u) ? FilterB : FilterA;
                    ID3D11ShaderResourceView* filterInputs[6] = { nullptr, depthSRV,
                        imageSRV_[final], imageSRV_[guideNow], nullptr, nullptr };
                    Pass(filterCS_, filterInputs, imageUAV_[target], nullptr,
                        halfWidth, halfHeight, nullptr, imageSRV_[countNow]);
                    final = target;
                }
            }
            else if (cb.debugView == 3) final = Noisy;
        }
        Split(immediate, executeOriginal, "GIResolve");
        ID3D11ShaderResourceView* resolveInputs[6] = { colorSRV, depthSRV,
            cb.debugView == 2 ? nullptr : imageSRV_[final],
            cb.debugView == 2 ? nullptr : imageSRV_[guideNow], nullptr, nullptr };
        Pass(resolveCS_, resolveInputs, outputUAV_, nullptr, width_, height_,
            nullptr, cb.debugView == 2 ? nullptr : imageSRV_[countNow]);
        ID3D11Buffer* nullCB[3]{};
        deferred_->CSSetConstantBuffers(0, 3, nullCB);
        ID3D11CommandList* list = nullptr;
        const HRESULT hr = deferred_->FinishCommandList(FALSE, &list);
        if (FAILED(hr) || !list) { Drop(list); historyValid_ = false; return false; }
        if (executeOriginal) executeOriginal(immediate, list, TRUE);
        else immediate->ExecuteCommandList(list, TRUE);
        list->Release();
        if (gatherNow && cb.debugView != 2)
        {
            readbackFilled_[readbackIndex_] = true;
            readbackIndex_ = (readbackIndex_ + 1u) % 3u;
        }
        // This frame becomes the history for the next one.
        if (cb.debugView != 2)
        {
            std::memcpy(previousView_, view, sizeof(previousView_));
            std::memcpy(previousProjection_, projection, sizeof(previousProjection_));
            previousJitter_[0] = cb.jitter[0]; previousJitter_[1] = cb.jitter[1];
            historyValid_ = true;
            historyFrame_ = frame;
            flip_ ^= 1u;
        }
        return true;
    }
};

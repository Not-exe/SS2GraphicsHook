#pragma once
#include <d3d11.h>
#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

// Short screen-space shadows for world items and props (pickups, crates,
// debris). Each item is known only by its model origin and the room lights
// the engine assigned to its draw, so the pass marches the visible depth
// from a receiver toward that light, but only through a sphere around the
// item, and only accepts blockers that lie inside that sphere.
//
// When the object's own mesh has been read (ObjectBounds), its real box is
// used: a blocker counts only where the ray is inside the object's box,
// however far behind the visible face that is, so large props (vending
// machines, pillars) cast their whole shadow, a flat object (a corpse)
// cannot cast from the empty space above it, and flat slabs (doors, wall
// panels) are left out. Until then, or when it cannot be read, a fixed
// ItemRadius sphere around the origin.
struct ItemScreenShadowConfig
{
    bool enabled = false;
    float strength = 0.55f;
    // Sphere around an item's origin assumed to contain it (world units).
    float itemRadius = 2.0f;
    // How far past the item its shadow may reach before fading out.
    float reach = 4.0f;
    // Blockers deeper than this behind the visible surface are ignored.
    float thickness = 0.75f;
    float bias = 0.03f;
    // Items farther than this from the camera are skipped.
    float maxDistance = 40.0f;
    unsigned steps = 20, debugView = 0;
    // Radius in pixels of the depth-aware blur applied to the shadow mask.
    unsigned softness = 2;
    // Trace one pixel in four and rebuild the rest with a depth-aware
    // upsample. The shadow is soft already; this costs a quarter as much.
    bool halfResolution = true;
};

class ItemScreenShadows
{
public:
    enum : unsigned { MaxEntries = 32, MaxItems = 96 };
    using CompileFn = bool (*)(ID3D11Device*, const char*, const char*,
        const char*, const char*, const D3D_SHADER_MACRO*, ID3DBlob**);
    using ExecuteFn = void (STDMETHODCALLTYPE *)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
private:
    struct Item
    {
        float origin[3]{};
        float center[3]{};
        float radius = 0.0f; // 0 = not measured; use ItemRadius.
        bool box = false;    // Model-space box and transform known.
        float matrix[16]{};  // Model to world, row-vector.
        float lo[3]{}, hi[3]{};
        float light[2][3]{};
        float weight[2]{};
        unsigned lights = 0;
        float distance2 = 0.0f;
    };
    struct alignas(16) Constants
    {
        float size[2], jitter[2];
        float projection[16], inverseProjection[16];
        float strength, reach, thickness, bias;
        UINT steps, count, debugView, maskWeapon;
        UINT softness, halfRes, padding[2];
        float center[MaxEntries][4]; // view xyz, radius (negative = assumed)
        float light[MaxEntries][4];  // view xyz, weight
        // View space to the object's model space, as three columns (dot a
        // float4(view,1) with each), and its model-space box (w: 1 = known).
        float toModel[MaxEntries * 3][4];
        float boxLo[MaxEntries][4];
        float boxHi[MaxEntries][4];
    };
    static_assert(sizeof(Constants) == 1216 + MaxEntries * 80, "ItemScreenShadows CB layout");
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
    static bool Invert(const float m[16], float out[16])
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
        if (!std::isfinite(det) || std::fabs(det) < 1.0e-12f) return false;
        for (int i = 0; i < 16; ++i) out[i] = inv[i] / det;
        return true;
    }
    // A flat slab of some size (a door, a wall panel, a sign): it lies in a
    // wall and its "shadow" would only show through that wall.
    static bool IsSlab(const Item& item)
    {
        if (!item.box) return false;
        float extent[3];
        for (int axis = 0; axis < 3; ++axis)
        {
            const float* row = item.matrix + axis * 4;
            extent[axis] = (item.hi[axis] - item.lo[axis]) *
                std::sqrt(row[0]*row[0] + row[1]*row[1] + row[2]*row[2]);
        }
        const float largest = (std::max)(extent[0], (std::max)(extent[1], extent[2]));
        const float smallest = (std::min)(extent[0], (std::min)(extent[1], extent[2]));
        return largest > 2.5f && smallest < largest * 0.2f;
    }
    Item items_[MaxItems];
    unsigned itemCount_ = 0;
    uint64_t itemFrame_ = UINT64_MAX;
    unsigned lastEntries_ = 0;
    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* deferred_ = nullptr;
    ID3D11ComputeShader* shader_ = nullptr;
    ID3D11ComputeShader* traceShader_ = nullptr;
    ID3D11Texture2D* mask_ = nullptr;
    ID3D11ShaderResourceView* maskSRV_ = nullptr;
    ID3D11UnorderedAccessView* maskUAV_ = nullptr;
    ID3D11Buffer* constants_ = nullptr;
    ID3D11Texture2D* output_ = nullptr;
    ID3D11UnorderedAccessView* outputUAV_ = nullptr;
    UINT width_ = 0, height_ = 0;
    const char* error_ = "not initialized";
    template<class T> static void Drop(T*& p) { if (p) { p->Release(); p = nullptr; } }
    void DropImages()
    {
        Drop(outputUAV_); Drop(output_);
        Drop(maskUAV_); Drop(maskSRV_); Drop(mask_);
        width_ = height_ = 0;
    }
    static const char* Source()
    {
        return R"ITEMSH(
Texture2D<float4> Scene : register(t0);
Texture2D<float> Depth : register(t1);
Texture2D<float> WeaponDepth : register(t2);
Texture2D<float2> MaskIn : register(t3);
RWTexture2D<float4> Result : register(u0);
RWTexture2D<float2> MaskOut : register(u1);
cbuffer ItemConstants : register(b0)
{
    float2 Size; float2 Jitter;
    row_major float4x4 Projection;
    row_major float4x4 InverseProjection;
    float Strength; float Reach; float Thickness; float Bias;
    uint Steps; uint Count; uint DebugView; uint MaskWeapon;
    uint Softness; uint HalfRes; uint2 Padding;
    float4 ItemCenter[32];
    float4 ItemLight[32];
    float4 ToModel[96];
    float4 BoxLo[32];
    float4 BoxHi[32];
};
// Inside entry e's model-space box, grown by `grow` of its size.
bool InBox(uint e, float3 view, float grow)
{
    float4 p = float4(view, 1);
    float3 m = float3(dot(p, ToModel[e * 3]), dot(p, ToModel[e * 3 + 1]),
        dot(p, ToModel[e * 3 + 2]));
    float3 margin = (BoxHi[e].xyz - BoxLo[e].xyz) * grow + 0.02;
    return all(m >= BoxLo[e].xyz - margin) && all(m <= BoxHi[e].xyz + margin);
}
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
bool Project(float3 position, out int2 q)
{
    q = 0;
    float4 clip = mul(float4(position,1), Projection);
    if (clip.w <= 1.e-6) return false;
    float2 samplePixel = float2(clip.x / clip.w * 0.5 + 0.5,
        0.5 - clip.y / clip.w * 0.5) * Size + Jitter;
    if (any(samplePixel < 0) || any(samplePixel >= Size)) return false;
    q = int2(samplePixel);
    return true;
}
// True when the surface at q carries on as a flat plane for `extent` world
// units in most directions: a wall, floor or door face rather than an item.
bool BroadPlane(int2 q, float3 surface, float extent)
{
    float3 normal = NormalAt(q, surface);
    if (dot(normal,normal) < 0.5) return false;
    float3 helper = abs(normal.z) < 0.8 ? float3(0,0,1) : float3(1,0,0);
    float3 tangent = normalize(cross(normal, helper));
    float3 bitangent = cross(normal, tangent);
    uint support = 0;
    [unroll] for (int i = 0; i < 4; ++i)
    {
        float3 expected = surface + (i < 2 ? tangent : bitangent) *
            ((i & 1) == 0 ? extent : -extent);
        int2 n;
        if (!Project(expected, n)) continue;
        float z = Depth.Load(int3(n,0));
        if (!ValidDepth(z)) continue;
        float3 neighbor = Reconstruct(n, z);
        if (abs(dot(neighbor - surface, normal)) <= max(extent * 0.08, 0.05) &&
            length(neighbor - expected) <= extent * 0.5) ++support;
    }
    return support >= 3;
}
// Returns the distance along the ray at which the item blocks it, or -1.
// weight falls to zero as the blocker nears the edge of the item's sphere,
// so a shadow never ends on the sphere's outline.
float March(int2 pixel, float3 origin, float3 dir, float t0, float t1,
    float4 item, bool measured, uint entry, float noise, float3 normal,
    out float weight)
{
    bool boxed = BoxLo[entry].w > 0.5;
    weight = 0;
    // A large object gets more samples along the longer chord through it.
    uint steps = (uint)((float)Steps * clamp(item.w / 2.0, 1.0, 2.5));
    float span = (t1 - t0) / (float)steps;
    float thickness = Thickness;
    [loop] for (uint i = 0; i < steps; ++i)
    {
        float t = t0 + span * ((float)i + noise);
        float3 ray = origin + dir * t;
        float4 clip = mul(float4(ray,1), Projection);
        if (clip.w <= 1.e-6) break;
        float2 uv = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
        float2 samplePixel = uv * Size + Jitter;
        if (any(samplePixel < 0) || any(samplePixel >= Size)) break;
        int2 q = int2(samplePixel);
        int2 offset = q - pixel;
        if (dot(float2(offset), float2(offset)) < 2.5) continue;
        float z = Depth.Load(int3(q,0));
        if (!ValidDepth(z)) continue;
        float3 surface = Reconstruct(q,z);
        float gap = abs(ray.z) - abs(surface.z);
        float bias = Bias + abs(ray.z) * 0.004;
        if (gap <= bias) continue;
        // Nothing within arm's reach of the camera casts: that is the
        // player's own weapon or hands, never a world object.
        if (abs(surface.z) < 1.0) continue;
        // A surface cannot shadow itself: a blocker lying on the receiver's
        // own plane (the wall behind a table, inside the table's box) is
        // that wall, not the object.
        if (dot(normal, normal) > 0.5 &&
            abs(dot(surface - origin, normal)) < 0.06 + abs(surface.z) * 0.003)
            continue;
        if (MaskWeapon != 0 && ValidDepth(WeaponDepth.Load(int3(q,0)))) continue;
        if (boxed)
        {
            // The ray point must be inside the object itself, however deep
            // behind its visible face (under a tray, inside a cabinet), and
            // the surface hiding it must be the object's own.
            if (!InBox(entry, ray, 0.02) || !InBox(entry, surface, 0.08)) continue;
        }
        else if (gap >= thickness) continue;
        // Only the item itself may cast: walls and floors that happen to
        // cross the ray outside its sphere are already in the lightmaps.
        float3 fromItem = surface - item.xyz;
        float edge = dot(fromItem,fromItem) / (item.w * item.w);
        if (edge >= 1.0) continue;
        // Glowing surfaces (lamp faces, screens) do not cast.
        float3 blockerColor = Scene.Load(int3(q,0)).rgb;
        if (max(blockerColor.r, max(blockerColor.g, blockerColor.b)) > 0.9) continue;
        // Nor does the room itself: a wall or floor that happens to pass
        // through the item's sphere is not the item. With measured bounds,
        // only a plane that carries on past the whole object is the room,
        // so the object's own large flat faces still cast.
        if (BroadPlane(q, surface, item.w * (boxed ? 1.05 : 0.6))) continue;
        // An assumed sphere fades its edge so the shadow never shows its
        // outline; a measured one holds the whole object at full strength.
        weight = boxed ? 1.0 : 1.0 - smoothstep(measured ? 0.85 : 0.45, 1.0, edge);
        return t;
    }
    return -1.0;
}
[numthreads(8,8,1)]
void Trace(uint3 id : SV_DispatchThreadID)
{
    // At half resolution each mask texel traces the top-left pixel of its
    // 2x2 block; the composite rebuilds the others from depth.
    uint scale = HalfRes != 0 ? 2u : 1u;
    if (any(id.xy >= ((uint2)Size + scale - 1) / scale)) return;
    int2 m = int2(id.xy);
    int2 p = min(m * (int)scale, int2(Size) - 1);
    float depth = Depth.Load(int3(p,0));
    if (!ValidDepth(depth) || Count == 0) { MaskOut[m] = 0; return; }
    if (MaskWeapon != 0 && ValidDepth(WeaponDepth.Load(int3(p,0))))
    { MaskOut[m] = 0; return; }
    float3 receiver = Reconstruct(p,depth);
    float3 normal = 0;
    bool haveNormal = false;
    float noise = frac(52.9829189 * frac(dot(float2(p), float2(0.06711056, 0.00583715))));
    float total = 0;
    float nearItem = 0;
    [loop] for (uint i = 0; i < Count; ++i)
    {
        float4 item = ItemCenter[i];
        bool measured = item.w > 0;
        item.w = abs(item.w);
        float3 toItem = item.xyz - receiver;
        float range = item.w + Reach;
        if (dot(toItem,toItem) > range * range) continue;
        nearItem = 1;
        float3 toLight = ItemLight[i].xyz - receiver;
        float lightDistance = length(toLight);
        if (lightDistance < 0.05) continue;
        float3 dir = toLight / lightDistance;
        // The ray has to pass through the item's sphere on its way to the light.
        float along = dot(toItem, dir);
        float3 miss = toItem - dir * along;
        float miss2 = dot(miss,miss);
        float radius2 = item.w * item.w;
        if (miss2 >= radius2) continue;
        float halfChord = sqrt(radius2 - miss2);
        float t0 = max(along - halfChord, 0.0);
        float t1 = min(along + halfChord, lightDistance);
        if (t1 - t0 < 0.01) continue;
        if (!haveNormal) { normal = NormalAt(p,receiver); haveNormal = true; }
        // A surface facing away from this light is already unlit by it.
        if (dot(normal,normal) > 0.5 && dot(normal,dir) <= 0.03) continue;
        float blocker = 0;
        float hit = March(p, receiver + normal * Bias, dir, t0, t1, item,
            measured, i, noise, normal, blocker);
        if (hit < 0) continue;
        float fade = saturate(1.0 - hit / Reach);
        // Ease out toward the limit of the item's influence as well.
        float rim = saturate((range - length(toItem)) / (range * 0.35));
        total += ItemLight[i].w * fade * fade * blocker * rim;
    }
    MaskOut[m] = float2(saturate(total), nearItem);
}
// Composite: a small depth-aware blur turns the noisy, stepped trace into a
// soft shadow without letting it spread across depth edges.
[numthreads(8,8,1)]
void Main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= (uint2)Size)) return;
    int2 p = int2(id.xy);
    float4 color = Scene.Load(int3(p,0));
    float depth = Depth.Load(int3(p,0));
    float nearItem = 0;
    float shadow = 0;
    if (HalfRes != 0)
    {
        // Rebuild this pixel from the traced half-resolution texels around
        // it, weighting each by how close its traced pixel's depth is.
        int2 m = p / 2;
        int2 maskLast = (int2(Size) + 1) / 2 - 1;
        int r = max(1, ((int)Softness + 1) / 2);
        float peakShadow = 0;
        [loop] for (int y = -r; y <= r; ++y)
        [loop] for (int x = -r; x <= r; ++x)
        {
            float2 tap = MaskIn.Load(int3(clamp(m + int2(x,y), int2(0,0), maskLast),0));
            peakShadow = max(peakShadow, tap.x);
            nearItem = max(nearItem, tap.y);
        }
        // Nothing traced nearby is shadowed: skip the depth work.
        if (peakShadow > 0 && ValidDepth(depth))
        {
            float viewZ = abs(Reconstruct(p, depth).z);
            float tolerance = 0.05 + viewZ * 0.02;
            float total = 0, weightSum = 0;
            float2 here = (float2(p) + 0.5) * 0.5;
            [loop] for (int y = -r; y <= r; ++y)
            [loop] for (int x = -r; x <= r; ++x)
            {
                int2 q = clamp(m + int2(x,y), int2(0,0), maskLast);
                int2 traced = min(q * 2, int2(Size) - 1);
                float z = Depth.Load(int3(traced,0));
                if (!ValidDepth(z)) continue;
                float2 offset = float2(q) + 0.25 - here;
                float w = saturate(1.0 - abs(abs(Reconstruct(traced, z).z) - viewZ) / tolerance) *
                    saturate(1.0 - 0.3 * length(offset));
                total += MaskIn.Load(int3(q,0)).x * w;
                weightSum += w;
            }
            if (weightSum > 1.e-4) shadow = total / weightSum;
        }
    }
    else
    {
    float2 center = MaskIn.Load(int3(p,0));
    nearItem = center.y;
    shadow = center.x;
    int radius = (int)Softness;
    if (radius > 0 && nearItem > 0 && ValidDepth(depth))
    {
        float viewZ = abs(Reconstruct(p, depth).z);
        float tolerance = 0.05 + viewZ * 0.02;
        float total = 0, weightSum = 0;
        [loop] for (int y = -radius; y <= radius; ++y)
        [loop] for (int x = -radius; x <= radius; ++x)
        {
            int2 q = clamp(p + int2(x,y), int2(0,0), int2(Size) - 1);
            float z = Depth.Load(int3(q,0));
            if (!ValidDepth(z)) continue;
            float w = saturate(1.0 - abs(abs(Reconstruct(q, z).z) - viewZ) / tolerance) *
                (1.0 - 0.15 * (abs(x) + abs(y)));
            total += MaskIn.Load(int3(q,0)).x * w;
            weightSum += w;
        }
        if (weightSum > 1.e-4) shadow = total / weightSum;
    }
    }
    if (DebugView == 1)
    { Result[p] = float4(1 - shadow, 1 - shadow, 1 - shadow, color.a); return; }
    if (DebugView == 2)
    { Result[p] = float4(lerp(color.rgb, float3(0.1,0.8,0.2), nearItem * 0.5) * (1 - shadow), color.a); return; }
    // Leave emissive surfaces (screens, lamps, sprites) alone.
    float peak = max(color.r, max(color.g,color.b));
    shadow *= Strength * (1.0 - smoothstep(0.80,0.97,peak));
    Result[p] = float4(color.rgb * (1 - shadow), color.a);
}
)ITEMSH";
    }
    static void ToView(const float view[16], const float p[3], float out[3])
    {
        for (int axis = 0; axis < 3; ++axis)
            out[axis] = p[0] * view[axis] + p[1] * view[4 + axis] +
                p[2] * view[8 + axis] + view[12 + axis];
    }
public:
    ItemScreenShadows() = default;
    ItemScreenShadows(const ItemScreenShadows&) = delete;
    ItemScreenShadows& operator=(const ItemScreenShadows&) = delete;
    ~ItemScreenShadows() { if (!SS2IsProcessTerminating()) Shutdown(); }
    void Shutdown()
    {
        DropImages(); Drop(constants_); Drop(shader_); Drop(traceShader_);
        Drop(deferred_); Drop(device_);
        error_ = "not initialized";
    }
    const char* Error() const { return error_; }
    ID3D11Texture2D* Output() const { return output_; }
    unsigned ItemCount(uint64_t frame) const
    { return itemFrame_ == frame ? itemCount_ : 0u; }
    unsigned LastEntries() const { return lastEntries_; }
    // True when this origin was already recorded this frame (another
    // material range of the same object).
    bool Known(uint64_t frame, const float center[3]) const
    {
        if (itemFrame_ != frame) return false;
        for (unsigned i = 0; i < itemCount_; ++i)
        {
            const float dx = items_[i].origin[0] - center[0];
            const float dy = items_[i].origin[1] - center[1];
            const float dz = items_[i].origin[2] - center[2];
            if (dx*dx + dy*dy + dz*dz < 0.04f) return true;
        }
        return false;
    }
    bool Full(uint64_t frame) const
    { return itemFrame_ == frame && itemCount_ >= MaxItems; }
    // lights: world positions; weights: each light's share of the item's
    // total lighting (0..1).
    // sphere/radius: the object's measured bounds in world space, if known
    // (radius <= 0 otherwise).
    void AddItem(uint64_t frame, const float center[3], const float camera[3],
        const float lights[][3], const float* weights, unsigned lightCount,
        const float* sphere = nullptr, float radius = 0.0f,
        const float* matrix = nullptr, const float* boxLo = nullptr,
        const float* boxHi = nullptr)
    {
        if (itemFrame_ != frame) { itemFrame_ = frame; itemCount_ = 0; }
        if (itemCount_ >= MaxItems || !lightCount) return;
        Item& item = items_[itemCount_++];
        item = Item{};
        std::memcpy(item.origin, center, sizeof(item.origin));
        std::memcpy(item.center, sphere && radius > 0.0f ? sphere : center,
            sizeof(item.center));
        item.radius = sphere && radius > 0.0f ? radius : 0.0f;
        if (item.radius > 0.0f && matrix && boxLo && boxHi)
        {
            item.box = true;
            std::memcpy(item.matrix, matrix, sizeof(item.matrix));
            std::memcpy(item.lo, boxLo, sizeof(item.lo));
            std::memcpy(item.hi, boxHi, sizeof(item.hi));
        }
        item.lights = (std::min)(lightCount, 2u);
        for (unsigned i = 0; i < item.lights; ++i)
        {
            std::memcpy(item.light[i], lights[i], sizeof(item.light[i]));
            item.weight[i] = weights[i];
        }
        const float dx = center[0] - camera[0], dy = center[1] - camera[1];
        const float dz = center[2] - camera[2];
        item.distance2 = dx*dx + dy*dy + dz*dz;
    }
    // Another part of an object already recorded this frame: widen its
    // sphere to take in this part's measured bounds as well.
    void GrowItem(uint64_t frame, const float origin[3], const float sphere[3],
        float radius, const float* matrix = nullptr,
        const float* boxLo = nullptr, const float* boxHi = nullptr)
    {
        if (itemFrame_ != frame || !sphere || radius <= 0.0f) return;
        for (unsigned i = 0; i < itemCount_; ++i)
        {
            Item& item = items_[i];
            const float ox = item.origin[0] - origin[0];
            const float oy = item.origin[1] - origin[1];
            const float oz = item.origin[2] - origin[2];
            if (ox*ox + oy*oy + oz*oz >= 0.04f) continue;
            // Parts of one object share its transform: grow the box.
            if (matrix && boxLo && boxHi)
            {
                if (!item.box)
                {
                    item.box = true;
                    std::memcpy(item.matrix, matrix, sizeof(item.matrix));
                    std::memcpy(item.lo, boxLo, sizeof(item.lo));
                    std::memcpy(item.hi, boxHi, sizeof(item.hi));
                }
                else
                    for (int axis = 0; axis < 3; ++axis)
                    {
                        item.lo[axis] = (std::min)(item.lo[axis], boxLo[axis]);
                        item.hi[axis] = (std::max)(item.hi[axis], boxHi[axis]);
                    }
            }
            if (item.radius <= 0.0f)
            {
                std::memcpy(item.center, sphere, sizeof(item.center));
                item.radius = radius;
                return;
            }
            // Smallest sphere holding both.
            float d[3] = { sphere[0] - item.center[0], sphere[1] - item.center[1],
                sphere[2] - item.center[2] };
            const float distance = std::sqrt(d[0]*d[0] + d[1]*d[1] + d[2]*d[2]);
            if (distance + radius <= item.radius) return;
            if (distance + item.radius <= radius)
            {
                std::memcpy(item.center, sphere, sizeof(item.center));
                item.radius = radius;
                return;
            }
            const float merged = (distance + item.radius + radius) * 0.5f;
            const float shift = (merged - item.radius) / (distance > 1.0e-6f ? distance : 1.0e-6f);
            for (int axis = 0; axis < 3; ++axis) item.center[axis] += d[axis] * shift;
            item.radius = merged;
            return;
        }
    }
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
                compile(device_,Source(),"ItemScreenShadows","Main","cs_5_0",nullptr,&code);
            if (ok) ok = code && SUCCEEDED(device_->CreateComputeShader(
                code->GetBufferPointer(),code->GetBufferSize(),nullptr,&shader_));
            Drop(code);
            if (ok) ok = compile(device_,Source(),"ItemScreenShadows","Trace","cs_5_0",nullptr,&code);
            if (ok) ok = code && SUCCEEDED(device_->CreateComputeShader(
                code->GetBufferPointer(),code->GetBufferSize(),nullptr,&traceShader_));
            Drop(code);
            D3D11_BUFFER_DESC desc{};
            desc.ByteWidth = sizeof(Constants); desc.Usage = D3D11_USAGE_DYNAMIC;
            desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER; desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (ok) ok = SUCCEEDED(device_->CreateBuffer(&desc,nullptr,&constants_));
            if (!ok)
            {
                Drop(constants_); Drop(shader_); Drop(traceShader_); Drop(deferred_);
                error_ = "shader/context/constant-buffer setup failed";
                return false;
            }
        }
        Drop(current);
        if (!shader_ || !traceShader_ || !deferred_ || !constants_) return false;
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
            desc.Format = DXGI_FORMAT_R8G8_UNORM;
            desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
            // Full size so either trace resolution fits without reallocating.
            if (FAILED(device_->CreateTexture2D(&desc,nullptr,&mask_)) ||
                FAILED(device_->CreateShaderResourceView(mask_,nullptr,&maskSRV_)) ||
                FAILED(device_->CreateUnorderedAccessView(mask_,nullptr,&maskUAV_)))
            { DropImages(); error_ = "mask allocation failed"; return false; }
            width_ = desc.Width; height_ = desc.Height;
        }
        error_ = "none"; return true;
    }
    // Returns false (and leaves the world untouched) when there is nothing
    // to shadow this frame.
    bool Execute(ID3D11DeviceContext* immediate, uint64_t frame,
        ID3D11ShaderResourceView* color, ID3D11ShaderResourceView* depth,
        ID3D11ShaderResourceView* weapon, const float projection[16],
        const float inverseProjection[16], const float view[16],
        const float jitter[2], const ItemScreenShadowConfig& cfg,
        ExecuteFn executeOriginal)
    {
        lastEntries_ = 0;
        if (!immediate || !color || !depth || !projection || !inverseProjection ||
            !view || !jitter || !outputUAV_ || !maskUAV_ || !maskSRV_ ||
            !deferred_ || !constants_ || !shader_ || !traceShader_)
            return false;
        if (itemFrame_ != frame || !itemCount_) { error_ = "no items"; return false; }
        // Nearest items first; the constant buffer holds a fixed number.
        unsigned order[MaxItems];
        unsigned count = 0;
        const float limit2 = cfg.maxDistance * cfg.maxDistance;
        for (unsigned i = 0; i < itemCount_; ++i)
            if (items_[i].distance2 <= limit2) order[count++] = i;
        std::sort(order, order + count, [this](unsigned a, unsigned b)
            { return items_[a].distance2 < items_[b].distance2; });
        Constants cb{};
        float inverseView[16]{};
        const bool haveInverseView = Invert(view, inverseView);
        for (unsigned n = 0; n < count && cb.count < MaxEntries; ++n)
        {
            const Item& item = items_[order[n]];
            if (IsSlab(item)) continue;
            // View space to model space: inverse(view) then inverse(model).
            float toModel[16]{};
            float inverseModel[16]{};
            const bool boxed = item.box && haveInverseView &&
                Invert(item.matrix, inverseModel);
            if (boxed) Multiply(inverseView, inverseModel, toModel);
            for (unsigned l = 0; l < item.lights && cb.count < MaxEntries; ++l)
            {
                for (int column = 0; column < 3; ++column)
                    for (int r = 0; r < 4; ++r)
                        cb.toModel[cb.count * 3 + column][r] = toModel[r * 4 + column];
                for (int axis = 0; axis < 3; ++axis)
                {
                    cb.boxLo[cb.count][axis] = item.lo[axis];
                    cb.boxHi[cb.count][axis] = item.hi[axis];
                }
                cb.boxLo[cb.count][3] = boxed ? 1.0f : 0.0f;
                ToView(view, item.center, cb.center[cb.count]);
                // A measured sphere gets a little margin; an assumed one is
                // passed negative so the shader treats it more cautiously.
                cb.center[cb.count][3] = item.radius > 0.0f ?
                    (std::min)((std::max)(item.radius * 1.1f, 0.3f), 24.0f) :
                    -cfg.itemRadius;
                ToView(view, item.light[l], cb.light[cb.count]);
                // Fades out over the last quarter of MaxDistance instead of
                // stopping there: a table's shadow popped in all at once as
                // the player walked within range of it.
                const float distance = std::sqrt(item.distance2);
                const float fade = (std::min)(1.0f, (std::max)(0.0f,
                    (cfg.maxDistance - distance) / (cfg.maxDistance * 0.25f)));
                cb.light[cb.count][3] = item.weight[l] * fade;
                ++cb.count;
            }
        }
        if (!cb.count) { error_ = "no items in range"; return false; }
        lastEntries_ = cb.count;
        cb.size[0] = static_cast<float>(width_); cb.size[1] = static_cast<float>(height_);
        std::memcpy(cb.jitter,jitter,sizeof(cb.jitter));
        std::memcpy(cb.projection,projection,sizeof(cb.projection));
        std::memcpy(cb.inverseProjection,inverseProjection,sizeof(cb.inverseProjection));
        cb.strength = cfg.strength; cb.reach = cfg.reach;
        cb.thickness = cfg.thickness; cb.bias = cfg.bias;
        cb.steps = cfg.steps; cb.debugView = cfg.debugView;
        cb.maskWeapon = weapon ? 1u : 0u;
        cb.softness = cfg.softness;
        cb.halfRes = cfg.halfResolution ? 1u : 0u;
        deferred_->ClearState();
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(deferred_->Map(constants_,0,D3D11_MAP_WRITE_DISCARD,0,&mapped)) || !mapped.pData)
        { error_ = "constant-buffer map failed"; return false; }
        std::memcpy(mapped.pData,&cb,sizeof(cb)); deferred_->Unmap(constants_,0);
        ID3D11UnorderedAccessView* nullUAVs[2]{};
        ID3D11ShaderResourceView* nullSRVs[4]{};
        deferred_->CSSetConstantBuffers(0,1,&constants_);
        // Pass 1: trace into the mask.
        ID3D11ShaderResourceView* traceInputs[4] = {color,depth,weapon,nullptr};
        ID3D11UnorderedAccessView* traceOutputs[2] = {nullptr,maskUAV_};
        deferred_->CSSetShader(traceShader_,nullptr,0);
        deferred_->CSSetShaderResources(0,4,traceInputs);
        deferred_->CSSetUnorderedAccessViews(0,2,traceOutputs,nullptr);
        const UINT traceScale = cfg.halfResolution ? 2u : 1u;
        const UINT traceWidth = (width_ + traceScale - 1) / traceScale;
        const UINT traceHeight = (height_ + traceScale - 1) / traceScale;
        deferred_->Dispatch((traceWidth+7)/8,(traceHeight+7)/8,1);
        deferred_->CSSetUnorderedAccessViews(0,2,nullUAVs,nullptr);
        deferred_->CSSetShaderResources(0,4,nullSRVs);
        // Pass 2: blur the mask and apply it.
        ID3D11ShaderResourceView* inputs[4] = {color,depth,nullptr,maskSRV_};
        ID3D11UnorderedAccessView* outputs[2] = {outputUAV_,nullptr};
        deferred_->CSSetShader(shader_,nullptr,0);
        deferred_->CSSetShaderResources(0,4,inputs);
        deferred_->CSSetUnorderedAccessViews(0,2,outputs,nullptr);
        deferred_->Dispatch((width_+7)/8,(height_+7)/8,1);
        deferred_->CSSetUnorderedAccessViews(0,2,nullUAVs,nullptr);
        deferred_->CSSetShaderResources(0,4,nullSRVs);
        ID3D11CommandList* list = nullptr;
        HRESULT hr = deferred_->FinishCommandList(FALSE,&list);
        if (FAILED(hr) || !list)
        { Drop(list); error_ = "command-list creation failed"; return false; }
        if (executeOriginal) executeOriginal(immediate,list,TRUE);
        else immediate->ExecuteCommandList(list,TRUE);
        Drop(list); error_ = "none"; return true;
    }
};

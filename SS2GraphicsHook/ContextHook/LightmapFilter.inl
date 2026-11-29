// ContextHook/LightmapFilter.inl
// Smoother baked lighting: the game's level shader rebuilt with a choice of
// light-map filter, swapped in when the game creates its own.
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.
//
// The game ships two builds of its level ("world rep") pixel shader in
// hlsl.kpf: DarkWorldRep-fbf0... reads the light-map atlas with plain
// bilinear filtering, DarkWorldRep-331b... with a 4-tap cubic B-spline.
// Both are created at start-up and have the same interface. This file holds
// a source rebuild of them (from their disassembly) where only the light-map
// read differs:
//   0 = game: leave the game's shaders alone
//   1 = bilinear (the game's sharp, stair-stepped look)
//   2 = cubic B-spline (the game's smooth option: soft, slightly blurred)
//   3 = Catmull-Rom (default): smooth like the cubic but it passes through
//       the baked values, so shadow edges and small lamps keep their shape;
//       clamped to the nearest texels so it cannot ring at hard edges.
// Everything else (cube maps, animated lights, dynamic lights, incidence
// maps, fog, vertex colour) is the game's own maths, unchanged.
// INI [Lightmaps] Filter (restart to change); log [LIGHTMAP].
//
// Wet surfaces ([WetSurfaces], WetSurfaces.inl): on the organic levels the
// hook binds a constant buffer at b7 that turns on a wet, fleshy material
// for strongly coloured textures: relief from the texture's own detail,
// lit from the direction the light map says the light comes from, darker
// crevices, and a glossy highlight (also from the game's dynamic lights).
// Unbound, b7 reads as zeros and the shader is the plain rebuild.

static const uint64_t kWorldShaderBicubic = 0x59170037e3fd2726ull;   // 9872 bytes
static const uint64_t kWorldShaderBilinear = 0xec34d96603e0db01ull;  // 7280 bytes

static const char* const kWorldRepShader = R"WR(
cbuffer RenderView : register(b0) { float4 RV[53]; };          // [52].xyz = view origin
cbuffer DarkMaterial_Params : register(b1) { float4 MP[7]; };
Texture2D BaseTexture : register(t0);
Texture2D LightMapTexture : register(t1);
struct DarkLight { float4 position; float4 color; };
StructuredBuffer<DarkLight> lightsArray : register(t2);
StructuredBuffer<float> animLightBrightness : register(t3);
TextureCube CubeMap : register(t4);
Texture2D AlphaIncidenceMap : register(t5);
Texture2D ColorIncidenceMap : register(t6);
SamplerState sBase : register(s0);
SamplerState sLightMap : register(s1);
SamplerState sCube : register(s4);
SamplerState sAlphaIncidence : register(s5);
SamplerState sColorIncidence : register(s6);
// Wet surfaces & corridor specular (bound by the hook; zeros = off).
// WetA: amount, relief, sheen, pulse. WetB: time (s), cavity, colourfulness
// where the effect starts and where it is full.
// SpecA: dynamic light specular, subtle corridor sheen, shininess, reserved.
cbuffer HookWet : register(b7) { float4 WetA; float4 WetB; float4 SpecA; };

struct PSIn
{
    float4 position : SV_POSITION;
    float3 normal : NORMAL;
    float3 world : FRAGCOORD;
    float2 uv : TEXCOORD0;
    float2 lightUV : TEXCOORD1;
    float2 uvStep : UVSTEP;
    nointerpolation uint alCount : ALCOUNT;
    nointerpolation uint alIndex : ALINDEX;
    nointerpolation uint lightBits : LIGHTBITS;
    float4 color : COLOR;
    float4 fog : FOG;
};

float3 LM(float2 uv) { return LightMapTexture.SampleLevel(sLightMap, uv, 0).rgb; }

#if LM_FILTER == 1
float3 LightMap(float2 uv) { return LM(uv); }
#elif LM_FILTER == 2
// The game's own 4-tap cubic B-spline.
float3 LightMap(float2 uv)
{
    float2 size; LightMapTexture.GetDimensions(size.x, size.y);
    float2 c = uv * size + 0.5;
    float2 i = floor(c), f = frac(c);
    float2 w0 = ((3.0 - f) * f - 3.0) * f + 1.0;              // 6 * (1-f)^3
    float2 w1 = (f * f * (3.0 * f - 6.0) + 4.0) / 6.0;
    float2 g0 = w0 / 6.0 + w1;
    float2 w2 = ((-3.0 * f + 3.0) * f + 3.0) * f + 1.0;
    float2 w3 = f * f * f / 6.0;
    float2 g1 = w2 / 6.0 + w3;
    float2 h0 = w1 / g0, h1 = w3 / g1;
    float2 p0 = (i + h0 - 1.5) / size, p1 = (i + h1 + 0.5) / size;
    return g0.y * (g0.x * LM(p0) + g1.x * LM(float2(p1.x, p0.y))) +
           g1.y * (g0.x * LM(float2(p0.x, p1.y)) + g1.x * LM(p1));
}
#else
// Catmull-Rom in 9 bilinear taps, clamped to the 2x2 texels around the
// point so it never overshoots at a hard edge.
float3 LightMap(float2 uv)
{
    float2 size; LightMapTexture.GetDimensions(size.x, size.y);
    float2 s = uv * size;
    float2 t1 = floor(s - 0.5) + 0.5;
    float2 f = s - t1;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 o12 = w2 / w12;
    float2 a = (t1 - 1.0) / size, b = (t1 + o12) / size, c = (t1 + 2.0) / size;
    float3 r =
        (LM(float2(a.x, a.y)) * w0.x + LM(float2(b.x, a.y)) * w12.x + LM(float2(c.x, a.y)) * w3.x) * w0.y +
        (LM(float2(a.x, b.y)) * w0.x + LM(float2(b.x, b.y)) * w12.x + LM(float2(c.x, b.y)) * w3.x) * w12.y +
        (LM(float2(a.x, c.y)) * w0.x + LM(float2(b.x, c.y)) * w12.x + LM(float2(c.x, c.y)) * w3.x) * w3.y;
    int2 p = int2(t1 - 0.5);
    float3 n0 = LightMapTexture.Load(int3(p, 0)).rgb;
    float3 n1 = LightMapTexture.Load(int3(p + int2(1, 0), 0)).rgb;
    float3 n2 = LightMapTexture.Load(int3(p + int2(0, 1), 0)).rgb;
    float3 n3 = LightMapTexture.Load(int3(p + int2(1, 1), 0)).rgb;
    return clamp(r, min(min(n0, n1), min(n2, n3)), max(max(n0, n1), max(n2, n3)));
}
#endif

float Lum(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }

// World-space change per unit of a texture coordinate set (u and v), from
// the screen-space derivatives.
void UVFrame(float3 world, float2 uv, out float3 Tu, out float3 Tv)
{
    float3 dpx = ddx(world), dpy = ddy(world);
    float2 dux = ddx(uv), duy = ddy(uv);
    float det = dux.x * duy.y - duy.x * dux.y;
    float inv = abs(det) > 1.0e-12 ? 1.0 / det : 0.0;
    Tu = (dpx * duy.y - dpy * dux.y) * inv;
    Tv = (dpy * dux.x - dpx * duy.x) * inv;
}
// Wet glints: the highlight the bumps add over what the flat polygon itself
// would show. A highlight from the polygon's own (flat) normal lit whole
// polygons at once and showed the low polygon count; only the detail
// catches the light this way, on the flanks of folds and veins.
float Glint(float3 bumped, float3 flat, float3 H)
{
    float b = pow(saturate(dot(bumped, H)), 16.0);
    float f = pow(saturate(dot(flat, H)), 16.0);
    return max(b - f, 0.0);
}
// A direction in the surface's plane (unit), or zero.
float3 InPlane(float3 t, float3 n)
{
    t -= n * dot(t, n);
    float len = length(t);
    return len > 1.0e-8 ? t / len : float3(0.0, 0.0, 0.0);
}

float Incidence(float maxDistance, float3 world, float3 normal, out float2 uv)
{
    float3 toEye = RV[52].xyz - world;
    float distance = length(toEye);
    float c = dot(toEye / distance, normal);
    uv = float2(1.0 - acos(c) * 0.636619747, distance / maxDistance);
    return 0;
}

float4 main(PSIn i) : SV_TARGET
{
    float4 base;
    if (asint(MP[5].z) == 1)
    {
        float3 v = RV[52].xyz - i.world;
        float3 r = v - 2.0 * dot(v, i.normal) * i.normal;
        base = CubeMap.SampleBias(sCube, float3(r.y, -r.z, -r.x), MP[5].y);
    }
    else base = BaseTexture.Sample(sBase, i.uv);

    // Wet surfaces: the bumped normal and how organic this texel is.
    // Screen-space derivatives are taken here, outside any branch.
    float2 uvdx = ddx(i.uv), uvdy = ddy(i.uv);
    float3 Tu, Tv, Lu, Lv;
    UVFrame(i.world, i.uv, Tu, Tv);
    UVFrame(i.world, i.lightUV, Lu, Lv);
    float organic = 0.0;
    float3 N = normalize(i.normal);
    float3 Nb = N;
    float3 V = normalize(RV[52].xyz - i.world);
    float cavity = 1.0;
    float3 dynamicSheen = 0.0;
    [branch] if (WetA.x > 0.0 && asint(MP[5].z) != 1 && asint(MP[5].x) == 1)
    {
        float mx = max(base.r, max(base.g, base.b));
        float mn = min(base.r, min(base.g, base.b));
        float sat = mx > 1.0e-3 ? (mx - mn) / mx : 0.0;
        organic = WetA.x * smoothstep(WetB.z, max(WetB.w, WetB.z + 1.0e-3), sat);
        float2 tsize;
        BaseTexture.GetDimensions(tsize.x, tsize.y);
        // One texel apart, or the pixel's footprint when that is larger: the
        // relief then comes from the detail actually visible at this
        // distance, instead of sparkling from finer detail than the pixel.
        float2 footprint = max(abs(uvdx), abs(uvdy));
        float2 du = float2(max(1.0 / max(tsize.x, 1.0), footprint.x), 0.0);
        float2 dv = float2(0.0, max(1.0 / max(tsize.y, 1.0), footprint.y));
        float h = Lum(base.rgb);
        float hl = Lum(BaseTexture.SampleGrad(sBase, i.uv - du, uvdx, uvdy).rgb);
        float hr = Lum(BaseTexture.SampleGrad(sBase, i.uv + du, uvdx, uvdy).rgb);
        float hd = Lum(BaseTexture.SampleGrad(sBase, i.uv - dv, uvdx, uvdy).rgb);
        float hu = Lum(BaseTexture.SampleGrad(sBase, i.uv + dv, uvdx, uvdy).rgb);
        // A slow swell of the relief: living tissue.
        float pulse = 1.0 + WetA.w * sin(WetB.x * 1.3 +
            dot(i.world, float3(0.21, 0.17, 0.13)));
        Nb = normalize(N - organic * WetA.y * pulse *
            ((hr - hl) * InPlane(Tu, N) + (hu - hd) * InPlane(Tv, N)));
        // Crevices: texels darker than their surroundings (a blurrier mip).
        float blurred = Lum(BaseTexture.SampleGrad(sBase, i.uv, uvdx * 5.66, uvdy * 5.66).rgb);
        cavity = lerp(1.0, saturate(1.0 - WetB.y * 4.0 * max(blurred - h, 0.0)), organic);
    }

    float3 light = 1.0;
    float3 relief = 1.0, sheen = 0.0, corridorSpec = 0.0;
    const bool allowSpec = (SpecA.x > 0.0 || SpecA.y > 0.0) &&
        asint(MP[5].z) != 1 && asint(MP[5].x) == 1;
    const float baseLum = Lum(base.rgb);
    const float shininess = max(SpecA.z, 4.0);
    // Clean painted/bare metal panels catch specular; dark panel seams and grime stay matte.
    const float surfaceMask = smoothstep(0.05, 0.42, baseLum) * (1.0 - organic);
    const float3 specTint = lerp(float3(1.0, 1.0, 1.0),
        base.rgb / max(baseLum, 0.15), 0.35);
    if (asint(MP[5].x) == 1)
    {
        light = LightMap(i.lightUV);
        [loop] for (uint k = 0; k < i.alCount; ++k)
            light += animLightBrightness[i.alIndex + k] *
                LightMap(i.lightUV + float(k + 1) * i.uvStep);
        float3 dynamicLight = 0;
        float3 dynSpec = 0;
        uint bits = i.lightBits;
        [loop] for (uint n = 0; bits != 0; ++n, bits >>= 1)
        {
            if ((bits & 1u) == 0) continue;
            DarkLight l = lightsArray[n];
            float3 d = l.position.xyz - i.world;
            float facing = max(dot(i.normal, d), 0.0);
            float d2 = dot(d, d);
            float inside = l.position.w - d2;
            float w = (inside >= 0.0 ? 1.0 : 0.0) * l.color.w * facing * inside /
                max(d2 * l.position.w, 1.0e-4);
            dynamicLight += w * l.color.rgb;
            if (organic > 0.0 && inside > 0.0)
            {
                float3 H = normalize(normalize(d) + V);
                dynamicSheen += l.color.w * Glint(Nb, N, H) * l.color.rgb;
            }
            if (allowSpec && SpecA.x > 0.0 && facing > 0.0 && inside > 0.0)
            {
                float dist = sqrt(max(d2, 1.0e-4));
                float3 L = d / dist;
                float NdotL = saturate(dot(N, L));
                float3 H = normalize(L + V);
                float NdotH = saturate(dot(N, H));
                float VdotH = saturate(dot(V, H));
                float fresnel = 0.06 + 0.94 * pow(1.0 - VdotH, 5.0);
                float tight = pow(NdotH, shininess);
                float broad = pow(NdotH, max(shininess * 0.25, 4.0)) * 0.22;
                float atten = l.color.w * inside / max(dist * l.position.w, 1.0e-4);
                dynSpec += atten * NdotL * fresnel * (tight + broad) * l.color.rgb;
            }
        }
        // Baked light-map gradient direction: shared by wet organic surfaces
        // and subtle corridor sheen so the 4 LM taps are only taken once.
        const bool needBakedDir = organic > 0.0 || (allowSpec && SpecA.y > 0.0 && surfaceMask > 0.0);
        [branch] if (needBakedDir)
        {
            float2 lsize;
            LightMapTexture.GetDimensions(lsize.x, lsize.y);
            float2 lu = float2(1.0 / max(lsize.x, 1.0), 0.0);
            float2 lv = float2(0.0, 1.0 / max(lsize.y, 1.0));
            float gu = Lum(LM(i.lightUV + lu)) - Lum(LM(i.lightUV - lu));
            float gv = Lum(LM(i.lightUV + lv)) - Lum(LM(i.lightUV - lv));
            float3 toward = gu * InPlane(Lu, N) + gv * InPlane(Lv, N);
            float baked = max(Lum(light), 1.0e-3);
            float slope = length(toward);
            float tilt = saturate(slope / baked * 4.0);
            float3 Ld = normalize(N + (slope > 1.0e-6 ? toward / slope : 0.0) * tilt * 1.5);
            if (organic > 0.0)
            {
                float flat = max(dot(N, Ld), 0.25);
                relief = lerp(1.0, saturate(dot(Nb, Ld)) / flat, organic);
                float3 H = normalize(Ld + V);
                sheen = WetA.z * organic * (Glint(Nb, N, H) * 1.5 * light + dynamicSheen);
            }
            if (allowSpec && SpecA.y > 0.0 && surfaceMask > 0.0)
            {
                float NdotV = saturate(dot(N, V));
                float fresnel = 0.05 + 0.95 * pow(1.0 - NdotV, 4.0);
                float3 H = normalize(Ld + V);
                float lobe = pow(saturate(dot(N, H)), max(shininess * 0.45, 8.0));
                float grazing = pow(1.0 - NdotV, 3.5);
                corridorSpec += SpecA.y * light *
                    (fresnel * lobe * 1.4 + grazing * 0.14);
            }
        }
        if (allowSpec && SpecA.x > 0.0 && surfaceMask > 0.0)
            corridorSpec += SpecA.x * dynSpec;
        corridorSpec *= surfaceMask * specTint;
        light = light * relief * cavity + dynamicLight;
    }

    float4 incidence = 1.0;
    if (asint(MP[5].w) == 1)
    {
        float2 uv; Incidence(MP[6].x, i.world, i.normal, uv);
        incidence.w = AlphaIncidenceMap.SampleLevel(sAlphaIncidence, uv, 0).x;
    }
    if (asint(MP[6].y) == 1)
    {
        float2 uv; Incidence(MP[6].z, i.world, i.normal, uv);
        incidence.xyz = ColorIncidenceMap.SampleLevel(sColorIncidence, uv, 0).xyz;
    }
    float4 c = incidence * base * float4(light, 1.0);
    c.w *= i.color.w;
    // Keep corridor specular off semi-transparent water/glass polygons.
    float opaqueMask = smoothstep(0.5, 0.95, c.w);
    float3 totalSheen = sheen + corridorSpec * opaqueMask;
    float3 lit = c.xyz * i.color.xyz + totalSheen * i.color.xyz;
    return float4(lerp(i.fog.xyz, lit, i.fog.w), c.w);
}
)WR";

static int g_lightmapFilter = -1;      // read once: replacements are made at creation
static std::atomic<int> g_lightmapReplaced{ 0 };
static std::mutex g_worldRepShaderLock;
static std::unordered_set<ID3D11PixelShader*> g_worldRepPixelShaders;

static bool IsWorldRepShaderBytecode(const void* code, size_t length, bool* outBicubic = nullptr)
{
    if (!code || (length != 9872 && length != 7280)) return false;
    uint64_t hash = 1469598103934665603ull;
    const auto* bytes = static_cast<const unsigned char*>(code);
    for (size_t i = 0; i < length; ++i) { hash ^= bytes[i]; hash *= 1099511628211ull; }
    const bool bicubic = hash == kWorldShaderBicubic;
    if (!bicubic && hash != kWorldShaderBilinear) return false;
    if (outBicubic) *outBicubic = bicubic;
    return true;
}

void ContextHookOnPixelShaderCreated(ID3D11PixelShader* shader,
    const void* code, size_t length)
{
    if (!shader) return;
    const bool worldRep = IsWorldRepShaderBytecode(code, length);
    std::lock_guard<std::mutex> lock(g_worldRepShaderLock);
    if (worldRep) g_worldRepPixelShaders.insert(shader);
    else g_worldRepPixelShaders.erase(shader);
}

static bool IsWorldRepPixelShaderBound(ID3D11DeviceContext* context)
{
    if (!context) return false;
    ID3D11PixelShader* ps = nullptr;
    context->PSGetShader(&ps, nullptr, nullptr);
    if (!ps) return false;
    bool match = false;
    {
        std::lock_guard<std::mutex> lock(g_worldRepShaderLock);
        match = g_worldRepPixelShaders.count(ps) != 0;
    }
    ps->Release();
    return match;
}

static int LightmapFilterMode()
{
    if (g_lightmapFilter < 0)
    {
        const UINT mode = GetPrivateProfileIntW(L"Lightmaps", L"Filter", 3,
            HookIniPath().c_str());
        g_lightmapFilter = mode > 3 ? 3 : static_cast<int>(mode);
    }
    return g_lightmapFilter;
}

// Called by the device hook before the game's pixel shader is created: for
// the level shader, compiles the rebuild with the chosen filter and hands
// back its code to create instead.
bool ContextHookReplacePixelShader(ID3D11Device* device, const void* code,
    size_t length, ID3DBlob** replacement)
{
    if (!replacement) return false;
    *replacement = nullptr;
    bool bicubic = false;
    if (!device || !IsWorldRepShaderBytecode(code, length, &bicubic)) return false;
    int mode = LightmapFilterMode();
    static const char* const kNames[] = { "game", "bilinear", "cubic B-spline", "Catmull-Rom" };
    // Wet surfaces and corridor specular need the rebuild: with Filter=0 it
    // keeps the game's own filter (B-spline for the cubic build, bilinear for the other).
    const bool wet = GetPrivateProfileIntW(L"WetSurfaces", L"Enabled", 1,
        HookIniPath().c_str()) != 0;
    const bool spec = GetPrivateProfileIntW(L"CorridorSpecular", L"Enabled", 1,
        HookIniPath().c_str()) != 0;
    if (mode == 0 && (wet || spec)) mode = bicubic ? 2 : 1;
    if (mode == 0)
    {
        ContextLog(std::string("[LIGHTMAP] Level shader created (") +
            (bicubic ? "game's cubic" : "game's bilinear") + "); Filter=0 leaves it as is");
        return false;
    }
    char filter[4] = { static_cast<char>('0' + mode), 0, 0, 0 };
    const D3D_SHADER_MACRO macros[] = { { "LM_FILTER", filter }, { nullptr, nullptr } };
    ID3DBlob* blob = nullptr;
    if (!CompileHookShader(device, kWorldRepShader, "WorldRepLightmap", "main",
            "ps_5_0", macros, &blob) || !blob)
    {
        ContextLog("[LIGHTMAP] Rebuilt level shader failed to compile; keeping the game's");
        return false;
    }
    *replacement = blob;
    ++g_lightmapReplaced;
    ContextLog(std::string("[LIGHTMAP] Level shader (game's ") +
        (bicubic ? "cubic" : "bilinear") + " build) replaced: Filter=" +
        std::to_string(mode) + " (" + kNames[mode] + ")" + (wet ? ", wet surfaces ready" : ""));
    return true;
}

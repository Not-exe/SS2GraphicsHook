// ContextHook/NativeScreenPhase.inl
// Runs KEX's own SSAO and screen-space lighting at output resolution, then
// resolves the result back to the render-size world color.
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

// ---------------------------------------------------------
// Hybrid native screen-space phase for KEX SSAO / lighting.
//
// Main geometry continues to render at the DLSS render resolution.  Once the
// geometry pass is complete and KEX first asks for its original full-resolution
// depth, seed KEX's original world-color texture from the low-resolution world
// color and let the native screen-space lighting/AO chain run in the exact
// output-resolution coordinate system it was authored for.  At the world->post
// handoff, resolve that native-lit color back to the DLSS render-resolution
// world color before our low-resolution contact/mutant shadows and NGX run.
//
// This avoids trying to make KEX's fixed 2560/1280/640/320/160 screen-space
// chain behave as though it had been authored for an arbitrary NGX render size.
// ---------------------------------------------------------
static uint64_t g_nativeScreenSpacePhaseFrame = UINT64_MAX;
static bool g_nativeScreenSpacePhaseActive = false;

static bool NativeScreenSpacePhaseEnabled()
{
    static int cached = -1;
    if (cached >= 0)
        return cached != 0;

    cached = GetPrivateProfileIntW(
        L"DLSS.Features",
        L"NativeScreenSpacePhase",
        1,
        HookIniPath().c_str()) != 0 ? 1 : 0;

    ContextLog(std::string("*** NATIVE SCREEN SPACE PHASE Enabled=") +
        std::to_string(cached));
    return cached != 0;
}

static bool NativeScreenSpacePhaseActive(uint64_t frame)
{
    return NativeScreenSpacePhaseEnabled() &&
        g_nativeScreenSpacePhaseActive &&
        g_nativeScreenSpacePhaseFrame == frame;
}

// Coloured ambient occlusion settings for this frame (defined with the wet
// surfaces, WetSurfaces.inl): amount, assumed brightness, AO power, unused.
// Leaves `out` alone when the current level does not use it.
static void ColouredOcclusionSettings(float out[4]);

struct WorldColorStretchResources
{
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11PixelShader* aoTransferPS = nullptr;
    ID3D11SamplerState* linearSampler = nullptr;
    ID3D11SamplerState* pointSampler = nullptr;
    ID3D11RasterizerState* raster = nullptr;
    ID3D11Buffer* constants = nullptr;
    ID3D11DeviceContext* deferred = nullptr;
    bool attempted = false;
};

static WorldColorStretchResources g_worldColorStretch{};

static void ReleaseWorldColorStretchResources()
{
    auto drop = [](auto*& p) { if (p) { p->Release(); p = nullptr; } };
    drop(g_worldColorStretch.vs);
    drop(g_worldColorStretch.ps);
    drop(g_worldColorStretch.aoTransferPS);
    drop(g_worldColorStretch.linearSampler);
    drop(g_worldColorStretch.pointSampler);
    drop(g_worldColorStretch.raster);
    drop(g_worldColorStretch.constants);
    drop(g_worldColorStretch.deferred);
    g_worldColorStretch.attempted = false;
}

// Dedicated SRV for KEX's ORIGINAL output-resolution D32.  Do not reuse
// g_worldDepthSRV here: the motion-vector path intentionally makes that SRV
// prefer g_dlssWorldDepthTexture when DLSS is active, which would make both
// sides of the native-screen upscale sample the same low-resolution depth.
static ID3D11ShaderResourceView* g_nativeScreenDepthSRV = nullptr;
static ID3D11Texture2D* g_nativeScreenDepthSRVSource = nullptr;

// V30: Preserve the exact low-resolution world color that NGX would have seen
// and transfer native screen-space processing as scalar AO plus a selective
// chroma residual.  This keeps material hue stable while retaining late native
// decals such as blood that are drawn after the pre-SSAO color snapshot.
//
// V28 foundation: Preserve the exact low-resolution world color that NGX would have seen
// without the native KEX SSAO detour, plus a copy of the native seeded color
// before KEX modifies it.  At resolve time we transfer only the native
// screen-space attenuation back onto the untouched low-res color.  This keeps
// coplanar decals (blood, signs, grates, etc.) out of the low->native->low
// resampling loop that can make them pulse with the 18-phase DLSS jitter.
static ID3D11Texture2D* g_nativeScreenLowBaseTexture = nullptr;
static ID3D11ShaderResourceView* g_nativeScreenLowBaseSRV = nullptr;
static ID3D11Texture2D* g_nativeScreenSeedTexture = nullptr;
static ID3D11ShaderResourceView* g_nativeScreenSeedSRV = nullptr;
static UINT g_nativeScreenLowBaseWidth = 0;
static UINT g_nativeScreenLowBaseHeight = 0;
static DXGI_FORMAT g_nativeScreenLowBaseFormat = DXGI_FORMAT_UNKNOWN;
static UINT g_nativeScreenSeedWidth = 0;
static UINT g_nativeScreenSeedHeight = 0;
static DXGI_FORMAT g_nativeScreenSeedFormat = DXGI_FORMAT_UNKNOWN;

static void ReleaseNativeScreenColorSnapshots()
{
    if (g_nativeScreenLowBaseSRV)
    {
        g_nativeScreenLowBaseSRV->Release();
        g_nativeScreenLowBaseSRV = nullptr;
    }
    if (g_nativeScreenLowBaseTexture)
    {
        g_nativeScreenLowBaseTexture->Release();
        g_nativeScreenLowBaseTexture = nullptr;
    }
    if (g_nativeScreenSeedSRV)
    {
        g_nativeScreenSeedSRV->Release();
        g_nativeScreenSeedSRV = nullptr;
    }
    if (g_nativeScreenSeedTexture)
    {
        g_nativeScreenSeedTexture->Release();
        g_nativeScreenSeedTexture = nullptr;
    }
    g_nativeScreenLowBaseWidth = 0;
    g_nativeScreenLowBaseHeight = 0;
    g_nativeScreenLowBaseFormat = DXGI_FORMAT_UNKNOWN;
    g_nativeScreenSeedWidth = 0;
    g_nativeScreenSeedHeight = 0;
    g_nativeScreenSeedFormat = DXGI_FORMAT_UNKNOWN;
}

static bool EnsureNativeScreenColorSnapshots(
    ID3D11Device* device,
    ID3D11Texture2D* lowResColor,
    ID3D11Texture2D* nativeColor)
{
    if (!device || !lowResColor || !nativeColor)
        return false;

    D3D11_TEXTURE2D_DESC lowDesc{};
    D3D11_TEXTURE2D_DESC nativeDesc{};
    lowResColor->GetDesc(&lowDesc);
    nativeColor->GetDesc(&nativeDesc);

    const bool ready =
        g_nativeScreenLowBaseTexture &&
        g_nativeScreenLowBaseSRV &&
        g_nativeScreenSeedTexture &&
        g_nativeScreenSeedSRV &&
        g_nativeScreenLowBaseWidth == lowDesc.Width &&
        g_nativeScreenLowBaseHeight == lowDesc.Height &&
        g_nativeScreenLowBaseFormat == lowDesc.Format &&
        g_nativeScreenSeedWidth == nativeDesc.Width &&
        g_nativeScreenSeedHeight == nativeDesc.Height &&
        g_nativeScreenSeedFormat == nativeDesc.Format;
    if (ready)
        return true;

    ReleaseNativeScreenColorSnapshots();

    D3D11_TEXTURE2D_DESC snapshot = lowDesc;
    snapshot.MipLevels = 1;
    snapshot.ArraySize = 1;
    snapshot.SampleDesc.Count = 1;
    snapshot.SampleDesc.Quality = 0;
    snapshot.Usage = D3D11_USAGE_DEFAULT;
    snapshot.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    snapshot.CPUAccessFlags = 0;
    snapshot.MiscFlags = 0;

    HRESULT hr = device->CreateTexture2D(
        &snapshot, nullptr, &g_nativeScreenLowBaseTexture);
    if (SUCCEEDED(hr))
        hr = device->CreateShaderResourceView(
            g_nativeScreenLowBaseTexture, nullptr,
            &g_nativeScreenLowBaseSRV);

    if (SUCCEEDED(hr))
    {
        snapshot = nativeDesc;
        snapshot.MipLevels = 1;
        snapshot.ArraySize = 1;
        snapshot.SampleDesc.Count = 1;
        snapshot.SampleDesc.Quality = 0;
        snapshot.Usage = D3D11_USAGE_DEFAULT;
        snapshot.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        snapshot.CPUAccessFlags = 0;
        snapshot.MiscFlags = 0;
        hr = device->CreateTexture2D(
            &snapshot, nullptr, &g_nativeScreenSeedTexture);
    }
    if (SUCCEEDED(hr))
        hr = device->CreateShaderResourceView(
            g_nativeScreenSeedTexture, nullptr,
            &g_nativeScreenSeedSRV);

    if (FAILED(hr) ||
        !g_nativeScreenLowBaseTexture || !g_nativeScreenLowBaseSRV ||
        !g_nativeScreenSeedTexture || !g_nativeScreenSeedSRV)
    {
        ContextLog("*** V28 NATIVE AO SNAPSHOT CREATE FAILED HRESULT=" +
            std::to_string(static_cast<unsigned int>(hr)));
        ReleaseNativeScreenColorSnapshots();
        return false;
    }

    g_nativeScreenLowBaseWidth = lowDesc.Width;
    g_nativeScreenLowBaseHeight = lowDesc.Height;
    g_nativeScreenLowBaseFormat = lowDesc.Format;
    g_nativeScreenSeedWidth = nativeDesc.Width;
    g_nativeScreenSeedHeight = nativeDesc.Height;
    g_nativeScreenSeedFormat = nativeDesc.Format;

    ContextLog("*** V28 NATIVE AO SNAPSHOTS CREATED Low=" +
        std::to_string(lowDesc.Width) + "x" + std::to_string(lowDesc.Height) +
        " Native=" + std::to_string(nativeDesc.Width) + "x" +
        std::to_string(nativeDesc.Height));
    return true;
}

static void ReleaseNativeScreenDepthSRV()
{
    if (g_nativeScreenDepthSRV)
    {
        g_nativeScreenDepthSRV->Release();
        g_nativeScreenDepthSRV = nullptr;
    }
    if (g_nativeScreenDepthSRVSource)
    {
        g_nativeScreenDepthSRVSource->Release();
        g_nativeScreenDepthSRVSource = nullptr;
    }
}

static bool EnsureNativeScreenDepthSRV(ID3D11Device* device)
{
    if (!device || !g_worldDepthTexture)
        return false;

    if (g_nativeScreenDepthSRV &&
        g_nativeScreenDepthSRVSource == g_worldDepthTexture)
    {
        return true;
    }

    ReleaseNativeScreenDepthSRV();

    D3D11_TEXTURE2D_DESC desc{};
    g_worldDepthTexture->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_R32_TYPELESS ||
        (desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0)
    {
        ContextLog("*** NATIVE SCREEN DEPTH SRV REJECTED Format=" +
            std::to_string(static_cast<unsigned int>(desc.Format)) +
            " Bind=" + std::to_string(desc.BindFlags));
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = DXGI_FORMAT_R32_FLOAT;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MostDetailedMip = 0;
    srvDesc.Texture2D.MipLevels = 1;

    const HRESULT hr = device->CreateShaderResourceView(
        g_worldDepthTexture, &srvDesc, &g_nativeScreenDepthSRV);
    if (FAILED(hr) || !g_nativeScreenDepthSRV)
    {
        ContextLog("*** NATIVE SCREEN DEPTH SRV CREATE FAILED HRESULT=" +
            std::to_string(static_cast<unsigned int>(hr)));
        return false;
    }

    g_worldDepthTexture->AddRef();
    g_nativeScreenDepthSRVSource = g_worldDepthTexture;

    ContextLog("*** NATIVE SCREEN DEPTH SRV CREATED Size=" +
        std::to_string(desc.Width) + "x" + std::to_string(desc.Height));
    return true;
}

static bool EnsureWorldColorStretchResources(ID3D11DeviceContext* context)
{
    if (!context)
        return false;

    if (g_worldColorStretch.vs &&
        g_worldColorStretch.ps &&
        g_worldColorStretch.linearSampler &&
        g_worldColorStretch.pointSampler &&
        g_worldColorStretch.raster &&
        g_worldColorStretch.constants &&
        g_worldColorStretch.deferred)
    {
        return true;
    }

    if (g_worldColorStretch.attempted)
        return false;

    g_worldColorStretch.attempted = true;

    ID3D11Device* device = nullptr;
    context->GetDevice(&device);
    if (!device)
        return false;

    HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!compiler)
    {
        ContextLog("*** NATIVE SCREEN PHASE ERROR d3dcompiler_47.dll unavailable");
        device->Release();
        return false;
    }

    auto compile = reinterpret_cast<decltype(&D3DCompile)>(
        GetProcAddress(compiler, "D3DCompile"));
    if (!compile)
    {
        ContextLog("*** NATIVE SCREEN PHASE ERROR D3DCompile export missing");
        FreeLibrary(compiler);
        device->Release();
        return false;
    }

    const char* vsSource = R"HLSL(
struct VOut
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

VOut main(uint id : SV_VertexID)
{
    VOut o;
    if (id == 0)
    {
        o.position = float4(-1.0,  1.0, 0.0, 1.0);
        o.uv = float2(0.0, 0.0);
    }
    else if (id == 1)
    {
        o.position = float4( 3.0,  1.0, 0.0, 1.0);
        o.uv = float2(2.0, 0.0);
    }
    else
    {
        o.position = float4(-1.0, -3.0, 0.0, 1.0);
        o.uv = float2(0.0, 2.0);
    }
    return o;
}
)HLSL";

    const char* psSource = R"HLSL(
Texture2D<float4> SourceTexture : register(t0);
Texture2D<float> SourceDepth : register(t1);
Texture2D<float> DestinationDepth : register(t2);
SamplerState LinearClamp : register(s0);
SamplerState PointClamp : register(s1);

cbuffer StretchConstants : register(b0)
{
    float2 SourceSize;
    float2 DestinationSize;
    float2 SourceJitter;
    float DepthAwareUpsample;
    float DepthThreshold;
    float4 Padding;
};

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    // Normal path: keep the existing smooth linear filter.
    if (DepthAwareUpsample < 0.5)
    {
        return SourceTexture.SampleLevel(LinearClamp, uv, 0.0);
    }

    // Anti-halo path for LOWRES_TO_NATIVE.  The low-resolution world and the
    // native replay depth are already rendered with the SAME raster phase:
    // the native replay viewport scales the low-resolution viewport offset by
    // Output/Render.  Do not add SourceJitter again here; doing so double-jitters
    // the reconstructed color against the replayed depth and makes decals and
    // emissives shimmer as the temporal phase changes.
    //
    // SV_Position addresses destination pixel centres.  Convert to a manual
    // bilinear source-texel coordinate by subtracting 0.5, matching the texel
    // centre convention used by Texture2D::Sample.  Omitting this half-texel
    // term also biases the reconstruction toward the next texel and is most
    // visible near screen edges where clamping magnifies the error.
    float2 sourcePixel =
        position.xy * SourceSize / DestinationSize - 0.5;
    float2 base = floor(sourcePixel);
    float2 fracPart = sourcePixel - base;
    int2 maxSource = int2(SourceSize) - 1;
    int2 rawBase = int2(base);
    // Clamp EACH raw bilinear tap independently.  Deriving p10/p01/p11 from
    // an already-clamped p00 incorrectly pulls texel 1 into the filter at the
    // left/top screen borders, making edge content shimmer more aggressively.
    int2 p00 = clamp(rawBase, int2(0, 0), maxSource);
    int2 p10 = clamp(rawBase + int2(1, 0), int2(0, 0), maxSource);
    int2 p01 = clamp(rawBase + int2(0, 1), int2(0, 0), maxSource);
    int2 p11 = clamp(rawBase + int2(1, 1), int2(0, 0), maxSource);

    float bilinearWeights[4] =
    {
        (1.0 - fracPart.x) * (1.0 - fracPart.y),
        fracPart.x * (1.0 - fracPart.y),
        (1.0 - fracPart.x) * fracPart.y,
        fracPart.x * fracPart.y
    };

    int2 taps[4] = { p00, p10, p01, p11 };
    float dstDepth = DestinationDepth.Load(int3(int2(position.xy), 0));

    // Preserve ordinary bilinear filtering on the SAME surface, but reject
    // taps that belong to a different depth layer.  This is important for
    // coplanar decals: all four taps can legitimately share the table/wall
    // depth even when only some contain blood/signage/emissive color.  A
    // winner-take-all tap selection makes those details pop with TAA jitter.
    float4 accumulated = 0.0;
    float totalWeight = 0.0;
    float bestDepthDelta = 1.0e30;
    float4 nearestDepthColor = SourceTexture.Load(int3(p00, 0));

    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        float srcDepth = SourceDepth.Load(int3(taps[i], 0));
        float depthDelta = abs(srcDepth - dstDepth);
        float threshold = max(DepthThreshold, max(srcDepth, dstDepth) * 0.00025);

        // Full weight on matching geometry, smoothly falling to zero before a
        // different surface can bleed across the edge.
        float depthWeight = 1.0 - smoothstep(threshold, threshold * 3.0, depthDelta);
        float weight = bilinearWeights[i] * depthWeight;

        float4 color = SourceTexture.Load(int3(taps[i], 0));
        accumulated += color * weight;
        totalWeight += weight;

        if (depthDelta < bestDepthDelta)
        {
            bestDepthDelta = depthDelta;
            nearestDepthColor = color;
        }
    }

    // At silhouettes where all four low-res taps were rejected, use the tap
    // closest in depth rather than pulling color from the opposite surface.
    return totalWeight > 1.0e-5
        ? accumulated / totalWeight
        : nearestDepthColor;
}
)HLSL";

    const char* aoTransferPsSource = R"HLSL(
Texture2D<float4> NativePost : register(t0);
Texture2D<float4> NativeSeed : register(t1);
Texture2D<float4> LowBase : register(t2);
Texture2D<float> NativeDepth : register(t3);
Texture2D<float> LowDepth : register(t4);
Texture2D<float> ViewmodelDepth : register(t5);
SamplerState LinearClamp : register(s0);

cbuffer StretchConstants : register(b0)
{
    // SourceSize = native/output resolution.
    // DestinationSize = low DLSS render resolution.
    float2 SourceSize;
    float2 DestinationSize;
    float2 SourceJitter;
    float DepthAwareUpsample;
    float DepthThreshold;

    // Padding.x = viewmodel mask enabled
    // Padding.y = emissive protection enabled
    // Padding.z = emissive threshold
    // Padding.w = emissive softness
    float4 Padding;
    // Coloured occlusion (on the levels that ask for it):
    // x = amount (0 = the game's grey AO), y = surface brightness assumed
    // for the colour of the bounced light, z = AO strength (power).
    float4 ColouredAO;
};

// Ambient occlusion that keeps the surface's colour: light that bounces
// around a fold of red tissue is red, so the fold darkens toward deep red
// instead of grey. The multi-bounce fit of Jimenez et al. (2016), with the
// surface colour taken from the scene's own hue.
float3 ColourOcclusion(float ao, float3 base)
{
    ao = pow(saturate(ao), max(ColouredAO.z, 0.1));
    float peak = max(base.r, max(base.g, base.b));
    float3 hue = peak > 1.0e-4 ? base / peak : float3(1.0, 1.0, 1.0);
    float3 albedo = saturate(hue * ColouredAO.y);
    float3 a = 2.0404 * albedo - 0.3324;
    float3 b = -4.7951 * albedo + 0.6417;
    float3 c = 2.7552 * albedo + 0.6903;
    float3 multi = max(ao.xxx, ((ao * a + b) * ao + c) * ao);
    return lerp(ao.xxx, multi, saturate(ColouredAO.x));
}

float4 TransferAt(float2 nativePixel, float lowDepth)
{
    float2 clampedPixel = clamp(nativePixel, 0.0, SourceSize - 1.0);
    int2 depthPixel = int2(round(clampedPixel));
    float nativeDepth = NativeDepth.Load(int3(depthPixel, 0));

    // Reject transfer across real geometry edges. Coplanar decals intentionally
    // pass this test because they share the receiver's depth.
    float threshold = max(DepthThreshold,
        max(abs(lowDepth), abs(nativeDepth)) * 0.00025);
    if (lowDepth > 0.000001 && lowDepth < 0.999999 &&
        nativeDepth > 0.000001 && nativeDepth < 0.999999 &&
        abs(nativeDepth - lowDepth) > threshold * 3.0)
    {
        return float4(-1.0, 0.0, 0.0, 0.0);
    }

    float2 sampleUV = (clampedPixel + 0.5) / SourceSize;
    float3 seed = NativeSeed.SampleLevel(LinearClamp, sampleUV, 0.0).rgb;
    float3 post = NativePost.SampleLevel(LinearClamp, sampleUV, 0.0).rgb;

    const float3 lumaWeights = float3(0.2126, 0.7152, 0.0722);
    float seedLuma = dot(seed, lumaWeights);
    float postLuma = dot(post, lumaWeights);

    // SSAO is fundamentally scalar attenuation. Estimate that scalar from
    // luminance instead of per-channel RGB so saturated decals cannot turn
    // gray because one of their channels is close to zero.
    float attenuation = 1.0;
    if (seedLuma > 1.0e-4)
        attenuation = saturate(postLuma / seedLuma);

    float3 expected = seed * attenuation;
    float3 residual = post - expected;

    // A pure AO change has almost identical chromaticity before and after the
    // native pass. A late decal/material draw (blood is the key case) changes
    // chromaticity strongly. Transfer only that unexplained color component.
    float seedSum = max(seed.r + seed.g + seed.b, 1.0e-4);
    float postSum = max(post.r + post.g + post.b, 1.0e-4);
    float3 seedChroma = seed / seedSum;
    float3 postChroma = post / postSum;
    float chromaDelta = length(postChroma - seedChroma);

    // Smooth classification avoids a hard threshold flickering at decal edges.
    float residualWeight = smoothstep(0.035, 0.12, chromaDelta);

    // Very dark pixels do not contain reliable chroma information. In that
    // case retain only the scalar AO term.
    residualWeight *= saturate(max(seedLuma, postLuma) * 16.0);

    // Neutral fog/additive scattering can brighten the scene without much
    // chroma change. The old chroma-only residual discarded that contribution.
    // Preserve it when post luminance exceeds the seed; AO is darkening only.
    float brighteningWeight = smoothstep(0.0, 0.015,
        postLuma - seedLuma);
    return float4(attenuation,
        residual * max(residualWeight, brighteningWeight));
}

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    int2 lowPixel = clamp(int2(position.xy), int2(0, 0),
        int2(DestinationSize) - 1);
    float4 base = LowBase.Load(int3(lowPixel, 0));
    float lowDepth = LowDepth.Load(int3(lowPixel, 0));

    // Padding.x is used as the viewmodel-mask enable bit.  The first-person
    // weapon is drawn directly into the preserved low-res base using its
    // private D32.  It must not receive KEX world SSAO or native chroma
    // reconstruction, otherwise the weapon can be darkened/removed by world
    // depth and appear only while intersecting nearby geometry.
    if (Padding.x > 0.5)
    {
        float vmDepth = ViewmodelDepth.Load(int3(lowPixel, 0));
        if (vmDepth > 0.000001 && vmDepth < 0.999999)
            return base;
    }

    // Centre of this low-res pixel expressed in native texel coordinates.
    float2 centre =
        (float2(lowPixel) + 0.5) * SourceSize / DestinationSize - 0.5;
    float2 footprint = SourceSize / DestinationSize;

    // Filter the transferred lighting terms, never the preserved scene color.
    // This keeps decals/textures in LowBase stable while allowing late native
    // color changes (such as blood decals drawn after the AO seed snapshot) to
    // be reconstructed as a chroma residual.
    const float2 offsets[9] =
    {
        float2( 0.00,  0.00),
        float2(-0.30,  0.00),
        float2( 0.30,  0.00),
        float2( 0.00, -0.30),
        float2( 0.00,  0.30),
        float2(-0.25, -0.25),
        float2( 0.25, -0.25),
        float2(-0.25,  0.25),
        float2( 0.25,  0.25)
    };
    const float weights[9] =
    {
        4.0,
        1.5, 1.5, 1.5, 1.5,
        1.0, 1.0, 1.0, 1.0
    };

    float attenuationSum = 0.0;
    float3 residualSum = 0.0;
    float total = 0.0;

    [unroll]
    for (int i = 0; i < 9; ++i)
    {
        float4 transfer = TransferAt(
            centre + offsets[i] * footprint,
            lowDepth);

        if (transfer.x >= 0.0)
        {
            attenuationSum += transfer.x * weights[i];
            residualSum += transfer.yzw * weights[i];
            total += weights[i];
        }
    }

    float attenuation = total > 0.0
        ? attenuationSum / total
        : 1.0;
    float3 residual = total > 0.0
        ? residualSum / total
        : 0.0;

    // V31: Protect emissive pixels from native KEX SSAO.  We classify from
    // LowBase, which is the scene before native AO transfer, so an emitter is
    // not hidden just because AO already darkened NativePost.  Peak channel
    // catches white as well as saturated colored emitters.
    if (Padding.y > 0.5)
    {
        float peak = max(base.r, max(base.g, base.b));
        float emissiveMask = smoothstep(
            Padding.z,
            min(1.0f, Padding.z + max(Padding.w, 0.001f)),
            peak);

        // Keep emissive radiance out of AO darkening while allowing positive
        // scattering over it. Bloom is applied later by KEX.
        attenuation = lerp(attenuation, 1.0f, emissiveMask);
        // Positive scattering may cover an emitter too. Only suppress the
        // darkening component; do not erase bright fog over luminous surfaces.
        residual = max(residual, 0.0f) +
            min(residual, 0.0f) * (1.0f - emissiveMask);
    }

    // Base carries the original low-res material/detail. Scalar AO cannot
    // change its hue. Chroma residual restores only late native color changes.
    float3 result = base.rgb * (ColouredAO.x > 0.0 || ColouredAO.z != 1.0 ?
        ColourOcclusion(attenuation, base.rgb) : attenuation.xxx) + residual;
    return float4(saturate(result), base.a);
}
)HLSL";

    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* psBlob = nullptr;
    ID3DBlob* aoTransferBlob = nullptr;
    ID3DBlob* errorBlob = nullptr;

    HRESULT hr = compile(
        vsSource, std::strlen(vsSource), "SS2NativeScreenStretchVS",
        nullptr, nullptr, "main", "vs_5_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsBlob, &errorBlob);

    if (FAILED(hr) && errorBlob)
    {
        ContextLog(std::string("*** NATIVE SCREEN PHASE VS COMPILE ERROR ") +
            std::string(
                static_cast<const char*>(errorBlob->GetBufferPointer()),
                errorBlob->GetBufferSize()));
    }
    if (errorBlob)
    {
        errorBlob->Release();
        errorBlob = nullptr;
    }

    if (SUCCEEDED(hr))
    {
        hr = compile(
            psSource, std::strlen(psSource), "SS2NativeScreenStretchPS",
            nullptr, nullptr, "main", "ps_5_0",
            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psBlob, &errorBlob);
    }

    if (FAILED(hr) && errorBlob)
    {
        ContextLog(std::string("*** NATIVE SCREEN PHASE PS COMPILE ERROR ") +
            std::string(
                static_cast<const char*>(errorBlob->GetBufferPointer()),
                errorBlob->GetBufferSize()));
    }
    if (errorBlob)
    {
        errorBlob->Release();
        errorBlob = nullptr;
    }

    if (SUCCEEDED(hr))
    {
        hr = compile(
            aoTransferPsSource, std::strlen(aoTransferPsSource),
            "SS2NativeScreenAOTransferPS",
            nullptr, nullptr, "main", "ps_5_0",
            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
            &aoTransferBlob, &errorBlob);
    }

    if (FAILED(hr) && errorBlob)
    {
        ContextLog(std::string("*** V28 NATIVE AO TRANSFER PS COMPILE ERROR ") +
            std::string(
                static_cast<const char*>(errorBlob->GetBufferPointer()),
                errorBlob->GetBufferSize()));
    }
    if (errorBlob)
    {
        errorBlob->Release();
        errorBlob = nullptr;
    }

    if (SUCCEEDED(hr) && vsBlob && psBlob && aoTransferBlob)
    {
        hr = device->CreateVertexShader(
            vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr,
            &g_worldColorStretch.vs);
        if (SUCCEEDED(hr))
        {
            hr = device->CreatePixelShader(
                psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr,
                &g_worldColorStretch.ps);
        }
        if (SUCCEEDED(hr))
        {
            hr = device->CreatePixelShader(
                aoTransferBlob->GetBufferPointer(),
                aoTransferBlob->GetBufferSize(), nullptr,
                &g_worldColorStretch.aoTransferPS);
        }

        D3D11_SAMPLER_DESC linearSD{};
        linearSD.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        linearSD.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        linearSD.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        linearSD.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        linearSD.MinLOD = 0.0f;
        linearSD.MaxLOD = D3D11_FLOAT32_MAX;
        if (SUCCEEDED(hr))
            hr = device->CreateSamplerState(&linearSD, &g_worldColorStretch.linearSampler);

        D3D11_SAMPLER_DESC pointSD = linearSD;
        pointSD.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        if (SUCCEEDED(hr))
            hr = device->CreateSamplerState(&pointSD, &g_worldColorStretch.pointSampler);

        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        rd.ScissorEnable = FALSE;
        if (SUCCEEDED(hr))
            hr = device->CreateRasterizerState(&rd, &g_worldColorStretch.raster);

        D3D11_BUFFER_DESC cbd{};
        // Four 16-byte HLSL cbuffer registers (the stretch pass uses the
        // first three). Keep this in lockstep with StretchConstantsCPU below.
        cbd.ByteWidth = 64;
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (SUCCEEDED(hr))
            hr = device->CreateBuffer(&cbd, nullptr, &g_worldColorStretch.constants);

        if (SUCCEEDED(hr))
            hr = device->CreateDeferredContext(0, &g_worldColorStretch.deferred);
    }

    if (vsBlob) vsBlob->Release();
    if (psBlob) psBlob->Release();
    if (aoTransferBlob) aoTransferBlob->Release();
    FreeLibrary(compiler);
    device->Release();

    if (FAILED(hr) ||
        !g_worldColorStretch.vs ||
        !g_worldColorStretch.ps ||
        !g_worldColorStretch.aoTransferPS ||
        !g_worldColorStretch.linearSampler ||
        !g_worldColorStretch.pointSampler ||
        !g_worldColorStretch.raster ||
        !g_worldColorStretch.constants ||
        !g_worldColorStretch.deferred)
    {
        ContextLog("*** NATIVE SCREEN PHASE ERROR stretch resources unavailable HRESULT=" +
            std::to_string(static_cast<unsigned int>(hr)));
        return false;
    }

    ContextLog("*** NATIVE SCREEN PHASE stretch shader ready");
    return true;
}

static bool StretchWorldColor(
    ID3D11DeviceContext* immediate,
    ID3D11ShaderResourceView* sourceSRV,
    ID3D11RenderTargetView* destinationRTV,
    UINT destinationWidth,
    UINT destinationHeight,
    const char* label,
    uint64_t frame,
    bool depthAwareUpsample,
    ID3D11ShaderResourceView* sourceDepthSRV,
    ID3D11ShaderResourceView* destinationDepthSRV)
{
    if (!immediate || !sourceSRV || !destinationRTV ||
        destinationWidth == 0 || destinationHeight == 0 ||
        !EnsureWorldColorStretchResources(immediate))
    {
        return false;
    }

    ID3D11Device* device = nullptr;
    immediate->GetDevice(&device);
    if (!device)
        return false;

    ID3D11Resource* sourceResource = nullptr;
    sourceSRV->GetResource(&sourceResource);
    ID3D11Texture2D* sourceTexture = nullptr;
    UINT sourceWidth = destinationWidth;
    UINT sourceHeight = destinationHeight;
    if (sourceResource)
    {
        sourceResource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&sourceTexture));
        sourceResource->Release();
    }
    if (sourceTexture)
    {
        D3D11_TEXTURE2D_DESC srcDesc{};
        sourceTexture->GetDesc(&srcDesc);
        sourceWidth = srcDesc.Width;
        sourceHeight = srcDesc.Height;
        sourceTexture->Release();
    }

    ID3D11DeviceContext* dc = g_worldColorStretch.deferred;
    dc->ClearState();

    struct StretchConstantsCPU
    {
        float sourceSize[2];
        float destinationSize[2];
        float sourceJitter[2];
        float depthAwareUpsample;
        float depthThreshold;
        float padding[4];
    } cb{};
    cb.sourceSize[0] = static_cast<float>(sourceWidth);
    cb.sourceSize[1] = static_cast<float>(sourceHeight);
    cb.destinationSize[0] = static_cast<float>(destinationWidth);
    cb.destinationSize[1] = static_cast<float>(destinationHeight);
    cb.depthAwareUpsample = depthAwareUpsample ? 1.0f : 0.0f;
    cb.depthThreshold = 0.0012f;
    // SourceJitter is retained in the cbuffer layout for binary/layout
    // stability, but must remain zero.  The source and native replay depth
    // already share the same jittered viewport phase.
    cb.sourceJitter[0] = 0.0f;
    cb.sourceJitter[1] = 0.0f;

    D3D11_MAPPED_SUBRESOURCE mapped{};
    HRESULT hr = dc->Map(g_worldColorStretch.constants, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (FAILED(hr) || !mapped.pData)
    {
        device->Release();
        ContextLog(std::string("*** NATIVE SCREEN PHASE STRETCH FAILED Label=") +
            (label ? label : "?") + " MapConstants HRESULT=" +
            std::to_string(static_cast<unsigned int>(hr)));
        return false;
    }
    std::memcpy(mapped.pData, &cb, sizeof(cb));
    dc->Unmap(g_worldColorStretch.constants, 0);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = static_cast<float>(destinationWidth);
    vp.Height = static_cast<float>(destinationHeight);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;

    dc->IASetInputLayout(nullptr);
    dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    dc->VSSetShader(g_worldColorStretch.vs, nullptr, 0);
    dc->PSSetShader(g_worldColorStretch.ps, nullptr, 0);
    dc->GSSetShader(nullptr, nullptr, 0);
    dc->HSSetShader(nullptr, nullptr, 0);
    dc->DSSetShader(nullptr, nullptr, 0);
    dc->RSSetState(g_worldColorStretch.raster);
    dc->RSSetViewports(1, &vp);
    dc->OMSetRenderTargets(1, &destinationRTV, nullptr);
    dc->PSSetConstantBuffers(0, 1, &g_worldColorStretch.constants);

    ID3D11ShaderResourceView* srvs[3] = { sourceSRV, sourceDepthSRV, destinationDepthSRV };
    dc->PSSetShaderResources(0, 3, srvs);
    ID3D11SamplerState* samplers[2] =
    {
        g_worldColorStretch.linearSampler,
        g_worldColorStretch.pointSampler
    };
    dc->PSSetSamplers(0, 2, samplers);
    dc->Draw(3, 0);

    ID3D11ShaderResourceView* nullSRVs[3] = { nullptr, nullptr, nullptr };
    ID3D11SamplerState* nullSamplers[2] = { nullptr, nullptr };
    dc->PSSetShaderResources(0, 3, nullSRVs);
    dc->PSSetSamplers(0, 2, nullSamplers);
    dc->OMSetRenderTargets(0, nullptr, nullptr);

    ID3D11CommandList* commandList = nullptr;
    hr = dc->FinishCommandList(FALSE, &commandList);
    if (FAILED(hr) || !commandList)
    {
        device->Release();
        ContextLog(std::string("*** NATIVE SCREEN PHASE STRETCH FAILED Label=") +
            (label ? label : "?") + " HRESULT=" +
            std::to_string(static_cast<unsigned int>(hr)));
        return false;
    }

    if (g_originalExecuteCommandList)
        g_originalExecuteCommandList(immediate, commandList, TRUE);
    else
        immediate->ExecuteCommandList(commandList, TRUE);
    commandList->Release();
    device->Release();

    static uint64_t s_stretchLogs = 0;
    if (++s_stretchLogs <= 16 || (s_stretchLogs % 600) == 0)
    {
        ContextLog(std::string("*** NATIVE SCREEN PHASE STRETCH Frame=") +
            std::to_string(frame) + " Label=" + (label ? label : "?") +
            " Destination=" + std::to_string(destinationWidth) + "x" +
            std::to_string(destinationHeight) +
            " Mode=" + (depthAwareUpsample ? std::string("DEPTH_AWARE_PHASE_LOCKED") : std::string("LINEAR")) +
            " NativeDepth=" + std::to_string(reinterpret_cast<uintptr_t>(destinationDepthSRV)));
    }
    return true;
}

static bool TransferNativeScreenOcclusionToLowRes(
    ID3D11DeviceContext* immediate,
    ID3D11ShaderResourceView* nativePostSRV,
    ID3D11ShaderResourceView* nativeSeedSRV,
    ID3D11ShaderResourceView* lowBaseSRV,
    ID3D11ShaderResourceView* nativeDepthSRV,
    ID3D11ShaderResourceView* lowDepthSRV,
    ID3D11ShaderResourceView* viewmodelDepthSRV,
    ID3D11RenderTargetView* lowDestinationRTV,
    UINT nativeWidth,
    UINT nativeHeight,
    UINT lowWidth,
    UINT lowHeight,
    uint64_t frame)
{
    if (!immediate || !nativePostSRV || !nativeSeedSRV || !lowBaseSRV ||
        !nativeDepthSRV || !lowDepthSRV || !lowDestinationRTV ||
        nativeWidth == 0 || nativeHeight == 0 ||
        lowWidth == 0 || lowHeight == 0 ||
        !EnsureWorldColorStretchResources(immediate))
    {
        return false;
    }

    ID3D11DeviceContext* dc = g_worldColorStretch.deferred;
    dc->ClearState();

    struct StretchConstantsCPU
    {
        float sourceSize[2];
        float destinationSize[2];
        float sourceJitter[2];
        float depthAwareUpsample;
        float depthThreshold;
        float padding[4];
        float colouredAO[4];
    } cb{};
    cb.sourceSize[0] = static_cast<float>(nativeWidth);
    cb.sourceSize[1] = static_cast<float>(nativeHeight);
    cb.destinationSize[0] = static_cast<float>(lowWidth);
    cb.destinationSize[1] = static_cast<float>(lowHeight);
    cb.depthThreshold = 0.0012f;

    // Emissive-safe AO transfer: the game's SSAO must not darken lights and
    // screens. Peak channel above 0.78 (soft over 0.17) counts as emissive.
    cb.padding[0] = viewmodelDepthSRV ? 1.0f : 0.0f;
    cb.padding[1] = 1.0f;
    cb.padding[2] = 0.78f;
    cb.padding[3] = 0.17f;
    // Coloured occlusion on the levels that want it (WetSurfaces.inl).
    cb.colouredAO[2] = 1.0f;
    ColouredOcclusionSettings(cb.colouredAO);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    HRESULT hr = dc->Map(g_worldColorStretch.constants, 0,
        D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (FAILED(hr) || !mapped.pData)
    {
        ContextLog("*** V28 NATIVE AO TRANSFER FAILED MapConstants HRESULT=" +
            std::to_string(static_cast<unsigned int>(hr)));
        return false;
    }
    std::memcpy(mapped.pData, &cb, sizeof(cb));
    dc->Unmap(g_worldColorStretch.constants, 0);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = static_cast<float>(lowWidth);
    vp.Height = static_cast<float>(lowHeight);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;

    dc->IASetInputLayout(nullptr);
    dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    dc->VSSetShader(g_worldColorStretch.vs, nullptr, 0);
    dc->PSSetShader(g_worldColorStretch.aoTransferPS, nullptr, 0);
    dc->GSSetShader(nullptr, nullptr, 0);
    dc->HSSetShader(nullptr, nullptr, 0);
    dc->DSSetShader(nullptr, nullptr, 0);
    dc->RSSetState(g_worldColorStretch.raster);
    dc->RSSetViewports(1, &vp);
    dc->OMSetRenderTargets(1, &lowDestinationRTV, nullptr);
    dc->PSSetConstantBuffers(0, 1, &g_worldColorStretch.constants);

    ID3D11ShaderResourceView* srvs[6] =
    {
        nativePostSRV,
        nativeSeedSRV,
        lowBaseSRV,
        nativeDepthSRV,
        lowDepthSRV,
        viewmodelDepthSRV
    };
    dc->PSSetShaderResources(0, 6, srvs);
    dc->PSSetSamplers(0, 1, &g_worldColorStretch.linearSampler);
    dc->Draw(3, 0);

    ID3D11ShaderResourceView* nullSRVs[6] =
    { nullptr, nullptr, nullptr, nullptr, nullptr, nullptr };
    ID3D11SamplerState* nullSampler = nullptr;
    ID3D11Buffer* nullCB = nullptr;
    dc->PSSetShaderResources(0, 6, nullSRVs);
    dc->PSSetSamplers(0, 1, &nullSampler);
    dc->PSSetConstantBuffers(0, 1, &nullCB);
    dc->OMSetRenderTargets(0, nullptr, nullptr);

    ID3D11CommandList* commandList = nullptr;
    hr = dc->FinishCommandList(FALSE, &commandList);
    if (FAILED(hr) || !commandList)
    {
        ContextLog("*** V28 NATIVE AO TRANSFER FAILED FinishCommandList HRESULT=" +
            std::to_string(static_cast<unsigned int>(hr)));
        return false;
    }

    if (g_originalExecuteCommandList)
        g_originalExecuteCommandList(immediate, commandList, TRUE);
    else
        immediate->ExecuteCommandList(commandList, TRUE);
    commandList->Release();

    static uint64_t s_transferLogs = 0;
    if (++s_transferLogs <= 16 || (s_transferLogs % 600) == 0)
    {
        ContextLog("*** V30 NATIVE AO+CHROMA TRANSFER Frame=" +
            std::to_string(frame) +
            " Native=" + std::to_string(nativeWidth) + "x" +
            std::to_string(nativeHeight) +
            " Low=" + std::to_string(lowWidth) + "x" +
            std::to_string(lowHeight) +
            " ColorBase=PRESERVED ChromaResidual=1 EmissiveProtect=1");
    }
    return true;
}

static bool BeginNativeScreenSpacePhase(
    ID3D11DeviceContext* context,
    uint64_t frame)
{
    if (!context || !NativeScreenSpacePhaseEnabled())
        return false;

    if (NativeScreenSpacePhaseActive(frame))
        return true;

    if (!g_worldSceneColorTexture ||
        !g_dlssWorldColorSRV ||
        !g_dlssWorldDepthSRV ||
        !NativeDepthReadyForFrame(frame))
    {
        return false;
    }

    ID3D11Device* device = nullptr;
    context->GetDevice(&device);
    if (!device)
        return false;

    if (!EnsureNativeScreenDepthSRV(device))
    {
        device->Release();
        return false;
    }

    D3D11_TEXTURE2D_DESC nativeDesc{};
    g_worldSceneColorTexture->GetDesc(&nativeDesc);
    if (nativeDesc.Width != DLSSOutputWidth() ||
        nativeDesc.Height != DLSSOutputHeight() ||
        (nativeDesc.BindFlags & D3D11_BIND_RENDER_TARGET) == 0)
    {
        device->Release();
        return false;
    }

    if (!g_dlssWorldColorTexture ||
        !EnsureNativeScreenColorSnapshots(
            device, g_dlssWorldColorTexture, g_worldSceneColorTexture))
    {
        device->Release();
        return false;
    }

    // Preserve the exact jittered low-res world color before any native
    // screen-space processing touches it.  This is the color NGX should
    // ultimately receive, modulated only by KEX's native AO attenuation.
    context->CopyResource(
        g_nativeScreenLowBaseTexture,
        g_dlssWorldColorTexture);

    ID3D11RenderTargetView* nativeRTV = nullptr;
    const HRESULT hr = device->CreateRenderTargetView(
        g_worldSceneColorTexture, nullptr, &nativeRTV);
    device->Release();
    if (FAILED(hr) || !nativeRTV)
    {
        ContextLog("*** NATIVE SCREEN PHASE ERROR create native world RTV HRESULT=" +
            std::to_string(static_cast<unsigned int>(hr)));
        return false;
    }

    const bool seeded = StretchWorldColor(
        context,
        g_dlssWorldColorSRV,
        nativeRTV,
        nativeDesc.Width,
        nativeDesc.Height,
        "LOWRES_TO_NATIVE",
        frame,
        true,
        g_dlssWorldDepthSRV,
        g_nativeScreenDepthSRV);
    nativeRTV->Release();

    if (!seeded)
        return false;

    // Snapshot the native color BEFORE KEX's SSAO/screen-space chain.  The
    // resolve uses NativePost / NativeSeed only to recover attenuation; it no
    // longer downsamples the scene color itself.
    context->CopyResource(
        g_nativeScreenSeedTexture,
        g_worldSceneColorTexture);

    g_nativeScreenSpacePhaseFrame = frame;
    g_nativeScreenSpacePhaseActive = true;

    ContextLogEvery("*** NATIVE SCREEN PHASE BEGIN Frame=" +
        std::to_string(frame) +
        " Replay=" +
        std::to_string(NativeFullResDepthReplayCountForFrame(frame)) +
        " LowRes=" + std::to_string(DLSSRenderWidth()) + "x" +
        std::to_string(DLSSRenderHeight()) +
        " Native=" + std::to_string(DLSSOutputWidth()) + "x" +
        std::to_string(DLSSOutputHeight()));
    return true;
}

static bool ResolveNativeScreenSpacePhaseToLowRes(
    ID3D11DeviceContext* context,
    uint64_t frame)
{
    if (!NativeScreenSpacePhaseActive(frame))
        return true;

    if (!context || !g_worldSceneColorSRV || !g_dlssWorldColorRTV)
        return false;

    bool resolved = TransferNativeScreenOcclusionToLowRes(
        context,
        g_worldSceneColorSRV,
        g_nativeScreenSeedSRV,
        g_nativeScreenLowBaseSRV,
        g_nativeScreenDepthSRV,
        g_dlssWorldDepthSRV,
        g_viewmodelPrivateDepthFrame == frame
            ? g_viewmodelDepthSRV : nullptr,
        g_dlssWorldColorRTV,
        DLSSOutputWidth(),
        DLSSOutputHeight(),
        DLSSRenderWidth(),
        DLSSRenderHeight(),
        frame);

    // Keep the old full-color resolve only as a safety fallback.  Seeing this
    // log means the blood/decal-preserving AO transfer did not execute.
    if (!resolved)
    {
        ContextLog("*** V28 NATIVE AO TRANSFER FALLBACK Frame=" +
            std::to_string(frame));
        resolved = StretchWorldColor(
            context,
            g_worldSceneColorSRV,
            g_dlssWorldColorRTV,
            DLSSRenderWidth(),
            DLSSRenderHeight(),
            "NATIVE_TO_LOWRES_FALLBACK",
            frame,
            false,
            nullptr,
            nullptr);
    }

    if (resolved)
    {
        ContextLogEvery("*** NATIVE SCREEN PHASE RESOLVE Frame=" +
            std::to_string(frame) +
            " Native=" + std::to_string(DLSSOutputWidth()) + "x" +
            std::to_string(DLSSOutputHeight()) +
            " LowRes=" + std::to_string(DLSSRenderWidth()) + "x" +
            std::to_string(DLSSRenderHeight()) +
            " Mode=AO_PLUS_CHROMA_PRESERVE_BASE");
        g_nativeScreenSpacePhaseActive = false;
    }
    else
    {
        ContextLog("*** NATIVE SCREEN PHASE RESOLVE FAILED Frame=" +
            std::to_string(frame));
    }

    return resolved;
}

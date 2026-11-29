// ContextHook/Smoke.inl
// Volumetric smoke ([Smoke]; see SmokeVolume.h): settings, particle and
// texture classification, and the pass.
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

// Volumetric smoke ([Smoke] in SS2DLSS.ini). See SmokeVolume.h.
#include "../SmokeVolume.h"
static SmokeVolume g_smoke;
static SmokeVolumeConfig g_smokeConfig;
static void SmokeLoadConfig()
{
    static unsigned loadedGeneration = 0;
    if (loadedGeneration == g_configGeneration) return;
    const std::wstring& path = HookIniPath();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    loadedGeneration = g_configGeneration;
    const wchar_t* section = L"Smoke";
    auto number = [&](const wchar_t* key, float fallback, float lo, float hi) {
        wchar_t defaultText[64]{};
        swprintf_s(defaultText, _countof(defaultText), L"%.8g",
            static_cast<double>(fallback));
        wchar_t text[128]{};
        GetPrivateProfileStringW(section, key, defaultText, text,
            static_cast<DWORD>(_countof(text)), path.c_str());
        wchar_t* end = nullptr;
        const double value = std::wcstod(text, &end);
        const float result = end != text && std::isfinite(value) ?
            static_cast<float>(value) : fallback;
        return (std::max)(lo, (std::min)(hi, result));
    };
    auto integer = [&](const wchar_t* key, UINT fallback, UINT lo, UINT hi) {
        const UINT v = static_cast<UINT>(GetPrivateProfileIntW(section, key,
            static_cast<INT>(fallback), path.c_str()));
        return (std::max)(lo, (std::min)(hi, v));
    };
    auto& cfg = g_smokeConfig;
    cfg.enabled = GetPrivateProfileIntW(section, L"Enabled", 0, path.c_str()) != 0;
    cfg.particleStride = integer(L"ParticleStride", cfg.particleStride, 0u, 256u);
    cfg.particleTexture = integer(L"ParticleTexture", cfg.particleTexture, 0u, 16384u);
    cfg.minCoverage = number(L"MinTextureCoverage", cfg.minCoverage, 0.0f, 1.0f);
    cfg.thickness = number(L"Thickness", cfg.thickness, 0.05f, 50.0f);
    cfg.softness = number(L"Softness", cfg.softness, 0.0f, 50.0f);
    cfg.shadow = number(L"Shadow", cfg.shadow, 0.0f, 20.0f);
    cfg.selfShadow = number(L"SelfShadow", cfg.selfShadow, 0.0f, 1.0f);
    cfg.sceneShadow = number(L"SceneShadow", cfg.sceneShadow, 0.0f, 1.0f);
    cfg.ambient = number(L"Ambient", cfg.ambient, 0.0f, 1.0f);
    cfg.reach = number(L"Reach", cfg.reach, 0.5f, 100.0f);
    cfg.noise = number(L"Noise", cfg.noise, 0.0f, 1.0f);
    cfg.noiseScale = number(L"NoiseScale", cfg.noiseScale, 0.01f, 20.0f);
    cfg.density = number(L"Density", cfg.density, 0.0f, 10.0f);
    cfg.brightness = number(L"Brightness", cfg.brightness, 0.0f, 10.0f);
    cfg.stretch = number(L"WispStretch", cfg.stretch, 0.02f, 4.0f);
    cfg.rise = number(L"WispRise", cfg.rise, -10.0f, 10.0f);
    cfg.sharpness = number(L"WispSharpness", cfg.sharpness, 0.1f, 8.0f);
    cfg.warp = number(L"WispWarp", cfg.warp, 0.0f, 4.0f);
    cfg.wispDistance = number(L"WispDistance", cfg.wispDistance, 0.1f, 100.0f);
    cfg.steps = integer(L"Steps", cfg.steps, 4u, 32u);
    cfg.upAxis = integer(L"UpAxis", cfg.upAxis, 0u, 2u);
    cfg.debugView = integer(L"DebugView", 0u, 0u, 5u);
    ContextLog("[SMOKE] CONFIG Enabled=" + std::to_string(cfg.enabled ? 1 : 0) +
        " ParticleStride=" + std::to_string(cfg.particleStride) +
        " ParticleTexture=" + std::to_string(cfg.particleTexture) +
        " Thickness=" + std::to_string(cfg.thickness) +
        " Shadow=" + std::to_string(cfg.shadow) +
        " DebugView=" + std::to_string(cfg.debugView));
}
// Smoke needs the engine's lights, gathered from object draws.
static bool SmokeWantsLights()
{
    SmokeLoadConfig();
    return g_smokeConfig.enabled;
}

// Snowflakes and other small particles use the same sprite shader and
// texture size as mist. They are told apart by their texture: a puff of
// smoke covers much of its square, a flake only a small dot. Each texture's
// average opacity is read once, from a small mip copied to the CPU a few
// frames after it is first seen (never waiting on the GPU).
namespace SmokeTextures
{
struct Entry
{
    ID3D11Texture2D* staging = nullptr;
    uint64_t requested = 0;
    int state = 0; // 0 waiting, 1 known, 2 unreadable.
    float coverage = 0.0f;
    float holes = 0.0f; // Share of texels that are (nearly) fully transparent.
    bool compressed = false;
};
static std::unordered_map<const void*, Entry> entries;
static uint64_t budgetFrame = UINT64_MAX;
static void Reset()
{
    for (auto& kv : entries)
        if (kv.second.staging) { kv.second.staging->Release(); kv.second.staging = nullptr; }
    entries.clear();
    budgetFrame = UINT64_MAX;
}
// 0 = RGBA8/BGRA8, 1/2/3 = BC1/BC2/BC3 (alpha decoded per 4x4 block),
// -1 = a format whose alpha is not read.
static int AlphaLayout(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return 0;
    case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC1_TYPELESS: return 1;
    case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC2_TYPELESS: return 2;
    case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS: return 3;
    default: return -1;
    }
}
// Sum of alpha (0..255) and count of texels with alpha below 64.
static void ReadAlpha(int layout, const unsigned char* data, UINT pitch,
    UINT width, UINT height, double& sum, double& holes)
{
    auto add = [&](unsigned a) { sum += a; if (a < 64) holes += 1.0; };
    if (layout == 0)
    {
        for (UINT y = 0; y < height; ++y)
            for (UINT x = 0; x < width; ++x)
                add(data[static_cast<size_t>(y) * pitch + x * 4 + 3]);
        return;
    }
    const UINT blockBytes = layout == 1 ? 8u : 16u;
    for (UINT by = 0; by < height / 4; ++by)
        for (UINT bx = 0; bx < width / 4; ++bx)
        {
            const unsigned char* b = data + static_cast<size_t>(by) * pitch +
                static_cast<size_t>(bx) * blockBytes;
            if (layout == 1)
            {
                const unsigned c0 = b[0] | (b[1] << 8), c1 = b[2] | (b[3] << 8);
                const uint32_t bits = b[4] | (b[5] << 8) | (b[6] << 16) |
                    (static_cast<uint32_t>(b[7]) << 24);
                for (int i = 0; i < 16; ++i)
                    add(c0 <= c1 && ((bits >> (2 * i)) & 3u) == 3u ? 0u : 255u);
            }
            else if (layout == 2)
            {
                for (int i = 0; i < 16; ++i)
                    add(((b[i / 2] >> ((i & 1) * 4)) & 0xFu) * 17u);
            }
            else
            {
                unsigned palette[8];
                palette[0] = b[0]; palette[1] = b[1];
                if (palette[0] > palette[1])
                    for (int i = 1; i < 7; ++i)
                        palette[i + 1] = ((7 - i) * palette[0] + i * palette[1]) / 7;
                else
                {
                    for (int i = 1; i < 5; ++i)
                        palette[i + 1] = ((5 - i) * palette[0] + i * palette[1]) / 5;
                    palette[6] = 0; palette[7] = 255;
                }
                uint64_t bits = 0;
                for (int i = 0; i < 6; ++i)
                    bits |= static_cast<uint64_t>(b[2 + i]) << (8 * i);
                for (int i = 0; i < 16; ++i)
                    add(palette[(bits >> (3 * i)) & 7u]);
            }
        }
}
static UINT requests = 0;
// 1 = smoke, 0 = not smoke, -1 = not known yet.
static int Classify(ID3D11DeviceContext* context, ID3D11Texture2D* texture,
    uint64_t frame, float minCoverage)
{
    if (budgetFrame != frame) { budgetFrame = frame; requests = 0; }
    auto it = entries.find(texture);
    if (it == entries.end())
    {
        if (requests >= 4 || entries.size() > 4096) return -1;
        ++requests;
        Entry e;
        D3D11_TEXTURE2D_DESC d{};
        texture->GetDesc(&d);
        const DXGI_FORMAT f = d.Format;
        UINT mip = 0;
        while (mip + 1 < d.MipLevels && (d.Width >> (mip + 1)) >= 8 &&
            (d.Height >> (mip + 1)) >= 8) ++mip;
        const int layout = AlphaLayout(f);
        // Block-compressed levels must hold whole 4x4 blocks.
        e.compressed = layout > 0;
        const bool readable = layout >= 0 && d.SampleDesc.Count == 1 &&
            (layout == 0 || (d.ArraySize == 1 && ((d.Width >> mip) % 4u) == 0 &&
                ((d.Height >> mip) % 4u) == 0 && (d.Width >> mip) >= 4 &&
                (d.Height >> mip) >= 4));
        ID3D11Device* device = nullptr;
        context->GetDevice(&device);
        if (readable && device)
        {
            D3D11_TEXTURE2D_DESC sd{};
            sd.Width = (std::max)(1u, d.Width >> mip);
            sd.Height = (std::max)(1u, d.Height >> mip);
            sd.MipLevels = sd.ArraySize = 1;
            sd.Format = f;
            sd.SampleDesc.Count = 1;
            sd.Usage = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (SUCCEEDED(device->CreateTexture2D(&sd, nullptr, &e.staging)) && e.staging)
            {
                context->CopySubresourceRegion(e.staging, 0, 0, 0, 0, texture,
                    D3D11CalcSubresource(mip, 0, d.MipLevels), nullptr);
                e.requested = frame;
            }
            else e.state = 2;
        }
        else e.state = 2;
        if (device) device->Release();
        it = entries.emplace(texture, e).first;
        if (e.state == 2)
            ContextLog("[SMOKE] TEXTURE " + std::to_string(reinterpret_cast<uintptr_t>(texture)) +
                " unreadable format; treated as smoke");
    }
    Entry& e = it->second;
    if (e.state == 0 && e.staging && frame >= e.requested + 2)
    {
        D3D11_MAPPED_SUBRESOURCE m{};
        const HRESULT hr = context->Map(e.staging, 0, D3D11_MAP_READ,
            D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr != DXGI_ERROR_WAS_STILL_DRAWING)
        {
            if (SUCCEEDED(hr) && m.pData)
            {
                D3D11_TEXTURE2D_DESC sd{};
                e.staging->GetDesc(&sd);
                double sum = 0.0, holes = 0.0;
                ReadAlpha(AlphaLayout(sd.Format),
                    static_cast<const unsigned char*>(m.pData), m.RowPitch,
                    sd.Width, sd.Height, sum, holes);
                context->Unmap(e.staging, 0);
                e.coverage = static_cast<float>(sum / (255.0 * sd.Width * sd.Height));
                e.holes = static_cast<float>(holes / (double(sd.Width) * sd.Height));
                e.state = 1;
                ContextLog("[SMOKE] TEXTURE " + std::to_string(reinterpret_cast<uintptr_t>(texture)) +
                    " Coverage=" + std::to_string(e.coverage) +
                    " Holes=" + std::to_string(e.holes) +
                    " Smoke=" + std::to_string(e.compressed ||
                        e.coverage >= minCoverage ? 1 : 0));
            }
            else e.state = 2;
            e.staging->Release();
            e.staging = nullptr;
        }
    }
    if (e.state == 2) return 1;
    if (e.state == 0) return -1;
    // Compressed textures were always taken as smoke before their alpha
    // could be read; keep that so smoke detection is unchanged.
    if (e.compressed) return 1;
    return e.coverage >= minCoverage ? 1 : 0;
}
// 1 = a cut-out texture (more than maxHoles of it transparent), 0 = solid
// or unreadable, -1 = not known yet.
static int Cutout(ID3D11DeviceContext* context, ID3D11Texture2D* texture,
    uint64_t frame, float maxHoles)
{
    Classify(context, texture, frame, 0.0f);
    auto it = entries.find(texture);
    if (it == entries.end() || it->second.state == 0) return -1;
    if (it->second.state == 2) return 0;
    return it->second.holes > maxHoles ? 1 : 0;
}
} // namespace SmokeTextures

// The game's particle sprites: vertex size and texture width as configured
// (the cold mist and steam use 24-byte vertices and 64x64 textures).
static bool SmokeIsParticle(ID3D11DeviceContext* context, bool checkTexture)
{
    if (!g_smokeConfig.particleStride) return false;
    const DrawVB0Info& vb0 = DrawStateVB0(context);
    if (!vb0.ptr || vb0.stride != g_smokeConfig.particleStride) return false;
    if (!checkTexture) return true;
    ID3D11ShaderResourceView* t0 = nullptr;
    context->PSGetShaderResources(0, 1, &t0);
    bool smoke = false;
    if (t0)
    {
        ID3D11Resource* r = nullptr;
        t0->GetResource(&r);
        D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
        if (r) r->GetType(&dim);
        if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        {
            auto* texture = static_cast<ID3D11Texture2D*>(r);
            D3D11_TEXTURE2D_DESC d{};
            texture->GetDesc(&d);
            smoke = (!g_smokeConfig.particleTexture ||
                    d.Width == g_smokeConfig.particleTexture) &&
                (g_smokeConfig.minCoverage <= 0.0f ||
                 SmokeTextures::Classify(context, texture,
                    g_frame.load(std::memory_order_relaxed),
                    g_smokeConfig.minCoverage) == 1);
        }
        if (r) r->Release();
        t0->Release();
    }
    return smoke;
}
// Alpha-blended, depth-tested and not writing depth: smoke, not sparks.
static bool SmokeBlendMatches(ID3D11DeviceContext* context)
{
    const DrawBlendInfo& b = DrawStateBlend(context);
    if (!b.hasState || !b.blendEnable || b.srcBlend != D3D11_BLEND_SRC_ALPHA ||
        b.destBlend != D3D11_BLEND_INV_SRC_ALPHA || b.blendOp != D3D11_BLEND_OP_ADD)
        return false;
    const DrawDepthInfo& d = DrawStateDepth(context);
    return d.hasState && d.zeroWrite;
}

static void RunSmokePass(ID3D11DeviceContext* context, uint64_t frame)
{
    GpuProfiler::Mark(context, "Smoke");
    // Volumetric smoke, from the smoke sprites captured during the
    // world draws, shadowed toward the engine's lights.
    SmokeLoadConfig();
    if (g_smokeConfig.enabled && g_dlssWorldColorTexture &&
        g_dlssWorldColorSRV && g_dlssWorldDepthSRV &&
        g_smoke.DrawsForFrame(frame))
    {
        float smokeProjection[16]{}, smokeView[16]{}, smokeCamera[3]{};
        float smokeLights[32][4]{};
        UINT smokeLightCount = 0;
        // The lights are gathered from whatever objects are drawn,
        // so the list changes as the camera turns. Lights are kept
        // for five seconds after they were last seen, so shadows do
        // not jump or flicker when an object leaves the view.
        struct KnownLight { float p[4]; uint64_t seen; };
        static KnownLight known[32];
        static UINT knownCount = 0;
        if (g_giEngineLights.frame == frame)
            for (UINT i = 0; i < g_giEngineLights.count && i < 32u; ++i)
            {
                const float* c = g_giEngineLights.color[i];
                const float* at = g_giEngineLights.position[i];
                const float strength = 0.2126f * c[0] + 0.7152f * c[1] +
                    0.0722f * c[2];
                if (!(strength > 0.0f)) continue;
                UINT slot = knownCount;
                for (UINT k = 0; k < knownCount; ++k)
                {
                    const float dx = known[k].p[0] - at[0];
                    const float dy = known[k].p[1] - at[1];
                    const float dz = known[k].p[2] - at[2];
                    if (dx * dx + dy * dy + dz * dz < 2.25f) { slot = k; break; }
                }
                if (slot == knownCount)
                {
                    if (knownCount < 32u) ++knownCount;
                    else
                    {
                        slot = 0;
                        for (UINT k = 1; k < knownCount; ++k)
                            if (known[k].seen < known[slot].seen) slot = k;
                    }
                }
                std::memcpy(known[slot].p, at, sizeof(float) * 3);
                known[slot].p[3] = strength;
                known[slot].seen = frame;
            }
        for (UINT k = 0; k < knownCount;)
        {
            if (frame > known[k].seen + 300) known[k] = known[--knownCount];
            else ++k;
        }
        for (UINT k = 0; k < knownCount; ++k)
        {
            std::memcpy(smokeLights[smokeLightCount], known[k].p, sizeof(float) * 4);
            ++smokeLightCount;
        }
        // The eight strongest by strength over distance to the camera.
        bool smoked = false;
        if (GetCurrentWorldCameraState(smokeProjection, smokeView,
                smokeCamera, nullptr))
        {
            auto score = [&](const float* l) {
                const float dx = l[0] - smokeCamera[0];
                const float dy = l[1] - smokeCamera[1];
                const float dz = l[2] - smokeCamera[2];
                return l[3] / (1.0f + dx * dx + dy * dy + dz * dz);
            };
            for (UINT i = 0; i < smokeLightCount; ++i)
                for (UINT j = i + 1; j < smokeLightCount; ++j)
                    if (score(smokeLights[j]) > score(smokeLights[i]))
                        for (int k = 0; k < 4; ++k)
                            std::swap(smokeLights[i][k], smokeLights[j][k]);
            smoked = g_smoke.Execute(context, frame,
                g_dlssWorldColorSRV, g_dlssWorldDepthSRV,
                smokeProjection, smokeView, smokeLights,
                (std::min)(smokeLightCount, SmokeVolume::kLights),
                g_smokeConfig, g_originalExecuteCommandList);
            if (smoked)
                context->CopyResource(g_dlssWorldColorTexture,
                    g_smoke.Output());
        }
        static uint64_t smokeLogs = 0, smokeFailures = 0;
        if (++smokeLogs <= 8 || smokeLogs % 600 == 0 ||
            (!smoked && ++smokeFailures <= 8))
            ContextLog("[SMOKE] Frame=" + std::to_string(frame) +
                " Draws=" + std::to_string(g_smoke.DrawsForFrame(frame)) +
                " Lights=" + std::to_string(smokeLightCount) +
                " Applied=" + std::to_string(smoked ? 1 : 0) +
                " Error=" + g_smoke.Error());
    }
}

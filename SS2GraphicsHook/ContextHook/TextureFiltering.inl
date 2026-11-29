// ContextHook/TextureFiltering.inl
// Automatic negative mip-LOD bias for DLSS/FSR upscaling and optional 16x
// anisotropic filtering on world textures ([Upscaling] AutoMipBias,
// MipBiasOffset, AnisotropicFiltering).
//
// Applied lazily in HookPSSetSamplers during the world pass (bypassed during
// internal hook passes and post-process/HUD), so changes in the F11 menu or
// resolution/mode changes take effect live without restarting the game.
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

struct TextureFilteringConfig
{
    bool autoMipBias = true;
    float mipBiasOffset = 0.0f;
    UINT anisotropy = 16; // 0 = game default, 2..16 = forced AF
};
static TextureFilteringConfig g_textureFilteringConfig{};

struct TextureFilteringState
{
    struct Entry
    {
        ID3D11SamplerState* original = nullptr;
        ID3D11SamplerState* replacement = nullptr; // nullptr = inspected, leave untouched
    };
    static constexpr UINT kMaxEntries = 64;
    Entry entries[kMaxEntries]{};
    UINT count = 0;
    ID3D11Device* device = nullptr;
    uint64_t activeKey = UINT64_MAX;
};
static TextureFilteringState g_textureFiltering{};

static void TextureFilteringReleaseCache()
{
    auto& s = g_textureFiltering;
    for (UINT i = 0; i < s.count; ++i)
    {
        if (s.entries[i].replacement)
        {
            s.entries[i].replacement->Release();
            s.entries[i].replacement = nullptr;
        }
        if (s.entries[i].original)
        {
            s.entries[i].original->Release();
            s.entries[i].original = nullptr;
        }
    }
    s.count = 0;
    s.device = nullptr;
    s.activeKey = UINT64_MAX;
}

static void TextureFilteringLoadConfig()
{
    static unsigned loadedGeneration = UINT_MAX;
    if (loadedGeneration == g_configGeneration) return;
    const std::wstring& path = HookIniPath();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    loadedGeneration = g_configGeneration;
    auto& cfg = g_textureFilteringConfig;
    cfg = TextureFilteringConfig{};
    const wchar_t* section = L"Upscaling";
    cfg.autoMipBias = GetPrivateProfileIntW(section, L"AutoMipBias", 1,
        path.c_str()) != 0;
    {
        wchar_t text[64]{};
        GetPrivateProfileStringW(section, L"MipBiasOffset", L"0.0", text,
            static_cast<DWORD>(_countof(text)), path.c_str());
        wchar_t* end = nullptr;
        const double value = std::wcstod(text, &end);
        if (end != text && std::isfinite(value))
            cfg.mipBiasOffset = static_cast<float>(
                (std::max)(-1.5, (std::min)(1.0, value)));
    }
    const UINT af = static_cast<UINT>(GetPrivateProfileIntW(section,
        L"AnisotropicFiltering", 16, path.c_str()));
    cfg.anisotropy = af >= 2u ? (std::min<UINT>)(D3D11_MAX_MAXANISOTROPY, af) : 0u;
    ContextLog("[TEXTURE] CONFIG AutoMipBias=" +
        std::to_string(cfg.autoMipBias ? 1 : 0) +
        " MipBiasOffset=" + std::to_string(cfg.mipBiasOffset) +
        " AnisotropicFiltering=" + std::to_string(cfg.anisotropy));
}

static bool TextureFilteringRemapSamplers(ID3D11DeviceContext* context,
    ID3D11SamplerState* const* originals, UINT count,
    ID3D11SamplerState** outRemapped)
{
    TextureFilteringLoadConfig();
    const auto& cfg = g_textureFilteringConfig;

    float autoBias = 0.0f;
    const uint32_t renderH = DLSSRenderHeight();
    const uint32_t outputH = DLSSOutputHeight();
    if (cfg.autoMipBias &&
        ss2ngx::GetDLSSMode() != ss2ngx::DLSSMode::Native &&
        renderH > 0u && outputH > renderH)
    {
        autoBias = std::log2(static_cast<float>(renderH) /
            static_cast<float>(outputH));
    }
    const float deltaBias = autoBias + cfg.mipBiasOffset;
    const UINT targetAniso = cfg.anisotropy;
    if (targetAniso < 2u && std::fabs(deltaBias) <= 0.0005f)
        return false;

    const int32_t biasMilli = static_cast<int32_t>(std::lround(deltaBias * 1000.0f));
    const uint64_t key =
        (static_cast<uint64_t>(static_cast<uint32_t>(biasMilli)) << 16) |
        static_cast<uint64_t>(targetAniso & 0xffffu);

    auto& s = g_textureFiltering;
    if (s.activeKey != key)
    {
        TextureFilteringReleaseCache();
        s.activeKey = key;
        ContextLog("[TEXTURE] ACTIVE Render=" + std::to_string(DLSSRenderWidth()) +
            "x" + std::to_string(renderH) +
            " Output=" + std::to_string(DLSSOutputWidth()) +
            "x" + std::to_string(outputH) +
            " MipLODBias=" + std::to_string(deltaBias) +
            " Anisotropy=" + std::to_string(targetAniso));
    }

    bool anyChanged = false;
    ID3D11Device* device = nullptr;
    for (UINT i = 0; i < count; ++i)
    {
        ID3D11SamplerState* orig = originals[i];
        outRemapped[i] = orig;
        if (!orig) continue;

        ID3D11SamplerState* replacement = nullptr;
        bool found = false;
        for (UINT e = 0; e < s.count; ++e)
        {
            if (s.entries[e].original == orig)
            {
                replacement = s.entries[e].replacement;
                found = true;
                break;
            }
        }
        if (!found)
        {
            if (!device) context->GetDevice(&device);
            if (!device) continue;
            if (s.device && s.device != device)
            {
                TextureFilteringReleaseCache();
                s.activeKey = key;
            }
            s.device = device;

            D3D11_SAMPLER_DESC desc{};
            orig->GetDesc(&desc);
            // Only enhance standard linear/anisotropic texture samplers; never
            // alter point-filtered, comparison (shadow), or min/max samplers.
            const bool eligible =
                desc.Filter == D3D11_FILTER_MIN_MAG_MIP_LINEAR ||
                desc.Filter == D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT ||
                desc.Filter == D3D11_FILTER_ANISOTROPIC;
            if (eligible)
            {
                D3D11_SAMPLER_DESC mod = desc;
                if (targetAniso >= 2u)
                {
                    mod.Filter = D3D11_FILTER_ANISOTROPIC;
                    mod.MaxAnisotropy = (std::min<UINT>)(D3D11_MAX_MAXANISOTROPY,
                        (std::max<UINT>)(mod.MaxAnisotropy, targetAniso));
                }
                if (std::fabs(deltaBias) > 0.0005f && desc.MaxLOD > desc.MinLOD)
                {
                    mod.MipLODBias = (std::max)(-3.0f,
                        (std::min)(3.0f, desc.MipLODBias + deltaBias));
                }
                const bool changed = mod.Filter != desc.Filter ||
                    mod.MaxAnisotropy != desc.MaxAnisotropy ||
                    std::fabs(mod.MipLODBias - desc.MipLODBias) > 0.0005f;
                if (changed)
                {
                    if (FAILED(device->CreateSamplerState(&mod, &replacement)))
                        replacement = nullptr;
                }
            }
            if (s.count >= TextureFilteringState::kMaxEntries)
            {
                TextureFilteringReleaseCache();
                s.activeKey = key;
                s.device = device;
            }
            orig->AddRef();
            s.entries[s.count++] = { orig, replacement };
        }
        if (replacement)
        {
            outRemapped[i] = replacement;
            anyChanged = true;
        }
    }
    if (device) device->Release();
    return anyChanged;
}

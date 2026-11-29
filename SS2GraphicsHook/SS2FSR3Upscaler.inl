// SS2FSR3Upscaler.inl
// AMD FidelityFX Super Resolution 3.1 (upscaler only) on Direct3D 11.
//
// Included by SS2FSR2Backend.cpp; not compiled on its own.
//
// AMD ships FSR 3.1 for D3D12 and Vulkan only. This is a port of the SDK's
// host code (upscalers/fsr3/internal/ffx_fsr3upscaler.cpp, FSR 3.1.6, MIT)
// to D3D11: the same resources, constants, clears and passes in the same
// order, with AMD's own HLSL compiled for shader model 5.0 at run time
// (third_party/FSR3/ffx_fsr3upscaler_shaders.inl, cached on disk in
// SS2ShaderCache). Shader bindings are matched by name through D3D
// reflection, as the SDK's backends do.
//
// Compiling takes a few seconds the first time, so it runs on a worker
// thread; the caller keeps using FSR 2 until FSR 3.1 is ready, and for
// good if FSR 3.1 cannot run here (the log says why).
//
// Fixed choices for SS2: render-resolution motion vectors without jitter,
// no frame generation, no auto-generated reactive mask, 32-bit maths,
// reference Lanczos (the SDK's choice outside AMD wave32/64 hardware).
//
// Portions Copyright (C) 2026 Advanced Micro Devices, Inc., MIT licence
// (third_party/FSR3/LICENSE.txt).

namespace ss2fsr3
{
namespace
{
#include "third_party/FSR3/ffx_fsr3upscaler_shaders.inl"

    template<class T> void Release3(T*& p) { if (p) { p->Release(); p = nullptr; } }

    // ---- Resources ---------------------------------------------------------

    // Names the shaders bind, resolved per frame to a texture.
    enum Res : uint8_t
    {
        R_INPUT_COLOR, R_INPUT_DEPTH, R_INPUT_MOTION, R_INPUT_EXPOSURE, R_FRAME_INFO,
        R_REACTIVE, R_TRANSPARENCY, R_RECONSTRUCTED_DEPTH, R_DILATED_MOTION,
        R_DILATED_DEPTH, R_INTERNAL_UPSCALED, R_ACCUMULATION, R_LUMA_HISTORY,
        R_RCAS_INPUT, R_LANCZOS_LUT, R_SPD_MIPS, R_DILATED_REACTIVE, R_NEW_LOCKS,
        R_FARTHEST_DEPTH, R_FARTHEST_DEPTH_MIP1, R_SHADING_CHANGE, R_CURRENT_LUMA,
        R_PREVIOUS_LUMA, R_LUMA_INSTABILITY, R_OUTPUT, R_SPD_ATOMIC,
        R_SPD_MIP0, R_SPD_MIP1, R_SPD_MIP2, R_SPD_MIP3, R_SPD_MIP4, R_SPD_MIP5,
        R_COUNT
    };
    struct NamedRes { const char* name; Res res; };
    const NamedRes kSrvNames[] = {
        { "r_input_color_jittered", R_INPUT_COLOR }, { "r_input_motion_vectors", R_INPUT_MOTION },
        { "r_input_depth", R_INPUT_DEPTH }, { "r_input_exposure", R_INPUT_EXPOSURE },
        { "r_frame_info", R_FRAME_INFO }, { "r_reactive_mask", R_REACTIVE },
        { "r_transparency_and_composition_mask", R_TRANSPARENCY },
        { "r_reconstructed_previous_nearest_depth", R_RECONSTRUCTED_DEPTH },
        { "r_dilated_motion_vectors", R_DILATED_MOTION }, { "r_dilated_depth", R_DILATED_DEPTH },
        { "r_internal_upscaled_color", R_INTERNAL_UPSCALED }, { "r_accumulation", R_ACCUMULATION },
        { "r_luma_history", R_LUMA_HISTORY }, { "r_rcas_input", R_RCAS_INPUT },
        { "r_lanczos_lut", R_LANCZOS_LUT }, { "r_spd_mips", R_SPD_MIPS },
        { "r_dilated_reactive_masks", R_DILATED_REACTIVE }, { "r_new_locks", R_NEW_LOCKS },
        { "r_farthest_depth", R_FARTHEST_DEPTH }, { "r_farthest_depth_mip1", R_FARTHEST_DEPTH_MIP1 },
        { "r_shading_change", R_SHADING_CHANGE }, { "r_current_luma", R_CURRENT_LUMA },
        { "r_previous_luma", R_PREVIOUS_LUMA }, { "r_luma_instability", R_LUMA_INSTABILITY },
    };
    const NamedRes kUavNames[] = {
        { "rw_reconstructed_previous_nearest_depth", R_RECONSTRUCTED_DEPTH },
        { "rw_dilated_motion_vectors", R_DILATED_MOTION }, { "rw_dilated_depth", R_DILATED_DEPTH },
        { "rw_internal_upscaled_color", R_INTERNAL_UPSCALED }, { "rw_accumulation", R_ACCUMULATION },
        { "rw_luma_history", R_LUMA_HISTORY }, { "rw_upscaled_output", R_OUTPUT },
        { "rw_dilated_reactive_masks", R_DILATED_REACTIVE }, { "rw_frame_info", R_FRAME_INFO },
        { "rw_spd_global_atomic", R_SPD_ATOMIC }, { "rw_new_locks", R_NEW_LOCKS },
        { "rw_shading_change", R_SHADING_CHANGE }, { "rw_farthest_depth", R_FARTHEST_DEPTH },
        { "rw_farthest_depth_mip1", R_FARTHEST_DEPTH_MIP1 }, { "rw_current_luma", R_CURRENT_LUMA },
        { "rw_luma_instability", R_LUMA_INSTABILITY },
        { "rw_spd_mip0", R_SPD_MIP0 }, { "rw_spd_mip1", R_SPD_MIP1 }, { "rw_spd_mip2", R_SPD_MIP2 },
        { "rw_spd_mip3", R_SPD_MIP3 }, { "rw_spd_mip4", R_SPD_MIP4 }, { "rw_spd_mip5", R_SPD_MIP5 },
    };
    enum Cb : uint8_t { CB_MAIN, CB_SPD, CB_RCAS, CB_COUNT };
    const char* const kCbNames[CB_COUNT] = { "cbFSR3Upscaler", "cbSPD", "cbRCAS" };
    const char* const kSamplerNames[2] = { "s_PointClamp", "s_LinearClamp" };

    // Textures this port owns (the SDK's internal and shared resources).
    enum Tex : uint8_t
    {
        T_ACCUMULATION_1, T_ACCUMULATION_2, T_LUMA_1, T_LUMA_2, T_INTERMEDIATE,
        T_SHADING_CHANGE, T_NEW_LOCKS, T_UPSCALED_1, T_UPSCALED_2, T_SPD_MIPS,
        T_FARTHEST_DEPTH_MIP1, T_LUMA_HISTORY_1, T_LUMA_HISTORY_2, T_SPD_ATOMIC,
        T_DILATED_REACTIVE, T_LANCZOS_LUT, T_DEFAULT_REACTIVE, T_DEFAULT_EXPOSURE,
        T_FRAME_INFO, T_DILATED_DEPTH, T_DILATED_MOTION, T_RECONSTRUCTED_DEPTH,
        T_COUNT, T_NONE = 0xff
    };
    struct Owned
    {
        ID3D11Texture2D* texture = nullptr;
        ID3D11ShaderResourceView* srv = nullptr;
        ID3D11UnorderedAccessView* uav = nullptr;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    };

    // ---- Pipelines ---------------------------------------------------------

    enum Pass : uint8_t
    {
        P_PREPARE_INPUTS, P_LUMA_PYRAMID, P_SHADING_CHANGE_PYRAMID, P_SHADING_CHANGE,
        P_PREPARE_REACTIVITY, P_LUMA_INSTABILITY, P_ACCUMULATE, P_ACCUMULATE_SHARPEN,
        P_RCAS, P_COUNT
    };
    const char* const kPassFiles[P_COUNT] = {
        "ffx_fsr3upscaler_prepare_inputs_pass.hlsl", "ffx_fsr3upscaler_luma_pyramid_pass.hlsl",
        "ffx_fsr3upscaler_shading_change_pyramid_pass.hlsl", "ffx_fsr3upscaler_shading_change_pass.hlsl",
        "ffx_fsr3upscaler_prepare_reactivity_pass.hlsl", "ffx_fsr3upscaler_luma_instability_pass.hlsl",
        "ffx_fsr3upscaler_accumulate_pass.hlsl", "ffx_fsr3upscaler_accumulate_pass.hlsl",
        "ffx_fsr3upscaler_rcas_pass.hlsl",
    };
    const char* const kPassNames[P_COUNT] = { "PrepareInputs", "LumaPyramid",
        "ShadingChangePyramid", "ShadingChange", "PrepareReactivity", "LumaInstability",
        "Accumulate", "AccumulateSharpen", "RCAS" };

    struct Bind { uint8_t slot, what; };
    struct Layout
    {
        std::vector<Bind> srvs, uavs, cbs, samplers;
        uint32_t srvEnd = 0, uavEnd = 0;
    };
    struct Pipeline
    {
        ID3D11ComputeShader* cs = nullptr;
        Layout layout;
    };

    // Permutation key: what the shaders are compiled for.
    uint32_t Key(bool hdr, bool inverted) { return (hdr ? 1u : 0u) | (inverted ? 2u : 0u); }

    // ---- Shader sources and compiling -------------------------------------

    const std::vector<std::pair<std::string, std::string>>& Sources()
    {
        static const std::vector<std::pair<std::string, std::string>> files = [] {
            std::vector<std::pair<std::string, std::string>> out;
            for (const auto& f : kFsr3ShaderFiles)
            {
                std::string text;
                for (const char* const* c = f.chunks; *c; ++c) text += *c;
                out.emplace_back(f.name, std::move(text));
            }
            return out;
        }();
        return files;
    }
    const std::string* FindSource(const char* name)
    {
        const char* base = name;
        for (const char* p = name; *p; ++p) if (*p == '/' || *p == '\\') base = p + 1;
        for (const auto& f : Sources()) if (f.first == base) return &f.second;
        return nullptr;
    }

    class Includes final : public ID3DInclude
    {
    public:
        HRESULT __stdcall Open(D3D_INCLUDE_TYPE, LPCSTR name, LPCVOID, LPCVOID* data, UINT* bytes) override
        {
            const std::string* text = name ? FindSource(name) : nullptr;
            if (!text || !data || !bytes) return E_FAIL;
            *data = text->data();
            *bytes = static_cast<UINT>(text->size());
            return S_OK;
        }
        HRESULT __stdcall Close(LPCVOID) override { return S_OK; }
    };

    uint64_t Mix(uint64_t h, const void* data, size_t n)
    {
        const auto* b = static_cast<const unsigned char*>(data);
        for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; }
        h ^= 0xffu; h *= 1099511628211ull;
        return h;
    }
    uint64_t SourcesHash()
    {
        static const uint64_t hash = [] {
            uint64_t h = 1469598103934665603ull;
            const char tag[] = "SS2 FSR 3.1.6 DX11 v1 O3";
            h = Mix(h, tag, sizeof(tag));
            for (const auto& f : Sources())
            { h = Mix(h, f.first.data(), f.first.size()); h = Mix(h, f.second.data(), f.second.size()); }
            return h;
        }();
        return hash;
    }

    bool Reflect(ID3DBlob* blob, Layout& layout, std::string& error)
    {
        ID3D11ShaderReflection* reflection = nullptr;
        if (FAILED(D3DReflect(blob->GetBufferPointer(), blob->GetBufferSize(),
                IID_ID3D11ShaderReflection, reinterpret_cast<void**>(&reflection))) || !reflection)
        { error = "shader reflection failed"; return false; }
        D3D11_SHADER_DESC desc{};
        reflection->GetDesc(&desc);
        layout = Layout{};
        bool ok = true;
        for (UINT i = 0; i < desc.BoundResources && ok; ++i)
        {
            D3D11_SHADER_INPUT_BIND_DESC b{};
            if (FAILED(reflection->GetResourceBindingDesc(i, &b)) || !b.Name) continue;
            const std::string name = b.Name;
            const auto slot = static_cast<uint8_t>(b.BindPoint);
            int found = -1;
            switch (b.Type)
            {
            case D3D_SIT_CBUFFER:
                for (int k = 0; k < CB_COUNT; ++k) if (name == kCbNames[k]) found = k;
                if (found >= 0) layout.cbs.push_back({ slot, static_cast<uint8_t>(found) });
                break;
            case D3D_SIT_SAMPLER:
                for (int k = 0; k < 2; ++k) if (name == kSamplerNames[k]) found = k;
                if (found >= 0) layout.samplers.push_back({ slot, static_cast<uint8_t>(found) });
                break;
            case D3D_SIT_TEXTURE:
                for (const auto& n : kSrvNames) if (name == n.name) found = n.res;
                if (found >= 0)
                {
                    layout.srvs.push_back({ slot, static_cast<uint8_t>(found) });
                    layout.srvEnd = (std::max)(layout.srvEnd, b.BindPoint + 1u);
                }
                break;
            case D3D_SIT_UAV_RWTYPED:
                for (const auto& n : kUavNames) if (name == n.name) found = n.res;
                if (found >= 0)
                {
                    layout.uavs.push_back({ slot, static_cast<uint8_t>(found) });
                    layout.uavEnd = (std::max)(layout.uavEnd, b.BindPoint + 1u);
                }
                break;
            default:
                break;
            }
            if (found < 0) { error = "unknown shader binding " + name; ok = false; }
        }
        reflection->Release();
        return ok;
    }

    // One permutation's shaders, compiled off the render thread. Only
    // D3DCompile/D3DReflect run there; the D3D objects are made by Install.
    struct Job
    {
        uint32_t key = 0;
        std::wstring cacheDirectory;
        std::atomic<int> state{ 0 };           // 0 running, 1 done, 2 failed
        std::atomic<bool> cancel{ false };
        ID3DBlob* blobs[P_COUNT]{};
        Layout layouts[P_COUNT];
        std::string error;
        std::mutex logLock;
        std::vector<std::string> log;
        std::thread thread;

        void Log(std::string text) { std::lock_guard<std::mutex> lock(logLock); log.push_back(std::move(text)); }
        ~Job() { for (auto*& b : blobs) Release3(b); }
    };

    std::wstring CacheFile(const std::wstring& directory, uint64_t key)
    {
        if (directory.empty()) return std::wstring();
        CreateDirectoryW(directory.c_str(), nullptr);
        wchar_t name[48]{};
        swprintf_s(name, _countof(name), L"\\fsr3_%016llx.dxbc", static_cast<unsigned long long>(key));
        return directory + name;
    }

    bool LoadCached(const std::wstring& path, ID3DBlob** blob)
    {
        if (path.empty()) return false;
        FILE* file = nullptr;
        if (_wfopen_s(&file, path.c_str(), L"rb") != 0 || !file) return false;
        std::fseek(file, 0, SEEK_END);
        const long size = std::ftell(file);
        std::fseek(file, 0, SEEK_SET);
        bool ok = false;
        if (size > 32 && size < 16 * 1024 * 1024 && SUCCEEDED(D3DCreateBlob(static_cast<SIZE_T>(size), blob)) && *blob)
        {
            ok = std::fread((*blob)->GetBufferPointer(), 1, static_cast<size_t>(size), file) == static_cast<size_t>(size) &&
                std::memcmp((*blob)->GetBufferPointer(), "DXBC", 4) == 0 &&
                *reinterpret_cast<const uint32_t*>(
                    static_cast<const char*>((*blob)->GetBufferPointer()) + 24) ==
                    static_cast<uint32_t>(size);
            if (!ok) Release3(*blob);
        }
        std::fclose(file);
        return ok;
    }

    void Compile(Job& job)
    {
        Includes includes;
        const bool hdr = (job.key & 1u) != 0, inverted = (job.key & 2u) != 0;
        const auto start = std::chrono::steady_clock::now();
        int compiled = 0;
        for (int p = 0; p < P_COUNT && !job.cancel; ++p)
        {
            const D3D_SHADER_MACRO macros[] = {
                { "FFX_GPU", "1" }, { "FFX_HLSL", "1" }, { "FFX_HALF", "0" },
                { "FFX_SPD_NO_WAVE_OPERATIONS", "1" },
                { "FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE", "0" },
                { "FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT", hdr ? "1" : "0" },
                { "FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS", "1" },
                { "FFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS", "0" },
                { "FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH", inverted ? "1" : "0" },
                { "FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING", p == P_ACCUMULATE_SHARPEN ? "1" : "0" },
                { nullptr, nullptr } };
            uint64_t key = Mix(SourcesHash(), kPassFiles[p], std::strlen(kPassFiles[p]));
            for (const auto* m = macros; m->Name; ++m)
            { key = Mix(key, m->Name, std::strlen(m->Name)); key = Mix(key, m->Definition, std::strlen(m->Definition)); }
            const std::wstring path = CacheFile(job.cacheDirectory, key);
            ID3DBlob*& blob = job.blobs[p];
            if (!LoadCached(path, &blob))
            {
                const std::string* source = FindSource(kPassFiles[p]);
                if (!source) { job.error = std::string("missing shader source ") + kPassFiles[p]; job.state = 2; return; }
                ID3DBlob* errors = nullptr;
                const auto t0 = std::chrono::steady_clock::now();
                const HRESULT hr = D3DCompile(source->data(), source->size(), kPassFiles[p], macros,
                    &includes, "CS", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &errors);
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                if (FAILED(hr) || !blob)
                {
                    std::string text = errors && errors->GetBufferPointer() ?
                        std::string(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize()) : std::string();
                    if (text.size() > 1500) text.resize(1500);
                    Release3(errors);
                    char code[16]{};
                    std::snprintf(code, sizeof(code), "0x%08lx", static_cast<unsigned long>(hr));
                    job.error = std::string(kPassNames[p]) + " failed to compile (" + code + "): " + text;
                    job.state = 2;
                    return;
                }
                Release3(errors);
                ++compiled;
                job.Log(std::string("[FSR3] Compiled ") + kPassNames[p] + " in " + std::to_string(static_cast<int>(ms)) + " ms");
                if (!path.empty())
                {
                    FILE* file = nullptr;
                    if (_wfopen_s(&file, path.c_str(), L"wb") == 0 && file)
                    {
                        const size_t size = blob->GetBufferSize();
                        const bool written = std::fwrite(blob->GetBufferPointer(), 1, size, file) == size;
                        std::fclose(file);
                        if (!written) DeleteFileW(path.c_str());
                    }
                }
            }
            std::string error;
            if (!Reflect(blob, job.layouts[p], error))
            { job.error = std::string(kPassNames[p]) + ": " + error; job.state = 2; return; }
        }
        if (job.cancel) { job.error = "cancelled"; job.state = 2; return; }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        job.Log("[FSR3] Shaders ready (HDR=" + std::to_string(hdr) + " InvertedDepth=" + std::to_string(inverted) +
            ", " + std::to_string(compiled) + " compiled, " + std::to_string(P_COUNT - compiled) +
            " from cache, " + std::to_string(static_cast<int>(ms)) + " ms)");
        job.state = 1;
    }

    // ---- State -------------------------------------------------------------

    struct Constants
    {
        int32_t renderSize[2], previousFrameRenderSize[2];
        int32_t upscaleSize[2], previousFrameUpscaleSize[2];
        int32_t maxRenderSize[2], maxUpscaleSize[2];
        float deviceToViewDepth[4];
        float jitterOffset[2], previousFrameJitterOffset[2];
        float motionVectorScale[2], downscaleFactor[2];
        float motionVectorJitterCancellation[2];
        float tanHalfFOV, jitterPhaseCount;
        float deltaTime, deltaPreExposure, viewSpaceToMetersFactor, frameIndex;
        float velocityFactor, reactivenessScale, shadingChangeScale;
        float accumulationAddedPerFrame, minDisocclusionAccumulation;
    };
    static_assert(sizeof(Constants) == 148, "must match cbFSR3Upscaler");
    struct SpdConstants { uint32_t mips, numWorkGroups, workGroupOffset[2], renderSize[2], pad[2]; };
    struct RcasConstants { uint32_t config[4]; };

    struct InputView
    {
        ID3D11Texture2D* texture = nullptr;
        ID3D11ShaderResourceView* srv = nullptr;
        ID3D11UnorderedAccessView* uav = nullptr;
        void Reset() { Release3(srv); Release3(uav); texture = nullptr; }
    };

    struct State
    {
        ID3D11Device* device = nullptr;
        uint32_t rw = 0, rh = 0, ow = 0, oh = 0;
        std::wstring cacheDirectory;
        Owned tex[T_COUNT];
        ID3D11UnorderedAccessView* spdMipUav[6]{};
        ID3D11Buffer* cb[CB_COUNT]{};
        ID3D11SamplerState* samplers[2]{};
        Pipeline pipelines[P_COUNT];
        uint32_t installedKey = UINT32_MAX;
        std::shared_ptr<Job> job;
        bool failed = false;
        bool maxUav64 = false;
        std::string failure;
        // Per-frame host state (ffx_fsr3upscaler.cpp).
        Constants constants{};
        bool firstExecution = true;
        uint32_t resourceFrameIndex = 0;
        InputView color, depth, motion, reactive, output;
        std::vector<std::string> pendingLog;
    } s;

    void Fail(std::string why) { s.failed = true; s.failure = std::move(why); }

    void ReleasePipelines()
    {
        for (auto& p : s.pipelines) { Release3(p.cs); p.layout = Layout{}; }
        s.installedKey = UINT32_MAX;
    }

    void StopJob()
    {
        if (!s.job) return;
        s.job->cancel = true;
        if (s.job->thread.joinable()) s.job->thread.join();
        s.job.reset();
    }

    void StartJob(uint32_t key)
    {
        StopJob();
        auto job = std::make_shared<Job>();
        job->key = key;
        job->cacheDirectory = s.cacheDirectory;
        try { job->thread = std::thread([job] { Compile(*job); }); }
        catch (...) { Fail("could not start the shader compile thread"); return; }
        s.job = std::move(job);
    }

    void DrainJobLog()
    {
        if (!s.job) return;
        std::lock_guard<std::mutex> lock(s.job->logLock);
        for (auto& line : s.job->log) s.pendingLog.push_back(std::move(line));
        s.job->log.clear();
    }

    bool Install(Job& job)
    {
        ReleasePipelines();
        for (int p = 0; p < P_COUNT; ++p)
        {
            const Layout& layout = job.layouts[p];
            if (!s.maxUav64 && layout.uavEnd > D3D11_PS_CS_UAV_REGISTER_COUNT)
            { Fail(std::string(kPassNames[p]) + " needs more than 8 UAV slots (needs feature level 11.1)"); return false; }
            if (FAILED(s.device->CreateComputeShader(job.blobs[p]->GetBufferPointer(),
                    job.blobs[p]->GetBufferSize(), nullptr, &s.pipelines[p].cs)))
            { Fail(std::string("CreateComputeShader failed for ") + kPassNames[p]); ReleasePipelines(); return false; }
            s.pipelines[p].layout = layout;
        }
        s.installedKey = job.key;
        return true;
    }

    bool MakeTexture(Tex id, DXGI_FORMAT format, uint32_t w, uint32_t h, bool uav,
        UINT mips = 1, const void* init = nullptr, UINT pitch = 0)
    {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = (std::max)(1u, w); d.Height = (std::max)(1u, h);
        d.MipLevels = mips; d.ArraySize = 1; d.Format = format; d.SampleDesc.Count = 1;
        d.Usage = init ? D3D11_USAGE_IMMUTABLE : D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | (uav ? D3D11_BIND_UNORDERED_ACCESS : 0);
        D3D11_SUBRESOURCE_DATA data{ init, pitch, 0 };
        Owned& o = s.tex[id];
        o.format = format;
        if (FAILED(s.device->CreateTexture2D(&d, init ? &data : nullptr, &o.texture)) ||
            FAILED(s.device->CreateShaderResourceView(o.texture, nullptr, &o.srv)))
            return false;
        if (uav)
        {
            D3D11_UNORDERED_ACCESS_VIEW_DESC u{};
            u.Format = format; u.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D; u.Texture2D.MipSlice = 0;
            if (FAILED(s.device->CreateUnorderedAccessView(o.texture, &u, &o.uav))) return false;
        }
        return true;
    }

    float Lanczos2(float x)
    {
        const float pi = 3.141592653589793f;
        return std::fabs(x) < 1.0e-7f ? 1.0f :
            (std::sin(pi * x) / (pi * x)) * (std::sin(0.5f * pi * x) / (0.5f * pi * x));
    }

    uint16_t ToHalf(float value)
    {
        uint32_t f; std::memcpy(&f, &value, 4);
        const uint32_t sign = (f >> 16) & 0x8000u;
        int32_t exponent = static_cast<int32_t>((f >> 23) & 0xff) - 127 + 15;
        uint32_t mantissa = f & 0x7fffffu;
        if (exponent <= 0)
        {
            if (exponent < -10) return static_cast<uint16_t>(sign);
            mantissa |= 0x800000u;
            return static_cast<uint16_t>(sign | (mantissa >> (14 - exponent)));
        }
        if (exponent >= 31) return static_cast<uint16_t>(sign | 0x7c00u);
        return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exponent) << 10) | (mantissa >> 13));
    }

    bool TypedLoad(DXGI_FORMAT format)
    {
        D3D11_FEATURE_DATA_FORMAT_SUPPORT2 support{ format, 0 };
        return SUCCEEDED(s.device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &support, sizeof(support))) &&
            (support.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0;
    }

    // Views of the caller's textures, kept while the texture stays the same.
    bool InputSrv(InputView& v, ID3D11Texture2D* t, DXGI_FORMAT format)
    {
        if (v.texture == t && v.srv) return true;
        v.Reset();
        D3D11_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = format; d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; d.Texture2D.MipLevels = 1;
        if (FAILED(s.device->CreateShaderResourceView(t, &d, &v.srv))) return false;
        v.texture = t;
        return true;
    }
    bool OutputUav(InputView& v, ID3D11Texture2D* t, DXGI_FORMAT format)
    {
        if (v.texture == t && v.uav) return true;
        v.Reset();
        D3D11_UNORDERED_ACCESS_VIEW_DESC d{};
        d.Format = format; d.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        if (FAILED(s.device->CreateUnorderedAccessView(t, &d, &v.uav))) return false;
        v.texture = t;
        return true;
    }

    void ClearUav(ID3D11DeviceContext* c, ID3D11UnorderedAccessView* uav, DXGI_FORMAT format, const float value[4])
    {
        if (!uav) return;
        // The SDK clears with the bits of the float values; on D3D11 a float
        // clear converts, so integer formats get the bits explicitly.
        if (format == DXGI_FORMAT_R32_UINT)
        {
            UINT bits[4];
            std::memcpy(bits, value, sizeof(bits));
            c->ClearUnorderedAccessViewUint(uav, bits);
        }
        else c->ClearUnorderedAccessViewFloat(uav, value);
    }

    bool Upload(ID3D11DeviceContext* c, ID3D11Buffer* buffer, const void* data, size_t size)
    {
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(c->Map(buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)) || !m.pData) return false;
        std::memcpy(m.pData, data, size);
        c->Unmap(buffer, 0);
        return true;
    }
}

// ---- Public ---------------------------------------------------------------

struct Frame
{
    ID3D11Texture2D* color = nullptr;
    ID3D11Texture2D* depth = nullptr;
    ID3D11Texture2D* motion = nullptr;
    ID3D11Texture2D* reactive = nullptr;   // may be null
    ID3D11Texture2D* output = nullptr;
    DXGI_FORMAT colorFormat = DXGI_FORMAT_UNKNOWN, depthFormat = DXGI_FORMAT_UNKNOWN,
        motionFormat = DXGI_FORMAT_UNKNOWN, reactiveFormat = DXGI_FORMAT_UNKNOWN,
        outputFormat = DXGI_FORMAT_UNKNOWN;
    float jitterX = 0, jitterY = 0;
    float frameTimeMs = 16.6667f;
    float cameraNear = 0.1f, cameraFar = 1000.0f, fovY = 1.0f;
    float viewSpaceToMeters = 1.0f;
    float sharpness = 0.0f;
    bool reset = false, hdr = false, inverted = false, infinite = false, autoExposure = true;
};
enum class Result { Dispatched, Pending, Failed };

void Destroy()
{
    StopJob();
    ReleasePipelines();
    for (auto& o : s.tex) { Release3(o.uav); Release3(o.srv); Release3(o.texture); o.format = DXGI_FORMAT_UNKNOWN; }
    for (auto*& u : s.spdMipUav) Release3(u);
    for (auto*& b : s.cb) Release3(b);
    for (auto*& sm : s.samplers) Release3(sm);
    s.color.Reset(); s.depth.Reset(); s.motion.Reset(); s.reactive.Reset(); s.output.Reset();
    Release3(s.device);
    s.failed = false; s.failure.clear();
    s.constants = Constants{};
    s.firstExecution = true;
    s.resourceFrameIndex = 0;
}

const char* Failure() { return s.failure.c_str(); }

std::vector<std::string> TakeLog()
{
    DrainJobLog();
    std::vector<std::string> out;
    out.swap(s.pendingLog);
    return out;
}

// Creates the resources (render thread, fast). Shaders are compiled when
// Dispatch first learns the permutation it needs.
bool Create(ID3D11Device* device, uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh,
    const std::wstring& cacheDirectory)
{
    Destroy();
    if (!device) { Fail("no device"); return false; }
    s.device = device; device->AddRef();
    s.rw = rw; s.rh = rh; s.ow = ow; s.oh = oh;
    s.cacheDirectory = cacheDirectory;
    const D3D_FEATURE_LEVEL level = device->GetFeatureLevel();
    s.maxUav64 = level >= D3D_FEATURE_LEVEL_11_1;
    if (level < D3D_FEATURE_LEVEL_11_0) { Fail("needs a feature level 11.0 GPU"); return false; }
    // The shaders read back three non-32-bit-scalar UAV formats (D3D 11.3
    // typed UAV loads; any DX12-class GPU has them).
    if (!TypedLoad(DXGI_FORMAT_R16G16_FLOAT) || !TypedLoad(DXGI_FORMAT_R8_UNORM) ||
        !TypedLoad(DXGI_FORMAT_R32G32B32A32_FLOAT))
    { Fail("the GPU/driver lacks typed UAV loads (R16G16_FLOAT, R8_UNORM, R32G32B32A32_FLOAT)"); return false; }
    if (rw < 64 || rh < 64) { Fail("render size too small"); return false; }

    static int16_t lut[128];
    for (int i = 0; i < 128; ++i)
        lut[i] = static_cast<int16_t>(std::lround(Lanczos2(2.0f * i / 127.0f) * 32767.0f));
    const uint8_t zeroByte = 0;
    const float zeroExposure[2] = { 0.0f, 0.0f };
    bool ok =
        MakeTexture(T_ACCUMULATION_1, DXGI_FORMAT_R8_UNORM, rw, rh, true) &&
        MakeTexture(T_ACCUMULATION_2, DXGI_FORMAT_R8_UNORM, rw, rh, true) &&
        MakeTexture(T_LUMA_1, DXGI_FORMAT_R16_FLOAT, rw, rh, true) &&
        MakeTexture(T_LUMA_2, DXGI_FORMAT_R16_FLOAT, rw, rh, true) &&
        MakeTexture(T_INTERMEDIATE, DXGI_FORMAT_R16_FLOAT, rw, rh, true) &&
        MakeTexture(T_SHADING_CHANGE, DXGI_FORMAT_R8_UNORM, rw / 2, rh / 2, true) &&
        MakeTexture(T_NEW_LOCKS, DXGI_FORMAT_R8_UNORM, ow, oh, true) &&
        MakeTexture(T_UPSCALED_1, DXGI_FORMAT_R16G16B16A16_FLOAT, ow, oh, true) &&
        MakeTexture(T_UPSCALED_2, DXGI_FORMAT_R16G16B16A16_FLOAT, ow, oh, true) &&
        MakeTexture(T_SPD_MIPS, DXGI_FORMAT_R16G16_FLOAT, rw / 2, rh / 2, true, 0) &&
        MakeTexture(T_FARTHEST_DEPTH_MIP1, DXGI_FORMAT_R16_FLOAT, rw / 2, rh / 2, true) &&
        MakeTexture(T_LUMA_HISTORY_1, DXGI_FORMAT_R16G16B16A16_FLOAT, rw, rh, true) &&
        MakeTexture(T_LUMA_HISTORY_2, DXGI_FORMAT_R16G16B16A16_FLOAT, rw, rh, true) &&
        MakeTexture(T_SPD_ATOMIC, DXGI_FORMAT_R32_UINT, 1, 1, true) &&
        MakeTexture(T_DILATED_REACTIVE, DXGI_FORMAT_R8G8B8A8_UNORM, rw, rh, true) &&
        MakeTexture(T_LANCZOS_LUT, DXGI_FORMAT_R16_SNORM, 128, 1, false, 1, lut, sizeof(lut)) &&
        MakeTexture(T_DEFAULT_REACTIVE, DXGI_FORMAT_R8_UNORM, 1, 1, false, 1, &zeroByte, 1) &&
        MakeTexture(T_DEFAULT_EXPOSURE, DXGI_FORMAT_R32G32_FLOAT, 1, 1, false, 1, zeroExposure, sizeof(zeroExposure)) &&
        MakeTexture(T_FRAME_INFO, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 1, true) &&
        MakeTexture(T_DILATED_DEPTH, DXGI_FORMAT_R32_FLOAT, rw, rh, true) &&
        MakeTexture(T_DILATED_MOTION, DXGI_FORMAT_R16G16_FLOAT, rw, rh, true) &&
        MakeTexture(T_RECONSTRUCTED_DEPTH, DXGI_FORMAT_R32_UINT, rw, rh, true);
    if (ok)
    {
        D3D11_TEXTURE2D_DESC d{};
        s.tex[T_SPD_MIPS].texture->GetDesc(&d);
        ok = d.MipLevels >= 6;
        for (UINT mip = 0; ok && mip < 6; ++mip)
        {
            D3D11_UNORDERED_ACCESS_VIEW_DESC u{};
            u.Format = DXGI_FORMAT_R16G16_FLOAT; u.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            u.Texture2D.MipSlice = mip;
            ok = SUCCEEDED(device->CreateUnorderedAccessView(s.tex[T_SPD_MIPS].texture, &u, &s.spdMipUav[mip]));
        }
    }
    const UINT cbSizes[CB_COUNT] = { 160, sizeof(SpdConstants), sizeof(RcasConstants) };
    for (int i = 0; ok && i < CB_COUNT; ++i)
    {
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = cbSizes[i]; b.Usage = D3D11_USAGE_DYNAMIC;
        b.BindFlags = D3D11_BIND_CONSTANT_BUFFER; b.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ok = SUCCEEDED(device->CreateBuffer(&b, nullptr, &s.cb[i]));
    }
    for (int i = 0; ok && i < 2; ++i)
    {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = i ? D3D11_FILTER_MIN_MAG_MIP_LINEAR : D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        ok = SUCCEEDED(device->CreateSamplerState(&sd, &s.samplers[i]));
    }
    if (!ok) { Destroy(); Fail("could not create its textures"); return false; }
    s.constants.maxUpscaleSize[0] = static_cast<int32_t>(ow);
    s.constants.maxUpscaleSize[1] = static_cast<int32_t>(oh);
    s.constants.velocityFactor = 1.0f;
    s.constants.reactivenessScale = 1.0f;
    s.constants.shadingChangeScale = 1.0f;
    s.constants.accumulationAddedPerFrame = 1.0f / 3.0f;
    s.constants.minDisocclusionAccumulation = -1.0f / 3.0f;
    return true;
}

bool Failed() { return s.failed; }

// Records one FSR 3.1 upscale into the (deferred) context. Pending while
// the shaders for this permutation are still compiling.
Result Dispatch(ID3D11DeviceContext* c, const Frame& f)
{
    if (s.failed || !s.device) return Result::Failed;
    const uint32_t key = Key(f.hdr, f.inverted);
    if (s.installedKey != key)
    {
        if (!s.job || s.job->key != key) StartJob(key);
        if (s.failed) return Result::Failed;
        DrainJobLog();
        const int state = s.job->state.load();
        if (state == 0) return Result::Pending;
        if (s.job->thread.joinable()) s.job->thread.join();
        DrainJobLog();
        if (state == 2) { Fail(s.job->error); s.job.reset(); return Result::Failed; }
        const bool installed = Install(*s.job);
        s.job.reset();
        if (!installed) return Result::Failed;
        s.firstExecution = true;   // new shaders: start the history again
    }

    // Views of this frame's inputs.
    const DXGI_FORMAT depthView = f.depthFormat == DXGI_FORMAT_R32_TYPELESS ? DXGI_FORMAT_R32_FLOAT : f.depthFormat;
    if (!InputSrv(s.color, f.color, f.colorFormat) || !InputSrv(s.depth, f.depth, depthView) ||
        !InputSrv(s.motion, f.motion, f.motionFormat) ||
        (f.reactive && !InputSrv(s.reactive, f.reactive, f.reactiveFormat)) ||
        !OutputUav(s.output, f.output, f.outputFormat))
    { Fail("could not create views of the game's textures"); return Result::Failed; }

    const float zero[4] = { 0, 0, 0, 0 };
    if (s.firstExecution)
    {
        ClearUav(c, s.tex[T_ACCUMULATION_1].uav, s.tex[T_ACCUMULATION_1].format, zero);
        ClearUav(c, s.tex[T_ACCUMULATION_2].uav, s.tex[T_ACCUMULATION_2].format, zero);
        ClearUav(c, s.tex[T_LUMA_1].uav, s.tex[T_LUMA_1].format, zero);
        ClearUav(c, s.tex[T_LUMA_2].uav, s.tex[T_LUMA_2].format, zero);
    }
    const bool odd = (s.resourceFrameIndex & 1u) != 0;
    const Tex accumulationSrv = odd ? T_ACCUMULATION_2 : T_ACCUMULATION_1;
    const Tex accumulationUav = odd ? T_ACCUMULATION_1 : T_ACCUMULATION_2;
    const Tex upscaledSrv = odd ? T_UPSCALED_2 : T_UPSCALED_1;
    const Tex upscaledUav = odd ? T_UPSCALED_1 : T_UPSCALED_2;
    const Tex lumaHistorySrv = odd ? T_LUMA_HISTORY_2 : T_LUMA_HISTORY_1;
    const Tex lumaHistoryUav = odd ? T_LUMA_HISTORY_1 : T_LUMA_HISTORY_2;
    const Tex currentLuma = odd ? T_LUMA_2 : T_LUMA_1;
    const Tex previousLuma = odd ? T_LUMA_1 : T_LUMA_2;
    const bool resetAccumulation = f.reset || s.firstExecution;
    s.firstExecution = false;

    // Constants, as fsr3upscalerDispatch computes them.
    Constants& k = s.constants;
    k.previousFrameJitterOffset[0] = k.jitterOffset[0];
    k.previousFrameJitterOffset[1] = k.jitterOffset[1];
    k.jitterOffset[0] = f.jitterX;
    k.jitterOffset[1] = f.jitterY;
    k.previousFrameRenderSize[0] = k.renderSize[0];
    k.previousFrameRenderSize[1] = k.renderSize[1];
    k.renderSize[0] = static_cast<int32_t>(s.rw);
    k.renderSize[1] = static_cast<int32_t>(s.rh);
    k.maxRenderSize[0] = static_cast<int32_t>(s.rw);
    k.maxRenderSize[1] = static_cast<int32_t>(s.rh);
    const float aspect = static_cast<float>(s.rw) / static_cast<float>(s.rh);
    const float horizontalFov = std::atan(std::tan(f.fovY / 2) * aspect) * 2;
    k.tanHalfFOV = std::tan(horizontalFov * 0.5f);
    k.viewSpaceToMetersFactor = f.viewSpaceToMeters > 0.0f ? f.viewSpaceToMeters : 1.0f;
    {
        float nearest = (std::min)(f.cameraNear, f.cameraFar), farthest = (std::max)(f.cameraNear, f.cameraFar);
        if (f.inverted) std::swap(nearest, farthest);
        const float q = farthest / (nearest - farthest);
        const float c2[2][2] = { { q, -1.0f - FLT_EPSILON }, { q, 0.0f + FLT_EPSILON } };
        const float e2[2][2] = { { q * nearest, -nearest - FLT_EPSILON }, { q * nearest, farthest } };
        k.deviceToViewDepth[0] = -1.0f * c2[f.inverted][f.infinite];
        k.deviceToViewDepth[1] = e2[f.inverted][f.infinite];
        const float cotHalfFovY = std::cos(0.5f * f.fovY) / std::sin(0.5f * f.fovY);
        k.deviceToViewDepth[2] = 1.0f / (cotHalfFovY / aspect);
        k.deviceToViewDepth[3] = 1.0f / cotHalfFovY;
    }
    k.previousFrameUpscaleSize[0] = k.upscaleSize[0];
    k.previousFrameUpscaleSize[1] = k.upscaleSize[1];
    k.upscaleSize[0] = static_cast<int32_t>(s.ow);
    k.upscaleSize[1] = static_cast<int32_t>(s.oh);
    k.downscaleFactor[0] = static_cast<float>(k.renderSize[0]) / k.upscaleSize[0];
    k.downscaleFactor[1] = static_cast<float>(k.renderSize[1]) / k.upscaleSize[1];
    k.deltaPreExposure = 1.0f;
    // Motion vectors are in render pixels (scale 1).
    k.motionVectorScale[0] = 1.0f / k.renderSize[0];
    k.motionVectorScale[1] = 1.0f / k.renderSize[1];
    k.motionVectorJitterCancellation[0] = k.motionVectorJitterCancellation[1] = 0.0f;
    const float phases = static_cast<float>(static_cast<int32_t>(8.0f * std::pow(static_cast<float>(s.ow) / s.rw, 2.0f)));
    if (resetAccumulation || k.jitterPhaseCount == 0.0f) k.jitterPhaseCount = phases;
    else if (phases > k.jitterPhaseCount) k.jitterPhaseCount += 1.0f;
    else if (phases < k.jitterPhaseCount) k.jitterPhaseCount -= 1.0f;
    k.deltaTime = (std::max)(0.0f, (std::min)(1.0f, f.frameTimeMs / 1000.0f));
    k.frameIndex = resetAccumulation ? 0.0f : k.frameIndex + 1.0f;

    const uint32_t srcX = (s.rw + 7) / 8, srcY = (s.rh + 7) / 8;
    const uint32_t dstX = (s.ow + 7) / 8, dstY = (s.oh + 7) / 8;
    const uint32_t changeX = (static_cast<uint32_t>(s.rw * 0.5f) + 7) / 8;
    const uint32_t changeY = (static_cast<uint32_t>(s.rh * 0.5f) + 7) / 8;

    if (resetAccumulation)
    {
        const float frameInfo[4] = { -1.0f, 1.0f, 0.0f, 0.0f };
        ClearUav(c, s.tex[accumulationSrv].uav, s.tex[accumulationSrv].format, zero);
        ClearUav(c, s.spdMipUav[0], DXGI_FORMAT_R16G16_FLOAT, zero);
        ClearUav(c, s.tex[T_FRAME_INFO].uav, s.tex[T_FRAME_INFO].format, frameInfo);
    }
    {
        const float farClear[4] = { f.inverted ? 0.0f : 1.0f, f.inverted ? 0.0f : 1.0f, f.inverted ? 0.0f : 1.0f, f.inverted ? 0.0f : 1.0f };
        ClearUav(c, s.tex[T_RECONSTRUCTED_DEPTH].uav, s.tex[T_RECONSTRUCTED_DEPTH].format, farClear);
        ClearUav(c, s.tex[T_SPD_ATOMIC].uav, s.tex[T_SPD_ATOMIC].format, zero);
        ClearUav(c, s.spdMipUav[0], DXGI_FORMAT_R16G16_FLOAT, zero);
    }

    // SPD setup for the whole render rectangle.
    SpdConstants spd{};
    const uint32_t spdX = (s.rw - 1) / 64 + 1, spdY = (s.rh - 1) / 64 + 1;
    spd.numWorkGroups = spdX * spdY;
    spd.mips = static_cast<uint32_t>((std::min)(std::floor(std::log2(static_cast<float>((std::max)(s.rw, s.rh)))), 12.0f));
    spd.renderSize[0] = s.rw; spd.renderSize[1] = s.rh;
    RcasConstants rcas{};
    {
        const float sharpness = std::exp2(-((-2.0f * f.sharpness) + 2.0f));
        std::memcpy(&rcas.config[0], &sharpness, 4);
        const uint32_t half = ToHalf(sharpness);
        rcas.config[1] = half | (half << 16);
    }
    if (!Upload(c, s.cb[CB_MAIN], &k, sizeof(k)) || !Upload(c, s.cb[CB_SPD], &spd, sizeof(spd)) ||
        !Upload(c, s.cb[CB_RCAS], &rcas, sizeof(rcas)))
    { Fail("could not update its constant buffers"); return Result::Failed; }

    const auto srvFor = [&](uint8_t r) -> ID3D11ShaderResourceView* {
        switch (r)
        {
        case R_INPUT_COLOR: return s.color.srv;
        case R_INPUT_DEPTH: return s.depth.srv;
        case R_INPUT_MOTION: return s.motion.srv;
        case R_INPUT_EXPOSURE: return f.autoExposure ? s.tex[T_FRAME_INFO].srv : s.tex[T_DEFAULT_EXPOSURE].srv;
        case R_FRAME_INFO: return s.tex[T_FRAME_INFO].srv;
        case R_REACTIVE: return f.reactive ? s.reactive.srv : s.tex[T_DEFAULT_REACTIVE].srv;
        case R_TRANSPARENCY: return s.tex[T_DEFAULT_REACTIVE].srv;
        case R_RECONSTRUCTED_DEPTH: return s.tex[T_RECONSTRUCTED_DEPTH].srv;
        case R_DILATED_MOTION: return s.tex[T_DILATED_MOTION].srv;
        case R_DILATED_DEPTH: return s.tex[T_DILATED_DEPTH].srv;
        case R_INTERNAL_UPSCALED: return s.tex[upscaledSrv].srv;
        case R_ACCUMULATION: return s.tex[accumulationSrv].srv;
        case R_LUMA_HISTORY: return s.tex[lumaHistorySrv].srv;
        case R_RCAS_INPUT: return s.tex[upscaledUav].srv;
        case R_LANCZOS_LUT: return s.tex[T_LANCZOS_LUT].srv;
        case R_SPD_MIPS: return s.tex[T_SPD_MIPS].srv;
        case R_DILATED_REACTIVE: return s.tex[T_DILATED_REACTIVE].srv;
        case R_NEW_LOCKS: return s.tex[T_NEW_LOCKS].srv;
        case R_FARTHEST_DEPTH: case R_LUMA_INSTABILITY: return s.tex[T_INTERMEDIATE].srv;
        case R_FARTHEST_DEPTH_MIP1: return s.tex[T_FARTHEST_DEPTH_MIP1].srv;
        case R_SHADING_CHANGE: return s.tex[T_SHADING_CHANGE].srv;
        case R_CURRENT_LUMA: return s.tex[currentLuma].srv;
        case R_PREVIOUS_LUMA: return s.tex[previousLuma].srv;
        default: return nullptr;
        }
    };
    const auto uavFor = [&](uint8_t r) -> ID3D11UnorderedAccessView* {
        switch (r)
        {
        case R_RECONSTRUCTED_DEPTH: return s.tex[T_RECONSTRUCTED_DEPTH].uav;
        case R_DILATED_MOTION: return s.tex[T_DILATED_MOTION].uav;
        case R_DILATED_DEPTH: return s.tex[T_DILATED_DEPTH].uav;
        case R_INTERNAL_UPSCALED: return s.tex[upscaledUav].uav;
        case R_ACCUMULATION: return s.tex[accumulationUav].uav;
        case R_LUMA_HISTORY: return s.tex[lumaHistoryUav].uav;
        case R_OUTPUT: return s.output.uav;
        case R_DILATED_REACTIVE: return s.tex[T_DILATED_REACTIVE].uav;
        case R_FRAME_INFO: return s.tex[T_FRAME_INFO].uav;
        case R_SPD_ATOMIC: return s.tex[T_SPD_ATOMIC].uav;
        case R_NEW_LOCKS: return s.tex[T_NEW_LOCKS].uav;
        case R_SHADING_CHANGE: return s.tex[T_SHADING_CHANGE].uav;
        case R_FARTHEST_DEPTH: case R_LUMA_INSTABILITY: return s.tex[T_INTERMEDIATE].uav;
        case R_FARTHEST_DEPTH_MIP1: return s.tex[T_FARTHEST_DEPTH_MIP1].uav;
        case R_CURRENT_LUMA: return s.tex[currentLuma].uav;
        case R_SPD_MIP0: case R_SPD_MIP1: case R_SPD_MIP2: case R_SPD_MIP3: case R_SPD_MIP4: case R_SPD_MIP5:
            return s.spdMipUav[r - R_SPD_MIP0];
        default: return nullptr;
        }
    };

    bool bindingsOk = true;
    const auto run = [&](Pass pass, uint32_t x, uint32_t y) {
        const Pipeline& p = s.pipelines[pass];
        const Layout& l = p.layout;
        ID3D11ShaderResourceView* srvs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
        ID3D11UnorderedAccessView* uavs[D3D11_1_UAV_SLOT_COUNT]{};
        for (const Bind& b : l.srvs) { srvs[b.slot] = srvFor(b.what); bindingsOk = bindingsOk && srvs[b.slot]; }
        for (const Bind& b : l.uavs) { uavs[b.slot] = uavFor(b.what); bindingsOk = bindingsOk && uavs[b.slot]; }
        c->CSSetShader(p.cs, nullptr, 0);
        for (const Bind& b : l.cbs) c->CSSetConstantBuffers(b.slot, 1, &s.cb[b.what]);
        for (const Bind& b : l.samplers) c->CSSetSamplers(b.slot, 1, &s.samplers[b.what]);
        if (l.srvEnd) c->CSSetShaderResources(0, l.srvEnd, srvs);
        if (l.uavEnd) c->CSSetUnorderedAccessViews(0, l.uavEnd, uavs, nullptr);
        c->Dispatch(x, y, 1);
        // Unbind so the next pass can use these textures the other way round.
        ID3D11ShaderResourceView* noSrv[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
        ID3D11UnorderedAccessView* noUav[D3D11_1_UAV_SLOT_COUNT]{};
        if (l.srvEnd) c->CSSetShaderResources(0, l.srvEnd, noSrv);
        if (l.uavEnd) c->CSSetUnorderedAccessViews(0, l.uavEnd, noUav, nullptr);
    };
    const bool sharpen = f.sharpness > 0.0f;
    run(P_PREPARE_INPUTS, srcX, srcY);
    run(P_LUMA_PYRAMID, spdX, spdY);
    run(P_SHADING_CHANGE_PYRAMID, spdX, spdY);
    run(P_SHADING_CHANGE, changeX, changeY);
    run(P_PREPARE_REACTIVITY, srcX, srcY);
    run(P_LUMA_INSTABILITY, srcX, srcY);
    run(sharpen ? P_ACCUMULATE_SHARPEN : P_ACCUMULATE, dstX, dstY);
    if (sharpen) run(P_RCAS, (s.ow + 15) / 16, (s.oh + 15) / 16);
    c->CSSetShader(nullptr, nullptr, 0);
    if (!bindingsOk) { Fail("a shader binding had no texture"); return Result::Failed; }

    s.resourceFrameIndex = (s.resourceFrameIndex + 1) % 2;
    return Result::Dispatched;
}
}

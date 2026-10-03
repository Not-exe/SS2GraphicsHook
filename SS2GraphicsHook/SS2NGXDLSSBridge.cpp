#include "SS2NGXDLSSBridge.h"
#include "ContextHookExports.h"
#include "HookLogConfig.h"

#define NOMINMAX
#include <Windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>
#include <nvsdk_ngx_helpers.h>

#include <algorithm>
#include <cwctype>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>

#pragma comment(lib, "nvsdk_ngx_d.lib")

static_assert(
    sizeof(ss2ngx::Config) >= 16,
    "Wrong or stale SS2NGXDLSSBridge.h is being compiled.");

namespace
{
    std::mutex g_logMutex;

    void NGXLog(const std::string& message)
    {
        if (!SS2HookLoggingEnabled()) return;
        std::lock_guard<std::mutex> lock(g_logMutex);

        HMODULE self = nullptr;
        GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&NGXLog),
            &self);

        wchar_t modulePath[MAX_PATH]{};
        GetModuleFileNameW(
            self,
            modulePath,
            MAX_PATH);

        std::wstring logPath = modulePath;
        const size_t slash =
            logPath.find_last_of(L"\\/");

        if (slash != std::wstring::npos)
            logPath.resize(slash + 1);
        else
            logPath.clear();

        logPath += L"SS2GraphicsHook.log";

        std::ofstream log(
            logPath,
            std::ios::app);

        if (log.is_open())
            log << "[NGX] " << message << '\n';

        OutputDebugStringA(
            ("[NGX] " + message + "\n").c_str());
    }

    bool NGXSuccess(
        NVSDK_NGX_Result result,
        const char* operation)
    {
        if (NVSDK_NGX_SUCCEED(result))
            return true;

        std::ostringstream ss;
        ss
            << operation
            << " failed. NGX result=0x"
            << std::hex
            << std::uppercase
            << static_cast<unsigned int>(result);

        NGXLog(ss.str());
        return false;
    }

    std::wstring GetNGXDataPath()
    {
        wchar_t localAppData[MAX_PATH]{};

        DWORD length =
            GetEnvironmentVariableW(
                L"LOCALAPPDATA",
                localAppData,
                MAX_PATH);

        std::wstring root;

        if (length > 0 && length < MAX_PATH)
        {
            root.assign(localAppData, length);
        }
        else
        {
            wchar_t temp[MAX_PATH]{};
            DWORD tempLength =
                GetTempPathW(MAX_PATH, temp);

            if (tempLength > 0 &&
                tempLength < MAX_PATH)
            {
                root.assign(temp, tempLength);
            }
            else
            {
                root = L".";
            }
        }

        if (!root.empty() &&
            root.back() != L'\\' &&
            root.back() != L'/')
        {
            root += L'\\';
        }

        root += L"SS2GraphicsHook";
        CreateDirectoryW(root.c_str(), nullptr);

        root += L"\\NGX";
        CreateDirectoryW(root.c_str(), nullptr);

        return root;
    }

    using D3DCompileFn = HRESULT(WINAPI*)(
        LPCVOID,
        SIZE_T,
        LPCSTR,
        const D3D_SHADER_MACRO*,
        ID3DInclude*,
        LPCSTR,
        LPCSTR,
        UINT,
        UINT,
        ID3DBlob**,
        ID3DBlob**);

    struct DownsampleConstants
    {
        float sourceWidth;
        float sourceHeight;
        float renderWidth;
        float renderHeight;
    };

    struct State
    {
        bool initialized = false;
        bool dlssAvailable = false;
        bool featureReady = false;

        ss2ngx::Config config{};

        ID3D11Device* device = nullptr;
        ID3D11DeviceContext* immediateContext = nullptr;

        NVSDK_NGX_Parameter* capabilityParams = nullptr;
        NVSDK_NGX_Parameter* featureParams = nullptr;
        NVSDK_NGX_Handle* featureHandle = nullptr;

        uint32_t renderWidth = 0;
        uint32_t renderHeight = 0;

        uint32_t minRenderWidth = 0;
        uint32_t minRenderHeight = 0;
        uint32_t maxRenderWidth = 0;
        uint32_t maxRenderHeight = 0;

        float recommendedSharpness = 0.0f;

        // Render-resolution inputs supplied to DLSS.
        ID3D11Texture2D* inputTexture = nullptr;
        ID3D11ShaderResourceView* inputSRV = nullptr;
        ID3D11UnorderedAccessView* inputUAV = nullptr;

        ID3D11Texture2D* depthTexture = nullptr;
        ID3D11ShaderResourceView* depthSRV = nullptr;
        ID3D11UnorderedAccessView* depthUAV = nullptr;

        ID3D11Texture2D* motionTexture = nullptr;
        ID3D11ShaderResourceView* motionSRV = nullptr;
        ID3D11UnorderedAccessView* motionUAV = nullptr;

        // Final-resolution output supplied back into KEX post-processing.
        ID3D11Texture2D* outputTexture = nullptr;
        ID3D11ShaderResourceView* outputSRV = nullptr;
        ID3D11UnorderedAccessView* outputUAV = nullptr;

        ID3D11ComputeShader* downsampleCS = nullptr;
        ID3D11Buffer* downsampleCB = nullptr;
        ID3D11SamplerState* linearSampler = nullptr;

        uint64_t lastEvaluatedCameraFrame = UINT64_MAX;
        uint64_t evaluateCount = 0;

        std::wstring dataPath;
    };

    State g_state{};

    std::wstring GetModuleDirectory()
    {
        HMODULE module = nullptr;
        wchar_t path[MAX_PATH]{};

        if (!GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&GetModuleDirectory),
                &module) ||
            !GetModuleFileNameW(module, path, MAX_PATH))
        {
            return L".";
        }

        std::wstring directory(path);
        const size_t slash = directory.find_last_of(L"\\/");
        return slash == std::wstring::npos
            ? L"."
            : directory.substr(0, slash);
    }

    std::wstring GetIniPath()
    {
        std::wstring path = GetModuleDirectory();
        if (!path.empty() && path.back() != L'\\' && path.back() != L'/')
            path += L'\\';
        path += L"SS2DLSS.ini";
        return path;
    }

    bool EnsureDefaultIniExists(const std::wstring& path)
    {
        const DWORD attributes =
            GetFileAttributesW(path.c_str());

        if (attributes != INVALID_FILE_ATTRIBUTES &&
            (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
        {
            return true;
        }

        FILE* file = nullptr;
        if (_wfopen_s(&file, path.c_str(), L"wb") != 0 || !file)
        {
            NGXLog(
                "SS2DLSS.ini was not found and the default file could not be created; "
                "built-in defaults will be used.");
            return false;
        }

        static const char kDefaultIni[] =
            "; System Shock 2 NGX/DLSS configuration\r\n"
            "; Generated automatically beside dxgi.dll.\r\n"
            "; Edit this file, save it, then restart the game.\r\n"
            "; Width/Height should match the game's output resolution.\r\n"
            "\r\n"
            "[Display]\r\n"
            "Width=2560\r\n"
            "Height=1440\r\n"
            "\r\n"
            "[DLSS]\r\n"
            "; Valid: Native, DLAA, Quality, Balanced, Performance, UltraPerformance\r\n"
            "Mode=Quality\r\n"
            "\r\n"
            "[DLSS.Features]\r\n"
            "; Safe feature switches supported by the current renderer path.\r\n"
            "AutoExposure=true\r\n"
            "LowResolutionMotionVectors=true\r\n"
            "\r\n"
            "[ScreenSpaceGI]\r\n"
            "; Optional one-bounce diffuse lighting from visible surfaces.\r\n"
            "; 0=off, 1=on; details and tuning in the bundled SS2DLSS.ini.\r\n"
            "Enabled=0\r\n"
            "Strength=0.16\r\n"
            "MaxDistance=3.0\r\n"
            "Thickness=0.18\r\n"
            "NormalBias=0.08\r\n"
            "MaxRadiance=0.85\r\n"
            "Rays=4\r\n"
            "Steps=8\r\n"
            "; DebugView: 0=off, 1=bounce, 2=depth, 3=ray hits.\r\n"
            "DebugView=0\r\n"
            "\r\n"
            "[Logging]\r\n"
            "SS2GraphicsHook=0\r\n";

        const size_t bytes =
            fwrite(
                kDefaultIni,
                1,
                sizeof(kDefaultIni) - 1,
                file);

        fclose(file);

        if (bytes != sizeof(kDefaultIni) - 1)
        {
            NGXLog(
                "Default SS2DLSS.ini creation was incomplete; built-in defaults remain available.");
            return false;
        }

        const int utf8Bytes = WideCharToMultiByte(CP_UTF8, 0, path.c_str(),
            -1, nullptr, 0, nullptr, nullptr);
        std::string utf8Path;
        if (utf8Bytes > 1)
        {
            utf8Path.resize(static_cast<size_t>(utf8Bytes));
            WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1,
                &utf8Path[0], utf8Bytes, nullptr, nullptr);
            utf8Path.pop_back(); // discard the terminating NUL
        }
        NGXLog("Created default SS2DLSS.ini Path=" + utf8Path);

        return true;
    }

    bool ParseIniBool(const std::wstring& value, bool fallback)
    {
        std::wstring text = value;
        std::transform(text.begin(), text.end(), text.begin(),
            [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
        if (text == L"1" || text == L"true" || text == L"yes" || text == L"on")
            return true;
        if (text == L"0" || text == L"false" || text == L"no" || text == L"off")
            return false;
        return fallback;
    }

    std::wstring ReadIniText(const wchar_t* section, const wchar_t* key,
        const wchar_t* fallback, const std::wstring& path)
    {
        wchar_t value[128]{};
        GetPrivateProfileStringW(section, key, fallback, value,
            static_cast<DWORD>(_countof(value)), path.c_str());
        return value;
    }

    NVSDK_NGX_PerfQuality_Value GetNGXMode(ss2ngx::DLSSMode mode)
    {
        switch (mode)
        {
        case ss2ngx::DLSSMode::DLAA:
            return NVSDK_NGX_PerfQuality_Value_DLAA;
        case ss2ngx::DLSSMode::Balanced:
            return NVSDK_NGX_PerfQuality_Value_Balanced;
        case ss2ngx::DLSSMode::Performance:
            return NVSDK_NGX_PerfQuality_Value_MaxPerf;
        case ss2ngx::DLSSMode::UltraPerformance:
            return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
        case ss2ngx::DLSSMode::Quality:
        default:
            return NVSDK_NGX_PerfQuality_Value_MaxQuality;
        }
    }

    const char* GetModeName(ss2ngx::DLSSMode mode)
    {
        switch (mode)
        {
        case ss2ngx::DLSSMode::Native: return "Native";
        case ss2ngx::DLSSMode::DLAA: return "DLAA";
        case ss2ngx::DLSSMode::Balanced: return "Balanced";
        case ss2ngx::DLSSMode::Performance: return "Performance";
        case ss2ngx::DLSSMode::UltraPerformance: return "UltraPerformance";
        case ss2ngx::DLSSMode::Quality:
        default: return "Quality";
        }
    }

    template<typename T>
    void SafeRelease(T*& ptr)
    {
        if (ptr)
        {
            ptr->Release();
            ptr = nullptr;
        }
    }

    void ReleaseTextureResources()
    {
        SafeRelease(g_state.outputUAV);
        SafeRelease(g_state.outputSRV);
        SafeRelease(g_state.outputTexture);

        SafeRelease(g_state.motionUAV);
        SafeRelease(g_state.motionSRV);
        SafeRelease(g_state.motionTexture);

        SafeRelease(g_state.depthUAV);
        SafeRelease(g_state.depthSRV);
        SafeRelease(g_state.depthTexture);

        SafeRelease(g_state.inputUAV);
        SafeRelease(g_state.inputSRV);
        SafeRelease(g_state.inputTexture);
    }

    void ReleaseDownsampleResources()
    {
        SafeRelease(g_state.linearSampler);
        SafeRelease(g_state.downsampleCB);
        SafeRelease(g_state.downsampleCS);
    }

    void ReleaseFeature()
    {
        if (g_state.featureHandle)
        {
            NVSDK_NGX_Result result =
                NVSDK_NGX_D3D11_ReleaseFeature(
                    g_state.featureHandle);

            if (NVSDK_NGX_FAILED(result))
            {
                NGXSuccess(
                    result,
                    "NVSDK_NGX_D3D11_ReleaseFeature");
            }

            g_state.featureHandle = nullptr;
        }

        if (g_state.featureParams)
        {
            NVSDK_NGX_Result result =
                NVSDK_NGX_D3D11_DestroyParameters(
                    g_state.featureParams);

            if (NVSDK_NGX_FAILED(result))
            {
                NGXSuccess(
                    result,
                    "NVSDK_NGX_D3D11_DestroyParameters(feature)");
            }

            g_state.featureParams = nullptr;
        }

        g_state.featureReady = false;
    }

    bool QueryDLSSAvailability()
    {
        if (!g_state.capabilityParams)
            return false;

        int available = 0;

        NVSDK_NGX_Result result =
            g_state.capabilityParams->Get(
                NVSDK_NGX_Parameter_SuperSampling_Available,
                &available);

        if (NVSDK_NGX_FAILED(result))
        {
            result =
                g_state.capabilityParams->Get(
                    NVSDK_NGX_EParameter_SuperSampling_Available,
                    &available);
        }

        if (NVSDK_NGX_FAILED(result))
        {
            NGXSuccess(
                result,
                "Get(SuperSampling_Available)");
            return false;
        }  

        g_state.dlssAvailable =
            available != 0;

        NGXLog(
            g_state.dlssAvailable
                ? "DLSS Super Sampling reported available."
                : "DLSS Super Sampling reported unavailable.");

        return g_state.dlssAvailable;
    }

    bool QueryOptimalSettings()
    {
        if (!g_state.capabilityParams)
            return false;

        unsigned int optimalW = 0;
        unsigned int optimalH = 0;
        unsigned int maxW = 0;
        unsigned int maxH = 0;
        unsigned int minW = 0;
        unsigned int minH = 0;
        float sharpness = 0.0f;

        NVSDK_NGX_Result result =
            NGX_DLSS_GET_OPTIMAL_SETTINGS(
                g_state.capabilityParams,
                g_state.config.outputWidth,
                g_state.config.outputHeight,
                GetNGXMode(g_state.config.mode),
                &optimalW,
                &optimalH,
                &maxW,
                &maxH,
                &minW,
                &minH,
                &sharpness);

        if (NVSDK_NGX_FAILED(result) ||
            optimalW == 0 ||
            optimalH == 0)
        {
            NGXSuccess(
                result,
                "NGX_DLSS_GET_OPTIMAL_SETTINGS");

            float scale = 1.5f;
            if (g_state.config.mode == ss2ngx::DLSSMode::Balanced) scale = 1.7f;
            else if (g_state.config.mode == ss2ngx::DLSSMode::Performance) scale = 2.0f;
            else if (g_state.config.mode == ss2ngx::DLSSMode::UltraPerformance) scale = 3.0f;
            optimalW = (std::max)(1u, static_cast<unsigned int>(
                g_state.config.outputWidth / scale + 0.5f));
            optimalH = (std::max)(1u, static_cast<unsigned int>(
                g_state.config.outputHeight / scale + 0.5f));

            minW = optimalW;
            minH = optimalH;
            maxW = optimalW;
            maxH = optimalH;
            sharpness = 0.0f;

            NGXLog(
                "Optimal-settings query unavailable; using mode-ratio fallback.");
        }

        g_state.renderWidth = optimalW;
        g_state.renderHeight = optimalH;

        g_state.minRenderWidth = minW;
        g_state.minRenderHeight = minH;
        g_state.maxRenderWidth = maxW;
        g_state.maxRenderHeight = maxH;
        g_state.recommendedSharpness = sharpness;

        std::ostringstream ss;
        ss
            << "DLSS settings: Mode=" << GetModeName(g_state.config.mode)
            << " Render=" << optimalW << "x" << optimalH
            << " Output="
            << g_state.config.outputWidth
            << "x"
            << g_state.config.outputHeight
            << " Min=" << minW << "x" << minH
            << " Max=" << maxW << "x" << maxH
            << " Sharpness=" << sharpness;

        NGXLog(ss.str());

        return true;
    }

    bool CompileDownsampleShader()
    {
        if (!g_state.device)
            return false;

        if (g_state.downsampleCS &&
            g_state.downsampleCB &&
            g_state.linearSampler)
        {
            return true;
        }

        static const char* shaderSource = R"HLSL(
Texture2D<float4> SourceColor  : register(t0);
Texture2D<float>  SourceDepth  : register(t1);
Texture2D<float2> SourceMotion : register(t2);

RWTexture2D<float4> OutColor   : register(u0);
RWTexture2D<float>  OutDepth   : register(u1);
RWTexture2D<float2> OutMotion  : register(u2);

SamplerState LinearClamp : register(s0);

cbuffer DownsampleCB : register(b0)
{
    float SourceWidth;
    float SourceHeight;
    float RenderWidth;
    float RenderHeight;
};

[numthreads(8, 8, 1)]
void CSMain(uint3 dispatchId : SV_DispatchThreadID)
{
    uint2 p = dispatchId.xy;

    if (p.x >= (uint)RenderWidth ||
        p.y >= (uint)RenderHeight)
    {
        return;
    }

    float2 uv =
        (float2(p) + 0.5f) /
        float2(RenderWidth, RenderHeight);

    // Color: linear sample from the full-res KEX world buffer.
    float4 color =
        SourceColor.SampleLevel(
            LinearClamp,
            uv,
            0.0f);

    // Depth: point sample. Averaging hardware depth across edges is wrong.
    uint2 srcPixel =
        min(
            uint2(
                uv *
                float2(SourceWidth, SourceHeight)
            ),
            uint2(
                (uint)SourceWidth - 1,
                (uint)SourceHeight - 1
            )
        );

    float depth =
        SourceDepth.Load(
            int3(srcPixel, 0));

    // Motion: linear sample, then convert from output-pixel units
    // to render-pixel units because this low-res MV texture is tagged
    // with the DLSS MVLowRes feature flag.
    float2 motion =
        SourceMotion.SampleLevel(
            LinearClamp,
            uv,
            0.0f);

    motion *=
        float2(
            RenderWidth / SourceWidth,
            RenderHeight / SourceHeight
        );

    OutColor[p] = color;
    OutDepth[p] = depth;
    OutMotion[p] = motion;
}
)HLSL";

        HMODULE compiler =
            LoadLibraryW(L"d3dcompiler_47.dll");

        if (!compiler)
        {
            NGXLog(
                "Could not load d3dcompiler_47.dll for DLSS input downsample shader.");
            return false;
        }

        D3DCompileFn compileFn =
            reinterpret_cast<D3DCompileFn>(
                GetProcAddress(
                    compiler,
                    "D3DCompile"));

        if (!compileFn)
        {
            FreeLibrary(compiler);
            NGXLog(
                "D3DCompile entry point not found.");
            return false;
        }

        ID3DBlob* shaderBlob = nullptr;
        ID3DBlob* errorBlob = nullptr;

        HRESULT hr =
            compileFn(
                shaderSource,
                std::strlen(shaderSource),
                "SS2NGXDLSSDownsample",
                nullptr,
                nullptr,
                "CSMain",
                "cs_5_0",
                D3DCOMPILE_OPTIMIZATION_LEVEL3,
                0,
                &shaderBlob,
                &errorBlob);

        if (FAILED(hr) ||
            !shaderBlob)
        {
            if (errorBlob)
            {
                NGXLog(
                    std::string(
                        "DLSS downsample shader compile error: ") +
                    static_cast<const char*>(
                        errorBlob->GetBufferPointer()));
            }

            SafeRelease(errorBlob);
            SafeRelease(shaderBlob);
            FreeLibrary(compiler);
            return false;
        }

        hr =
            g_state.device->CreateComputeShader(
                shaderBlob->GetBufferPointer(),
                shaderBlob->GetBufferSize(),
                nullptr,
                &g_state.downsampleCS);

        SafeRelease(errorBlob);
        SafeRelease(shaderBlob);
        FreeLibrary(compiler);

        if (FAILED(hr) ||
            !g_state.downsampleCS)
        {
            NGXLog(
                "CreateComputeShader(DLSS downsample) failed.");
            return false;
        }

        D3D11_BUFFER_DESC cbDesc{};
        cbDesc.ByteWidth =
            sizeof(DownsampleConstants);
        cbDesc.Usage =
            D3D11_USAGE_DYNAMIC;
        cbDesc.BindFlags =
            D3D11_BIND_CONSTANT_BUFFER;
        cbDesc.CPUAccessFlags =
            D3D11_CPU_ACCESS_WRITE;

        hr =
            g_state.device->CreateBuffer(
                &cbDesc,
                nullptr,
                &g_state.downsampleCB);

        if (FAILED(hr) ||
            !g_state.downsampleCB)
        {
            NGXLog(
                "CreateBuffer(DLSS downsample CB) failed.");
            return false;
        }

        D3D11_SAMPLER_DESC samplerDesc{};
        samplerDesc.Filter =
            D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        samplerDesc.AddressU =
            D3D11_TEXTURE_ADDRESS_CLAMP;
        samplerDesc.AddressV =
            D3D11_TEXTURE_ADDRESS_CLAMP;
        samplerDesc.AddressW =
            D3D11_TEXTURE_ADDRESS_CLAMP;
        samplerDesc.MinLOD = 0.0f;
        samplerDesc.MaxLOD =
            D3D11_FLOAT32_MAX;

        hr =
            g_state.device->CreateSamplerState(
                &samplerDesc,
                &g_state.linearSampler);

        if (FAILED(hr) ||
            !g_state.linearSampler)
        {
            NGXLog(
                "CreateSamplerState(DLSS downsample) failed.");
            return false;
        }

        NGXLog(
            "DLSS Quality input downsample compute shader created.");

        return true;
    }

    bool CreateTextureWithViews(
        UINT width,
        UINT height,
        DXGI_FORMAT format,
        UINT bindFlags,
        ID3D11Texture2D** outTexture,
        ID3D11ShaderResourceView** outSRV,
        ID3D11UnorderedAccessView** outUAV)
    {
        if (!g_state.device ||
            !outTexture)
        {
            return false;
        }

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = bindFlags;

        HRESULT hr =
            g_state.device->CreateTexture2D(
                &desc,
                nullptr,
                outTexture);

        if (FAILED(hr) ||
            !*outTexture)
        {
            std::ostringstream ss;
            ss
                << "CreateTexture2D failed Format="
                << static_cast<unsigned int>(format)
                << " Size=" << width << "x" << height
                << " HRESULT=0x"
                << std::hex
                << static_cast<unsigned long>(hr);

            NGXLog(ss.str());
            return false;
        }

        if (outSRV)
        {
            hr =
                g_state.device->CreateShaderResourceView(
                    *outTexture,
                    nullptr,
                    outSRV);

            if (FAILED(hr) ||
                !*outSRV)
            {
                NGXLog(
                    "CreateShaderResourceView failed.");
                return false;
            }
        }

        if (outUAV)
        {
            hr =
                g_state.device->CreateUnorderedAccessView(
                    *outTexture,
                    nullptr,
                    outUAV);

            if (FAILED(hr) ||
                !*outUAV)
            {
                NGXLog(
                    "CreateUnorderedAccessView failed.");
                return false;
            }
        }

        return true;
    }

    bool EnsureQualityTextures(
        ID3D11Texture2D* sourceColor)
    {
        if (!g_state.device ||
            !sourceColor ||
            g_state.renderWidth == 0 ||
            g_state.renderHeight == 0)
        {
            return false;
        }

        D3D11_TEXTURE2D_DESC sourceDesc{};
        sourceColor->GetDesc(&sourceDesc);

        if (sourceDesc.SampleDesc.Count != 1)
        {
            NGXLog(
                "DLSS Quality validation requires single-sample source color.");
            return false;
        }

        bool recreate = false;

        if (!g_state.inputTexture ||
            !g_state.depthTexture ||
            !g_state.motionTexture ||
            !g_state.outputTexture)
        {
            recreate = true;
        }
        else
        {
            D3D11_TEXTURE2D_DESC inputDesc{};
            D3D11_TEXTURE2D_DESC outputDesc{};

            g_state.inputTexture->GetDesc(
                &inputDesc);

            g_state.outputTexture->GetDesc(
                &outputDesc);

            recreate =
                inputDesc.Width != g_state.renderWidth ||
                inputDesc.Height != g_state.renderHeight ||
                inputDesc.Format != sourceDesc.Format ||
                outputDesc.Width != g_state.config.outputWidth ||
                outputDesc.Height != g_state.config.outputHeight ||
                outputDesc.Format != sourceDesc.Format;
        }

        if (!recreate)
            return true;

        ReleaseTextureResources();

        const UINT rw =
            g_state.renderWidth;

        const UINT rh =
            g_state.renderHeight;

        const UINT outputW =
            g_state.config.outputWidth;

        const UINT outputH =
            g_state.config.outputHeight;

        if (!CreateTextureWithViews(
                rw,
                rh,
                sourceDesc.Format,
                D3D11_BIND_SHADER_RESOURCE |
                D3D11_BIND_UNORDERED_ACCESS,
                &g_state.inputTexture,
                &g_state.inputSRV,
                &g_state.inputUAV))
        {
            return false;
        }

        if (!CreateTextureWithViews(
                rw,
                rh,
                DXGI_FORMAT_R32_FLOAT,
                D3D11_BIND_SHADER_RESOURCE |
                D3D11_BIND_UNORDERED_ACCESS,
                &g_state.depthTexture,
                &g_state.depthSRV,
                &g_state.depthUAV))
        {
            ReleaseTextureResources();
            return false;
        }

        if (!CreateTextureWithViews(
                rw,
                rh,
                DXGI_FORMAT_R32G32_FLOAT,
                D3D11_BIND_SHADER_RESOURCE |
                D3D11_BIND_UNORDERED_ACCESS,
                &g_state.motionTexture,
                &g_state.motionSRV,
                &g_state.motionUAV))
        {
            ReleaseTextureResources();
            return false;
        }

        if (!CreateTextureWithViews(
                outputW,
                outputH,
                sourceDesc.Format,
                D3D11_BIND_SHADER_RESOURCE |
                D3D11_BIND_UNORDERED_ACCESS |
                D3D11_BIND_RENDER_TARGET,
                &g_state.outputTexture,
                &g_state.outputSRV,
                &g_state.outputUAV))
        {
            ReleaseTextureResources();
            return false;
        }

        std::ostringstream ss;
        ss
            << "Created DLSS Quality validation textures."
            << " Render=" << rw << "x" << rh
            << " Output=" << outputW << "x" << outputH
            << " ColorFmt="
            << static_cast<unsigned int>(
                sourceDesc.Format);

        NGXLog(ss.str());

        return true;
    }

    bool EnsureDirectSROutputTexture(
        ID3D11Texture2D* sourceColor)
    {
        if (!g_state.device ||
            !sourceColor)
        {
            return false;
        }

        D3D11_TEXTURE2D_DESC sourceDesc{};
        sourceColor->GetDesc(&sourceDesc);

        if (sourceDesc.Width != g_state.renderWidth ||
            sourceDesc.Height != g_state.renderHeight)
        {
            std::ostringstream ss;
            ss
                << "Direct SR source size mismatch."
                << " Source="
                << sourceDesc.Width
                << "x"
                << sourceDesc.Height
                << " Expected="
                << g_state.renderWidth
                << "x"
                << g_state.renderHeight;

            NGXLog(ss.str());
            return false;
        }

        if (g_state.outputTexture)
        {
            D3D11_TEXTURE2D_DESC outputDesc{};
            g_state.outputTexture->GetDesc(
                &outputDesc);

            if (outputDesc.Width ==
                    g_state.config.outputWidth &&
                outputDesc.Height ==
                    g_state.config.outputHeight &&
                outputDesc.Format ==
                    sourceDesc.Format)
            {
                return true;
            }
        }

        ReleaseTextureResources();

        if (!CreateTextureWithViews(
                g_state.config.outputWidth,
                g_state.config.outputHeight,
                sourceDesc.Format,
                D3D11_BIND_SHADER_RESOURCE |
                D3D11_BIND_UNORDERED_ACCESS |
                D3D11_BIND_RENDER_TARGET,
                &g_state.outputTexture,
                &g_state.outputSRV,
                &g_state.outputUAV))
        {
            return false;
        }

        std::ostringstream ss;
        ss
            << "Created direct DLSS SR output texture."
            << " Render="
            << sourceDesc.Width
            << "x"
            << sourceDesc.Height
            << " Output="
            << g_state.config.outputWidth
            << "x"
            << g_state.config.outputHeight
            << " Format="
            << static_cast<unsigned int>(
                sourceDesc.Format);

        NGXLog(ss.str());

        return true;
    }

    bool DownsampleWorldInputs(
        ID3D11DeviceContext* context,
        ID3D11Texture2D* sourceColor)
    {
        if (!context ||
            !sourceColor ||
            !g_state.downsampleCS ||
            !g_state.downsampleCB ||
            !g_state.linearSampler ||
            !g_state.inputUAV ||
            !g_state.depthUAV ||
            !g_state.motionUAV)
        {
            return false;
        }

        ID3D11ShaderResourceView* sourceColorSRV =
            GetWorldSceneColorSRV();

        ID3D11ShaderResourceView* sourceDepthSRV =
            GetWorldDepthSRV();

        ID3D11ShaderResourceView* sourceMotionSRV =
            GetGeneratedCameraMotionSRV();

        if (!sourceColorSRV ||
            !sourceDepthSRV ||
            !sourceMotionSRV)
        {
            NGXLog(
                "DLSS Quality downsample missing source SRV(s).");
            return false;
        }

        D3D11_TEXTURE2D_DESC sourceDesc{};
        sourceColor->GetDesc(&sourceDesc);

        D3D11_MAPPED_SUBRESOURCE mapped{};

        HRESULT hr =
            context->Map(
                g_state.downsampleCB,
                0,
                D3D11_MAP_WRITE_DISCARD,
                0,
                &mapped);

        if (FAILED(hr) ||
            !mapped.pData)
        {
            NGXLog(
                "Map(DLSS downsample CB) failed.");
            return false;
        }

        DownsampleConstants constants{};
        constants.sourceWidth =
            static_cast<float>(
                sourceDesc.Width);
        constants.sourceHeight =
            static_cast<float>(
                sourceDesc.Height);
        constants.renderWidth =
            static_cast<float>(
                g_state.renderWidth);
        constants.renderHeight =
            static_cast<float>(
                g_state.renderHeight);

        std::memcpy(
            mapped.pData,
            &constants,
            sizeof(constants));

        context->Unmap(
            g_state.downsampleCB,
            0);

        ID3D11ComputeShader* oldCS = nullptr;
        ID3D11ShaderResourceView*
            oldSRVs[3]{};

        ID3D11UnorderedAccessView*
            oldUAVs[3]{};

        ID3D11Buffer* oldCB = nullptr;
        ID3D11SamplerState* oldSampler = nullptr;

        context->CSGetShader(
            &oldCS,
            nullptr,
            nullptr);

        context->CSGetShaderResources(
            0,
            3,
            oldSRVs);

        context->CSGetUnorderedAccessViews(
            0,
            3,
            oldUAVs);

        context->CSGetConstantBuffers(
            0,
            1,
            &oldCB);

        context->CSGetSamplers(
            0,
            1,
            &oldSampler);

        ID3D11ShaderResourceView*
            inputs[3] =
        {
            sourceColorSRV,
            sourceDepthSRV,
            sourceMotionSRV
        };

        ID3D11UnorderedAccessView*
            outputs[3] =
        {
            g_state.inputUAV,
            g_state.depthUAV,
            g_state.motionUAV
        };

        UINT initialCounts[3] =
        {
            UINT(-1),
            UINT(-1),
            UINT(-1)
        };

        context->CSSetShader(
            g_state.downsampleCS,
            nullptr,
            0);

        context->CSSetShaderResources(
            0,
            3,
            inputs);

        context->CSSetUnorderedAccessViews(
            0,
            3,
            outputs,
            initialCounts);

        context->CSSetConstantBuffers(
            0,
            1,
            &g_state.downsampleCB);

        context->CSSetSamplers(
            0,
            1,
            &g_state.linearSampler);

        context->Dispatch(
            (g_state.renderWidth + 7u) / 8u,
            (g_state.renderHeight + 7u) / 8u,
            1);

        // Explicitly unbind our resources before restoring prior CS state.
        ID3D11ShaderResourceView*
            nullSRVs[3]{};

        ID3D11UnorderedAccessView*
            nullUAVs[3]{};

        UINT nullCounts[3] =
        {
            UINT(-1),
            UINT(-1),
            UINT(-1)
        };

        context->CSSetShaderResources(
            0,
            3,
            nullSRVs);

        context->CSSetUnorderedAccessViews(
            0,
            3,
            nullUAVs,
            nullCounts);

        context->CSSetShader(
            oldCS,
            nullptr,
            0);

        context->CSSetShaderResources(
            0,
            3,
            oldSRVs);

        context->CSSetUnorderedAccessViews(
            0,
            3,
            oldUAVs,
            initialCounts);

        context->CSSetConstantBuffers(
            0,
            1,
            &oldCB);

        context->CSSetSamplers(
            0,
            1,
            &oldSampler);

        SafeRelease(oldSampler);
        SafeRelease(oldCB);

        for (auto*& srv : oldSRVs)
            SafeRelease(srv);

        for (auto*& uav : oldUAVs)
            SafeRelease(uav);

        SafeRelease(oldCS);

        return true;
    }

    bool IsWorldFrameReadyForNGX()
    {
        if (!GetWorldSceneColorTexture() ||
            !GetWorldDepthTexture() ||
            !GetGeneratedCameraMotionTexture())
        {
            return false;
        }

        float currentProjection[16]{};
        float currentView[16]{};
        float currentCameraPos[3]{};
        uint64_t currentFrame = 0;

        float previousProjection[16]{};
        float previousView[16]{};
        float previousCameraPos[3]{};
        uint64_t previousFrame = 0;

        if (!GetCurrentWorldCameraState(
                currentProjection,
                currentView,
                currentCameraPos,
                &currentFrame))
        {
            return false;
        }

        if (!GetPreviousWorldCameraState(
                previousProjection,
                previousView,
                previousCameraPos,
                &previousFrame))
        {
            return false;
        }

        if (currentFrame == 0 ||
            previousFrame == 0 ||
            currentFrame == previousFrame)
        {
            return false;
        }

        return true;
    }



    void ProbeDLSSOutput(
        ID3D11DeviceContext* context,
        uint64_t cameraFrame)
    {
        if (!context ||
            !g_state.device ||
            !g_state.outputTexture)
        {
            return;
        }

        static uint64_t s_probeCount = 0;

        // Only probe the first few successful evaluations.
        if (s_probeCount >= 3)
            return;

        ++s_probeCount;

        D3D11_TEXTURE2D_DESC outputDesc{};
        g_state.outputTexture->GetDesc(
            &outputDesc);

        if (outputDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM &&
            outputDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
            outputDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM)
        {
            std::ostringstream ss;
            ss
                << "DLSS OUTPUT PROBE skipped unsupported format="
                << static_cast<unsigned int>(
                    outputDesc.Format);

            NGXLog(ss.str());
            return;
        }

        D3D11_TEXTURE2D_DESC stagingDesc =
            outputDesc;

        stagingDesc.Usage =
            D3D11_USAGE_STAGING;

        stagingDesc.BindFlags = 0;
        stagingDesc.CPUAccessFlags =
            D3D11_CPU_ACCESS_READ;

        stagingDesc.MiscFlags = 0;

        ID3D11Texture2D* staging = nullptr;

        HRESULT hr =
            g_state.device->CreateTexture2D(
                &stagingDesc,
                nullptr,
                &staging);

        if (FAILED(hr) || !staging)
        {
            std::ostringstream ss;
            ss
                << "DLSS OUTPUT PROBE staging create failed HRESULT=0x"
                << std::hex
                << static_cast<unsigned long>(hr);

            NGXLog(ss.str());
            return;
        }

        context->CopyResource(
            staging,
            g_state.outputTexture);

        D3D11_MAPPED_SUBRESOURCE mapped{};

        hr =
            context->Map(
                staging,
                0,
                D3D11_MAP_READ,
                0,
                &mapped);

        if (FAILED(hr) ||
            !mapped.pData)
        {
            std::ostringstream ss;
            ss
                << "DLSS OUTPUT PROBE map failed HRESULT=0x"
                << std::hex
                << static_cast<unsigned long>(hr);

            NGXLog(ss.str());
            staging->Release();
            return;
        }

        unsigned int nonBlack = 0;
        unsigned int minRGB = 255;
        unsigned int maxRGB = 0;
        unsigned int samples = 0;

        constexpr unsigned int gridX = 8;
        constexpr unsigned int gridY = 8;

        for (unsigned int gy = 0;
            gy < gridY;
            ++gy)
        {
            const unsigned int y =
                (outputDesc.Height - 1) *
                gy /
                (gridY - 1);

            const unsigned char* row =
                static_cast<const unsigned char*>(
                    mapped.pData) +
                static_cast<size_t>(y) *
                mapped.RowPitch;

            for (unsigned int gx = 0;
                gx < gridX;
                ++gx)
            {
                const unsigned int x =
                    (outputDesc.Width - 1) *
                    gx /
                    (gridX - 1);

                const unsigned char* px =
                    row +
                    static_cast<size_t>(x) * 4u;

                unsigned int r = 0;
                unsigned int g = px[1];
                unsigned int b = 0;

                if (outputDesc.Format ==
                    DXGI_FORMAT_B8G8R8A8_UNORM)
                {
                    r = px[2];
                    b = px[0];
                }
                else
                {
                    r = px[0];
                    b = px[2];
                }

                const unsigned int localMin =
                    (std::min)(
                        r,
                        (std::min)(g, b));

                const unsigned int localMax =
                    (std::max)(
                        r,
                        (std::max)(g, b));

                minRGB =
                    (std::min)(
                        minRGB,
                        localMin);

                maxRGB =
                    (std::max)(
                        maxRGB,
                        localMax);

                if (r > 2u ||
                    g > 2u ||
                    b > 2u)
                {
                    ++nonBlack;
                }

                ++samples;
            }
        }

        context->Unmap(
            staging,
            0);

        staging->Release();

        std::ostringstream ss;
        ss
            << "DLSS OUTPUT PROBE"
            << " CameraFrame="
            << cameraFrame
            << " NonBlack="
            << nonBlack
            << "/"
            << samples
            << " MinRGB="
            << minRGB
            << " MaxRGB="
            << maxRGB
            << " Size="
            << outputDesc.Width
            << "x"
            << outputDesc.Height
            << " Format="
            << static_cast<unsigned int>(
                outputDesc.Format);

        NGXLog(ss.str());
    }


}

namespace ss2ngx
{
    Config LoadConfigFromIni(const Config& defaults)
    {
        Config config = defaults;
        const std::wstring path = GetIniPath();
        const bool iniAvailable =
            EnsureDefaultIniExists(path);

        const int width = GetPrivateProfileIntW(
            L"Display", L"Width", static_cast<int>(config.outputWidth), path.c_str());
        const int height = GetPrivateProfileIntW(
            L"Display", L"Height", static_cast<int>(config.outputHeight), path.c_str());
        if (width >= 640 && width <= 16384 && height >= 480 && height <= 16384)
        {
            config.outputWidth = static_cast<uint32_t>(width);
            config.outputHeight = static_cast<uint32_t>(height);
        }
        else
        {
            NGXLog("INI resolution rejected; valid range is 640x480 through 16384x16384.");
        }

        std::wstring mode = ReadIniText(L"DLSS", L"Mode", L"Quality", path);
        std::transform(mode.begin(), mode.end(), mode.begin(),
            [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
        if (mode == L"native" || mode == L"off") config.mode = DLSSMode::Native;
        else if (mode == L"dlaa") config.mode = DLSSMode::DLAA;
        else if (mode == L"balanced") config.mode = DLSSMode::Balanced;
        else if (mode == L"performance") config.mode = DLSSMode::Performance;
        else if (mode == L"ultraperformance" || mode == L"ultra_performance")
            config.mode = DLSSMode::UltraPerformance;
        else if (mode == L"quality") config.mode = DLSSMode::Quality;
        else
        {
            config.mode = DLSSMode::Quality;
            NGXLog("INI DLSS Mode rejected; using Quality.");
        }

        config.useDLAA = config.mode == DLSSMode::DLAA;
        config.forceQualityValidation = config.mode != DLSSMode::DLAA;
        config.autoExposure = ParseIniBool(
            ReadIniText(L"DLSS.Features", L"AutoExposure", L"true", path),
            config.autoExposure);
        config.lowResolutionMotionVectors = ParseIniBool(
            ReadIniText(L"DLSS.Features", L"LowResolutionMotionVectors", L"true", path),
            config.lowResolutionMotionVectors);
        std::ostringstream ss;
        ss << "Loaded SS2DLSS.ini Path=";
        const int utf8Bytes = WideCharToMultiByte(CP_UTF8, 0,
            path.c_str(), static_cast<int>(path.size()),
            nullptr, 0, nullptr, nullptr);
        std::string utf8Path;
        if (utf8Bytes > 0)
        {
            utf8Path.resize(static_cast<size_t>(utf8Bytes));
            WideCharToMultiByte(CP_UTF8, 0, path.c_str(),
                static_cast<int>(path.size()), &utf8Path[0], utf8Bytes,
                nullptr, nullptr);
        }
        ss << utf8Path
           << " Source=" << (iniAvailable ? "File" : "Defaults")
           << " Output=" << config.outputWidth << "x" << config.outputHeight
           << " Mode=" << GetModeName(config.mode)
           << " AutoExposure=" << (config.autoExposure ? 1 : 0)
           << " MVLowRes=" << (config.lowResolutionMotionVectors ? 1 : 0);
        NGXLog(ss.str());
        return config;
    }

    uint32_t GetOutputWidth()
    {
        return g_state.config.outputWidth ? g_state.config.outputWidth : 2560u;
    }

    uint32_t GetOutputHeight()
    {
        return g_state.config.outputHeight ? g_state.config.outputHeight : 1440u;
    }

    uint32_t GetRenderWidth()
    {
        return g_state.renderWidth ? g_state.renderWidth : 1707u;
    }

    uint32_t GetRenderHeight()
    {
        return g_state.renderHeight ? g_state.renderHeight : 960u;
    }

    DLSSMode GetDLSSMode()
    {
        return g_state.config.mode;
    }

    const char* GetActiveModeName()
    {
        return GetModeName(
            g_state.config.mode);
    }

    void LogActiveSettings(
        const char* reason)
    {
        int flags =
            NVSDK_NGX_DLSS_Feature_Flags_None;

        if (g_state.config.autoExposure)
        {
            flags |=
                NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
        }

        if (g_state.config.lowResolutionMotionVectors)
        {
            flags |=
                NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
        }

        std::ostringstream ss;
        ss
            << "ACTIVE DLSS SETTINGS"
            << " Reason=" << (reason ? reason : "unspecified")
            << " Initialized=" << (g_state.initialized ? 1 : 0)
            << " Available=" << (g_state.dlssAvailable ? 1 : 0)
            << " FeatureReady=" << (g_state.config.mode ==
                ss2ngx::DLSSMode::Native ? 0 :
                (g_state.featureReady ? 1 : 0))
            << " WorldHandoffReady=" << (g_state.featureReady ? 1 : 0)
            << " Mode=" << GetModeName(g_state.config.mode)
            << " PerfQuality="
            << (g_state.config.mode == ss2ngx::DLSSMode::Native ? -1 :
                static_cast<int>(GetNGXMode(g_state.config.mode)))
            << " Render=" << g_state.renderWidth << "x" << g_state.renderHeight
            << " Output=" << g_state.config.outputWidth << "x"
            << g_state.config.outputHeight
            << " AutoExposure=" << (g_state.config.autoExposure ? 1 : 0)
            << " MVLowRes="
            << (g_state.config.lowResolutionMotionVectors ? 1 : 0)
            << " FeatureFlags=0x"
            << std::hex << std::uppercase
            << static_cast<unsigned int>(flags)
            << std::dec;

        if (g_state.outputTexture)
        {
            D3D11_TEXTURE2D_DESC outputDesc{};
            g_state.outputTexture->GetDesc(
                &outputDesc);

            ss
                << " OutputTexture="
                << outputDesc.Width << "x" << outputDesc.Height
                << ":Fmt" << static_cast<unsigned int>(outputDesc.Format);
        }

        NGXLog(ss.str());
    }

    bool Initialize(
        ID3D11Device* device,
        ID3D11DeviceContext* immediateContext,
        const Config& config)
    {
        if (!device ||
            !immediateContext)
        {
            NGXLog(
                "Initialize rejected null D3D11 device/context.");
            return false;
        }

        if (g_state.initialized)
        {
            if (g_state.device == device &&
                g_state.immediateContext ==
                    immediateContext)
            {
                return true;
            }

            NGXLog(
                "Initialize called with a different device; shutting down prior NGX instance.");
            Shutdown();
        }

        g_state.config = LoadConfigFromIni(config);
        if (g_state.config.mode == DLSSMode::Native)
        {
            // The world capture/actor-shadow handoff still uses the paired
            // render targets, at output resolution. Do not initialize NGX.
            g_state.device = device;
            g_state.device->AddRef();
            g_state.immediateContext = immediateContext;
            g_state.immediateContext->AddRef();
            g_state.renderWidth = g_state.config.outputWidth;
            g_state.renderHeight = g_state.config.outputHeight;
            g_state.initialized = true;
            g_state.featureReady = true; // World handoff readiness.
            NGXLog("Native shadow mode active; NGX initialization and evaluation disabled.");
            LogActiveSettings("NativeWorldReady");
            return true;
        }
        g_state.dataPath =
            GetNGXDataPath();

        {
            std::ostringstream ss;
            ss
                << "Initializing direct NGX D3D11. AppId=0x"
                << std::hex
                << std::uppercase
                << g_state.config.applicationId
                << " Output="
                << std::dec
                << g_state.config.outputWidth
                << "x"
                << g_state.config.outputHeight;

            NGXLog(ss.str());
        }

        NVSDK_NGX_Result result =
            NVSDK_NGX_D3D11_Init(
                g_state.config.applicationId,
                g_state.dataPath.c_str(),
                device);

        if (!NGXSuccess(
                result,
                "NVSDK_NGX_D3D11_Init"))
        {
            return false;
        }

        g_state.device = device;
        g_state.device->AddRef();

        g_state.immediateContext =
            immediateContext;
        g_state.immediateContext->AddRef();

        g_state.initialized = true;

        NGXLog(
            "NVSDK_NGX_D3D11_Init succeeded.");

        result =
            NVSDK_NGX_D3D11_GetCapabilityParameters(
                &g_state.capabilityParams);

        if (!NGXSuccess(
                result,
                "NVSDK_NGX_D3D11_GetCapabilityParameters") ||
            !g_state.capabilityParams)
        {
            Shutdown();
            return false;
        }

        if (!QueryDLSSAvailability())
        {
            NGXLog(
                "Direct NGX initialized, but DLSS SR is not available.");
            return false;
        }

        if (g_state.config.mode != DLSSMode::DLAA)
        {
            if (!QueryOptimalSettings())
                return false;
        }
        else
        {
            g_state.renderWidth =
                g_state.config.outputWidth;

            g_state.renderHeight =
                g_state.config.outputHeight;
        }

        // Native low-resolution KEX world rendering is now supplied directly
        // to NGX, so the validation downsample shader is no longer required.
        return CreateDLSSFeature();
    }

    bool CreateDLSSFeature()
    {
        if (g_state.config.mode == DLSSMode::Native)
            return g_state.initialized;
        if (!g_state.initialized ||
            !g_state.dlssAvailable ||
            !g_state.immediateContext)
        {
            return false;
        }

        ReleaseFeature();

        NVSDK_NGX_Result result =
            NVSDK_NGX_D3D11_AllocateParameters(
                &g_state.featureParams);

        if (!NGXSuccess(
                result,
                "NVSDK_NGX_D3D11_AllocateParameters") ||
            !g_state.featureParams)
        {
            return false;
        }

        const bool superResolution =
            g_state.config.mode != DLSSMode::DLAA;

        NVSDK_NGX_DLSS_Create_Params createParams{};

        createParams.Feature.InWidth =
            superResolution
                ? g_state.renderWidth
                : g_state.config.outputWidth;

        createParams.Feature.InHeight =
            superResolution
                ? g_state.renderHeight
                : g_state.config.outputHeight;

        createParams.Feature.InTargetWidth =
            g_state.config.outputWidth;

        createParams.Feature.InTargetHeight =
            g_state.config.outputHeight;

        createParams.Feature.InPerfQualityValue =
            GetNGXMode(g_state.config.mode);

        int flags =
            NVSDK_NGX_DLSS_Feature_Flags_None;

        if (g_state.config.autoExposure)
        {
            flags |=
                NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
        }

        const bool effectiveMVLowRes =
            g_state.config.lowResolutionMotionVectors &&
            (g_state.renderWidth != g_state.config.outputWidth ||
             g_state.renderHeight != g_state.config.outputHeight);

        if (effectiveMVLowRes)
        {
            flags |=
                NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
        }

        // V25 motion vectors are intentionally NON-jittered. Projection
        // jitter is passed separately in InJitterOffsetX/Y, so do not set
        // NVSDK_NGX_DLSS_Feature_Flags_MVJittered here.
        createParams.InFeatureCreateFlags =
            flags;

        createParams.InEnableOutputSubrects =
            false;

        {
            std::ostringstream ss;
            ss
                << "EFFECTIVE NGX CREATE PARAMS"
                << " Mode=" << GetModeName(g_state.config.mode)
                << " PerfQuality="
                << static_cast<int>(createParams.Feature.InPerfQualityValue)
                << " Render="
                << createParams.Feature.InWidth
                << "x"
                << createParams.Feature.InHeight
                << " Target="
                << createParams.Feature.InTargetWidth
                << "x"
                << createParams.Feature.InTargetHeight
                << " AutoExposure="
                << (g_state.config.autoExposure ? 1 : 0)
                << " MVLowRes="
                << (effectiveMVLowRes ? 1 : 0)
                << " MVJittered=0"
                << " FeatureFlags=0x"
                << std::hex
                << std::uppercase
                << static_cast<unsigned int>(
                    createParams.InFeatureCreateFlags)
                << std::dec
                << " OutputSubrects="
                << (createParams.InEnableOutputSubrects ? 1 : 0);

            NGXLog(ss.str());
        }

        result =
            NGX_D3D11_CREATE_DLSS_EXT(
                g_state.immediateContext,
                &g_state.featureHandle,
                g_state.featureParams,
                &createParams);

        if (!NGXSuccess(
                result,
                "NGX_D3D11_CREATE_DLSS_EXT") ||
            !g_state.featureHandle)
        {
            ReleaseFeature();
            return false;
        }

        g_state.featureReady = true;
        g_state.lastEvaluatedCameraFrame =
            UINT64_MAX;

        NGXLog(
            superResolution
                ? "DLSS Super Resolution feature creation succeeded."
                : "DLAA feature creation succeeded.");

        LogActiveSettings(
            "FeatureCreated");

        return true;
    }

    static bool EvaluateActiveQualitySR(
        ID3D11DeviceContext* immediateContext)
    {
        if (!immediateContext ||
            !g_state.initialized ||
            !g_state.featureReady ||
            !g_state.featureHandle ||
            !g_state.featureParams)
        {
            static bool s_loggedStateNotReady = false;

            if (!s_loggedStateNotReady)
            {
                std::ostringstream ss;
                ss
                    << "DIRECT SR gate: NGX state not ready."
                    << " Context=" << immediateContext
                    << " Initialized=" << (g_state.initialized ? 1 : 0)
                    << " FeatureReady=" << (g_state.featureReady ? 1 : 0)
                    << " Handle=" << g_state.featureHandle
                    << " Params=" << g_state.featureParams;

                NGXLog(ss.str());
                s_loggedStateNotReady = true;
            }

            return false;
        }

        if (immediateContext !=
            g_state.immediateContext)
        {
            NGXLog(
                "EvaluateDLAA/QualitySR rejected non-initialization D3D11 context.");
            return false;
        }

        ID3D11Texture2D* sourceColor =
            GetDLSSWorldColorTexture();

        ID3D11Texture2D* sourceDepth =
            GetDLSSWorldDepthTexture();

        ID3D11Texture2D* sourceMotion =
            GetGeneratedCameraMotionTexture();

        if (!sourceColor ||
            !sourceDepth ||
            !sourceMotion)
        {
            static uint64_t s_missingInputLogCount = 0;
            ++s_missingInputLogCount;

            if (s_missingInputLogCount <= 10 ||
                (s_missingInputLogCount % 600) == 0)
            {
                std::ostringstream ss;
                ss
                    << "DIRECT SR gate: missing input."
                    << " Color=" << sourceColor
                    << " Depth=" << sourceDepth
                    << " Motion=" << sourceMotion;

                NGXLog(ss.str());
            }

            return false;
        }

        float projection[16]{};
        float view[16]{};
        float cameraPos[3]{};
        uint64_t cameraFrame = 0;

        if (!GetCurrentWorldCameraState(
                projection,
                view,
                cameraPos,
                &cameraFrame))
        {
            static bool s_loggedCameraMissing = false;

            if (!s_loggedCameraMissing)
            {
                NGXLog(
                    "DIRECT SR gate: current world camera state unavailable.");
                s_loggedCameraMissing = true;
            }

            return false;
        }

        if (g_state.lastEvaluatedCameraFrame ==
            cameraFrame)
        {
            return true;
        }

        D3D11_TEXTURE2D_DESC colorDesc{};
        D3D11_TEXTURE2D_DESC depthDesc{};
        D3D11_TEXTURE2D_DESC motionDesc{};

        sourceColor->GetDesc(&colorDesc);
        sourceDepth->GetDesc(&depthDesc);
        sourceMotion->GetDesc(&motionDesc);

        static bool s_loggedDirectInputSizes = false;

        if (!s_loggedDirectInputSizes)
        {
            std::ostringstream ss;
            ss
                << "DIRECT SR inputs:"
                << " Color="
                << colorDesc.Width << "x" << colorDesc.Height
                << " Fmt=" << static_cast<unsigned int>(colorDesc.Format)
                << " Depth="
                << depthDesc.Width << "x" << depthDesc.Height
                << " Fmt=" << static_cast<unsigned int>(depthDesc.Format)
                << " Motion="
                << motionDesc.Width << "x" << motionDesc.Height
                << " Fmt=" << static_cast<unsigned int>(motionDesc.Format)
                << " Expected="
                << g_state.renderWidth << "x" << g_state.renderHeight;

            NGXLog(ss.str());
            s_loggedDirectInputSizes = true;
        }

        if (colorDesc.Width != g_state.renderWidth ||
            colorDesc.Height != g_state.renderHeight ||
            depthDesc.Width != g_state.renderWidth ||
            depthDesc.Height != g_state.renderHeight ||
            motionDesc.Width != g_state.renderWidth ||
            motionDesc.Height != g_state.renderHeight)
        {
            static bool s_loggedInputMismatch = false;

            if (!s_loggedInputMismatch)
            {
                std::ostringstream ss;
                ss
                    << "Direct DLSS input-size mismatch."
                    << " Color="
                    << colorDesc.Width << "x" << colorDesc.Height
                    << " Depth="
                    << depthDesc.Width << "x" << depthDesc.Height
                    << " Motion="
                    << motionDesc.Width << "x" << motionDesc.Height
                    << " Expected="
                    << g_state.renderWidth << "x" << g_state.renderHeight;

                NGXLog(ss.str());
                s_loggedInputMismatch = true;
            }

            return false;
        }

        if (!EnsureDirectSROutputTexture(
                sourceColor))
        {
            static bool s_loggedOutputFailure = false;

            if (!s_loggedOutputFailure)
            {
                NGXLog(
                    "DIRECT SR gate: output texture creation/validation failed.");
                s_loggedOutputFailure = true;
            }

            return false;
        }

        NVSDK_NGX_D3D11_DLSS_Eval_Params evalParams{};

        evalParams.Feature.pInColor =
            sourceColor;

        evalParams.Feature.pInOutput =
            g_state.outputTexture;

        evalParams.pInDepth =
            sourceDepth;

        evalParams.pInMotionVectors =
            sourceMotion;

        evalParams.InRenderSubrectDimensions.Width =
            g_state.renderWidth;

        evalParams.InRenderSubrectDimensions.Height =
            g_state.renderHeight;

        float jitterX = 0.0f;
        float jitterY = 0.0f;
        uint64_t jitterFrame = 0;

        if (GetCurrentWorldJitter(
                &jitterX,
                &jitterY,
                &jitterFrame) &&
            jitterFrame == cameraFrame)
        {
            evalParams.InJitterOffsetX =
                jitterX;

            evalParams.InJitterOffsetY =
                jitterY;
        }
        else
        {
            evalParams.InJitterOffsetX = 0.0f;
            evalParams.InJitterOffsetY = 0.0f;
        }

        // Camera motion is now generated directly at render resolution,
        // already expressed in render-pixel units.
        evalParams.InMVScaleX = 1.0f;
        evalParams.InMVScaleY = 1.0f;

        const bool firstFrame =
            g_state.lastEvaluatedCameraFrame ==
                UINT64_MAX;

        // KEX may render/capture the world on alternating Present frames.
        // Delta=2 is a normal cadence, not a camera cut. Still reset for
        // backwards frame IDs or a genuine multi-frame discontinuity.
        const bool discontinuity =
            !firstFrame &&
            (cameraFrame <= g_state.lastEvaluatedCameraFrame ||
             cameraFrame - g_state.lastEvaluatedCameraFrame > 4);

        evalParams.InReset =
            (firstFrame || discontinuity)
                ? 1
                : 0;

        evalParams.InPreExposure = 1.0f;

        NVSDK_NGX_Result result =
            NGX_D3D11_EVALUATE_DLSS_EXT(
                immediateContext,
                g_state.featureHandle,
                g_state.featureParams,
                &evalParams);

        if (!NGXSuccess(
                result,
                "NGX_D3D11_EVALUATE_DLSS_EXT"))
        {
            return false;
        }

        // Diagnostic: prove whether NGX itself produced non-black output
        // before KEX post-processing consumes the SRV.
        ProbeDLSSOutput(
            immediateContext,
            cameraFrame);

        g_state.lastEvaluatedCameraFrame =
            cameraFrame;

        ++g_state.evaluateCount;

        if (g_state.evaluateCount <= 10 ||
            (g_state.evaluateCount % 600) == 0)
        {
            std::ostringstream ss;
            ss
                << "ACTIVE DLSS EVAL"
                << " Mode=" << GetModeName(g_state.config.mode)
                << " Count="
                << g_state.evaluateCount
                << " CameraFrame="
                << cameraFrame
                << " Reset="
                << evalParams.InReset
                << " Color="
                << colorDesc.Width << "x" << colorDesc.Height
                << " Depth="
                << depthDesc.Width << "x" << depthDesc.Height
                << " Motion="
                << motionDesc.Width << "x" << motionDesc.Height
                << " Render="
                << g_state.renderWidth
                << "x"
                << g_state.renderHeight
                << " Output="
                << g_state.config.outputWidth
                << "x"
                << g_state.config.outputHeight
                << " MVJittered=0"
                << " MVScale={"
                << evalParams.InMVScaleX
                << ","
                << evalParams.InMVScaleY
                << "}"
                << " Jitter={"
                << std::fixed
                << std::setprecision(4)
                << evalParams.InJitterOffsetX
                << ","
                << evalParams.InJitterOffsetY
                << "}";

            NGXLog(ss.str());
        }

        return true;
    }

    bool EvaluateDLAA(
        ID3D11DeviceContext* immediateContext)
    {
        // Compatibility name retained so existing ContextHook code does not
        // need a new exported bridge symbol. In this build it evaluates
        // DLSS Quality Super Resolution.
        return EvaluateActiveQualitySR(
            immediateContext);
    }

    ID3D11Texture2D* GetInputTexture()
    {
        return g_state.inputTexture;
    }

    ID3D11Texture2D* GetOutputTexture()
    {
        return g_state.outputTexture;
    }

    ID3D11ShaderResourceView* GetOutputSRV()
    {
        return g_state.outputSRV;
    }

    ID3D11UnorderedAccessView* GetOutputUAV()
    {
        return g_state.outputUAV;
    }


    bool CopyOutputTo(
        ID3D11DeviceContext* context,
        ID3D11Texture2D* destination)
    {
        if (!context ||
            !destination ||
            !g_state.outputTexture)
        {
            return false;
        }

        D3D11_TEXTURE2D_DESC src{};
        D3D11_TEXTURE2D_DESC dst{};

        g_state.outputTexture->GetDesc(&src);
        destination->GetDesc(&dst);

        if (src.Width != dst.Width ||
            src.Height != dst.Height ||
            src.Format != dst.Format ||
            src.SampleDesc.Count !=
                dst.SampleDesc.Count)
        {
            NGXLog(
                "CopyOutputTo rejected incompatible destination texture.");
            return false;
        }

        context->CopyResource(
            destination,
            g_state.outputTexture);

        return true;
    }

    bool IsInitialized()
    {
        return g_state.initialized;
    }

    bool IsDLSSAvailable()
    {
        return g_state.dlssAvailable;
    }

    bool IsFeatureReady()
    {
        return g_state.featureReady;
    }

    void Shutdown()
    {
        ReleaseFeature();
        ReleaseTextureResources();
        ReleaseDownsampleResources();

        if (g_state.capabilityParams)
        {
            NVSDK_NGX_Result result =
                NVSDK_NGX_D3D11_DestroyParameters(
                    g_state.capabilityParams);

            if (NVSDK_NGX_FAILED(result))
            {
                NGXSuccess(
                    result,
                    "NVSDK_NGX_D3D11_DestroyParameters(capabilities)");
            }

            g_state.capabilityParams = nullptr;
        }

        if (g_state.initialized &&
            g_state.config.mode != DLSSMode::Native &&
            g_state.device)
        {
            NVSDK_NGX_Result result =
                NVSDK_NGX_D3D11_Shutdown1(
                    g_state.device);

            if (NVSDK_NGX_FAILED(result))
            {
                NGXSuccess(
                    result,
                    "NVSDK_NGX_D3D11_Shutdown1");
            }
        }

        SafeRelease(g_state.immediateContext);
        SafeRelease(g_state.device);

        g_state.initialized = false;
        g_state.dlssAvailable = false;
        g_state.featureReady = false;

        g_state.renderWidth = 0;
        g_state.renderHeight = 0;
        g_state.minRenderWidth = 0;
        g_state.minRenderHeight = 0;
        g_state.maxRenderWidth = 0;
        g_state.maxRenderHeight = 0;

        g_state.lastEvaluatedCameraFrame =
            UINT64_MAX;

        g_state.evaluateCount = 0;

        NGXLog(
            "Direct NGX D3D11 bridge shutdown complete.");
    }
}

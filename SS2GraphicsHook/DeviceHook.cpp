#include "DeviceHook.h"
#include "HookLogConfig.h"
#include "PPMCaptureConfig.h"
#include "ShaderLightProbe.h"
#include "KexObjectLightPathProbe.h"

#define NOMINMAX
#include <Windows.h>
#include <dxgi.h>

#include <fstream>
#include <sstream>
#include <string>
#include <vector>

ID3D11Texture2D* g_candidateTexture = nullptr;


static void DeviceLog(const std::string& message)
{
    if (!SS2HookLoggingEnabled()) return;
    HMODULE self = nullptr;

    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&DeviceLog),
        &self
    );

    wchar_t modulePath[MAX_PATH]{};

    GetModuleFileNameW(
        self,
        modulePath,
        MAX_PATH
    );

    std::wstring path = modulePath;

    size_t slash = path.find_last_of(L"\\/");

    if (slash != std::wstring::npos)
        path.resize(slash + 1);

    path += L"SS2GraphicsHook.log";

    std::ofstream log(path, std::ios::app);

    if (log)
        log << message << std::endl;
}

bool DumpCandidateTexture(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    uint64_t frame)
{
    if (!SS2PPMCaptureEnabled()) return false;
    static int dumpCount = 0;
    static uint64_t lastDumpFrame = 0;

    if (dumpCount >= 10)
        return false;

    //
   // Capture approximately every 30 frames.
   //
    if (lastDumpFrame != 0 &&
        frame - lastDumpFrame < 10)
    {
        return false;
    }

    if (!device ||
        !context ||
        !g_candidateTexture)
    {
        return false;
    }

    // Hold the original texture across staging creation. CreateTexture2D is
    // hooked too; a new resource must never change the source mid-dump.
    ID3D11Texture2D* source = g_candidateTexture;
    source->AddRef();

    D3D11_TEXTURE2D_DESC srcDesc{};
    source->GetDesc(&srcDesc);

    //
    // Only dump our expected SNORM texture.
    //
    if (srcDesc.Format != DXGI_FORMAT_R8G8B8A8_SNORM)
    {
        source->Release();
        return false;
    }

    D3D11_TEXTURE2D_DESC stagingDesc =
        srcDesc;

    stagingDesc.Usage =
        D3D11_USAGE_STAGING;

    stagingDesc.BindFlags = 0;

    stagingDesc.CPUAccessFlags =
        D3D11_CPU_ACCESS_READ;

    stagingDesc.MiscFlags = 0;

    ID3D11Texture2D* staging = nullptr;

    HRESULT hr = device->CreateTexture2D(
        &stagingDesc,
        nullptr,
        &staging
    );

    if (FAILED(hr) || !staging)
    {
        DeviceLog(
            "DumpCandidateTexture: "
            "failed to create staging texture"
        );

        source->Release();
        return false;
    }

    //
    // GPU copy.
    //
    context->CopyResource(
        staging,
        source
    );

    //
    // Wait until the copy is available to CPU.
    //
    D3D11_MAPPED_SUBRESOURCE mapped{};

    hr = context->Map(
        staging,
        0,
        D3D11_MAP_READ,
        0,
        &mapped
    );

    if (FAILED(hr))
    {
        DeviceLog(
            "DumpCandidateTexture: Map failed"
        );

        staging->Release();
        source->Release();
        return false;
    }

    //
    // Determine output path next to dxgi.dll.
    //
    HMODULE self = nullptr;

    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(
            &DumpCandidateTexture
            ),
        &self
    );

    wchar_t modulePath[MAX_PATH]{};

    GetModuleFileNameW(
        self,
        modulePath,
        MAX_PATH
    );

    std::wstring path = modulePath;

    size_t slash =
        path.find_last_of(L"\\/");

    if (slash != std::wstring::npos)
        path.resize(slash + 1);

    path +=
        L"candidate_" +
        std::to_wstring(dumpCount) +
        L".ppm";

    std::ofstream out(
        path,
        std::ios::binary
    );

    if (!out)
    {
        context->Unmap(staging, 0);
        staging->Release();
        source->Release();

        DeviceLog(
            "DumpCandidateTexture: "
            "failed to open output file"
        );

        return false;
    }

    //
    // PPM RGB image.
    //
    out
        << "P6\n"
        << srcDesc.Width
        << " "
        << srcDesc.Height
        << "\n255\n";

    for (UINT y = 0;
        y < srcDesc.Height;
        ++y)
    {
        const signed char* row =
            reinterpret_cast<const signed char*>(
                static_cast<const unsigned char*>(
                    mapped.pData
                    ) +
                static_cast<size_t>(y) *
                mapped.RowPitch
                );

        for (UINT x = 0;
            x < srcDesc.Width;
            ++x)
        {
            //
            // R8G8B8A8_SNORM:
            //
            // Convert signed [-128,127]
            // into viewable [0,255].
            //
            int r =
                static_cast<int>(
                    row[x * 4 + 0]
                    ) + 128;

            int g =
                static_cast<int>(
                    row[x * 4 + 1]
                    ) + 128;

            int b =
                static_cast<int>(
                    row[x * 4 + 2]
                    ) + 128;

            unsigned char rgb[3] =
            {
                static_cast<unsigned char>(r),
                static_cast<unsigned char>(g),
                static_cast<unsigned char>(b)
            };

            out.write(
                reinterpret_cast<char*>(rgb),
                3
            );
        }
    }

    out.close();

    context->Unmap(
        staging,
        0
    );

    staging->Release();
    source->Release();

    lastDumpFrame = frame;
    ++dumpCount;

    DeviceLog(
        "*** Candidate texture dumped "
        "to candidate.ppm ***"
    );

    return true;
}


static const char* FormatName(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
        return "R8G8B8A8_UNORM";

    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return "R8G8B8A8_UNORM_SRGB";

    case DXGI_FORMAT_R16G16_FLOAT:
        return "R16G16_FLOAT";

    case DXGI_FORMAT_R16G16_SNORM:
        return "R16G16_SNORM";

    case DXGI_FORMAT_R16G16_UNORM:
        return "R16G16_UNORM";

    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return "R16G16B16A16_FLOAT";

    case DXGI_FORMAT_R32_FLOAT:
        return "R32_FLOAT";

    case DXGI_FORMAT_R32G32_FLOAT:
        return "R32G32_FLOAT";

    case DXGI_FORMAT_R32G32B32A32_FLOAT:
        return "R32G32B32A32_FLOAT";

    case DXGI_FORMAT_R24G8_TYPELESS:
        return "R24G8_TYPELESS";

    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        return "D24_UNORM_S8_UINT";

    case DXGI_FORMAT_R32_TYPELESS:
        return "R32_TYPELESS";

    case DXGI_FORMAT_D32_FLOAT:
        return "D32_FLOAT";

    case DXGI_FORMAT_R11G11B10_FLOAT:
        return "R11G11B10_FLOAT";

    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return "R10G10B10A2_UNORM";

    case DXGI_FORMAT_R8G8_UNORM:
        return "R8G8_UNORM";

    case DXGI_FORMAT_R8G8_SNORM:
        return "R8G8_SNORM";

    default:
        return "OTHER";
    }
}


using CreateTexture2D_t =
HRESULT(STDMETHODCALLTYPE*)(
    ID3D11Device* device,
    const D3D11_TEXTURE2D_DESC* desc,
    const D3D11_SUBRESOURCE_DATA* initialData,
    ID3D11Texture2D** texture
    );

static CreateTexture2D_t
g_originalCreateTexture2D = nullptr;

using CreatePixelShader_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*,
    const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**);
using CreateVertexShader_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*,
    const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11VertexShader**);
using CreateComputeShader_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*,
    const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11ComputeShader**);
static CreateVertexShader_t g_originalCreateVertexShader = nullptr;
static CreatePixelShader_t g_originalCreatePixelShader = nullptr;
static CreateComputeShader_t g_originalCreateComputeShader = nullptr;

static HRESULT STDMETHODCALLTYPE HookCreateVertexShader(ID3D11Device* device,
    const void* code, SIZE_T length, ID3D11ClassLinkage* linkage,
    ID3D11VertexShader** out)
{
    const HRESULT hr = g_originalCreateVertexShader(device, code, length,
        linkage, out);
    KexObjectLightPathProbe::Initialize();
    if (KexObjectLightPathProbe::enabled && SUCCEEDED(hr) && out && *out &&
        code && length && length <= 1048576u)
        (*out)->SetPrivateData(ShaderLightProbe::BytecodeGuid,
            static_cast<UINT>(length), code);
    return hr;
}

static HRESULT STDMETHODCALLTYPE HookCreatePixelShader(ID3D11Device* device,
    const void* code, SIZE_T length, ID3D11ClassLinkage* linkage,
    ID3D11PixelShader** out)
{
    const HRESULT hr = g_originalCreatePixelShader(device, code, length,
        linkage, out);
    ShaderLightProbe::Initialize();
    if (ShaderLightProbe::enabled && SUCCEEDED(hr) && out && *out &&
        code && length && length <= 1048576u)
        (*out)->SetPrivateData(ShaderLightProbe::BytecodeGuid,
            static_cast<UINT>(length), code);
    return hr;
}

static HRESULT STDMETHODCALLTYPE HookCreateComputeShader(ID3D11Device* device,
    const void* code, SIZE_T length, ID3D11ClassLinkage* linkage,
    ID3D11ComputeShader** out)
{
    const HRESULT hr = g_originalCreateComputeShader(device, code, length,
        linkage, out);
    ShaderLightProbe::Initialize();
    if (ShaderLightProbe::enabled && SUCCEEDED(hr) && out && *out &&
        code && length && length <= 1048576u)
        (*out)->SetPrivateData(ShaderLightProbe::BytecodeGuid,
            static_cast<UINT>(length), code);
    return hr;
}

static void InstallShaderBytecodeHooks(void** vtable)
{
    if (!vtable) return;
    struct Entry { size_t slot; void* hook; void** original; };
    Entry entries[] = {
        {12, reinterpret_cast<void*>(&HookCreateVertexShader),
            reinterpret_cast<void**>(&g_originalCreateVertexShader)},
        {15, reinterpret_cast<void*>(&HookCreatePixelShader),
            reinterpret_cast<void**>(&g_originalCreatePixelShader)},
        {18, reinterpret_cast<void*>(&HookCreateComputeShader),
            reinterpret_cast<void**>(&g_originalCreateComputeShader)}
    };
    for (const auto& entry : entries)
    {
        void** target = &vtable[entry.slot];
        if (*target == entry.hook) continue;
        if (!*entry.original) *entry.original = *target;
        DWORD previous = 0;
        if (!VirtualProtect(target, sizeof(void*), PAGE_EXECUTE_READWRITE,
            &previous)) continue;
        InterlockedExchangePointer(target, entry.hook);
        DWORD ignored = 0;
        VirtualProtect(target, sizeof(void*), previous, &ignored);
    }
}


static HRESULT STDMETHODCALLTYPE HookCreateTexture2D(
    ID3D11Device* device,
    const D3D11_TEXTURE2D_DESC* desc,
    const D3D11_SUBRESOURCE_DATA* initialData,
    ID3D11Texture2D** texture)
{
    HRESULT hr =
        g_originalCreateTexture2D(
            device,
            desc,
            initialData,
            texture
        );

    if (SUCCEEDED(hr) &&
        desc &&
        texture &&
        *texture)
    {
        // A format alone is not a lighting signature. In particular our
        // SNORM readback textures are STAGING, have CPU read access and no
        // render binding. Never replace the tracked render target with one.
        const bool renderableSNORM =
            desc->Format == DXGI_FORMAT_R8G8B8A8_SNORM &&
            desc->Usage == D3D11_USAGE_DEFAULT &&
            desc->CPUAccessFlags == 0 &&
            desc->SampleDesc.Count == 1 &&
            desc->ArraySize == 1 &&
            (desc->BindFlags & (D3D11_BIND_RENDER_TARGET |
                                D3D11_BIND_UNORDERED_ACCESS)) != 0;
        if (renderableSNORM)
        {
            if (g_candidateTexture)
            {
                g_candidateTexture->Release();
                g_candidateTexture = nullptr;
            }

            g_candidateTexture = *texture;
            g_candidateTexture->AddRef();

            DeviceLog(
                "*** Diagnostic renderable SNORM texture selected: "
                + std::to_string(desc->Width)
                + "x"
                + std::to_string(desc->Height)
                + " Bind=" + std::to_string(desc->BindFlags)
                + " ***"
            );
        }
    }

    if (SUCCEEDED(hr) && desc)
    {
        //
        // Ignore ordinary texture assets.
        //
        // We're interested in resources involved in rendering,
        // depth, compute, or shader-readable render buffers.
        //
        const bool interesting =
            (desc->BindFlags & D3D11_BIND_RENDER_TARGET) ||
            (desc->BindFlags & D3D11_BIND_DEPTH_STENCIL) ||
            (desc->BindFlags & D3D11_BIND_UNORDERED_ACCESS);

        if (interesting)
        {
            std::ostringstream ss;

            ss
                << "CreateTexture2D "
                << "Texture=";

            if (texture && *texture)
                ss << *texture;
            else
                ss << "NULL";

            ss
                << " "
                << desc->Width
                << "x"
                << desc->Height

                << " Format="
                << FormatName(desc->Format)
                << "("
                << static_cast<int>(desc->Format)
                << ")"

                << " Mips="
                << desc->MipLevels

                << " Array="
                << desc->ArraySize

                << " Samples="
                << desc->SampleDesc.Count

                << " Usage="
                << static_cast<int>(desc->Usage)

                << " Bind=0x"
                << std::hex
                << std::uppercase
                << desc->BindFlags

                << " CPU=0x"
                << desc->CPUAccessFlags

                << " Misc=0x"
                << desc->MiscFlags;

            DeviceLog(ss.str());
        }
    }

    return hr;
}


void HookD3D11Device(ID3D11Device* device)
{
    if (!device)
    {
        DeviceLog("HookD3D11Device received NULL");
        return;
    }

    void** vtable =
        *reinterpret_cast<void***>(device);

    InstallShaderBytecodeHooks(vtable);

    //
    // ID3D11Device:
    //
    // 0 QueryInterface
    // 1 AddRef
    // 2 Release
    // 3 CreateBuffer
    // 4 CreateTexture1D
    // 5 CreateTexture2D
    //
    constexpr size_t CREATE_TEXTURE_2D_INDEX = 5;

    void** target =
        &vtable[CREATE_TEXTURE_2D_INDEX];

    if (*target ==
        reinterpret_cast<void*>(
            &HookCreateTexture2D
            ))
    {
        DeviceLog(
            "CreateTexture2D already hooked"
        );

        return;
    }

    if (!g_originalCreateTexture2D)
    {
        g_originalCreateTexture2D =
            reinterpret_cast<CreateTexture2D_t>(
                *target
                );
    }

    DWORD oldProtect = 0;

    if (!VirtualProtect(
        target,
        sizeof(void*),
        PAGE_EXECUTE_READWRITE,
        &oldProtect))
    {
        DeviceLog(
            "VirtualProtect failed for CreateTexture2D"
        );

        return;
    }

    InterlockedExchangePointer(
        target,
        reinterpret_cast<void*>(
            &HookCreateTexture2D
            )
    );

    DWORD unused = 0;

    VirtualProtect(
        target,
        sizeof(void*),
        oldProtect,
        &unused
    );

    DeviceLog(
        "ID3D11Device::CreateTexture2D hook installed"
    );
}

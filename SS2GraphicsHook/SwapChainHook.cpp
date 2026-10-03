#include "SwapChainHook.h"
#include "ContextHook.h"
#include "ContextHookExports.h"
#include <Windows.h>
#include <d3d11.h>
#include "DeviceHook.h"
#include <fstream>
#include <string>
#include <sstream>
#include <algorithm>
#include "SS2NGXDLSSBridge.h"
#include "HookLogConfig.h"

void ProbeImmediateContextVtableIntegrityFromDevice(ID3D11Device* device);



static void SwapLog(const std::string& message)
{
    if (!SS2HookLoggingEnabled()) return;
    HMODULE self = nullptr;

    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&SwapLog),
        &self
    );

    wchar_t modulePath[MAX_PATH]{};
    GetModuleFileNameW(self, modulePath, MAX_PATH);

    std::wstring path = modulePath;

    size_t slash = path.find_last_of(L"\\/");

    if (slash != std::wstring::npos)
        path.resize(slash + 1);

    path += L"SS2GraphicsHook.log";

    std::ofstream log(path, std::ios::app);

    if (log)
        log << message << std::endl;

    OutputDebugStringA(
        ("[SS2GraphicsHook] " + message + "\n").c_str()
    );
}

using Present_t =
HRESULT(STDMETHODCALLTYPE*)(
    IDXGISwapChain* swapChain,
    UINT syncInterval,
    UINT flags
    );

static Present_t g_originalPresent = nullptr;

static unsigned long g_presentCount = 0;

static void InspectPipelineState(IDXGISwapChain* swapChain)
{
    ID3D11Device* device = nullptr;

    HRESULT hr = swapChain->GetDevice(
        __uuidof(ID3D11Device),
        reinterpret_cast<void**>(&device)
    );

    if (FAILED(hr) || !device)
    {
        SwapLog("InspectPipelineState: no D3D11 device");
        return;
    }

    ID3D11DeviceContext* context = nullptr;
    device->GetImmediateContext(&context);

    if (!context)
    {
        SwapLog("InspectPipelineState: no immediate context");
        device->Release();
        return;
    }

    SwapLog("----- PIPELINE STATE AT PRESENT -----");

    // -----------------------------------------------------
    // Viewport(s)
    // -----------------------------------------------------

    UINT viewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT viewports[
        D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE
    ]{};

        context->RSGetViewports(
            &viewportCount,
            viewports
        );

        SwapLog(
            "Viewport count = " +
            std::to_string(viewportCount)
        );

        for (UINT i = 0; i < viewportCount; ++i)
        {
            std::ostringstream ss;

            ss << "Viewport[" << i << "]"
                << " X=" << viewports[i].TopLeftX
                << " Y=" << viewports[i].TopLeftY
                << " Width=" << viewports[i].Width
                << " Height=" << viewports[i].Height
                << " MinDepth=" << viewports[i].MinDepth
                << " MaxDepth=" << viewports[i].MaxDepth;

            SwapLog(ss.str());
        }

        // -----------------------------------------------------
        // Current render targets / depth
        // -----------------------------------------------------

        ID3D11RenderTargetView* rtv = nullptr;
        ID3D11DepthStencilView* dsv = nullptr;

        context->OMGetRenderTargets(
            1,
            &rtv,
            &dsv
        );

        if (rtv)
        {
            ID3D11Resource* resource = nullptr;
            rtv->GetResource(&resource);

            if (resource)
            {
                ID3D11Texture2D* texture = nullptr;

                if (SUCCEEDED(
                    resource->QueryInterface(
                        __uuidof(ID3D11Texture2D),
                        reinterpret_cast<void**>(&texture)
                    )))
                {
                    D3D11_TEXTURE2D_DESC desc{};
                    texture->GetDesc(&desc);

                    std::ostringstream ss;

                    ss << "Bound RTV:"
                        << " Width=" << desc.Width
                        << " Height=" << desc.Height
                        << " Format=" << static_cast<int>(desc.Format)
                        << " Mips=" << desc.MipLevels
                        << " ArraySize=" << desc.ArraySize
                        << " SampleCount=" << desc.SampleDesc.Count
                        << " BindFlags=0x"
                        << std::hex
                        << std::uppercase
                        << desc.BindFlags;

                    SwapLog(ss.str());

                    texture->Release();
                }

                resource->Release();
            }

            rtv->Release();
        }
        else
        {
            SwapLog("Bound RTV: NULL");
        }

        if (dsv)
        {
            ID3D11Resource* resource = nullptr;
            dsv->GetResource(&resource);

            if (resource)
            {
                ID3D11Texture2D* texture = nullptr;

                if (SUCCEEDED(
                    resource->QueryInterface(
                        __uuidof(ID3D11Texture2D),
                        reinterpret_cast<void**>(&texture)
                    )))
                {
                    D3D11_TEXTURE2D_DESC desc{};
                    texture->GetDesc(&desc);

                    std::ostringstream ss;

                    ss << "Bound Depth:"
                        << " Width=" << desc.Width
                        << " Height=" << desc.Height
                        << " Format=" << static_cast<int>(desc.Format)
                        << " Mips=" << desc.MipLevels
                        << " ArraySize=" << desc.ArraySize
                        << " SampleCount=" << desc.SampleDesc.Count
                        << " BindFlags=0x"
                        << std::hex
                        << std::uppercase
                        << desc.BindFlags;

                    SwapLog(ss.str());

                    texture->Release();
                }

                resource->Release();
            }

            dsv->Release();
        }
        else
        {
            SwapLog("Bound Depth: NULL");
        }

        SwapLog("-------------------------------------");

        context->Release();
        device->Release();
}


// Read-only diagnostic: sample the final backbuffer immediately before Present.
// First three frames plus 120-Present snapshots (20 max); never modifies presentation.
static void ProbeFinalDLSSBackbuffer(IDXGISwapChain* swapChain)
{
    if (!swapChain || !ss2ngx::GetOutputTexture())
        return;
    static unsigned int s_probeCount = 0;
    // First 3 NGX frames plus every 120 Presents, bounded to 20 samples.
    // The later samples distinguish a brief loading fade from persistent black.
    if (s_probeCount >= 20) return;
    if (s_probeCount >= 3 && (g_presentCount % 120ull) != 0ull) return;
    ID3D11Texture2D* backBuffer = nullptr;
    if (FAILED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D),
        reinterpret_cast<void**>(&backBuffer))) || !backBuffer)
        return;
    D3D11_TEXTURE2D_DESC desc{};
    backBuffer->GetDesc(&desc);
    const bool formatOK = desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
        desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
        desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
        desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    if (!formatOK || desc.SampleDesc.Count != 1 ||
        desc.MipLevels != 1 || desc.ArraySize != 1)
    {
        SwapLog("*** DLSS FINAL BACKBUFFER PROBE unsupported texture layout");
        backBuffer->Release();
        ++s_probeCount;
        return;
    }
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    backBuffer->GetDevice(&device);
    if (!device) { backBuffer->Release(); return; }
    device->GetImmediateContext(&context);
    if (!context) { device->Release(); backBuffer->Release(); return; }
    D3D11_TEXTURE2D_DESC stageDesc = desc;
    stageDesc.Usage = D3D11_USAGE_STAGING;
    stageDesc.BindFlags = 0;
    stageDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    stageDesc.MiscFlags = 0;
    ID3D11Texture2D* stage = nullptr;
    HRESULT hr = device->CreateTexture2D(&stageDesc, nullptr, &stage);
    if (SUCCEEDED(hr) && stage)
    {
        context->CopyResource(stage, backBuffer);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        hr = context->Map(stage, 0, D3D11_MAP_READ, 0, &mapped);
        if (SUCCEEDED(hr) && mapped.pData)
        {
            unsigned int fullNonBlack = 0, centerNonBlack = 0;
            unsigned int fullMaxRGB = 0, centerMaxRGB = 0;
            for (UINT y = 0; y < 8; ++y)
            {
                const UINT py = ((2*y+1)*desc.Height)/16;
                const auto* row = static_cast<const unsigned char*>(mapped.pData)
                    + static_cast<size_t>(py)*mapped.RowPitch;
                for (UINT x = 0; x < 8; ++x)
                {
                    const UINT px = ((2*x+1)*desc.Width)/16;
                    const auto* p = row + static_cast<size_t>(px)*4;
                    const UINT mx = (std::max)(static_cast<UINT>(p[0]),
                        (std::max)(static_cast<UINT>(p[1]), static_cast<UINT>(p[2])));
                    if (mx > 2) ++fullNonBlack;
                    fullMaxRGB = (std::max)(fullMaxRGB, mx);
                    if (x >= 2 && x <= 5 && y >= 2 && y <= 5)
                    {
                        if (mx > 2) ++centerNonBlack;
                        centerMaxRGB = (std::max)(centerMaxRGB, mx);
                    }
                }
            }
            std::ostringstream ss;
            ss << "*** PRESENT COMPARE Mode=" << ss2ngx::GetActiveModeName() << " Frame=" << g_presentCount
               << " Backbuffer=" << backBuffer << " Swapchain=" << swapChain
               << " Size=" << desc.Width << "x" << desc.Height
               << " NonBlack=" << fullNonBlack << "/64"
               << " CenterNonBlack=" << centerNonBlack << "/16"
               << " MaxRGB=" << fullMaxRGB
               << " CenterMaxRGB=" << centerMaxRGB;
            SwapLog(ss.str());
            context->Unmap(stage, 0);
            ++s_probeCount;
        }
        else
        {
            SwapLog("*** DLSS FINAL BACKBUFFER Map failed");
            ++s_probeCount;
        }
        stage->Release();
    }
    else
    {
        SwapLog("*** DLSS FINAL BACKBUFFER staging create failed");
        ++s_probeCount;
    }
    context->Release();
    device->Release();
    backBuffer->Release();
}

static HRESULT STDMETHODCALLTYPE HookPresent(
    IDXGISwapChain* swapChain,
    UINT syncInterval,
    UINT flags)
{
    ++g_presentCount;
    // Register the actual buffer selected by DXGI; dimensions alone cannot
    // distinguish a swapchain texture from KEX's render targets.
    if (swapChain) {
        ID3D11Texture2D* presentBuffer=nullptr;
        if (SUCCEEDED(swapChain->GetBuffer(0,__uuidof(ID3D11Texture2D),
            reinterpret_cast<void**>(&presentBuffer))) && presentBuffer) {
            PresentTraceRegisterSwapchainBuffer(presentBuffer,g_presentCount);
            presentBuffer->Release();
        }
    }

    // Save the EXACT final backbuffer before Present, then poll F9 and arm
    // the NEXT frame. The current frame has already rendered at this point.
    ContextHookV11OnPresent(swapChain,g_presentCount);
    ContextHookSetFrame(g_presentCount);


    // -----------------------------------------------------
    // Recurring immediate-context vtable integrity probe.
    // This must execute on every Present so we can tell
    // whether KEX/D3D11 restores the Draw slots later.
    // -----------------------------------------------------
    {
        ID3D11Device* integrityDevice = nullptr;

        HRESULT integrityHr =
            swapChain->GetDevice(
                __uuidof(ID3D11Device),
                reinterpret_cast<void**>(&integrityDevice)
            );

        if (SUCCEEDED(integrityHr) && integrityDevice)
        {
            ProbeImmediateContextVtableIntegrityFromDevice(
                integrityDevice
            );

            integrityDevice->Release();
        }
    }


    //
    // Don't log every frame or the file will become enormous.
    //
    if (g_presentCount == 1)
    {
        SwapLog("================================");
        SwapLog("FIRST IDXGISwapChain::Present");
        SwapLog("================================");

        // Re-emit the authoritative NGX state at the first actual Present.
        // This makes it easy to confirm that SS2DLSS.ini affected the
        // feature the game is really using, not just the parser.
        ss2ngx::LogActiveSettings(
            "FirstPresent");

        InspectPipelineState(swapChain);

        //
        // Confirm D3D11 device
        //
        ID3D11Device* device = nullptr;

        HRESULT hr = swapChain->GetDevice(
            __uuidof(ID3D11Device),
            reinterpret_cast<void**>(&device)
        );

        if (SUCCEEDED(hr) && device)
        {
            SwapLog("Present: ID3D11Device confirmed");

            ID3D11DeviceContext* context = nullptr;
            device->GetImmediateContext(&context);

            if (context)
            {
                SwapLog(
                    "Present: Immediate D3D11 context obtained"
                );

                HookDeviceContext(context);

                context->Release();
            }

            device->Release();
        }
        else
        {
            SwapLog(
                "Present: Could not obtain ID3D11Device"
            );
        }

        //
        // Inspect current backbuffer
        //
        ID3D11Texture2D* backBuffer = nullptr;

        hr = swapChain->GetBuffer(
            0,
            __uuidof(ID3D11Texture2D),
            reinterpret_cast<void**>(&backBuffer)
        );

        if (SUCCEEDED(hr) && backBuffer)
        {
            D3D11_TEXTURE2D_DESC desc{};
            backBuffer->GetDesc(&desc);

            std::ostringstream ss;

            ss << "Present backbuffer:"
                << " Width=" << desc.Width
                << " Height=" << desc.Height
                << " Format=" << static_cast<int>(desc.Format)
                << " SampleCount=" << desc.SampleDesc.Count
                << " BindFlags=0x"
                << std::hex
                << std::uppercase
                << desc.BindFlags;

            SwapLog(ss.str());

            backBuffer->Release();
        }
        else
        {
            SwapLog(
                "Present: Could not retrieve backbuffer"
            );
        }
    }

    if (g_candidateTexture)
    {
        ID3D11Device* device = nullptr;

        if (SUCCEEDED(
            swapChain->GetDevice(
                __uuidof(ID3D11Device),
                reinterpret_cast<void**>(&device)
            )) &&
            device)
        {
            ID3D11DeviceContext* context = nullptr;

            device->GetImmediateContext(&context);

            if (context)
            {
                //DumpCandidateTexture(
                 //   device,
                  //  context,
                  //  g_presentCount
                //);

                context->Release();
            }

            device->Release();
        }
    }

    // DLSS Quality evaluation/substitution now occurs inside the
    // ContextHook PSSetShaderResources hook at the world->postprocess
    // transition. Do not overwrite the final swapchain backbuffer here;
    // doing so erases KEX UI/HUD rendered after the world pass.

    //
    // Periodic proof that Present continues firing.
    //
    if ((g_presentCount % 600) == 0)
    {
        SwapLog(
            "Present count = " +
            std::to_string(g_presentCount)
        );
    }

    // Identical final-backbuffer sampling in both comparison builds.
    ProbeFinalDLSSBackbuffer(swapChain);

    return g_originalPresent(
        swapChain,
        syncInterval,
        flags
    );
}

void HookSwapChain(IDXGISwapChain* swapChain)
{
    if (!swapChain)
    {
        SwapLog("HookSwapChain received NULL");
        return;
    }

    void** vtable =
        *reinterpret_cast<void***>(swapChain);

    //
    // IDXGISwapChain vtable:
    //
    // 0 QueryInterface
    // 1 AddRef
    // 2 Release
    // ...
    // 8 Present
    //
    constexpr size_t PRESENT_INDEX = 8;

    void** target = &vtable[PRESENT_INDEX];

    if (*target ==
        reinterpret_cast<void*>(&HookPresent))
    {
        SwapLog("Present already hooked");
        return;
    }

    if (!g_originalPresent)
    {
        g_originalPresent =
            reinterpret_cast<Present_t>(*target);
    }

    DWORD oldProtect = 0;

    if (!VirtualProtect(
        target,
        sizeof(void*),
        PAGE_EXECUTE_READWRITE,
        &oldProtect))
    {
        SwapLog(
            "VirtualProtect failed while hooking Present"
        );

        return;
    }

    InterlockedExchangePointer(
        target,
        reinterpret_cast<void*>(&HookPresent)
    );

    DWORD unused = 0;

    VirtualProtect(
        target,
        sizeof(void*),
        oldProtect,
        &unused
    );

    SwapLog("IDXGISwapChain::Present hook installed");
}

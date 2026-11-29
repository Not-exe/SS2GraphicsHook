#include "SwapChainHook.h"
#include "ContextHook.h"
#include "ContextHookExports.h"
#include <Windows.h>
#include <d3d11.h>
#include <dxgi1_5.h>
#include "DeviceHook.h"
#include <fstream>
#include <string>
#include <sstream>
#include <algorithm>
#include <atomic>
#include "SS2NGXDLSSBridge.h"
#include "HookLogConfig.h"




static void SwapLog(const std::string& message)
{
    SS2HookLog(message);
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



// ---- Variable refresh ----
static bool g_vrrActive = false;     // The swap chain is flip model.
static bool g_vrrTearing = false;    // It was made with ALLOW_TEARING.
static float g_refreshRate = 0.0f;   // The display's, for the automatic cap.

static bool TearingSupported(IUnknown* factory)
{
    if (!factory) return false;
    IDXGIFactory5* factory5 = nullptr;
    if (FAILED(factory->QueryInterface(__uuidof(IDXGIFactory5),
            reinterpret_cast<void**>(&factory5))) || !factory5) return false;
    BOOL allow = FALSE;
    const bool ok = SUCCEEDED(factory5->CheckFeatureSupport(
        DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow))) && allow;
    factory5->Release();
    return ok;
}
static bool Upgrade(IUnknown* factory, DXGI_SWAP_EFFECT& effect, UINT& count,
    UINT& flags, UINT samples)
{
    if (!ContextHookVrrRequested() || samples != 1) return false;
    if (effect == DXGI_SWAP_EFFECT_FLIP_DISCARD ||
        effect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL)
    {
        // Already flip model: only add tearing.
        if (!(flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) && TearingSupported(factory))
        { flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING; return true; }
        return false;
    }
    effect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    if (count < 2) count = 2;
    if (TearingSupported(factory)) flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    return true;
}
bool SwapChainPrepareDesc(IUnknown* factory, DXGI_SWAP_CHAIN_DESC& desc)
{
    return Upgrade(factory, desc.SwapEffect, desc.BufferCount, desc.Flags,
        desc.SampleDesc.Count);
}
bool SwapChainPrepareDesc1(IUnknown* factory, DXGI_SWAP_CHAIN_DESC1& desc)
{
    return Upgrade(factory, desc.SwapEffect, desc.BufferCount, desc.Flags,
        desc.SampleDesc.Count);
}
void SwapChainCreated(bool upgraded, UINT flags)
{
    g_vrrActive = upgraded;
    g_vrrTearing = upgraded && (flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;
    SwapLog(std::string("[VRR] Swap chain ") + (upgraded ? "flip model" : "unchanged") +
        " Tearing=" + (g_vrrTearing ? "1" : "0"));
}
// The display's refresh rate, looked up now and then (the window can move).
static void UpdateRefreshRate(IDXGISwapChain* swapChain)
{
    static unsigned counter = 0;
    if (!swapChain || (g_refreshRate > 0.0f && (++counter % 600) != 0)) return;
    IDXGIOutput* output = nullptr;
    if (FAILED(swapChain->GetContainingOutput(&output)) || !output) return;
    DXGI_OUTPUT_DESC desc{};
    if (SUCCEEDED(output->GetDesc(&desc)))
    {
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        if (EnumDisplaySettingsW(desc.DeviceName, ENUM_CURRENT_SETTINGS, &mode) &&
            mode.dmDisplayFrequency > 1)
            g_refreshRate = static_cast<float>(mode.dmDisplayFrequency);
    }
    output->Release();
}
// With VRR and no cap set, frames are held a little under the refresh rate
// (e.g. 138 at 144 Hz, 224 at 240 Hz) so they stay inside the variable range
// and v-sync never adds its wait.
static float EffectiveFrameLimit()
{
    const float set = ContextHookFrameLimit();
    if (set > 0.0f) return set;
    if (!g_vrrActive || g_refreshRate < 30.0f) return 0.0f;
    return g_refreshRate - g_refreshRate * g_refreshRate / 3600.0f;
}

// [Display] FrameLimit: hold each Present to a fixed rate. A frame that
// takes longer than the period is not waited on; after a long stall the
// schedule restarts instead of rushing frames out to catch up.
static void PaceFrame()
{
    const float fps = EffectiveFrameLimit();
    static LARGE_INTEGER frequency{};
    static long long next = 0;
    static HANDLE timer = nullptr;
    static bool timerTried = false;
    if (fps <= 0.0f) { next = 0; return; }
    if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
    if (!timerTried)
    {
        timerTried = true;
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
        timer = CreateWaitableTimerExW(nullptr, nullptr,
            CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!timer) timer = CreateWaitableTimerExW(nullptr, nullptr, 0,
            TIMER_ALL_ACCESS);
    }
    const long long period = static_cast<long long>(
        static_cast<double>(frequency.QuadPart) / fps);
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (!next || now.QuadPart - next > period * 4) next = now.QuadPart;
    const long long margin = frequency.QuadPart / 1000; // Spin the last 1 ms.
    const long long remaining = next - now.QuadPart;
    if (remaining > margin * 2 && timer)
    {
        LARGE_INTEGER due{};
        due.QuadPart = -static_cast<long long>(
            static_cast<double>(remaining - margin) * 1.0e7 /
            static_cast<double>(frequency.QuadPart));
        if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
            WaitForSingleObject(timer, 100);
    }
    for (;;)
    {
        QueryPerformanceCounter(&now);
        if (now.QuadPart >= next) break;
        YieldProcessor();
    }
    next += period;
}

struct ScopedActiveSwapChain
{
    IDXGISwapChain*& slot;
    IDXGISwapChain* prev;
    ScopedActiveSwapChain(IDXGISwapChain*& s, IDXGISwapChain* cur)
        : slot(s), prev(s) { slot = cur; }
    ~ScopedActiveSwapChain() { slot = prev; }
};

static HRESULT STDMETHODCALLTYPE HookPresent(
    IDXGISwapChain* swapChain,
    UINT syncInterval,
    UINT flags)
{
    static thread_local IDXGISwapChain* tls_activePresentSwapChain = nullptr;
    if (swapChain && tls_activePresentSwapChain == swapChain)
    {
        static std::atomic<bool> s_loggedPresentRecursion{ false };
        if (!s_loggedPresentRecursion.exchange(true, std::memory_order_relaxed))
        {
            SwapLog("[SWAPCHAIN] ERROR: Re-entrant HookPresent detected; breaking recursion.");
            SS2HookLogFlush();
        }
        return S_OK;
    }
    ScopedActiveSwapChain activeGuard(tls_activePresentSwapChain, swapChain);

    // The hook's own work at Present, before the driver call.
    const long long hitchWork = ContextHookHitchBegin();
    ++g_presentCount;
    // Register the actual buffer selected by DXGI; dimensions alone cannot
    // distinguish a swapchain texture from KEX's render targets.
    if (swapChain) {
        ID3D11Texture2D* presentBuffer=nullptr;
        if (SUCCEEDED(swapChain->GetBuffer(0,__uuidof(ID3D11Texture2D),
            reinterpret_cast<void**>(&presentBuffer))) && presentBuffer) {
            RegisterSwapchainBuffer(presentBuffer);
            presentBuffer->Release();
        }
    }

    // Save the EXACT final backbuffer before Present, then poll F9 and arm
    // the NEXT frame. The current frame has already rendered at this point.
    ContextHookOnPresent(swapChain,g_presentCount);
    ContextHookSetFrame(g_presentCount);


    // -----------------------------------------------------
    // Repair the draw hooks and generate camera motion for this frame.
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
            ContextHookPresentMaintenance(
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

    ContextHookHitchEnd(ContextHookHitchPresentWork, hitchWork);
    UpdateRefreshRate(swapChain);
    PaceFrame();
    // V-sync: on with VRR unless set otherwise. With v-sync off on a VRR
    // swap chain in a window, tearing must be allowed or the compositor
    // holds frames back.
    const int vsync = ContextHookVSync();
    if (vsync == 1 || (vsync == 0 && g_vrrActive)) syncInterval = 1;
    else if (vsync == 2) syncInterval = 0;
    if (syncInterval == 0 && g_vrrTearing &&
        !(flags & DXGI_PRESENT_TEST))
    {
        BOOL fullscreen = FALSE;
        swapChain->GetFullscreenState(&fullscreen, nullptr);
        if (!fullscreen) flags |= DXGI_PRESENT_ALLOW_TEARING;
    }
    // Driver and GPU wait inside Present, for the hitch log.
    if (!g_originalPresent)
        return E_FAIL;
    const long long hitchStart = ContextHookHitchBegin();
    const HRESULT result = g_originalPresent(
        swapChain,
        syncInterval,
        flags
    );
    ContextHookHitchEnd(ContextHookHitchPresent, hitchStart);
    return result;
}

// A swap chain made with ALLOW_TEARING must keep it on every resize.
using ResizeBuffers_t = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT,
    UINT, UINT, DXGI_FORMAT, UINT);
using ResizeBuffers1_t = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, UINT,
    UINT, UINT, DXGI_FORMAT, UINT, const UINT*, IUnknown* const*);
using ResizeTarget_t = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*,
    const DXGI_MODE_DESC*);
using SetFullscreenState_t = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*,
    BOOL, IDXGIOutput*);
static ResizeBuffers_t g_originalResizeBuffers = nullptr;
static ResizeBuffers1_t g_originalResizeBuffers1 = nullptr;
static ResizeTarget_t g_originalResizeTarget = nullptr;
static SetFullscreenState_t g_originalSetFullscreenState = nullptr;

static void NotifyAfterSwapChainResize(IDXGISwapChain* swapChain, UINT width, UINT height)
{
    if (!swapChain) return;
    UINT newW = width, newH = height;
    DXGI_SWAP_CHAIN_DESC desc{};
    if (SUCCEEDED(swapChain->GetDesc(&desc)))
    {
        if (desc.BufferDesc.Width) newW = desc.BufferDesc.Width;
        if (desc.BufferDesc.Height) newH = desc.BufferDesc.Height;
    }
    g_refreshRate = 0.0f;
    ContextHookOnAfterResize(swapChain, newW, newH);
}

static HRESULT STDMETHODCALLTYPE HookResizeBuffers(IDXGISwapChain* swapChain,
    UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags)
{
    static thread_local IDXGISwapChain* tls_active = nullptr;
    if (swapChain && tls_active == swapChain)
        return S_OK;
    ScopedActiveSwapChain activeGuard(tls_active, swapChain);

    SwapLog("[DISPLAY] ResizeBuffers Count=" + std::to_string(count) +
        " Size=" + std::to_string(width) + "x" + std::to_string(height));
    SS2HookLogFlush();
    if (!g_originalResizeBuffers) return E_FAIL;
    ContextHookOnBeforeResize(swapChain);
    if (g_vrrTearing) flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    const HRESULT hr = g_originalResizeBuffers(swapChain, count, width, height, format, flags);
    if (SUCCEEDED(hr))
    {
        NotifyAfterSwapChainResize(swapChain, width, height);
    }
    else
    {
        std::ostringstream ss;
        ss << "[DISPLAY] ResizeBuffers failed HRESULT=0x" << std::hex << std::uppercase
           << static_cast<unsigned long>(hr);
        SwapLog(ss.str());
    }
    SS2HookLogFlush();
    return hr;
}

static HRESULT STDMETHODCALLTYPE HookResizeBuffers1(IDXGISwapChain3* swapChain,
    UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags,
    const UINT* nodeMask, IUnknown* const* presentQueue)
{
    static thread_local IDXGISwapChain* tls_active = nullptr;
    if (swapChain && tls_active == swapChain)
        return S_OK;
    ScopedActiveSwapChain activeGuard(tls_active, swapChain);

    SwapLog("[DISPLAY] ResizeBuffers1 Count=" + std::to_string(count) +
        " Size=" + std::to_string(width) + "x" + std::to_string(height));
    SS2HookLogFlush();
    if (!g_originalResizeBuffers1) return E_FAIL;
    ContextHookOnBeforeResize(swapChain);
    if (g_vrrTearing) flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    const HRESULT hr = g_originalResizeBuffers1(swapChain, count, width, height,
        format, flags, nodeMask, presentQueue);
    if (SUCCEEDED(hr))
    {
        NotifyAfterSwapChainResize(swapChain, width, height);
    }
    else
    {
        std::ostringstream ss;
        ss << "[DISPLAY] ResizeBuffers1 failed HRESULT=0x" << std::hex << std::uppercase
           << static_cast<unsigned long>(hr);
        SwapLog(ss.str());
    }
    SS2HookLogFlush();
    return hr;
}

static HRESULT STDMETHODCALLTYPE HookResizeTarget(IDXGISwapChain* swapChain,
    const DXGI_MODE_DESC* pNewTargetParameters)
{
    static thread_local IDXGISwapChain* tls_active = nullptr;
    if (swapChain && tls_active == swapChain)
        return S_OK;
    ScopedActiveSwapChain activeGuard(tls_active, swapChain);

    const UINT w = pNewTargetParameters ? pNewTargetParameters->Width : 0;
    const UINT h = pNewTargetParameters ? pNewTargetParameters->Height : 0;
    SwapLog("[DISPLAY] ResizeTarget Size=" + std::to_string(w) + "x" + std::to_string(h));
    SS2HookLogFlush();
    if (!g_originalResizeTarget) return E_FAIL;
    return g_originalResizeTarget(swapChain, pNewTargetParameters);
}

static HRESULT STDMETHODCALLTYPE HookSetFullscreenState(IDXGISwapChain* swapChain,
    BOOL fullscreen, IDXGIOutput* target)
{
    static thread_local IDXGISwapChain* tls_active = nullptr;
    if (swapChain && tls_active == swapChain)
        return S_OK;
    ScopedActiveSwapChain activeGuard(tls_active, swapChain);

    SwapLog(std::string("[DISPLAY] SetFullscreenState Fullscreen=") +
        (fullscreen ? "1" : "0"));
    SS2HookLogFlush();
    if (!g_originalSetFullscreenState) return E_FAIL;
    ContextHookOnBeforeResize(swapChain);
    const HRESULT hr = g_originalSetFullscreenState(swapChain, fullscreen, target);
    g_refreshRate = 0.0f;
    if (FAILED(hr))
    {
        std::ostringstream ss;
        ss << "[DISPLAY] SetFullscreenState failed HRESULT=0x" << std::hex << std::uppercase
           << static_cast<unsigned long>(hr);
        SwapLog(ss.str());
    }
    SS2HookLogFlush();
    return hr;
}

namespace
{
struct SwapChainSlotRecord
{
    void** vtable;
    size_t index;
    void* hook;
    void** originalPtr;
    const char* name;
};

SRWLOCK g_swapChainVtableLock = SRWLOCK_INIT;
int g_swapChainSuspendDepth = 0;

SwapChainSlotRecord g_swapChainSlots[] = {
    { nullptr, 8,  reinterpret_cast<void*>(&HookPresent),
      reinterpret_cast<void**>(&g_originalPresent), "IDXGISwapChain::Present" },
    { nullptr, 10, reinterpret_cast<void*>(&HookSetFullscreenState),
      reinterpret_cast<void**>(&g_originalSetFullscreenState), "IDXGISwapChain::SetFullscreenState" },
    { nullptr, 13, reinterpret_cast<void*>(&HookResizeBuffers),
      reinterpret_cast<void**>(&g_originalResizeBuffers), "IDXGISwapChain::ResizeBuffers" },
    { nullptr, 14, reinterpret_cast<void*>(&HookResizeTarget),
      reinterpret_cast<void**>(&g_originalResizeTarget), "IDXGISwapChain::ResizeTarget" },
    { nullptr, 39, reinterpret_cast<void*>(&HookResizeBuffers1),
      reinterpret_cast<void**>(&g_originalResizeBuffers1), "IDXGISwapChain3::ResizeBuffers1" },
};

bool IsAddressInSelfModule(void* addr)
{
    if (!addr) return false;
    HMODULE selfMod = nullptr;
    HMODULE targetMod = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&HookSwapChain), &selfMod) || !selfMod)
        return false;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(addr), &targetMod))
        return false;
    return targetMod == selfMod;
}

bool WriteVtableSlot(void** vtable, size_t index, void* value)
{
    void** target = &vtable[index];
    DWORD oldProtect = 0;
    if (!VirtualProtect(target, sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect))
        return false;
    InterlockedExchangePointer(target, value);
    DWORD unused = 0;
    VirtualProtect(target, sizeof(void*), oldProtect, &unused);
    return true;
}

enum class PatchOutcome : uint8_t
{
    AlreadyHooked,
    Installed,
    SkippedSelf,
    ProtectFailed,
};

PatchOutcome PatchSlotLocked(SwapChainSlotRecord& slot, void** vt)
{
    if (!vt) return PatchOutcome::AlreadyHooked;
    void* current = vt[slot.index];
    if (current == slot.hook)
    {
        slot.vtable = vt;
        return PatchOutcome::AlreadyHooked;
    }
    if (IsAddressInSelfModule(current))
    {
        return PatchOutcome::SkippedSelf;
    }
    if (slot.vtable != vt || !*slot.originalPtr || *slot.originalPtr != current)
    {
        *slot.originalPtr = current;
    }
    if (!WriteVtableSlot(vt, slot.index, slot.hook))
    {
        return PatchOutcome::ProtectFailed;
    }
    slot.vtable = vt;
    return PatchOutcome::Installed;
}

void GetSwapChainVtables(IDXGISwapChain* swapChain, void**& outVt, void**& outVt3)
{
    outVt = nullptr;
    outVt3 = nullptr;
    if (!swapChain) return;
    outVt = *reinterpret_cast<void***>(swapChain);
    IDXGISwapChain3* swapChain3 = nullptr;
    if (SUCCEEDED(swapChain->QueryInterface(__uuidof(IDXGISwapChain3),
            reinterpret_cast<void**>(&swapChain3))) && swapChain3)
    {
        outVt3 = *reinterpret_cast<void***>(swapChain3);
        swapChain3->Release();
    }
}

void LogPatchOutcomes(const PatchOutcome outcomes[5])
{
    for (size_t i = 0; i < 5; ++i)
    {
        switch (outcomes[i])
        {
        case PatchOutcome::Installed:
            SwapLog(std::string(g_swapChainSlots[i].name) + " hook installed");
            break;
        case PatchOutcome::ProtectFailed:
            SwapLog(std::string("VirtualProtect failed while hooking ") + g_swapChainSlots[i].name);
            break;
        case PatchOutcome::SkippedSelf:
            SwapLog(std::string("[SWAPCHAIN] Skipped self-module slot for ") + g_swapChainSlots[i].name);
            break;
        case PatchOutcome::AlreadyHooked:
        default:
            break;
        }
    }
}
} // namespace

void SwapChainSuspendHooks()
{
    int restored = 0;
    AcquireSRWLockExclusive(&g_swapChainVtableLock);
    if (g_swapChainSuspendDepth++ == 0)
    {
        for (auto& slot : g_swapChainSlots)
        {
            if (slot.vtable && slot.originalPtr && *slot.originalPtr &&
                slot.vtable[slot.index] == slot.hook)
            {
                if (WriteVtableSlot(slot.vtable, slot.index, *slot.originalPtr))
                    ++restored;
            }
        }
    }
    ReleaseSRWLockExclusive(&g_swapChainVtableLock);
    if (restored > 0)
    {
        SwapLog("[SWAPCHAIN] Suspended " + std::to_string(restored) +
            " swap-chain vtable hooks for swap-chain recreation");
    }
}

void SwapChainResumeHooks(IDXGISwapChain* newSwapChain)
{
    void** vt = nullptr;
    void** vt3 = nullptr;
    if (newSwapChain)
        GetSwapChainVtables(newSwapChain, vt, vt3);

    PatchOutcome outcomes[5] = {
        PatchOutcome::AlreadyHooked, PatchOutcome::AlreadyHooked,
        PatchOutcome::AlreadyHooked, PatchOutcome::AlreadyHooked,
        PatchOutcome::AlreadyHooked
    };
    bool shouldLog = false;

    AcquireSRWLockExclusive(&g_swapChainVtableLock);
    if (g_swapChainSuspendDepth > 0)
        --g_swapChainSuspendDepth;
    if (g_swapChainSuspendDepth == 0)
    {
        shouldLog = true;
        if (newSwapChain && vt)
        {
            outcomes[0] = PatchSlotLocked(g_swapChainSlots[0], vt);
            outcomes[1] = PatchSlotLocked(g_swapChainSlots[1], vt);
            outcomes[2] = PatchSlotLocked(g_swapChainSlots[2], vt);
            outcomes[3] = PatchSlotLocked(g_swapChainSlots[3], vt);
            if (vt3)
                outcomes[4] = PatchSlotLocked(g_swapChainSlots[4], vt3);
        }
        else
        {
            for (size_t i = 0; i < 5; ++i)
            {
                if (g_swapChainSlots[i].vtable)
                    outcomes[i] = PatchSlotLocked(g_swapChainSlots[i], g_swapChainSlots[i].vtable);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_swapChainVtableLock);

    if (shouldLog)
        LogPatchOutcomes(outcomes);
}

void HookSwapChain(IDXGISwapChain* swapChain)
{
    if (!swapChain)
    {
        SwapLog("HookSwapChain received NULL");
        return;
    }

    void** vt = nullptr;
    void** vt3 = nullptr;
    GetSwapChainVtables(swapChain, vt, vt3);

    PatchOutcome outcomes[5] = {
        PatchOutcome::AlreadyHooked, PatchOutcome::AlreadyHooked,
        PatchOutcome::AlreadyHooked, PatchOutcome::AlreadyHooked,
        PatchOutcome::AlreadyHooked
    };

    AcquireSRWLockExclusive(&g_swapChainVtableLock);
    if (g_swapChainSuspendDepth == 0)
    {
        outcomes[0] = PatchSlotLocked(g_swapChainSlots[0], vt);
        outcomes[1] = PatchSlotLocked(g_swapChainSlots[1], vt);
        outcomes[2] = PatchSlotLocked(g_swapChainSlots[2], vt);
        outcomes[3] = PatchSlotLocked(g_swapChainSlots[3], vt);
        if (vt3)
            outcomes[4] = PatchSlotLocked(g_swapChainSlots[4], vt3);
    }
    ReleaseSRWLockExclusive(&g_swapChainVtableLock);

    LogPatchOutcomes(outcomes);
}

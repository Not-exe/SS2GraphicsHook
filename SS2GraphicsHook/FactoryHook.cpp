#include "SS2NGXDLSSBridge.h"
#include "DeviceHook.h"
#include "FactoryHook.h"
#include <Windows.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <d3d11.h>
#include "SwapChainHook.h"
#include "ContextHook.h"
#include "HookLogConfig.h"
#include <fstream>
#include <sstream>
#include <string>

void HookDeviceContextEarlyFromDevice(ID3D11Device* device);

// ---------------------------------------------------------
// Logging
// ---------------------------------------------------------

static void FactoryLog(const std::string& message)
{
    SS2HookLog(message);
}

// The size the game asked for; 0 means "the window's client area".
static void SwapChainSize(UINT width, UINT height, HWND window,
    UINT& outWidth, UINT& outHeight)
{
    outWidth = width;
    outHeight = height;
    if ((!outWidth || !outHeight) && window)
    {
        RECT client{};
        if (GetClientRect(window, &client))
        {
            if (!outWidth) outWidth = UINT(client.right - client.left);
            if (!outHeight) outHeight = UINT(client.bottom - client.top);
        }
    }
}

static bool InitializeNGXForDevice(
    ID3D11Device* device,
    const char* reason,
    UINT outputWidth = 0,
    UINT outputHeight = 0)
{
    if (!device)
        return false;

    ID3D11DeviceContext* context = nullptr;
    device->GetImmediateContext(
        &context);

    if (!context)
    {
        FactoryLog(
            std::string("NGX initialization skipped: no immediate context. Reason=") +
            (reason ? reason : "unknown"));
        return false;
    }

    ss2ngx::Config config =
        ss2ngx::DefaultConfig();

    config.applicationId =
        0x01337AFFull;

    // Use the game's own output size rather than one typed into the INI.
    if (outputWidth && outputHeight)
    {
        config.outputWidth = outputWidth;
        config.outputHeight = outputHeight;
        config.outputFromSwapChain = true;
        FactoryLog("Game output size " + std::to_string(outputWidth) + "x" +
            std::to_string(outputHeight) + " from the swap chain");
    }

    const bool ok =
        ss2ngx::Initialize(
            device,
            context,
            config);

    context->Release();

    FactoryLog(
        std::string(ss2ngx::GetDLSSMode() == ss2ngx::DLSSMode::Native ?
            "Native shadow world initialization " :
            "NGX initialization ") +
        (ok ? "succeeded" : "failed") +
        ". Reason=" +
        (reason ? reason : "unknown"));

    return ok;
}


// ---------------------------------------------------------
// Legacy CreateSwapChain
// ---------------------------------------------------------

using CreateSwapChain_t =
HRESULT(STDMETHODCALLTYPE*)(
    IDXGIFactory* factory,
    IUnknown* device,
    DXGI_SWAP_CHAIN_DESC* desc,
    IDXGISwapChain** swapChain
    );

static CreateSwapChain_t g_originalCreateSwapChain = nullptr;


// ---------------------------------------------------------
// CreateSwapChainForHwnd
// ---------------------------------------------------------

using CreateSwapChainForHwnd_t =
HRESULT(STDMETHODCALLTYPE*)(
    IDXGIFactory2* factory,
    IUnknown* device,
    HWND hwnd,
    const DXGI_SWAP_CHAIN_DESC1* desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc,
    IDXGIOutput* restrictToOutput,
    IDXGISwapChain1** swapChain
    );

static CreateSwapChainForHwnd_t
g_originalCreateSwapChainForHwnd = nullptr;


// ---------------------------------------------------------
// Inspect resulting swapchain
// ---------------------------------------------------------

static void InspectSwapChain(IDXGISwapChain* swapChain)
{
    if (!swapChain)
    {
        FactoryLog("InspectSwapChain received NULL");
        return;
    }

    FactoryLog("SwapChain captured successfully");
    HookSwapChain(swapChain);

    DXGI_SWAP_CHAIN_DESC desc{};

    if (SUCCEEDED(swapChain->GetDesc(&desc)))
    {
        std::ostringstream ss;

        ss << "Actual swap chain:"
            << " Width=" << desc.BufferDesc.Width
            << " Height=" << desc.BufferDesc.Height
            << " Format=" << static_cast<int>(desc.BufferDesc.Format)
            << " BufferCount=" << desc.BufferCount
            << " SampleCount=" << desc.SampleDesc.Count
            << " SwapEffect=" << static_cast<int>(desc.SwapEffect)
            << " Windowed=" << (desc.Windowed ? "true" : "false");

        FactoryLog(ss.str());
    }

    ID3D11Device* device = nullptr;

    HRESULT deviceHr = swapChain->GetDevice(
        __uuidof(ID3D11Device),
        reinterpret_cast<void**>(&device)
    );

    if (SUCCEEDED(deviceHr) && device)
    {
        FactoryLog(
            "SwapChain GetDevice confirms ID3D11Device"
        );

        // Install the draw hooks now; SwapChainHook repeats this at every
        // Present.
        ContextHookPresentMaintenance(device);

        device->Release();
    }
    else
    {
        FactoryLog(
            "SwapChain does not expose ID3D11Device"
        );
    }

    ID3D11Texture2D* backBuffer = nullptr;

    HRESULT bufferHr = swapChain->GetBuffer(
        0,
        __uuidof(ID3D11Texture2D),
        reinterpret_cast<void**>(&backBuffer)
    );

    if (SUCCEEDED(bufferHr) && backBuffer)
    {
        D3D11_TEXTURE2D_DESC bufferDesc{};
        backBuffer->GetDesc(&bufferDesc);

        std::ostringstream ss;

        ss << "Backbuffer:"
            << " Width=" << bufferDesc.Width
            << " Height=" << bufferDesc.Height
            << " Format=" << static_cast<int>(bufferDesc.Format)
            << " MipLevels=" << bufferDesc.MipLevels
            << " SampleCount=" << bufferDesc.SampleDesc.Count
            << " BindFlags=0x"
            << std::hex
            << std::uppercase
            << bufferDesc.BindFlags;

        FactoryLog(ss.str());

        backBuffer->Release();
    }
    else
    {
        FactoryLog("Could not retrieve D3D11 backbuffer");
    }
}


struct SwapChainHookSuspendScope
{
    bool active = true;
    SwapChainHookSuspendScope() { SwapChainSuspendHooks(); }
    void Finish(IDXGISwapChain* newSwapChain)
    {
        if (!active) return;
        active = false;
        SwapChainResumeHooks(newSwapChain);
    }
    ~SwapChainHookSuspendScope()
    {
        if (active) SwapChainResumeHooks(nullptr);
    }
};

// ---------------------------------------------------------
// Legacy CreateSwapChain hook
// ---------------------------------------------------------

static HRESULT STDMETHODCALLTYPE HookCreateSwapChain(
    IDXGIFactory* factory,
    IUnknown* device,
    DXGI_SWAP_CHAIN_DESC* desc,
    IDXGISwapChain** swapChain)
{
    FactoryLog(
        "IDXGIFactory::CreateSwapChain called"
    );
    SS2HookLogFlush();

    if (!g_originalCreateSwapChain)
        return E_FAIL;

    if (device)
    {
        ID3D11Device* preDevice = nullptr;
        if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D11Device),
                reinterpret_cast<void**>(&preDevice))) && preDevice)
        {
            ContextHookOnDeviceChanging(preDevice);
            preDevice->Release();
        }
    }

    // Variable refresh: a flip-model swap chain (see SwapChainHook.h). If
    // the changed request fails, the game's own is used.
    HRESULT hr = E_FAIL;
    bool upgraded = false;
    UINT createdFlags = desc ? desc->Flags : 0u;
    {
        SwapChainHookSuspendScope suspendSwapChain;
        if (desc)
        {
            DXGI_SWAP_CHAIN_DESC changed = *desc;
            if (SwapChainPrepareDesc(factory, changed))
            {
                hr = g_originalCreateSwapChain(factory, device, &changed, swapChain);
                upgraded = SUCCEEDED(hr);
                if (upgraded) createdFlags = changed.Flags;
                FactoryLog(std::string("[VRR] Flip-model swap chain ") +
                    (upgraded ? "created" : "refused; using the game's request"));
            }
        }
        if (!upgraded)
            hr = g_originalCreateSwapChain(
                factory,
                device,
                desc,
                swapChain
            );
        suspendSwapChain.Finish((SUCCEEDED(hr) && swapChain) ? *swapChain : nullptr);
    }
    if (SUCCEEDED(hr)) SwapChainCreated(upgraded, createdFlags);

    if (device)
    {
        ID3D11Device* d3d11Device = nullptr;

        HRESULT deviceHr = device->QueryInterface(
            __uuidof(ID3D11Device),
            reinterpret_cast<void**>(&d3d11Device)
        );

        if (SUCCEEDED(deviceHr) && d3d11Device)
        {
            UINT width = 0, height = 0;
            if (desc)
                SwapChainSize(desc->BufferDesc.Width, desc->BufferDesc.Height,
                    desc->OutputWindow, width, height);
            InitializeNGXForDevice(
                d3d11Device,
                "IDXGIFactory::CreateSwapChain", width, height);

            HookD3D11Device(d3d11Device);
            HookDeviceContextEarlyFromDevice(d3d11Device);
            d3d11Device->Release();
        }
    }

    if (SUCCEEDED(hr) &&
        swapChain &&
        *swapChain)
    {
        InspectSwapChain(*swapChain);
    }

    SS2HookLogFlush();
    return hr;
}


// ---------------------------------------------------------
// CreateSwapChainForHwnd hook
// ---------------------------------------------------------

static HRESULT STDMETHODCALLTYPE HookCreateSwapChainForHwnd(
    IDXGIFactory2* factory,
    IUnknown* device,
    HWND hwnd,
    const DXGI_SWAP_CHAIN_DESC1* desc,

    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc,
    IDXGIOutput* restrictToOutput,
    IDXGISwapChain1** swapChain)


{
    FactoryLog("================================");
    FactoryLog(
        "IDXGIFactory2::CreateSwapChainForHwnd called"
    );
    SS2HookLogFlush();

    if (desc)
    {
        std::ostringstream ss;

        ss << "Requested swap chain:"
            << " Width=" << desc->Width
            << " Height=" << desc->Height
            << " Format=" << static_cast<int>(desc->Format)
            << " BufferCount=" << desc->BufferCount
            << " SampleCount=" << desc->SampleDesc.Count
            << " SwapEffect=" << static_cast<int>(desc->SwapEffect)
            << " Scaling=" << static_cast<int>(desc->Scaling)
            << " AlphaMode=" << static_cast<int>(desc->AlphaMode)
            << " Flags=0x"
            << std::hex
            << std::uppercase
            << desc->Flags;

        FactoryLog(ss.str());
    }

    {
        std::ostringstream ss;

        ss << "HWND=0x"
            << std::hex
            << std::uppercase
            << reinterpret_cast<uintptr_t>(hwnd);

        FactoryLog(ss.str());
    }

    if (device)
    {
        ID3D11Device* d3d11Device = nullptr;

        HRESULT deviceHr = device->QueryInterface(
            __uuidof(ID3D11Device),
            reinterpret_cast<void**>(&d3d11Device)
        );

        if (SUCCEEDED(deviceHr) && d3d11Device)
        {
            FactoryLog(
                "Confirmed device is ID3D11Device"
            );

            ContextHookOnDeviceChanging(d3d11Device);
            HookD3D11Device(d3d11Device);
            d3d11Device->Release();
        }
        else
        {
            FactoryLog(
                "Device does NOT expose ID3D11Device"
            );
        }
    }

    if (!g_originalCreateSwapChainForHwnd)
    {
        FactoryLog(
            "ERROR: original CreateSwapChainForHwnd is NULL"
        );

        return E_FAIL;
    }

    HRESULT hr = E_FAIL;
    bool upgraded = false;
    UINT createdFlags = desc ? desc->Flags : 0u;
    {
        SwapChainHookSuspendScope suspendSwapChain;
        if (desc)
        {
            DXGI_SWAP_CHAIN_DESC1 changed = *desc;
            if (SwapChainPrepareDesc1(factory, changed))
            {
                hr = g_originalCreateSwapChainForHwnd(factory, device, hwnd,
                    &changed, fullscreenDesc, restrictToOutput, swapChain);
                upgraded = SUCCEEDED(hr);
                if (upgraded) createdFlags = changed.Flags;
                FactoryLog(std::string("[VRR] Flip-model swap chain ") +
                    (upgraded ? "created" : "refused; using the game's request"));
            }
        }
        if (!upgraded)
            hr = g_originalCreateSwapChainForHwnd(
                factory,
                device,
                hwnd,
                desc,
                fullscreenDesc,
                restrictToOutput,
                swapChain
            );
        suspendSwapChain.Finish((SUCCEEDED(hr) && swapChain) ? *swapChain : nullptr);
    }
    if (SUCCEEDED(hr)) SwapChainCreated(upgraded, createdFlags);

    if (SUCCEEDED(hr) && device)
    {
        ID3D11Device* d3dDevice = nullptr;

        if (SUCCEEDED(
            device->QueryInterface(
                __uuidof(ID3D11Device),
                reinterpret_cast<void**>(&d3dDevice)
            )) &&
            d3dDevice)
        {
            UINT width = 0, height = 0;
            if (swapChain && *swapChain)
            {
                DXGI_SWAP_CHAIN_DESC actualDesc{};
                if (SUCCEEDED((*swapChain)->GetDesc(&actualDesc)))
                {
                    width = actualDesc.BufferDesc.Width;
                    height = actualDesc.BufferDesc.Height;
                }
            }
            if ((!width || !height) && desc)
                SwapChainSize(desc->Width, desc->Height, hwnd, width, height);
            InitializeNGXForDevice(
                d3dDevice,
                "IDXGIFactory2::CreateSwapChainForHwnd", width, height);
            HookDeviceContextEarlyFromDevice(d3dDevice);
            d3dDevice->Release();
        }
    }


    {
        std::ostringstream ss;

        ss << "Original CreateSwapChainForHwnd "
            << "returned HRESULT=0x"
            << std::hex
            << std::uppercase
            << static_cast<unsigned long>(hr);

        FactoryLog(ss.str());
    }

    if (SUCCEEDED(hr) &&
        swapChain &&
        *swapChain)
    {
        InspectSwapChain(*swapChain);
    }

    FactoryLog("================================");
    SS2HookLogFlush();

    return hr;
}


// ---------------------------------------------------------
// Patch helper & suspend/resume for factory vtable hooks
// ---------------------------------------------------------

namespace
{
struct FactorySlotRecord
{
    void** vtable;
    size_t index;
    void* hook;
    void** originalPtr;
    const char* name;
};

SRWLOCK g_factoryVtableLock = SRWLOCK_INIT;
int g_factorySuspendDepth = 0;

FactorySlotRecord g_factorySlots[] = {
    { nullptr, 10, reinterpret_cast<void*>(&HookCreateSwapChain),
      reinterpret_cast<void**>(&g_originalCreateSwapChain),
      "IDXGIFactory::CreateSwapChain" },
    { nullptr, 15, reinterpret_cast<void*>(&HookCreateSwapChainForHwnd),
      reinterpret_cast<void**>(&g_originalCreateSwapChainForHwnd),
      "IDXGIFactory2::CreateSwapChainForHwnd" },
};

bool IsFactoryAddrInSelfModule(void* addr)
{
    if (!addr) return false;
    HMODULE selfMod = nullptr;
    HMODULE targetMod = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&HookFactory), &selfMod) || !selfMod)
        return false;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(addr), &targetMod))
        return false;
    return targetMod == selfMod;
}

bool WriteFactoryVtableSlot(void** vtable, size_t index, void* value)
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

enum class FactoryPatchOutcome : uint8_t
{
    None,
    AlreadyHooked,
    Installed,
    SkippedSelf,
    ProtectFailed,
};

FactoryPatchOutcome PatchFactorySlotLocked(FactorySlotRecord& slot, void** vt)
{
    if (!vt) return FactoryPatchOutcome::None;
    void* current = vt[slot.index];
    if (current == slot.hook)
    {
        slot.vtable = vt;
        return FactoryPatchOutcome::AlreadyHooked;
    }
    if (IsFactoryAddrInSelfModule(current))
    {
        return FactoryPatchOutcome::SkippedSelf;
    }
    if (slot.vtable != vt || !*slot.originalPtr || *slot.originalPtr != current)
    {
        *slot.originalPtr = current;
    }
    if (!WriteFactoryVtableSlot(vt, slot.index, slot.hook))
    {
        return FactoryPatchOutcome::ProtectFailed;
    }
    slot.vtable = vt;
    return FactoryPatchOutcome::Installed;
}

void QueryFactoryVtables(IUnknown* factoryUnknown, void**& outVt1, void**& outVt2)
{
    outVt1 = nullptr;
    outVt2 = nullptr;
    if (!factoryUnknown) return;

    IDXGIFactory* factory = nullptr;
    if (SUCCEEDED(factoryUnknown->QueryInterface(
            __uuidof(IDXGIFactory), reinterpret_cast<void**>(&factory))) && factory)
    {
        outVt1 = *reinterpret_cast<void***>(factory);
        factory->Release();
    }

    IDXGIFactory2* factory2 = nullptr;
    if (SUCCEEDED(factoryUnknown->QueryInterface(
            __uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory2))) && factory2)
    {
        outVt2 = *reinterpret_cast<void***>(factory2);
        factory2->Release();
    }
}

void LogFactoryOutcomes(const FactoryPatchOutcome outcomes[2])
{
    for (size_t i = 0; i < 2; ++i)
    {
        switch (outcomes[i])
        {
        case FactoryPatchOutcome::Installed:
            FactoryLog(std::string(g_factorySlots[i].name) + " hook installed");
            break;
        case FactoryPatchOutcome::AlreadyHooked:
            FactoryLog(std::string(g_factorySlots[i].name) + " already hooked");
            break;
        case FactoryPatchOutcome::ProtectFailed:
            FactoryLog(std::string("VirtualProtect failed for ") + g_factorySlots[i].name);
            break;
        case FactoryPatchOutcome::SkippedSelf:
            FactoryLog(std::string("[FACTORY] Skipped self-module slot for ") + g_factorySlots[i].name);
            break;
        case FactoryPatchOutcome::None:
        default:
            break;
        }
    }
}
} // namespace

void FactorySuspendHooks()
{
    AcquireSRWLockExclusive(&g_factoryVtableLock);
    if (g_factorySuspendDepth++ == 0)
    {
        for (auto& slot : g_factorySlots)
        {
            if (slot.vtable && slot.originalPtr && *slot.originalPtr &&
                slot.vtable[slot.index] == slot.hook)
            {
                WriteFactoryVtableSlot(slot.vtable, slot.index, *slot.originalPtr);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_factoryVtableLock);
}

void FactoryResumeHooks(IUnknown* newFactory)
{
    void** vt1 = nullptr;
    void** vt2 = nullptr;
    if (newFactory)
        QueryFactoryVtables(newFactory, vt1, vt2);

    FactoryPatchOutcome outcomes[2] = { FactoryPatchOutcome::None, FactoryPatchOutcome::None };
    bool shouldLog = false;

    AcquireSRWLockExclusive(&g_factoryVtableLock);
    if (g_factorySuspendDepth > 0)
        --g_factorySuspendDepth;
    if (g_factorySuspendDepth == 0)
    {
        shouldLog = true;
        if (newFactory)
        {
            if (vt1) outcomes[0] = PatchFactorySlotLocked(g_factorySlots[0], vt1);
            if (vt2) outcomes[1] = PatchFactorySlotLocked(g_factorySlots[1], vt2);
        }
        else
        {
            for (size_t i = 0; i < 2; ++i)
            {
                if (g_factorySlots[i].vtable)
                    outcomes[i] = PatchFactorySlotLocked(g_factorySlots[i], g_factorySlots[i].vtable);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_factoryVtableLock);

    if (shouldLog)
        LogFactoryOutcomes(outcomes);
}


// ---------------------------------------------------------
// Hook factory
// ---------------------------------------------------------

void HookFactory(IUnknown* factoryUnknown)
{
    if (!factoryUnknown)
    {
        FactoryLog("HookFactory received NULL");
        return;
    }

    void** vt1 = nullptr;
    void** vt2 = nullptr;
    QueryFactoryVtables(factoryUnknown, vt1, vt2);

    if (vt1) FactoryLog("IDXGIFactory interface obtained");
    if (vt2) FactoryLog("IDXGIFactory2 interface obtained");
    else FactoryLog("IDXGIFactory2 not available on this factory");

    FactoryPatchOutcome outcomes[2] = { FactoryPatchOutcome::None, FactoryPatchOutcome::None };

    AcquireSRWLockExclusive(&g_factoryVtableLock);
    if (g_factorySuspendDepth == 0)
    {
        if (vt1) outcomes[0] = PatchFactorySlotLocked(g_factorySlots[0], vt1);
        if (vt2) outcomes[1] = PatchFactorySlotLocked(g_factorySlots[1], vt2);
    }
    ReleaseSRWLockExclusive(&g_factoryVtableLock);

    LogFactoryOutcomes(outcomes);
}

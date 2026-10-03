#include "SS2NGXDLSSBridge.h"
#include "DeviceHook.h"
#include "FactoryHook.h"
#include <Windows.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <d3d11.h>
#include "SwapChainHook.h"
#include "HookLogConfig.h"
#include <fstream>
#include <sstream>
#include <string>




void HookDeviceContextEarlyFromDevice(ID3D11Device* device);
void ProbeImmediateContextVtableIntegrityFromDevice(ID3D11Device* device);
// Recurring integrity probe must also be called from SwapChainHook.cpp::Present.

// ---------------------------------------------------------
// Logging
// ---------------------------------------------------------

static void FactoryLog(const std::string& message)
{
    if (!SS2HookLoggingEnabled()) return;
    HMODULE self = nullptr;

    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&FactoryLog),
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

    OutputDebugStringA(
        ("[SS2GraphicsHook] " + message + "\n").c_str()
    );
}

static bool InitializeNGXForDevice(
    ID3D11Device* device,
    const char* reason)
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

        // One integrity sample at swap-chain inspection time.
        // The recurring per-Present probe belongs in SwapChainHook.cpp,
        // where IDXGISwapChain::Present is actually implemented.
        ProbeImmediateContextVtableIntegrityFromDevice(device);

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

    if (!g_originalCreateSwapChain)
        return E_FAIL;

    HRESULT hr = g_originalCreateSwapChain(
        factory,
        device,
        desc,
        swapChain
    );

    if (device)
    {
        ID3D11Device* d3d11Device = nullptr;

        HRESULT deviceHr = device->QueryInterface(
            __uuidof(ID3D11Device),
            reinterpret_cast<void**>(&d3d11Device)
        );

        if (SUCCEEDED(deviceHr) && d3d11Device)
        {
            InitializeNGXForDevice(
                d3d11Device,
                "IDXGIFactory::CreateSwapChain");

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

            InitializeNGXForDevice(
                d3d11Device,
                "IDXGIFactory2::CreateSwapChainForHwnd");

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

    HRESULT hr =
        g_originalCreateSwapChainForHwnd(
            factory,
            device,
            hwnd,
            desc,
            fullscreenDesc,
            restrictToOutput,
            swapChain
        );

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

    return hr;
}


// ---------------------------------------------------------
// Patch helper
// ---------------------------------------------------------

static bool PatchVtableEntry(
    void** vtable,
    size_t index,
    void* hook,
    void** original,
    const char* name)
{
    void** targetEntry = &vtable[index];

    if (*targetEntry == hook)
    {
        FactoryLog(
            std::string(name) + " already hooked"
        );

        return true;
    }

    if (*original == nullptr)
        *original = *targetEntry;

    DWORD oldProtect = 0;

    if (!VirtualProtect(
        targetEntry,
        sizeof(void*),
        PAGE_EXECUTE_READWRITE,
        &oldProtect))
    {
        FactoryLog(
            std::string("VirtualProtect failed for ") +
            name
        );

        return false;
    }

    InterlockedExchangePointer(
        targetEntry,
        hook
    );

    DWORD unused = 0;

    VirtualProtect(
        targetEntry,
        sizeof(void*),
        oldProtect,
        &unused
    );

    FactoryLog(
        std::string(name) + " hook installed"
    );

    return true;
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


    // -----------------------------------------------------
    // IDXGIFactory legacy hook
    // -----------------------------------------------------
    IDXGIFactory* factory = nullptr;

    HRESULT factoryHr =
        factoryUnknown->QueryInterface(
            __uuidof(IDXGIFactory),
            reinterpret_cast<void**>(&factory)
        );

    if (SUCCEEDED(factoryHr) && factory)
    {
        FactoryLog(
            "IDXGIFactory interface obtained"
        );

        void** vtable =
            *reinterpret_cast<void***>(factory);

        constexpr size_t CREATE_SWAP_CHAIN_INDEX = 10;

        PatchVtableEntry(
            vtable,
            CREATE_SWAP_CHAIN_INDEX,
            reinterpret_cast<void*>(
                &HookCreateSwapChain
                ),
            reinterpret_cast<void**>(
                &g_originalCreateSwapChain
                ),
            "IDXGIFactory::CreateSwapChain"
        );

        factory->Release();
    }


    // -----------------------------------------------------
    // IDXGIFactory2 hook
    // -----------------------------------------------------

    IDXGIFactory2* factory2 = nullptr;

    HRESULT factory2Hr =
        factoryUnknown->QueryInterface(
            __uuidof(IDXGIFactory2),
            reinterpret_cast<void**>(&factory2)
        );

    if (SUCCEEDED(factory2Hr) && factory2)
    {
        FactoryLog(
            "IDXGIFactory2 interface obtained"
        );

        void** vtable =
            *reinterpret_cast<void***>(factory2);

        //
        // IDXGIFactory2 method layout:
        //
        // 14 IsWindowedStereoEnabled
        // 15 CreateSwapChainForHwnd
        // 16 CreateSwapChainForCoreWindow
        // ...
        // 24 CreateSwapChainForComposition
        //

        constexpr size_t
            CREATE_SWAP_CHAIN_FOR_HWND_INDEX = 15;

        PatchVtableEntry(
            vtable,
            CREATE_SWAP_CHAIN_FOR_HWND_INDEX,
            reinterpret_cast<void*>(
                &HookCreateSwapChainForHwnd
                ),
            reinterpret_cast<void**>(
                &g_originalCreateSwapChainForHwnd
                ),
            "IDXGIFactory2::CreateSwapChainForHwnd"
        );

        factory2->Release();
    }
    else
    {
        FactoryLog(
            "IDXGIFactory2 not available on this factory"
        );
    }
}

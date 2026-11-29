#include <Windows.h>
#include <dxgi.h>

#include <fstream>
#include <string>
#include "HookLogConfig.h"

#include "Proxy.h"

#include <dxgi1_3.h>
#include "FactoryHook.h"



static void Log(const std::string& message)
{
    SS2HookLog(message);
}

struct FactoryHookSuspendScope
{
    bool active = true;
    FactoryHookSuspendScope() { FactorySuspendHooks(); }
    void Finish(IUnknown* factory)
    {
        if (!active) return;
        active = false;
        FactoryResumeHooks(factory);
    }
    ~FactoryHookSuspendScope()
    {
        if (active) FactoryResumeHooks(nullptr);
    }
};

using CreateDXGIFactory_t =
HRESULT(WINAPI*)(
    REFIID riid,
    void** ppFactory
    );


extern "C"
HRESULT WINAPI ProxyCreateDXGIFactory(
    REFIID riid,
    void** ppFactory)
{
    Log("ProxyCreateDXGIFactory() called");

    HMODULE dxgi = GetOriginalDxgi();

    if (!dxgi)
    {
        Log("GetOriginalDxgi() returned NULL");
        return E_FAIL;
    }

    Log("Getting real CreateDXGIFactory");

    auto original =
        reinterpret_cast<CreateDXGIFactory_t>(
            GetProcAddress(
                dxgi,
                "CreateDXGIFactory"
            )
            );

    if (!original)
    {
        Log(
            "GetProcAddress(CreateDXGIFactory) FAILED"
        );

        return E_FAIL;
    }

    Log("Calling real CreateDXGIFactory");

    HRESULT hr = E_FAIL;
    {
        FactoryHookSuspendScope suspendFactory;
        hr = original(
            riid,
            ppFactory
        );

        Log(
            "Real CreateDXGIFactory returned HRESULT = "
            + std::to_string(
                static_cast<unsigned long>(hr)
            )
        );

        if (SUCCEEDED(hr) &&
            ppFactory &&
            *ppFactory)
        {
            Log("Installing factory hook");

            suspendFactory.Finish(
                reinterpret_cast<IUnknown*>(*ppFactory)
            );
        }
    }

    return hr;
}

using CreateDXGIFactory1_t =
HRESULT(WINAPI*)(
    REFIID riid,
    void** ppFactory
    );

extern "C"
HRESULT WINAPI ProxyCreateDXGIFactory1(
    REFIID riid,
    void** ppFactory)
{
    Log("ProxyCreateDXGIFactory1() called");

    HMODULE dxgi = GetOriginalDxgi();

    if (!dxgi)
    {
        Log("GetOriginalDxgi() returned NULL");
        return E_FAIL;
    }

    auto original =
        reinterpret_cast<CreateDXGIFactory1_t>(
            GetProcAddress(
                dxgi,
                "CreateDXGIFactory1"
            )
            );

    if (!original)
    {
        Log("GetProcAddress(CreateDXGIFactory1) FAILED");
        return E_FAIL;
    }

    HRESULT hr = E_FAIL;
    {
        FactoryHookSuspendScope suspendFactory;
        hr = original(
            riid,
            ppFactory
        );

        Log(
            "Real CreateDXGIFactory1 returned HRESULT = "
            + std::to_string(
                static_cast<unsigned long>(hr)
            )
        );

        if (SUCCEEDED(hr) &&
            ppFactory &&
            *ppFactory)
        {
            Log(
                "Installing factory hook from "
                "CreateDXGIFactory1"
            );

            suspendFactory.Finish(
                reinterpret_cast<IUnknown*>(*ppFactory)
            );
        }
    }

    return hr;
}


using CreateDXGIFactory2_t =
HRESULT(WINAPI*)(
    UINT Flags,
    REFIID riid,
    void** ppFactory
    );

extern "C"
HRESULT WINAPI ProxyCreateDXGIFactory2(
    UINT Flags,
    REFIID riid,
    void** ppFactory)
{
    Log("ProxyCreateDXGIFactory2() called");

    HMODULE dxgi = GetOriginalDxgi();

    if (!dxgi)
    {
        Log("GetOriginalDxgi() returned NULL");
        return E_FAIL;
    }

    auto original =
        reinterpret_cast<CreateDXGIFactory2_t>(
            GetProcAddress(
                dxgi,
                "CreateDXGIFactory2"
            )
            );

    if (!original)
    {
        Log("GetProcAddress(CreateDXGIFactory2) FAILED");
        return E_FAIL;
    }

    Log("Calling real CreateDXGIFactory2");

    HRESULT hr = E_FAIL;
    {
        FactoryHookSuspendScope suspendFactory;
        hr = original(
            Flags,
            riid,
            ppFactory
        );

        Log(
            "Real CreateDXGIFactory2 returned HRESULT = "
            + std::to_string(
                static_cast<unsigned long>(hr)
            )
        );

        if (SUCCEEDED(hr) &&
            ppFactory &&
            *ppFactory)
        {
            Log("Installing factory hook from CreateDXGIFactory2");

            suspendFactory.Finish(
                reinterpret_cast<IUnknown*>(*ppFactory)
            );
        }
    }

    return hr;
}

using DXGIGetDebugInterface1_t =
HRESULT(WINAPI*)(
    UINT Flags,
    REFIID riid,
    void** pDebug
    );

extern "C"
HRESULT WINAPI ProxyDXGIGetDebugInterface1(
    UINT Flags,
    REFIID riid,
    void** pDebug)
{
    HMODULE dxgi = GetOriginalDxgi();
    if (!dxgi) return E_FAIL;
    auto original = reinterpret_cast<DXGIGetDebugInterface1_t>(
        GetProcAddress(dxgi, "DXGIGetDebugInterface1"));
    return original ? original(Flags, riid, pDebug) : E_NOINTERFACE;
}

using DXGIDeclareAdapterRemovalSupport_t = HRESULT(WINAPI*)();

extern "C"
HRESULT WINAPI ProxyDXGIDeclareAdapterRemovalSupport()
{
    HMODULE dxgi = GetOriginalDxgi();
    if (!dxgi) return E_FAIL;
    auto original = reinterpret_cast<DXGIDeclareAdapterRemovalSupport_t>(
        GetProcAddress(dxgi, "DXGIDeclareAdapterRemovalSupport"));
    return original ? original() : E_NOTIMPL;
}

using DXGIDisableVBlankVirtualization_t = HRESULT(WINAPI*)();

extern "C"
HRESULT WINAPI ProxyDXGIDisableVBlankVirtualization()
{
    HMODULE dxgi = GetOriginalDxgi();
    if (!dxgi) return E_FAIL;
    auto original = reinterpret_cast<DXGIDisableVBlankVirtualization_t>(
        GetProcAddress(dxgi, "DXGIDisableVBlankVirtualization"));
    return original ? original() : E_NOTIMPL;
}
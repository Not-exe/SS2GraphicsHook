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
    if (!SS2HookLoggingEnabled()) return;
    HMODULE self = nullptr;

    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&Log),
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

    HRESULT hr = original(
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

        HookFactory(
            reinterpret_cast<IUnknown*>(*ppFactory)
        );
    }

    return hr;
}
#include <dxgi1_3.h>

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

    HRESULT hr = original(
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

        HookFactory(
            reinterpret_cast<IUnknown*>(*ppFactory)
        );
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

    HRESULT hr = original(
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

        HookFactory(
            reinterpret_cast<IUnknown*>(*ppFactory)
        );
    }

    return hr;
}
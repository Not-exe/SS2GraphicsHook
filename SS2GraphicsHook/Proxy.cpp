#include "Proxy.h"

#include <Windows.h>
#include <atomic>
#include <fstream>
#include <mutex>
#include <string>
#include "HookLogConfig.h"

static std::atomic<HMODULE> g_dxgi{ nullptr };
static std::mutex g_dxgiMutex;

static void Log(const std::string& message)
{
    SS2HookLog(message);
}

bool LoadOriginalDxgi()
{
    if (g_dxgi.load(std::memory_order_acquire))
        return true;

    std::lock_guard<std::mutex> lock(g_dxgiMutex);
    if (g_dxgi.load(std::memory_order_relaxed))
        return true;

    Log("LoadOriginalDxgi() entered");

    wchar_t systemDirectory[MAX_PATH]{};

    UINT length = GetSystemDirectoryW(
        systemDirectory,
        MAX_PATH
    );

    if (length == 0 || length >= MAX_PATH)
    {
        Log("GetSystemDirectoryW FAILED");
        return false;
    }

    std::wstring path = systemDirectory;
    path += L"\\dxgi.dll";

    Log("Attempting to load system dxgi.dll");

    HMODULE loaded = LoadLibraryW(path.c_str());

    if (!loaded)
    {
        DWORD error = GetLastError();

        Log(
            "LoadLibraryW FAILED. Error = "
            + std::to_string(error)
        );

        return false;
    }

    g_dxgi.store(loaded, std::memory_order_release);
    Log("System dxgi.dll loaded successfully");

    wchar_t loadedPath[MAX_PATH]{};

    if (GetModuleFileNameW(
        loaded,
        loadedPath,
        MAX_PATH))
    {
        char converted[MAX_PATH]{};

        WideCharToMultiByte(
            CP_UTF8,
            0,
            loadedPath,
            -1,
            converted,
            MAX_PATH,
            nullptr,
            nullptr
        );

        Log(
            std::string("Loaded module path: ")
            + converted
        );
    }

    return true;
}

HMODULE GetOriginalDxgi()
{
    HMODULE dxgi = g_dxgi.load(std::memory_order_acquire);
    if (!dxgi)
    {
        LoadOriginalDxgi();
        dxgi = g_dxgi.load(std::memory_order_acquire);
    }

    return dxgi;
}
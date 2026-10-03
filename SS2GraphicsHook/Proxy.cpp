#include "Proxy.h"

#include <Windows.h>
#include <fstream>
#include <string>
#include "HookLogConfig.h"

static HMODULE g_dxgi = nullptr;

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

bool LoadOriginalDxgi()
{
    if (g_dxgi)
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

    g_dxgi = LoadLibraryW(path.c_str());

    if (!g_dxgi)
    {
        DWORD error = GetLastError();

        Log(
            "LoadLibraryW FAILED. Error = "
            + std::to_string(error)
        );

        return false;
    }

    Log("System dxgi.dll loaded successfully");

    wchar_t loadedPath[MAX_PATH]{};

    if (GetModuleFileNameW(
        g_dxgi,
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
    if (!g_dxgi)
        LoadOriginalDxgi();

    return g_dxgi;
}
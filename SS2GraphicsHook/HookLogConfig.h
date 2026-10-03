#pragma once

#include <Windows.h>
#include <string>

// The log switch is read on the first log call in each translation unit.
// Restart the game after changing it. Default off if the INI is absent.
inline bool SS2HookLoggingEnabled()
{
    static const bool enabled = []() -> bool
    {
        HMODULE self = nullptr;
        if (!GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&SS2HookLoggingEnabled),
                &self) || !self)
            return false;
        wchar_t modulePath[MAX_PATH]{};
        if (!GetModuleFileNameW(self, modulePath, MAX_PATH)) return false;
        std::wstring ini = modulePath;
        const size_t slash = ini.find_last_of(L"\\/");
        if (slash == std::wstring::npos) return false;
        ini.resize(slash + 1);
        ini += L"SS2DLSS.ini";
        return GetPrivateProfileIntW(L"Logging", L"SS2GraphicsHook", 0,
            ini.c_str()) != 0;
    }();
    return enabled;
}

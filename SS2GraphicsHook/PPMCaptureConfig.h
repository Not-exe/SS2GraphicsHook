#pragma once
#include <Windows.h>
#include <string>

// Applies to all hook-generated .ppm image dumps. Restart after changing it.
inline bool SS2PPMCaptureEnabled()
{
    static const bool enabled = []() -> bool
    {
        HMODULE self = nullptr;
        if (!GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&SS2PPMCaptureEnabled),
                &self) || !self)
            return false;
        wchar_t path[MAX_PATH]{};
        if (!GetModuleFileNameW(self, path, MAX_PATH)) return false;
        std::wstring ini = path;
        const size_t slash = ini.find_last_of(L"\\/");
        if (slash == std::wstring::npos) return false;
        ini.resize(slash + 1);
        ini += L"SS2DLSS.ini";
        return GetPrivateProfileIntW(L"Capture", L"WritePPM", 0,
            ini.c_str()) != 0;
    }();
    return enabled;
}

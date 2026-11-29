#include <Windows.h>

#include <cctype>
#include <cstring>
#include <string>
#include "HookLogConfig.h"

// Reads [Input] DirectInputControllers from SS2DLSS.ini using raw Win32 file
// I/O rather than GetPrivateProfileIntW so DllMain avoids kernel32's INI cache
// and registry-mapping machinery while holding the loader lock.
static bool ReadDirectInputEnabled(const wchar_t* iniPath)
{
    HANDLE file = CreateFileW(iniPath, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;

    char buf[65536]{};
    DWORD bytesRead = 0;
    const BOOL ok = ReadFile(file, buf, sizeof(buf) - 1, &bytesRead, nullptr);
    CloseHandle(file);
    if (!ok || bytesRead == 0)
        return false;

    bool inInputSection = false;
    const char* p = buf;
    const char* const end = buf + bytesRead;
    // Skip UTF-8 BOM if present.
    if (bytesRead >= 3 &&
        static_cast<unsigned char>(p[0]) == 0xEF &&
        static_cast<unsigned char>(p[1]) == 0xBB &&
        static_cast<unsigned char>(p[2]) == 0xBF)
    {
        p += 3;
    }

    while (p < end)
    {
        const char* lineEnd = p;
        while (lineEnd < end && *lineEnd != '\n' && *lineEnd != '\r') ++lineEnd;
        const char* s = p;
        while (s < lineEnd && (*s == ' ' || *s == '\t')) ++s;
        const char* e = lineEnd;
        while (e > s && (e[-1] == ' ' || e[-1] == '\t')) --e;

        if (s < e && *s != ';' && *s != '#')
        {
            if (*s == '[' && e[-1] == ']')
            {
                const size_t len = static_cast<size_t>((e - 1) - (s + 1));
                inInputSection = (len == 5 && _strnicmp(s + 1, "Input", 5) == 0);
            }
            else if (inInputSection)
            {
                const char* eq = s;
                while (eq < e && *eq != '=') ++eq;
                if (eq < e)
                {
                    const char* ke = eq;
                    while (ke > s && (ke[-1] == ' ' || ke[-1] == '\t')) --ke;
                    const size_t klen = static_cast<size_t>(ke - s);
                    if (klen == 22 && _strnicmp(s, "DirectInputControllers", 22) == 0)
                    {
                        const char* vs = eq + 1;
                        while (vs < e && (*vs == ' ' || *vs == '\t')) ++vs;
                        if (vs < e)
                        {
                            if (*vs == '1' || _strnicmp(vs, "true", 4) == 0 ||
                                _strnicmp(vs, "yes", 3) == 0 || _strnicmp(vs, "on", 2) == 0)
                                return true;
                            if (*vs == '0' || _strnicmp(vs, "false", 5) == 0 ||
                                _strnicmp(vs, "no", 2) == 0 || _strnicmp(vs, "off", 3) == 0)
                                return false;
                            return std::atoi(vs) != 0;
                        }
                    }
                }
            }
        }
        p = lineEnd;
        while (p < end && (*p == '\r' || *p == '\n')) ++p;
    }
    return false;
}

// [Input] DirectInputControllers=0 (the default) asks the game's SDL3 to
// leave DirectInput controllers alone. Whenever Windows reports a device
// change, SDL lists every DirectInput device again on the game's main
// thread, and with the Steam overlay hooking DirectInput each listing opened
// every HID device on the system: 50-160 ms stutters in SS2Hitch.log, with
// or without this hook. Xbox, PlayStation and Switch controllers still work
// through SDL's XInput and HIDAPI support; only older DirectInput-only
// gamepads and joysticks need DirectInputControllers=1.
//
// SDL reads its hints from the environment when it starts, which is after
// this DLL is loaded with the game's Direct3D imports. A value already set
// in the environment (by the user or a launcher) is left as it is.
static void ApplySdlInputHints(HMODULE self)
{
    wchar_t existing[8]{};
    if (GetEnvironmentVariableW(L"SDL_JOYSTICK_DIRECTINPUT", existing, 8) != 0)
        return;

    wchar_t path[MAX_PATH]{};
    if (!GetModuleFileNameW(self, path, MAX_PATH)) return;
    std::wstring ini = path;
    const size_t slash = ini.find_last_of(L"\\/");
    ini.resize(slash == std::wstring::npos ? 0 : slash + 1);
    ini += L"SS2DLSS.ini";
    if (ReadDirectInputEnabled(ini.c_str()))
        return;
    SetEnvironmentVariableW(L"SDL_JOYSTICK_DIRECTINPUT", L"0");
}

BOOL APIENTRY DllMain(
    HMODULE hModule,
    DWORD reason,
    LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(hModule);
        ApplySdlInputHints(hModule);

        OutputDebugStringA(
            "[SS2GraphicsHook] DLL_PROCESS_ATTACH reached\n"
        );
    }
    else if (reason == DLL_PROCESS_DETACH && reserved != nullptr)
    {
        SS2ProcessTerminatingFlag().store(true, std::memory_order_release);
    }

    return TRUE;
}

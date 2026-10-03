#include <Windows.h>

BOOL APIENTRY DllMain(
    HMODULE hModule,
    DWORD reason,
    LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(hModule);

        OutputDebugStringA(
            "[SS2GraphicsHook] DLL_PROCESS_ATTACH reached\n"
        );
    }

    return TRUE;
}
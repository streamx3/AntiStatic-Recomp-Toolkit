/* stubplain.dll: the stub game's DLL without static TLS, which the game loads itself (LoadLibraryA;
   load='lib' in run.sh's build config). It asks for no thread calls (DisableThreadLibraryCalls) and
   counts the DLL_THREAD_ATTACH calls its DllMain gets all the same. Written for the toolkit; no game
   in it. */
#include <windows.h>

static volatile LONG thread_calls;      /* DLL_THREAD_ATTACH calls of DllMain after it asked for none */
static unsigned disable_answer;         /* DisableThreadLibraryCalls: 0 if it said yes, else the error */

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH)
        disable_answer = DisableThreadLibraryCalls(h) ? 0 : GetLastError();
    if (reason == DLL_THREAD_ATTACH)
        InterlockedIncrement(&thread_calls);
    return TRUE;
}

/* DLL_THREAD_ATTACH calls of DllMain after DisableThreadLibraryCalls (none should come), plus 1000 if it
   was refused */
__declspec(dllexport) unsigned __cdecl stubplain_thread_calls(void)
{
    return (unsigned)thread_calls + (disable_answer ? 1000u : 0u);
}

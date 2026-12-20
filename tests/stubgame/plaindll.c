/* stubplain.dll: the stub game's DLL without static TLS, which the game loads itself (LoadLibraryA;
   load='lib' in run.sh's build config). It asks for no thread calls (DisableThreadLibraryCalls) and
   counts the DLL_THREAD_ATTACH calls its DllMain gets all the same; at ExitProcess its DLL_PROCESS_DETACH
   writes detach.txt. Written for the toolkit; no game in it. */
#include <windows.h>

static volatile LONG thread_calls;      /* DLL_THREAD_ATTACH calls of DllMain after it asked for none */
static unsigned disable_answer;         /* DisableThreadLibraryCalls: 0 if it said yes, else the error */
static volatile LONG *watch_busy;       /* (ExitProcess) a counter a busy thread of the game counts up */
static volatile LONG *watch_order;      /* ... set by stubtls.dll's DLL_PROCESS_DETACH */
static CRITICAL_SECTION *watch_cs;      /* ... a critical section of the game it enters first */

static void put(char *b, int *n, const char *s) { while (*s) b[(*n)++] = *s++; }
/* DLL_PROCESS_DETACH at ExitProcess: detach.txt (in the folder result.txt is in; run.sh checks it): this
   call is the process ending (lpReserved set), the busy thread no longer counts (stopped before the
   detach calls), and stubtls.dll, loaded after this DLL, was detached before it */
static void exit_report(LPVOID reserved)
{
    char b[128];
    int n = 0, stopped = 1;
    if (watch_cs) {
        EnterCriticalSection(watch_cs); /* (owned by a stopped thread in run.sh's exit_cs_held run: the
                                           process ends here) */
        LeaveCriticalSection(watch_cs);
    }
    if (watch_busy) {
        LONG a = *watch_busy;
        Sleep(20);
        stopped = *watch_busy == a;
    }
    put(b, &n, reserved ? "dll_process_detach 1\n" : "dll_process_detach 0\n");
    put(b, &n, stopped ? "exit_others_stopped 1\n" : "exit_others_stopped 0\n");
    put(b, &n, watch_order && *watch_order ? "dll_detach_reverse_order 1\n" : "dll_detach_reverse_order 0\n");
    HANDLE h = CreateFileA("detach.txt", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD wrote;
    WriteFile(h, b, (DWORD)n, &wrote, NULL);
    CloseHandle(h);
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH)
        disable_answer = DisableThreadLibraryCalls(h) ? 0 : GetLastError();
    if (reason == DLL_THREAD_ATTACH)
        InterlockedIncrement(&thread_calls);
    if (reason == DLL_PROCESS_DETACH)
        exit_report(reserved);
    return TRUE;
}

/* DLL_THREAD_ATTACH calls of DllMain after DisableThreadLibraryCalls (none should come), plus 1000 if it
   was refused */
__declspec(dllexport) unsigned __cdecl stubplain_thread_calls(void)
{
    return (unsigned)thread_calls + (disable_answer ? 1000u : 0u);
}
/* (ExitProcess) what its DLL_PROCESS_DETACH looks at */
__declspec(dllexport) void __cdecl stubplain_watch(volatile LONG *busy, volatile LONG *order, CRITICAL_SECTION *cs)
{
    watch_busy = busy;
    watch_order = order;
    watch_cs = cs;
}

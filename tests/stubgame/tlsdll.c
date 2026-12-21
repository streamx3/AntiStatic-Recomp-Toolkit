/* stubtls.dll: the stub game's DLL with static TLS, which the game loads itself (LoadLibraryA; load='lib' in
   run.sh's build config). Windows Vista and later give such a DLL its TLS index and a block in every thread
   at load (XP gave none); its TLS callbacks run only once it is loaded. No C runtime: the TLS directory is
   ours, as in game.c. Written for the toolkit; no game in it. */
#include <windows.h>

ULONG _tls_index;
__attribute__((section(".tls"))) char _tls_start = 0;
__attribute__((section(".tls$ZZZ"))) char _tls_end = 0;
__attribute__((section(".CRT$XLA"))) PIMAGE_TLS_CALLBACK __xl_a = 0;
__attribute__((section(".CRT$XLZ"))) PIMAGE_TLS_CALLBACK __xl_z = 0;
static volatile LONG attached, detached_before;     /* PROCESS_ATTACH seen; THREAD_DETACH before it */
static void NTAPI tls_cb(PVOID module, DWORD reason, PVOID reserved)
{
    (void)module; (void)reserved;
    if (reason == DLL_PROCESS_ATTACH)
        attached = 1;
    if (reason == DLL_THREAD_DETACH && !attached)
        InterlockedIncrement(&detached_before);
}
__attribute__((section(".CRT$XLB"), used)) PIMAGE_TLS_CALLBACK tls_cb_entry = tls_cb;
__attribute__((used)) const IMAGE_TLS_DIRECTORY32 _tls_used = {
    (DWORD)(UINT_PTR)&_tls_start, (DWORD)(UINT_PTR)&_tls_end, (DWORD)(UINT_PTR)&_tls_index,
    (DWORD)(UINT_PTR)(&__xl_a + 1), 0, 0};
static __thread unsigned dll_value = 0x5678;
static unsigned seen_in_dllmain;
static volatile LONG thread_calls;      /* DLL_THREAD_ATTACH calls of DllMain */
static volatile LONG thread_detach_calls;   /* DLL_THREAD_DETACH calls of DllMain */
static unsigned disable_answer;         /* DisableThreadLibraryCalls: 0 if it said yes, else the error */
static volatile LONG *detached_flag;    /* (ExitProcess) set at its DLL_PROCESS_DETACH */

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID reserved)
{
    (void)h; (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        seen_in_dllmain = dll_value;        /* this thread's copy of the template, before anything else */
        /* refused: a DLL with static TLS keeps its thread calls (ERROR_MOD_NOT_FOUND) */
        disable_answer = DisableThreadLibraryCalls(h) ? 0 : GetLastError();
    }
    if (reason == DLL_THREAD_ATTACH)
        InterlockedIncrement(&thread_calls);
    if (reason == DLL_THREAD_DETACH)
        InterlockedIncrement(&thread_detach_calls);
    if (reason == DLL_PROCESS_DETACH && detached_flag)
        *detached_flag = 1;
    return TRUE;
}

/* the calling thread's copy, then counted up */
__declspec(dllexport) unsigned __cdecl stubtls_next(void) { return dll_value++; }
/* what DllMain saw, and how many THREAD_DETACH callbacks came before the DLL was loaded (none should) */
__declspec(dllexport) unsigned __cdecl stubtls_seen(void) { return seen_in_dllmain + 0x10000u * (unsigned)detached_before; }
/* DLL_THREAD_ATTACH calls of DllMain (the DLL asked for none, and was refused: one per thread since) */
__declspec(dllexport) unsigned __cdecl stubtls_thread_calls(void) { return (unsigned)thread_calls; }
/* DLL_THREAD_DETACH calls of DllMain: one per thread that ended since it was loaded */
__declspec(dllexport) unsigned __cdecl stubtls_thread_detach_calls(void) { return (unsigned)thread_detach_calls; }
/* what DisableThreadLibraryCalls answered it: 0 yes, else the error (126) */
__declspec(dllexport) unsigned __cdecl stubtls_disable_answer(void) { return disable_answer; }
/* (ExitProcess) the word its DLL_PROCESS_DETACH sets */
__declspec(dllexport) void __cdecl stubtls_watch(volatile LONG *flag) { detached_flag = flag; }

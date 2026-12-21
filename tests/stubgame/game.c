/* AntiStatic's stub game: a small 32-bit Windows program written for the toolkit (no game in it),
   so the public repository can build and run the whole chain (translator -> generated C -> runtime
   core) with no game files. It uses no C runtime: just the Windows functions a game's start-up
   uses, and writes what it saw to result.txt, which tests/stubgame/run.sh checks.

   Built with any compiler targeting 32-bit Windows (zig cc -target x86-windows-gnu, mingw).
   The idea of a stub game that tests a recompiler with no game files is recomp-kit's
   (https://github.com/veritr1x/recomp-kit, MIT); this program is our own. */
#include <windows.h>

static char out[4096];
static int outn;

static void put(const char *s) { while (*s && outn < (int)sizeof out - 1) out[outn++] = *s++; }
static void put_u(unsigned v)
{
    char b[12]; int n = 0;
    do { b[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) { char c[2] = {b[--n], 0}; put(c); }
}
static void put_hex(unsigned v)
{
    for (int i = 28; i >= 0; i -= 4) { char c[2] = {"0123456789abcdef"[(v >> i) & 15], 0}; put(c); }
}
static void line(const char *k, unsigned v) { put(k); put(" "); put_u(v); put("\n"); }

static volatile LONG counter;
static HANDLE done;

/* STATIC TLS. With no C runtime linked, the TLS directory is ours (as mingw's tlssup.c defines
   it): the template between _tls_start and _tls_end (the compiler puts __thread variables in
   .tls$), the index the loader fills, and a callback list between __xl_a and __xl_z. */
ULONG _tls_index;
__attribute__((section(".tls"))) char _tls_start = 0;
__attribute__((section(".tls$ZZZ"))) char _tls_end = 0;
__attribute__((section(".CRT$XLA"))) PIMAGE_TLS_CALLBACK __xl_a = 0;
__attribute__((section(".CRT$XLZ"))) PIMAGE_TLS_CALLBACK __xl_z = 0;
static volatile LONG tls_attach[4];      /* callbacks seen, by reason */
static volatile LONG attach_probe, attach_inside, attach_overlap;   /* (loader_lock_test) */
static volatile LONG startup_cb_done, startup_thread_saw;          /* (loader_lock_test) */
static HANDLE startup_thread;
static void NTAPI tls_cb(PVOID module, DWORD reason, PVOID reserved);
__attribute__((section(".CRT$XLB"), used)) PIMAGE_TLS_CALLBACK tls_cb_entry = tls_cb;
__attribute__((used)) const IMAGE_TLS_DIRECTORY32 _tls_used = {
    (DWORD)(UINT_PTR)&_tls_start, (DWORD)(UINT_PTR)&_tls_end, (DWORD)(UINT_PTR)&_tls_index,
    (DWORD)(UINT_PTR)(&__xl_a + 1), 0, 0};
static __thread unsigned tls_value = 0x1234;
static __thread unsigned tls_zeroed[8];
static DWORD WINAPI startup_worker(LPVOID arg) { (void)arg; startup_thread_saw = startup_cb_done; return 0; }
static void NTAPI tls_cb(PVOID module, DWORD reason, PVOID reserved)
{
    (void)reserved;
    if (reason < 4 && module == GetModuleHandleA(NULL))
        InterlockedIncrement(&tls_attach[reason]);
    if (reason == DLL_PROCESS_ATTACH && module == GetModuleHandleA(NULL)) {
        /* a thread made during start-up (here, before the entry point): it must not begin before the
           start-up is done (loader_lock_test) */
        startup_thread = CreateThread(NULL, 0, startup_worker, NULL, 0, NULL);
        Sleep(20);                      /* (time for it to run, were it let) */
        startup_cb_done = 1;
    }
    if (reason == DLL_THREAD_ATTACH)
        tls_zeroed[7] = 0x77;           /* the new thread's own block, before its start function */
    if (reason == DLL_THREAD_ATTACH && attach_probe) {
        if (InterlockedIncrement(&attach_inside) > 1)
            attach_overlap = 1;
        Sleep(5);                       /* (time for another thread's attach to come in, were it let) */
        InterlockedDecrement(&attach_inside);
    }
}
static unsigned worker_tls, worker_tls7;

static DWORD WINAPI worker(LPVOID arg)
{
    worker_tls = tls_value;              /* this thread's copy: the template's value */
    worker_tls7 = tls_zeroed[7];
    tls_value = 99;
    for (int i = 0; i < 1000; i++)
        InterlockedIncrement(&counter);
    InterlockedExchangeAdd(&counter, (LONG)(UINT_PTR)arg);
    SetEvent(done);
    return 7;
}

/* x87 and integer arithmetic with results known exactly */
static unsigned maths(void)
{
    volatile double a = 2.0, b = 3.0;
    double r = 1.0;
    for (int i = 0; i < 20; i++)
        r = r * a / b + 0.125;
    volatile float f = (float)r;
    unsigned h = 2166136261u;
    for (int i = 0; i < 64; i++)
        h = (h ^ (unsigned)i) * 16777619u;
    return (unsigned)(f * 1000000.0f) ^ h;
}

/* two functions the rewrite test replaces (tests/stubgame/port/rewrite.c): exported, so the
   test finds their addresses in the program's export table. mix is rewritten by hand as C; it
   calls rotl, which stays translated (stdcall, so the rewrite pops what the original pops). */
__declspec(dllexport) __attribute__((noinline)) unsigned __stdcall stub_rotl(unsigned x, unsigned n)
{
    return (x << (n & 31)) | (x >> ((32 - n) & 31));
}
__declspec(dllexport) __attribute__((noinline)) unsigned __cdecl stub_mix(unsigned a, unsigned b)
{
    unsigned h = a * 0x9e3779b1u;
    for (unsigned i = 0; i < 8; i++)
        h = stub_rotl(h ^ b, i + 5) + i;
    return h;
}

/* SETJMP / LONGJMP, both ways a game has them: imported from its C runtime (the runtime core's
   own pair), and its own copy linked in (here my_setjmp / my_longjmp, MSVCRT's layout, found by
   run.sh in the export table and listed in the build config as SETJMP / LONGJMP). A longjmp
   from five calls down comes back to the place after the setjmp with its value. */
typedef unsigned jb_t[16];
__declspec(dllimport) int __cdecl _setjmp3(jb_t, int, ...);
__declspec(dllimport) void __cdecl longjmp(jb_t, int);
int __cdecl my_setjmp(jb_t);
void __cdecl my_longjmp(jb_t, int);
__asm__(".text\n"
        ".globl _my_setjmp\n_my_setjmp:\n"
        "  mov 4(%esp), %edx\n  mov %ebp, (%edx)\n  mov %ebx, 4(%edx)\n  mov %edi, 8(%edx)\n"
        "  mov %esi, 12(%edx)\n  mov %esp, 16(%edx)\n  mov (%esp), %eax\n  mov %eax, 20(%edx)\n"
        "  xor %eax, %eax\n  ret\n"
        ".globl _my_longjmp\n_my_longjmp:\n"
        "  mov 4(%esp), %edx\n  mov 8(%esp), %eax\n  mov (%edx), %ebp\n  mov 4(%edx), %ebx\n"
        "  mov 8(%edx), %edi\n  mov 12(%edx), %esi\n  mov 16(%edx), %esp\n  add $4, %esp\n"
        "  cmp $1, %eax\n  adc $0, %eax\n  jmp *20(%edx)\n"
        ".section .drectve\n.ascii \" -export:my_setjmp -export:my_longjmp\"\n.text\n");
static jb_t jb;
static volatile int unwound;
static __attribute__((noinline)) void deep(int n, int own)
{
    if (n == 0) {
        if (own) my_longjmp(jb, 0);     /* (0 comes back as 1) */
        else longjmp(jb, 7);
    }
    deep(n - 1, own);
    unwound++;                          /* never: the jump skips every return */
}
static __attribute__((noinline)) unsigned setjmp_test(int own)
{
    volatile unsigned passes = 0;
    volatile int keep = 40;             /* a local the jump must find as it was */
    int r = own ? my_setjmp(jb) : _setjmp3(jb, 0);
    passes++;
    if (r == 0) {
        keep = 41;
        deep(5, own);
    }
    return (unsigned)r * 1000 + passes * 100 + (unsigned)keep + (unsigned)unwound;
}

/* EXCEPTIONS AS VISUAL C++ 2008 HAS THEM (Nitronic Rush's MSVCR90), hand-written because this stub
   isn't built by MSVC. eh_cxx: a function with a try block (FuncInfo magic 0x19930522, its
   __ehhandler stub, a catch(...) funclet returning the place to go on at); the handler (the FuncInfo in eax, as
   the stub leaves it: its first try block's first catch) does what
   MSVCR90's does at the end: calls the funclet with the frame's ebp, then _JumpToContinuation's own
   instructions (unlink the registration, ebp and esp from the frame, jmp eax), which the translator
   finds as a frame-switching jump. eh_seh4: a function with an SEH4 frame (push -2, a scope table
   with its 16-byte cookie header, an __except block nothing else reaches) and a handler that calls
   the filter and goes into the block as _EH4_TransferToHandler does (ebp set, jmp). Each throws
   from a C function two calls down; the result shows the place was reached with the frame intact. */
static volatile unsigned eh_after_throw;
__attribute__((noinline)) void __cdecl eh_throw2(DWORD code)
{
    ULONG_PTR args[3] = {0x19930520, 0, 0};
    RaiseException(code, 1, code == 0xe06d7363 ? 3 : 0, args);
    eh_after_throw++;                   /* never: the throw doesn't come back */
}
__attribute__((noinline)) void __cdecl eh_throw1(DWORD code) { eh_throw2(code); eh_after_throw++; }
unsigned __cdecl eh_cxx(void);
unsigned __cdecl eh_seh4(void);
unsigned __cdecl eh_cxx3(void);
__asm__(".intel_syntax noprefix\n"
        ".text\n"
        ".globl _eh_cxx\n_eh_cxx:\n"
        "  push ebp\n  mov ebp, esp\n  push -1\n  .byte 0x68\n  .long _eh_cxx_stub\n"
        "  mov eax, dword ptr fs:[0]\n  push eax\n  sub esp, 0xc\n  push ebx\n  push esi\n"
        "  mov dword ptr [ebp-0x10], esp\n  lea eax, [ebp-0xc]\n  mov dword ptr fs:[0], eax\n"
        "  mov dword ptr [ebp-4], 0\n  mov dword ptr [ebp-0x14], 0x51\n"
        "  push 0xe06d7363\n  call _eh_throw1\n  add esp, 4\n  mov dword ptr [ebp-0x14], 0\n"
        "  jmp _eh_cxx_cont\n"
        "_eh_cxx_cont:\n"
        "  mov dword ptr [ebp-4], -1\n  mov eax, dword ptr [ebp-0x14]\n  add eax, 0x1000\n"
        "  mov ecx, dword ptr [ebp-0xc]\n  mov dword ptr fs:[0], ecx\n"
        "  lea esp, [ebp-0x20]\n  pop esi\n  pop ebx\n  mov esp, ebp\n  pop ebp\n  ret\n"
        "_eh_cxx_catch:\n  mov eax, offset _eh_cxx_cont\n  ret\n  int3\n  int3\n"
        "_eh_cxx_stub:\n  mov eax, offset _eh_cxx_funcinfo\n  .byte 0xe9\n  .long _eh_cxx_handler - . - 4\n"
        ".globl _eh_cxx_handler\n_eh_cxx_handler:\n"
        "  mov ecx, dword ptr [esp+4]\n  test dword ptr [ecx+4], 6\n  jnz 1f\n"
        "  mov edx, dword ptr [esp+8]\n  push ebp\n  lea ebp, [edx+0xc]\n"
        "  mov eax, dword ptr [eax+16]\n  mov eax, dword ptr [eax+16]\n  mov eax, dword ptr [eax+12]\n"
        "  call eax\n  pop ebp\n  mov edx, dword ptr [esp+8]\n  push edx\n  push eax\n  call _eh_jump_to_cont\n"
        "1:\n  mov eax, 1\n  ret\n"
        "_eh_jump_to_cont:\n"
        "  push ebp\n  mov ebp, esp\n  push ecx\n  push ebx\n  mov eax, dword ptr [ebp+0xc]\n  add eax, 0xc\n"
        "  mov dword ptr [ebp-4], eax\n  mov ebx, dword ptr fs:[0]\n  mov eax, dword ptr [ebx]\n"
        "  mov dword ptr fs:[0], eax\n  mov eax, dword ptr [ebp+8]\n  mov ebx, dword ptr [ebp+0xc]\n"
        "  mov ebp, dword ptr [ebp-4]\n  mov esp, dword ptr [ebx-4]\n  jmp eax\n"
        /* eh_cxx3: the same try block in a Visual C++ 2005+ frame set up by __EH_prolog3 (the
           handler stub passed in eax: `push N; mov eax, stub; call`) and torn down by
           __EH_epilog3 (`push ecx; ret`); both as MSVC's are, the security cookie a constant */
        ".globl _eh_cxx3\n_eh_cxx3:\n"
        "  push 8\n  mov eax, offset _eh_cxx3_stub\n  call _eh_prolog3\n"
        "  mov dword ptr [ebp-4], 0\n  mov dword ptr [ebp-0x14], 0x71\n"
        "  push 0xe06d7363\n  call _eh_throw1\n  add esp, 4\n  mov dword ptr [ebp-0x14], 0\n"
        "_eh_cxx3_cont:\n"
        "  mov dword ptr [ebp-4], -1\n  mov eax, dword ptr [ebp-0x14]\n  add eax, 0x3000\n"
        "  call _eh_epilog3\n  ret\n"
        "_eh_cxx3_catch:\n  mov eax, offset _eh_cxx3_cont\n  ret\n  int3\n  int3\n"
        "_eh_cxx3_stub:\n  mov eax, offset _eh_cxx3_funcinfo\n  .byte 0xe9\n  .long _eh_cxx_handler - . - 4\n"
        "_eh_prolog3:\n"
        "  push eax\n  push dword ptr fs:[0]\n  mov eax, dword ptr [esp+0xc]\n  mov dword ptr [esp+0xc], ebp\n"
        "  lea ebp, [esp+0xc]\n  sub esp, eax\n  push ebx\n  push esi\n  push edi\n"
        "  mov eax, 0x5a5a1234\n  xor eax, ebp\n  push eax\n  mov dword ptr [ebp-0x10], esp\n"
        "  push dword ptr [ebp-4]\n  mov dword ptr [ebp-4], -1\n  lea eax, [ebp-0xc]\n"
        "  mov dword ptr fs:[0], eax\n  ret\n"
        "_eh_epilog3:\n"
        "  mov ecx, dword ptr [ebp-0xc]\n  mov dword ptr fs:[0], ecx\n  pop ecx\n  pop edi\n  pop edi\n"
        "  pop esi\n  pop ebx\n  mov esp, ebp\n  pop ebp\n  push ecx\n  ret\n"
        ".globl _eh_seh4\n_eh_seh4:\n"
        "  push ebp\n  mov ebp, esp\n  push -2\n  .byte 0x68\n  .long _eh_seh4_table\n  .byte 0x68\n  .long _eh_seh4_handler\n"
        "  mov eax, dword ptr fs:[0]\n  push eax\n  push esi\n  sub esp, 8\n"
        "  mov dword ptr [ebp-0x18], esp\n  lea eax, [ebp-0x10]\n  mov dword ptr fs:[0], eax\n"
        "  mov dword ptr [ebp-4], 0\n  mov dword ptr [ebp-0x1c], 0x62\n"
        "  push 0xe0000001\n  call _eh_throw1\n  add esp, 4\n  mov dword ptr [ebp-0x1c], 0\n"
        "  mov dword ptr [ebp-4], -2\n  jmp 2f\n"
        "_eh_seh4_except:\n  mov esp, dword ptr [ebp-0x18]\n  mov dword ptr [ebp-4], -2\n"
        "  add dword ptr [ebp-0x1c], 0x2000\n"
        "2:\n  mov eax, dword ptr [ebp-0x1c]\n  mov ecx, dword ptr [ebp-0x10]\n  mov dword ptr fs:[0], ecx\n"
        "  lea esp, [ebp-0x14]\n  pop esi\n  mov esp, ebp\n  pop ebp\n  ret\n"
        "_eh_seh4_filter:\n  mov eax, 1\n  ret\n"
        "_eh_seh4_handler:\n"
        "  mov ecx, dword ptr [esp+4]\n  test dword ptr [ecx+4], 6\n  jnz 3f\n"
        "  mov edx, dword ptr [esp+8]\n  mov ecx, dword ptr [edx+8]\n  push ebp\n  lea ebp, [edx+0x10]\n"
        "  mov eax, dword ptr [ecx+20]\n  call eax\n  pop ebp\n"
        "  mov edx, dword ptr [esp+8]\n  mov ecx, dword ptr [edx+8]\n  mov esi, dword ptr [ecx+24]\n"
        "  lea ebp, [edx+0x10]\n  xor eax, eax\n  xor ecx, ecx\n  xor edx, edx\n  jmp esi\n"
        "3:\n  mov eax, 1\n  ret\n"
        ".section .rdata,\"dr\"\n  .p2align 2\n"
        "_eh_cxx_funcinfo:\n  .long 0x19930522, 1, _eh_cxx_unwind, 1, _eh_cxx_tryblocks, 0, 0, 0, 0\n"
        "_eh_cxx_unwind:\n  .long -1, 0\n"
        "_eh_cxx_tryblocks:\n  .long 0, 0, 1, 1, _eh_cxx_handlers\n"
        "_eh_cxx_handlers:\n  .long 0, 0, 0, _eh_cxx_catch\n"
        "_eh_cxx3_funcinfo:\n  .long 0x19930522, 1, _eh_cxx_unwind, 1, _eh_cxx3_tryblocks, 0, 0, 0, 0\n"
        "_eh_cxx3_tryblocks:\n  .long 0, 0, 1, 1, _eh_cxx3_handlers\n"
        "_eh_cxx3_handlers:\n  .long 0, 0, 0, _eh_cxx3_catch\n"
        "_eh_seh4_table:\n  .long -2, 0, -0x24, 0\n  .long -2, _eh_seh4_filter, _eh_seh4_except\n"
        ".text\n.att_syntax\n"
        ".section .drectve\n.ascii \" -export:eh_cxx_handler -export:eh_throw1\"\n.text\n");

/* DIRECTSOUND, the way games use it: a buffer filled by Lock, played looping, its play position
   read back while time passes (the game's clock), stopped, played once to its end, faster.
   The checks are on what a game relies on: positions advance at the buffer's own rate, the
   write position leads the play position, a stopped buffer holds still, a one-shot ends. */
typedef struct { DWORD size, flags, bytes, reserved; WAVEFORMATEX *fmt; } DSBDESC;
typedef struct { void **vt; } COMOBJ;
__declspec(dllimport) HRESULT WINAPI DirectSoundCreate(void *guid, COMOBJ **ds, void *outer);
typedef HRESULT (WINAPI *M0)(COMOBJ *);
typedef HRESULT (WINAPI *M1)(COMOBJ *, DWORD);
typedef HRESULT (WINAPI *M2)(COMOBJ *, DWORD, DWORD);
typedef HRESULT (WINAPI *M3)(COMOBJ *, DWORD, DWORD, DWORD);
typedef HRESULT (WINAPI *MCREATE)(COMOBJ *, DSBDESC *, COMOBJ **, void *);
typedef HRESULT (WINAPI *MPOS)(COMOBJ *, DWORD *, DWORD *);
typedef HRESULT (WINAPI *MSTATUS)(COMOBJ *, DWORD *);
typedef HRESULT (WINAPI *MLOCK)(COMOBJ *, DWORD, DWORD, void **, DWORD *, void **, DWORD *, DWORD);
typedef HRESULT (WINAPI *MUNLOCK)(COMOBJ *, void *, DWORD, void *, DWORD);
static void wait_ms(DWORD ms)           /* (as a game's loop does: the clock, not Sleep) */
{
    DWORD t0 = GetTickCount();
    while (GetTickCount() - t0 < ms) {}
}
static void sound_test(void)
{
    COMOBJ *ds = 0, *b = 0;
    line("ds_create", DirectSoundCreate(NULL, &ds, NULL) == 0 && ds);
    if (!ds) return;
    ((M2)ds->vt[6])(ds, 0, 2);                                      /* SetCooperativeLevel(PRIORITY) */
    WAVEFORMATEX f = {WAVE_FORMAT_PCM, 1, 22050, 44100, 2, 16, 0};   /* 22 kHz 16-bit mono: 44100 bytes a second */
    DSBDESC d = {sizeof d, 0x80 | 0x20 | 0x10000, 44100, 0, &f};    /* CTRLVOLUME|CTRLFREQUENCY|GETCURRENTPOSITION2, 1 s */
    line("ds_buffer", ((MCREATE)ds->vt[3])(ds, &d, &b, NULL) == 0 && b);
    if (!b) return;
    void *p1, *p2; DWORD n1, n2;
    line("ds_lock", ((MLOCK)b->vt[11])(b, 0, 44100, &p1, &n1, &p2, &n2, 0) == 0 && n1 == 44100);
    for (DWORD i = 0; i < n1 / 2; i++) ((short *)p1)[i] = (short)((i & 63) * 512 - 16384);
    ((MUNLOCK)b->vt[19])(b, p1, n1, p2, n2);
    ((M3)b->vt[12])(b, 0, 0, 1);                                    /* Play(LOOPING) */
    DWORD st = 0, play = 0, write = 0, play2 = 0;
    ((MSTATUS)b->vt[9])(b, &st);                                     /* GetStatus */
    line("ds_status_playing_looping", (st & 5) == 5);
    wait_ms(250);
    ((MPOS)b->vt[4])(b, &play, &write);
    line("ds_quarter_second_played", play > 9000 && play < 13500);  /* ~11025 */
    line("ds_write_ahead", ((write - play + 44100) % 44100) > 0 && ((write - play + 44100) % 44100) < 4410);
    wait_ms(1000);                                                  /* a lap: the loop wraps */
    ((MPOS)b->vt[4])(b, &play2, NULL);
    line("ds_loop_wraps", play2 < 44100 && (play2 > play ? play2 - play : play - play2) < 2205);
    ((M0)b->vt[18])(b);                                             /* Stop */
    ((MPOS)b->vt[4])(b, &play, NULL);
    wait_ms(300);
    ((MPOS)b->vt[4])(b, &play2, NULL);
    line("ds_stopped_holds", play == play2);
    ((M1)b->vt[13])(b, 0);                                          /* SetCurrentPosition(0) */
    ((M1)b->vt[17])(b, 44100);                                      /* SetFrequency: twice as fast */
    ((M3)b->vt[12])(b, 0, 0, 0);                                    /* Play once */
    wait_ms(250);
    ((MPOS)b->vt[4])(b, &play, NULL);
    line("ds_double_rate", play > 19000 && play < 25000);           /* ~22050 */
    wait_ms(600);
    ((MSTATUS)b->vt[9])(b, &st);
    line("ds_one_shot_ended", (st & 1) == 0);
    ((M0)b->vt[2])(b);
    ((M0)ds->vt[2])(ds);
}

/* MILES (runtime/music/mss32.c): the driver opened, a WAV image in memory played as a sample,
   playing while it lasts and done after it, as a game polls it */
__declspec(dllimport) int __stdcall AIL_startup(void);
__declspec(dllimport) int __stdcall AIL_waveOutOpen(void **drv, void **out, int id, WAVEFORMATEX *f);
__declspec(dllimport) void *__stdcall AIL_allocate_sample_handle(void *drv);
__declspec(dllimport) int __stdcall AIL_set_sample_file(void *s, const void *image, int block);
__declspec(dllimport) void __stdcall AIL_start_sample(void *s);
__declspec(dllimport) int __stdcall AIL_sample_status(void *s);
__declspec(dllimport) void __stdcall AIL_set_sample_volume(void *s, int volume);
__declspec(dllimport) void __stdcall AIL_release_sample_handle(void *s);
__declspec(dllimport) void __stdcall AIL_shutdown(void);
static unsigned char wav[44 + 11025];   /* 0.25 s of 22050 Hz 16-bit mono */
static void put4(unsigned char *p, unsigned v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static void miles_test(void)
{
    WAVEFORMATEX f = {WAVE_FORMAT_PCM, 2, 22050, 88200, 4, 16, 0};
    void *drv = 0, *out = 0;
    line("ail_startup", AIL_startup() != 0);
    line("ail_driver", AIL_waveOutOpen(&drv, &out, -1, &f) == 0 && drv);
    unsigned data = sizeof wav - 44;
    memcpy(wav, "RIFF", 4); put4(wav + 4, 36 + data); memcpy(wav + 8, "WAVEfmt ", 8);
    put4(wav + 16, 16); put4(wav + 20, 1 | 1u << 16); put4(wav + 24, 22050); put4(wav + 28, 44100);
    put4(wav + 32, 2 | 16u << 16); memcpy(wav + 36, "data", 4); put4(wav + 40, data);
    for (unsigned i = 0; i < data / 2; i++) ((short *)(wav + 44))[i] = (short)((i & 31) * 1024 - 16384);
    void *smp = AIL_allocate_sample_handle(drv);
    line("ail_sample", smp != 0 && AIL_set_sample_file(smp, wav, -1) != 0);
    AIL_set_sample_volume(smp, 100);
    AIL_start_sample(smp);
    line("ail_playing", AIL_sample_status(smp) == 4);     /* SMP_PLAYING */
    wait_ms(100);
    line("ail_still_playing", AIL_sample_status(smp) == 4);
    wait_ms(400);
    line("ail_done", AIL_sample_status(smp) == 2);        /* SMP_DONE */
    AIL_release_sample_handle(smp);
    AIL_shutdown();
}

/* CONSOLE CONTROL EVENTS: the handlers SetConsoleCtrlHandler registered run, last registered first, on a
   new thread of the program when an event comes (here GenerateConsoleCtrlEvent; in a port, its SIGINT),
   until one returns TRUE (111: the last one passed it on, the first got CTRL_C_EVENT, on another thread) */
static volatile LONG ctrl_order, ctrl_event = -1;
static volatile DWORD ctrl_thread;
static BOOL WINAPI ctrl_pass(DWORD ev) { (void)ev; if (ctrl_event < 0) ctrl_order = 1; return FALSE; }
static BOOL WINAPI ctrl_take(DWORD ev) { ctrl_thread = GetCurrentThreadId(); ctrl_event = (LONG)ev; return TRUE; }
static void console_ctrl_test(void)
{
    SetConsoleCtrlHandler(ctrl_take, TRUE);
    SetConsoleCtrlHandler(ctrl_pass, TRUE);
    GenerateConsoleCtrlEvent(CTRL_C_EVENT, 0);
    for (int i = 0; i < 500 && ctrl_event < 0; i++)
        Sleep(10);
    SetConsoleCtrlHandler(ctrl_pass, FALSE);
    SetConsoleCtrlHandler(ctrl_take, FALSE);
    line("console_ctrl_handlers", (unsigned)ctrl_order * 100u + (ctrl_event == CTRL_C_EVENT) * 10u +
                                  (ctrl_thread && ctrl_thread != GetCurrentThreadId()));
}

/* A DLL only the port stands in for (port/ext.c defines it in a file that includes the
   translation's funcs.h, as ports do), and a runtime stand-in the game does not import, found
   by GetProcAddress (the runtime's name table, no export table) */
__declspec(dllimport) int __stdcall StubExtValue(void);
typedef BOOL (WINAPI *IPFP)(DWORD);
/* A dialog run by the port with no window (runtime/win32/dialog.c dialog_drive, from port_dialog_box):
   its object in GWL_USERDATA, a command message, and EndDialog's value back to DialogBoxParamA */
static unsigned dlg_seen;
static INT_PTR CALLBACK dlg_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_INITDIALOG) { SetWindowLongA(h, GWL_USERDATA, (LONG)l); return TRUE; }
    if (m == WM_COMMAND && LOWORD(w) == 5) {
        RECT r;
        GetWindowRect(h, &r);
        dlg_seen = (unsigned)GetWindowLongA(h, GWL_USERDATA) + (unsigned)(r.right - r.left);
        return TRUE;
    }
    if (m == WM_COMMAND && LOWORD(w) == IDOK) { EndDialog(h, 77); return TRUE; }
    return FALSE;
}
/* The host window follows the game's windows: an owned popup shown first (a film window) becomes
   the main window, the game's own window is shown, then the popup is hidden and destroyed: the
   game's window takes over (WindowFromPoint answers the main window). Then that one is hidden with
   nothing else showing, and a new window shown takes over. */
static void window_test(void)
{
    WNDCLASSA wc = {0};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "stubwin";
    RegisterClassA(&wc);
    HWND game = CreateWindowExA(0, "stubwin", "game", WS_POPUP, 0, 0, 640, 480, NULL, NULL, wc.hInstance, NULL);
    HWND film = CreateWindowExA(0, "stubwin", "film", WS_POPUP, 0, 0, 640, 480, game, NULL, wc.hInstance, NULL);
    POINT pt = {10, 10};
    ShowWindow(film, SW_SHOW);
    line("window_first_shown_is_main", WindowFromPoint(pt) == film);
    ShowWindow(game, SW_SHOW);
    ShowWindow(film, SW_HIDE);
    line("window_hidden_main_handed_over", WindowFromPoint(pt) == game);
    DestroyWindow(film);
    line("window_after_destroy", WindowFromPoint(pt) == game);
    ShowWindow(game, SW_HIDE);
    HWND later = CreateWindowExA(0, "stubwin", "later", WS_POPUP, 0, 0, 640, 480, NULL, NULL, wc.hInstance, NULL);
    ShowWindow(later, SW_SHOW);
    line("window_shown_after_hidden_main", WindowFromPoint(pt) == later);
    DestroyWindow(later);
    DestroyWindow(game);
}

/* Threads after threads: a finished thread's stack and TLS go to the next one (the same stack
   address, the TLS template's value again); a thread that ends holding a mutex abandons it
   (WAIT_ABANDONED); GetCurrentThread() duplicated is a real handle to that thread (a waiter
   on the main thread's sees it running) */
/* THE LOADER LOCK: new threads' DLL_THREAD_ATTACH calls (every DLL's TLS callbacks and DllMain, then
   this program's TLS callbacks) run one thread at a time, as under Windows' loader lock: four threads
   started at once, whose attach (tls_cb) waits a little, never overlap. And the thread this program's
   TLS callback made during start-up began only once the start-up was done: it found the callback
   finished (1) */
static DWORD WINAPI idle_worker(LPVOID arg) { (void)arg; return 0; }
static void loader_lock_test(void)
{
    HANDLE t[4];
    attach_probe = 1;
    for (int i = 0; i < 4; i++)
        t[i] = CreateThread(NULL, 0, idle_worker, NULL, 0, NULL);
    for (int i = 0; i < 4; i++) {
        WaitForSingleObject(t[i], 10000);
        CloseHandle(t[i]);
    }
    attach_probe = 0;
    line("thread_attach_overlap", (unsigned)attach_overlap);
    line("startup_thread_after_init", (unsigned)startup_thread_saw);
}

static volatile DWORD seen_local[2], seen_tls[2];
static HANDLE mtx, main_dup;
static DWORD WINAPI reuse_worker(LPVOID arg)
{
    volatile int here = 0;
    int k = (int)(INT_PTR)arg;
    seen_local[k] = (DWORD)(UINT_PTR)&here;
    seen_tls[k] = tls_value;
    tls_value = 7;
    return 0;
}
static DWORD WINAPI mutex_worker(LPVOID arg)
{
    (void)arg;
    WaitForSingleObject(mtx, INFINITE);
    return WaitForSingleObject(main_dup, 0);       /* (the main thread runs: not signalled) */
}
static void thread_test(void)
{
    for (int k = 0; k < 2; k++) {
        HANDLE t = CreateThread(NULL, 0, reuse_worker, (LPVOID)(INT_PTR)k, 0, NULL);
        WaitForSingleObject(t, 10000);
        CloseHandle(t);
    }
    line("thread_stack_reused", seen_local[0] == seen_local[1]);
    line("thread_tls_fresh", seen_tls[0] == 0x1234 && seen_tls[1] == 0x1234);
    mtx = CreateMutexA(NULL, FALSE, NULL);
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &main_dup, 0, FALSE, 2);
    line("dup_is_new_handle", main_dup != GetCurrentThread());
    HANDLE t = CreateThread(NULL, 0, mutex_worker, NULL, 0, NULL);
    WaitForSingleObject(t, 10000);
    DWORD code = 0;
    GetExitCodeThread(t, &code);
    line("dup_main_not_signalled", code == WAIT_TIMEOUT);
    line("mutex_abandoned", WaitForSingleObject(mtx, 1000));
    ReleaseMutex(mtx);
    line("pseudo_close_ok", CloseHandle(GetCurrentThread()) != 0);
    CloseHandle(t);
    CloseHandle(main_dup);
    CloseHandle(mtx);
}

/* stubtls.dll (tlsdll.c), loaded here, after the worker threads have ended: its static TLS from its own
   template in this thread and in a new one, and DllMain saw it too */
typedef unsigned (__cdecl *u_fn)(void);
static u_fn tls_dll_next;
static DWORD WINAPI tls_dll_worker(LPVOID arg) { (void)arg; return tls_dll_next(); }
static void tls_dll_test(void)
{
    HMODULE plain = LoadLibraryA("stubplain.dll");      /* (no static TLS: it asks for no thread calls) */
    HMODULE m = LoadLibraryA("stubtls.dll");
    tls_dll_next = (u_fn)GetProcAddress(m, "stubtls_next");
    u_fn seen = (u_fn)GetProcAddress(m, "stubtls_seen");
    if (!tls_dll_next || !seen) { line("dll_tls_loaded", 0); return; }
    line("dll_tls_main", tls_dll_next());
    line("dll_tls_main_again", tls_dll_next());
    HANDLE t = CreateThread(NULL, 0, tls_dll_worker, NULL, 0, NULL);
    DWORD code = 0;
    WaitForSingleObject(t, 10000);
    GetExitCodeThread(t, &code);
    CloseHandle(t);
    line("dll_tls_new_thread", code);
    line("dll_tls_dllmain_and_early_detach", seen());
    /* DisableThreadLibraryCalls: the DLL without static TLS gets no thread calls after it (0); the one
       with static TLS is refused (ERROR_MOD_NOT_FOUND, as Windows documents) and gets this thread's */
    u_fn plain_calls = (u_fn)GetProcAddress(plain, "stubplain_thread_calls");
    line("dll_thread_calls_disabled", plain_calls ? plain_calls() : 99);
    u_fn answer = (u_fn)GetProcAddress(m, "stubtls_disable_answer");
    line("dll_disable_thread_calls_static_tls", answer ? answer() : 99);
    u_fn thread_calls = (u_fn)GetProcAddress(m, "stubtls_thread_calls");
    line("dll_thread_calls_static_tls", thread_calls ? thread_calls() : 99);
    /* ... and DllMain(DLL_THREAD_DETACH) when that thread ended (the TLS callbacks alone before) */
    u_fn detach_calls = (u_fn)GetProcAddress(m, "stubtls_thread_detach_calls");
    line("dll_thread_detach_calls", detach_calls ? detach_calls() : 99);
}

static void link_test(void)
{
    line("port_import", StubExtValue());
    line("default_import", GetPriorityClass(GetCurrentProcess()));   /* a replaceable default (API_WEAK) */
    IPFP ipfp = (IPFP)GetProcAddress(GetModuleHandleA("kernel32.dll"), "IsProcessorFeaturePresent");
    line("getprocaddress_unimported", ipfp != NULL);
    line("unimported_call", ipfp ? ipfp(PF_MMX_INSTRUCTIONS_AVAILABLE) + 1 : 0);
    line("dialog_result", (unsigned)DialogBoxParamA(GetModuleHandleA(NULL), MAKEINTRESOURCEA(9), NULL, dlg_proc, 1000));
    line("dialog_seen", dlg_seen);
}

/* EXITPROCESS with other threads running (a busy one, one waiting for ever): Windows stops them first,
   then calls every loaded DLL's DllMain with DLL_PROCESS_DETACH, last loaded first. The DLLs report it in
   detach.txt (plaindll.c), which run.sh checks. With exit_cs_held.txt in the folder (run.sh) the busy
   thread owns the critical section that DLL's detach enters: the process ends there */
typedef void (__cdecl *watch3_fn)(volatile LONG *, volatile LONG *, CRITICAL_SECTION *);
typedef void (__cdecl *watch1_fn)(volatile LONG *);
static volatile LONG exit_busy_count, exit_tls_detached;
static CRITICAL_SECTION exit_cs;
static DWORD WINAPI exit_busy(LPVOID arg)
{
    if (arg)
        EnterCriticalSection(&exit_cs);
    for (;;) {
        InterlockedIncrement(&exit_busy_count);
        Sleep(1);
    }
}
static DWORD WINAPI exit_waiter(LPVOID arg) { WaitForSingleObject((HANDLE)arg, INFINITE); return 0; }
static DWORD WINAPI exit_last(LPVOID arg) { Sleep(30); return (DWORD)(UINT_PTR)arg; }
static void exit_test(int with_threads)
{
    watch3_fn plain = (watch3_fn)GetProcAddress(GetModuleHandleA("stubplain.dll"), "stubplain_watch");
    watch1_fn tls = (watch1_fn)GetProcAddress(GetModuleHandleA("stubtls.dll"), "stubtls_watch");
    if (!plain || !tls)
        return;
    InitializeCriticalSection(&exit_cs);
    plain(&exit_busy_count, &exit_tls_detached, &exit_cs);
    tls(&exit_tls_detached);
    if (!with_threads)
        return;
    int cs_held = GetFileAttributesA("exit_cs_held.txt") != INVALID_FILE_ATTRIBUTES;
    CreateThread(NULL, 0, exit_waiter, CreateEventA(NULL, TRUE, FALSE, NULL), 0, NULL);
    CreateThread(NULL, 0, exit_busy, (LPVOID)(INT_PTR)cs_held, 0, NULL);
    while (exit_busy_count < 3)
        Sleep(1);
}

void __stdcall start(void)
{
    /* the thread made during start-up (tls_cb) has ended before anything here, so the same threads are
       counted in every run (tls_callbacks_process_thread_detach) */
    WaitForSingleObject(startup_thread, 10000);
    CloseHandle(startup_thread);
    put("stub game\n");
    const char *cmd = GetCommandLineA();
    put("cmdline "); put(cmd); put("\n");
    line("module_is_image", GetModuleHandleA(NULL) == (HMODULE)0x400000);

    HANDLE heap = GetProcessHeap();
    unsigned *p = HeapAlloc(heap, HEAP_ZERO_MEMORY, 4096);
    unsigned sum = 0;
    for (int i = 0; i < 1024; i++) { p[i] = (unsigned)i * 3u; sum += p[i]; }
    line("heap_sum", sum);
    line("heap_free", HeapFree(heap, 0, p) != 0);

    unsigned char *v = VirtualAlloc(NULL, 1 << 20, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    line("virtualalloc_zeroed", v && v[0] == 0 && v[(1 << 20) - 1] == 0);
    VirtualFree(v, 0, MEM_RELEASE);

    done = CreateEventA(NULL, TRUE, FALSE, NULL);
    DWORD tid;
    HANDLE t = CreateThread(NULL, 0, worker, (LPVOID)5, 0, &tid);
    line("event_wait", WaitForSingleObject(done, 10000));
    WaitForSingleObject(t, 10000);
    DWORD code = 0;
    GetExitCodeThread(t, &code);
    line("thread_exit_code", code);
    line("counter", (unsigned)counter);
    tls_value += 1;
    line("tls_main", tls_value);
    line("tls_worker", worker_tls);
    line("tls_worker_from_callback", worker_tls7);
    line("tls_main_zeroed", tls_zeroed[7]);
    line("tls_callbacks_process_thread_detach", tls_attach[1] * 100 + tls_attach[2] * 10 + tls_attach[3]);
    CloseHandle(t);

    HKEY k;
    DWORD val = 0x1234, type = 0, size = sizeof val, back = 0;
    RegCreateKeyExA(HKEY_CURRENT_USER, "Software\\AntiStatic\\Stub", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
    RegSetValueExA(k, "Value", 0, REG_DWORD, (const BYTE *)&val, sizeof val);
    RegQueryValueExA(k, "Value", NULL, &type, (BYTE *)&back, &size);
    RegCloseKey(k);
    line("registry_back", back);

    DWORD t0 = GetTickCount();
    Sleep(20);
    line("tick_moves", GetTickCount() >= t0);
    LARGE_INTEGER f;
    line("qpc_freq_nonzero", QueryPerformanceFrequency(&f) && f.QuadPart != 0);

    put("maths "); put_hex(maths()); put("\n");
    put("mix "); put_hex(stub_mix(0x12345678u, 0xcafef00du)); put("\n");
    line("setjmp_imported", setjmp_test(0));
    line("setjmp_own", setjmp_test(1));
    line("eh_cxx_catch_resumes", eh_cxx());
    line("eh_seh4_except_resumes", eh_seh4());
    line("eh_cxx3_catch_resumes", eh_cxx3());
    line("eh_after_throw", eh_after_throw);
    sound_test();
    miles_test();
    link_test();
    console_ctrl_test();
    window_test();
    loader_lock_test();
    thread_test();
    tls_dll_test();

    /* the game's CD (port.h PORT_CD_LABEL): drive D:, its label, a file on it */
    line("cd_drive_type", GetDriveTypeA("D:\\"));
    char label[32] = {0};
    GetVolumeInformationA("D:\\", label, sizeof label, NULL, NULL, NULL, NULL, 0);
    put("cd_label "); put(label); put("\n");
    HANDLE cd = CreateFileA("D:\\disc.txt", GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    char buf[16] = {0};
    DWORD got = 0;
    ReadFile(cd, buf, 15, &got, NULL);
    CloseHandle(cd);
    put("cd_file "); put(buf); put("\n");
    line("cd_read_only", (GetFileAttributesA("D:\\disc.txt") & FILE_ATTRIBUTE_READONLY) != 0);

    HANDLE h = CreateFileA("result.txt", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD wrote = 0;
    WriteFile(h, out, (DWORD)outn, &wrote, NULL);
    CloseHandle(h);
    if (GetFileAttributesA("exit_by_thread.txt") != INVALID_FILE_ATTRIBUTES) {
        /* EXITTHREAD on the first thread (exit_by_thread.txt, run.sh): it ends alone, the process lives on
           while another thread runs, and that thread's end, the last, ends the process as ExitProcess
           with its code, DLL_PROCESS_DETACH included */
        exit_test(0);
        CreateThread(NULL, 0, exit_last, (LPVOID)(UINT_PTR)(wrote == (DWORD)outn ? 42 : 1), 0, NULL);
        ExitThread(5);
    }
    exit_test(1);
    ExitProcess(wrote == (DWORD)outn ? 42 : 1);
}

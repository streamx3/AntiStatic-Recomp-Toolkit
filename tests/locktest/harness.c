/* AntiStatic lock test harness: runs the translated lock_worker (locks.s) from four threads at once,
   each with its own CPU record and stack, on one shared page, then checks every word it updated; and
   lock_negcheck on 100,000 values, comparing a locked neg's flags with a plain neg's.

     harness IMAGE.bin WORKER NEGCHECK PASSES      (addresses in hex; run.py passes them)

   The stubs are what translated code links against, as in tests/selftest/harness.c. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "runtime.h"

#define IMAGE_AT 0x400000u
#define SHARED 0x10000000u
#define STACKS 0x20000000u
#define STACK_SIZE 0x10000u
#define SENTINEL 0x7efe0000u
#define NTHREADS 4

/* ------------------------------------------------------------------ what the generated code calls */
static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(3);
}
void fatal(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(3);
}
int capture_armed, dev_recording, api_via_thunk;
void capture_point(CPU *c, uint32_t fn) { (void)c; (void)fn; }
void capture_return(CPU *c, uint32_t fn) { (void)c; (void)fn; }
static void (*find(uint32_t a))(CPU *)
{
    for (int k = 0; k < func_count; k++)
        if (func_table[k].addr == a) return func_table[k].fn;
    return 0;
}
void ijump(CPU *c, uint32_t t);
void ijump(CPU *c, uint32_t t) { icall(c, t); }
void icall(CPU *c, uint32_t t) { void (*f)(CPU *) = find(t); if (!f) die("call through a pointer to %08x", t); f(c); }
void bad_ret(CPU *c, uint32_t site, uint32_t expected) { if (c->ret != SENTINEL) die("return at %08x (%08x)", site, expected); }
void bad_jump(CPU *c, uint32_t site, uint32_t t) { (void)c; die("jump at %08x to %08x", site, t); }
void nonlocal_jump(CPU *c, uint32_t site, uint32_t t) { (void)c; die("nonlocal jump at %08x to %08x", site, t); }
void unsupported(CPU *c, uint32_t site, const char *what) { (void)c; die("untranslated at %08x: %s", site, what); }
void trap_int3(CPU *c, uint32_t site) { (void)c; die("int3 at %08x", site); }
void div_fault(CPU *c, uint32_t site) { (void)c; die("divide fault at %08x", site); }
void fell_off(CPU *c, uint32_t site) { (void)c; die("fell off the end at %08x", site); }
void returned_from_noreturn(CPU *c, uint32_t site) { (void)c; die("noreturn returned at %08x", site); }
void missing_import(CPU *c, const char *dll, const char *name) { (void)c; die("import %s!%s", dll, name); }
uint64_t cpu_rdtsc(CPU *c) { (void)c; return 0; }
void rep_movs(CPU *c, int n, uint32_t src, uint32_t dst, uint32_t count) { (void)c; (void)n; (void)src; (void)dst; (void)count; die("rep movs"); }
void rep_stos(CPU *c, int n, uint32_t dst, uint32_t value, uint32_t count) { (void)c; (void)n; (void)dst; (void)value; (void)count; die("rep stos"); }
f80 fstep_add(f80 v) { return v; }
f80 fstep_lerp(f80 v) { return v; }
f80 fstep_pow(f80 v) { return v; }
int64_t fpu_ftol_dither(f80 v, uint32_t *n) { (void)n; return fpu_ftol(v); }
uint32_t fcount(uint32_t frames) { return frames; }
int framerate_tick_call(CPU *c, void (*orig)(CPU *), uint32_t fn) { (void)fn; orig(c); return 1; }
void eh_push(CPU *c, EHFrame *f, uint32_t esp, const uint32_t *at) { (void)c; (void)f; (void)esp; (void)at; }
void eh_pop(EHFrame *f) { (void)f; }
void eh_lost(CPU *c, EHFrame *f) { (void)c; (void)f; die("exception frame lost"); }

/* ------------------------------------------------------------------ the runs */
static void map(uint32_t at, uint32_t size)
{
    void *p = mmap((void *)(uintptr_t)at, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p != (void *)(uintptr_t)at) { perror("mmap"); exit(1); }
}

static void (*worker)(CPU *);
static uint32_t passes;
static pthread_barrier_t go;
static void *thread_main(void *arg)
{
    int k = (int)(intptr_t)arg;
    CPU *c = calloc(1, sizeof *c);
    fpu_new(c);
    c->esp = STACKS + (uint32_t)k * STACK_SIZE + STACK_SIZE - 16;
    W32(c->esp, SENTINEL);
    c->ret = SENTINEL;
    c->ecx = passes;
    pthread_barrier_wait(&go);          /* (all four start together) */
    worker(c);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 5) { fprintf(stderr, "usage: harness IMAGE.bin WORKER NEGCHECK PASSES\n"); return 1; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    map(IMAGE_AT, (uint32_t)((n + 0xfff) & ~0xfff));
    if (fread((void *)(uintptr_t)IMAGE_AT, 1, n, f) != (size_t)n) { perror("read"); return 1; }
    fclose(f);
    worker = find((uint32_t)strtoul(argv[2], 0, 16));
    void (*negcheck)(CPU *) = find((uint32_t)strtoul(argv[3], 0, 16));
    passes = (uint32_t)strtoul(argv[4], 0, 0) & ~1u;
    if (!worker || !negcheck) die("lock_worker / lock_negcheck not translated");
    map(SHARED, 0x1000);
    map(STACKS, NTHREADS * STACK_SIZE);
    int bad = 0;

    /* a locked neg's flags and result against a plain neg's, single thread */
    CPU *c = calloc(1, sizeof *c);
    fpu_new(c);
    uint32_t x = 0x12345678u, nbad = 0, nval = 100000;
    for (uint32_t k = 0; k < nval; k++) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        W32(SHARED + 0x200, k < 4 ? (uint32_t[]){0, 0x80000000u, 0x8000u, 0x80u}[k] : x);
        c->esp = STACKS + STACK_SIZE - 16; W32(c->esp, SENTINEL); c->ret = SENTINEL;
        negcheck(c);
        for (int j = 0; j < 3; j++)
            nbad += ((R32(SHARED + 0x220 + 8 * j) ^ R32(SHARED + 0x224 + 8 * j)) & 0x8d5u) != 0;
        nbad += R32(SHARED + 0x204) != R32(SHARED + 0x208);
    }
    printf("  lock neg against neg, %u values: %u differ %s\n", nval, nbad, nbad ? "WRONG" : "ok");
    bad += nbad != 0;
    memset((void *)(uintptr_t)SHARED, 0, 0x1000);

    /* four threads at once */
    W32(SHARED + 0x1c, 5);
    pthread_barrier_init(&go, 0, NTHREADS);
    pthread_t t[NTHREADS];
    for (int k = 0; k < NTHREADS; k++) pthread_create(&t[k], 0, thread_main, (void *)(intptr_t)k);
    for (int k = 0; k < NTHREADS; k++) pthread_join(t[k], 0);
    uint64_t N = (uint64_t)NTHREADS * passes;
    uint32_t cf1 = 0, cf2 = 0;
    for (int k = 0; k < NTHREADS; k++) { cf1 += R32(SHARED + 0x80 + 4 * k); cf2 += R32(SHARED + 0x90 + 4 * k); }
    struct { const char *what; uint32_t got, want; } chk[] = {
        {"lock add [c+100], 1                  ", R32(SHARED + 0x100), (uint32_t)N},
        {"lock inc [c+104]                     ", R32(SHARED + 0x104), (uint32_t)N},
        {"lock add [c+108], 3                  ", R32(SHARED + 0x108), (uint32_t)(3 * N)},
        {"lock dec [c+10c]                     ", R32(SHARED + 0x10c), (uint32_t)(0 - N)},
        {"lock sub [c+110], 2                  ", R32(SHARED + 0x110), (uint32_t)(0 - 2 * N)},
        {"lock inc word [c+114]                ", R16(SHARED + 0x114), (uint32_t)(N & 0xffff)},
        {"lock add byte [c+116], 1             ", R8(SHARED + 0x116), (uint32_t)(N & 0xff)},
        {"lock bts/btr own bit: wrong CFs      ", cf1, 0},
        {"lock bts/btr bit -0x2000: wrong CFs  ", cf2, 0},
        {"lock bts/btr [c+0] at the end        ", R32(SHARED + 0x00), 0},
        {"lock btc [c+4] at the end            ", R32(SHARED + 0x04), 0},
        {"lock or/and [c+8] at the end         ", R32(SHARED + 0x08), 0},
        {"lock xor [c+c] at the end            ", R32(SHARED + 0x0c), 0},
        {"lock adc [c+10], 0 after stc         ", R32(SHARED + 0x10), (uint32_t)N},
        {"lock sbb [c+14], -1 after clc        ", R32(SHARED + 0x14), (uint32_t)N},
        {"lock not [c+18] at the end           ", R32(SHARED + 0x18), 0},
        {"lock neg [c+1c] at the end           ", R32(SHARED + 0x1c), 5},
        {"lock bts/btr [c+400] at the end      ", R32(SHARED + 0x400), 0},
        {"lock inc byte [c+20+id], the dword   ", R32(SHARED + 0x20), (passes & 0xff) * 0x01010101u},
        {"lock add word [c+26] / sub byte [c+25]", R32(SHARED + 0x24),
         ((uint32_t)(N & 0xffff) << 16) | (((uint32_t)(0 - N) & 0xff) << 8)},
        {"thread ids taken (lock xadd)         ", R32(SHARED + 0x40), NTHREADS},
    };
    for (unsigned k = 0; k < sizeof chk / sizeof chk[0]; k++) {
        int ok = chk[k].got == chk[k].want;
        bad += !ok;
        printf("  %s %10u, want %10u %s\n", chk[k].what, chk[k].got, chk[k].want, ok ? "ok" : "WRONG");
    }
    printf("%s: %d threads x %u passes\n", bad ? "FAILED" : "ok", NTHREADS, passes);
    return bad ? 1 : 0;
}

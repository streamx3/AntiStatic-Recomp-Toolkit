/* Kernel objects: the handle table, threads, events, mutexes, critical sections and waits.
   Waits use one process-wide lock and condition variable: simple, and these objects are
   few and rarely contended. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "runtime.h"
#include "image.h"

extern void set_current_cpu(CPU *c);

static pthread_mutex_t klock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t kcond = PTHREAD_COND_INITIALIZER;
static void kick(void);

/* ------------------------------------------------------------------ handles */
#define MAXH 4096
#define HBASE 0x1000u
static struct { int type; void *obj; } htab[MAXH];

uint32_t handle_new(int type, void *obj)
{
    pthread_mutex_lock(&klock);
    for (int i = 1; i < MAXH; i++)
        if (htab[i].type == H_FREE) {
            htab[i].type = type;
            htab[i].obj = obj;
            pthread_mutex_unlock(&klock);
            return HBASE + 4u * i;
        }
    pthread_mutex_unlock(&klock);
    fatal("out of handles");
}

static int hindex(uint32_t h)
{
    if (h < HBASE || (h & 3))
        return -1;
    uint32_t i = (h - HBASE) / 4;
    return i < MAXH ? (int)i : -1;
}

void *handle_get(uint32_t h, int type)
{
    int i = hindex(h);
    if (i < 0 || htab[i].type != type)
        return NULL;
    return htab[i].obj;
}

int handle_type(uint32_t h)
{
    int i = hindex(h);
    return i < 0 ? H_FREE : htab[i].type;
}

void handle_close(uint32_t h)
{
    int i = hindex(h);
    if (i < 0)
        return;
    pthread_mutex_lock(&klock);
    htab[i].type = H_FREE;
    htab[i].obj = NULL;
    kick();                             /* (a waiter on it looks again: a closed handle counts as signalled) */
    pthread_mutex_unlock(&klock);
}

/* ------------------------------------------------------------------ waitable objects */
typedef struct { int manual, signalled; } Event;
typedef struct { CPU *owner; int count, abandoned; } Mutex;   /* abandoned: its owner ended holding it */
struct Thread {
    Thread *all_next;                   /* every guest thread (threads_stop_others), the main one too */
    pthread_t pt;
    CPU *cpu;
    uint32_t start, param, exit_code;
    int finished;
    int suspended;                      /* CREATE_SUSPENDED: waits for ResumeThread before starting */
    uint32_t (*host_start)(CPU *c, uint32_t param);   /* (a thread the runtime starts: host code, not start) */
    volatile int parked;                /* a process stop took it: it runs nothing any more (rt_stop_park) */
    volatile int blocked;               /* it waits on a condition variable (rt_cond_wait) */
};

/* PROCESS STOP (ExitProcess; runtime.h "process stop" has the rules for the rest of the runtime).
   rt_exiter is the thread that called ExitProcess and got the loader lock (main.c
   process_exit_detach); it sets rt_stopping and signals every other thread of the program
   (threads_stop_others, below the critical sections), then waits until each has confirmed. */
__thread int rt_depth;
__thread volatile int rt_stop_pending;
static __thread Thread *rt_self;        /* the calling thread's record (NULL: a host thread) */
static Thread *volatile rt_exiter;
static volatile int rt_stopping;
static Thread main_thread_rec;          /* the main thread's (also for its duplicated handle) */
static Thread *all_threads;

static int stop_wanted(Thread *t)
{
    return t && __atomic_load_n(&rt_stopping, __ATOMIC_SEQ_CST) && t != __atomic_load_n(&rt_exiter, __ATOMIC_SEQ_CST);
}

int rt_exit_phase(void)
{
    if (!__atomic_load_n(&rt_stopping, __ATOMIC_RELAXED))
        return 0;
    Thread *t = rt_self;
    return t && t == __atomic_load_n(&rt_exiter, __ATOMIC_SEQ_CST);
}

/* the calling thread stops for good (a store and pause(): safe in the signal's handler) */
void rt_stop_park(void)
{
    Thread *t = rt_self;
    if (t)
        __atomic_store_n(&t->parked, 1, __ATOMIC_SEQ_CST);
    for (;;)
#ifdef _WIN32
        sleep(1000);                    /* (a Windows host sends no stop signal: only threads that find the
                                           stop flag themselves come here) */
#else
        pause();
#endif
}

/* A wait on a condition variable. Each change of `blocked` here is followed by a look at the stop
   flag, and the stopping thread sets the flag before it looks at `blocked`, so one of the two always
   sees the other: a thread counted as stopped because it waits here finds the flag when it wakes,
   gives the mutex back and stops, having touched nothing; a thread that woke before the flag was set
   is no longer counted as waiting. */
int rt_cond_timedwait(pthread_cond_t *cv, pthread_mutex_t *m, const struct timespec *until)
{
    Thread *t = rt_self;
    if (!t)
        return until ? pthread_cond_timedwait(cv, m, until) : pthread_cond_wait(cv, m);
    __atomic_store_n(&t->blocked, 1, __ATOMIC_SEQ_CST);
    int r = 0;
    if (!stop_wanted(t))
        r = until ? pthread_cond_timedwait(cv, m, until) : pthread_cond_wait(cv, m);
    __atomic_store_n(&t->blocked, 0, __ATOMIC_SEQ_CST);
    if (stop_wanted(t)) {
        pthread_mutex_unlock(m);
        rt_stop_park();
    }
    return r;
}
int rt_cond_wait(pthread_cond_t *cv, pthread_mutex_t *m) { return rt_cond_timedwait(cv, m, NULL); }

/* a thread of the program begins on the calling host thread (thread_main: CreateThread's, a console
   control event's): it is in the runtime until it enters the program's code (guest_callv) */
static void thread_begins(Thread *t)
{
    rt_depth = 1;
    rt_self = t;
}

static int signalled_locked(uint32_t h, CPU *self)
{
    switch (handle_type(h)) {
    case H_EVENT: return ((Event *)handle_get(h, H_EVENT))->signalled;
    case H_MUTEX: { Mutex *m = handle_get(h, H_MUTEX); return !m->owner || m->owner == self; }
    case H_THREAD: return ((Thread *)handle_get(h, H_THREAD))->finished;
    case H_SEMAPHORE: { extern int semaphore_signalled_locked(uint32_t); return semaphore_signalled_locked(h); }
    default: return 1;
    }
}

static int acquire_locked(uint32_t h, CPU *self);

/* ------------------------------------------------------------------ test runs: one at a time */
/* In --test runs the game's threads (the main one and its file loader, 0x543a80) take turns
   instead of running at once, so every run interleaves them the same way: one holds the turn
   and runs until it waits for something that is not there, sleeps, finishes, or (the main
   thread) ends a frame; the turn then goes, in a fixed order, to the next thread that can run.
   Everything here is under klock. */
enum { P_RUN, P_WANT, P_SLEEP, P_BLOCK, P_DONE };
#define DET_MAX 32
static struct { CPU *cpu; int state, n, all, timed; uint32_t hs[64]; } parts[DET_MAX];
static int nparts, tok = -1;

static int det_me(CPU *self)
{
    for (int i = 0; i < nparts; i++)
        if (parts[i].cpu == self) return i;
#if defined(PORT_TEST_SCHEDULER) && PORT_TEST_SCHEDULER == 2
    /* (the C++ line's test scheduler) a finished thread's place is taken
       again: the turn order the ports of that line recorded their baselines with */
    for (int i = 0; i < nparts; i++)
        if (parts[i].state == P_DONE && i != tok) {
            memset(&parts[i], 0, sizeof parts[i]);
            parts[i].cpu = self;
            parts[i].state = P_RUN;
            return i;
        }
#endif
    if (nparts == DET_MAX) fatal("--test: more than %d threads", DET_MAX);
    parts[nparts].cpu = self;
    parts[nparts].state = P_RUN;
    if (tok < 0) tok = nparts;
    return nparts++;
}

static int det_satisfied(int i)
{
    int any = 0, all = 1;
    for (int k = 0; k < parts[i].n; k++) {
        int s = signalled_locked(parts[i].hs[k], parts[i].cpu);
        any |= s;
        all &= s;
    }
    return parts[i].all ? all : any;
}

static int det_runnable(int i, int yielding)
{
    Thread *t = parts[i].cpu->thread;
    if (t && t->suspended > 0) return 0;
    switch (parts[i].state) {
    case P_WANT: case P_SLEEP: return 1;
    case P_BLOCK: return det_satisfied(i) || (parts[i].timed && yielding);
    default: return 0;
    }
}

static void *det_watch(void *arg);
static volatile unsigned long det_turns;

/* the turn goes to the next thread after `from` that can run (itself last) */
static void det_schedule(int from, int yielding)
{
    static int watching;
    if (!watching) {
        watching = 1;
        pthread_t w;
        pthread_create(&w, NULL, det_watch, NULL);
    }
    det_turns++;
    tok = -1;
    for (int k = 1; k <= nparts; k++) {
        int i = (from + k) % nparts;
        if (det_runnable(i, yielding)) { tok = i; break; }
    }
    LOG(LOG_THREAD, "turn: %d -> %d (%s; states %d %d %d)", from, tok, yielding ? "yield" : "block",
        parts[0].state, nparts > 1 ? parts[1].state : -1, nparts > 2 ? parts[2].state : -1);
    kick();
}

/* a watchdog for test runs: the turn stuck for 5 s prints every thread's stack (Linux: by a signal
   to each thread; on Windows it says so only) */
#include <dirent.h>
#include <execinfo.h>
#include <signal.h>
#ifndef _WIN32
#include <sys/syscall.h>
#endif
#include <unistd.h>
static volatile unsigned long det_turns;
#ifndef _WIN32
static void det_stack(int sig)
{
    void *bt[24];
    int n = backtrace(bt, 24);
    char head[64];
    int k = snprintf(head, sizeof head, "--- thread %ld:\n", (long)syscall(SYS_gettid));
    if (write(2, head, k) < 0) {}
    backtrace_symbols_fd(bt, n, 2);
    (void)sig;
}
#endif
volatile int det_watch_quiet;           /* (set while a capture is written: capture.c) */
static void *det_watch(void *arg)
{
    unsigned long last = 0;
    int same = 0;
    for (;;) {
        sleep(1);
        if (det_turns != last || det_watch_quiet) { last = det_turns; same = 0; continue; }
        if (++same != 5) continue;
#ifdef _WIN32
        if (write(2, "--test: the turn is stuck\n", 26) < 0) {}
#else
        if (write(2, "--test: the turn is stuck; stacks:\n", 36) < 0) {}
        signal(SIGUSR2, det_stack);
        DIR *d = opendir("/proc/self/task");
        struct dirent *e;
        while (d && (e = readdir(d)))
            if (e->d_name[0] != '.') {
                syscall(SYS_tgkill, getpid(), atoi(e->d_name), SIGUSR2);
                usleep(50000);
            }
        if (d) closedir(d);
#endif
    }
    (void)arg;
    return NULL;
}

void devrec_others_begin(void), devrec_others_end(void);

static void det_wait_turn(int me)
{
    int others = tok != me && dev_recording;    /* (other threads' writes meanwhile: devrec.c) */
    if (others) devrec_others_begin();
    while (tok != me)
        rt_cond_wait(&kcond, &klock);
    parts[me].state = P_RUN;
    if (others) devrec_others_end();
}

/* a sleep, or the main thread's frame end: the others that can run take their turns first */
/* a forked check child (runtime/rewrite/fncheck.c, audit.c) has only the thread that forked: it
   never gives its turn away (no other thread could give it back) */
int fncheck_solo;
void det_yield(void)
{
    if (!deterministic || fncheck_solo) return;
    CPU *self = current_cpu();
    if (!self) return;
    pthread_mutex_lock(&klock);
    int me = det_me(self);
    parts[me].state = P_SLEEP;
    det_schedule(me, 1);
    det_wait_turn(me);
    pthread_mutex_unlock(&klock);
}

/* takes the object; 1 if it was a mutex its owner left behind (the wait says WAIT_ABANDONED, once) */
static int acquire_locked(uint32_t h, CPU *self)
{
    switch (handle_type(h)) {
    case H_EVENT: { Event *e = handle_get(h, H_EVENT); if (!e->manual) e->signalled = 0; break; }
    case H_MUTEX: {
        Mutex *m = handle_get(h, H_MUTEX);
        m->owner = self;
        m->count++;
        int was = m->abandoned;
        m->abandoned = 0;
        return was;
    }
    case H_SEMAPHORE: { extern void semaphore_take_locked(uint32_t); semaphore_take_locked(h); break; }
    default: break;
    }
    return 0;
}

/* a thread ending: the mutexes it still owns are let go, abandoned (as Windows does; before, every
   later waiter waited for good: SwARc 76e4a75) */
static void mutexes_abandon_locked(CPU *self)
{
    for (int i = 1; i < MAXH; i++)
        if (htab[i].type == H_MUTEX) {
            Mutex *m = htab[i].obj;
            if (m->owner == self) {
                LOG(LOG_THREAD, "thread %d ended holding a mutex: abandoned", self->thread_index);
                m->owner = NULL;
                m->count = 0;
                m->abandoned = 1;
            }
        }
}

static int det_check_locked(int n, const uint32_t *hs, int all, CPU *self)
{
    if (all) {
        for (int i = 0; i < n; i++)
            if (!signalled_locked(hs[i], self)) return -1;
        int ab = 0;
        for (int i = 0; i < n; i++) ab |= acquire_locked(hs[i], self);
        return ab ? 0x80 : 0;           /* (WAIT_ABANDONED_0) */
    }
    for (int i = 0; i < n; i++)
        if (signalled_locked(hs[i], self)) return acquire_locked(hs[i], self) ? 0x80 + i : i;
    return -1;
}

int wait_handles(int n, const uint32_t *hs, int all, uint32_t ms)
{
    CPU *self = current_cpu();
    /* a handle that is no handle (0, or one closed before the wait) fails the wait, as on
       Windows (WAIT_FAILED, ERROR_INVALID_HANDLE); one closed during the wait counts as
       signalled, Windows keeping the object alive for it (pcrecomp b114191) */
    for (int i = 0; i < n; i++)
        if (hs[i] == 0 || (hindex(hs[i]) >= 0 && handle_type(hs[i]) == H_FREE)) {
            extern void set_last_error(uint32_t e);
            set_last_error(6);
            LOG(LOG_THREAD, "wait on %x: not a handle", hs[i]);
            return (int)0xffffffffu;
        }
    if (deterministic && self) {
        pthread_mutex_lock(&klock);
        int me = det_me(self), r = det_check_locked(n, hs, all, self);
        while (r < 0 && ms != 0) {
            parts[me].state = P_BLOCK;
            parts[me].n = n > 64 ? 64 : n;
            memcpy(parts[me].hs, hs, 4 * (size_t)parts[me].n);
            parts[me].all = all;
            parts[me].timed = ms != 0xffffffffu;
            det_schedule(me, 0);
            det_wait_turn(me);
            r = det_check_locked(n, hs, all, self);
            if (r < 0 && ms != 0xffffffffu) {           /* given the turn at a frame end: time out */
#if defined(PORT_TEST_SCHEDULER) && PORT_TEST_SCHEDULER == 2
                /* ... and if the main thread waits without a timeout for what only time brings
                   (LIXS: a DirectSound stream's notification, while its sound thread ticks in
                   10 ms waits), the time this wait gave up after passes, as it would in real time
                   [verified: a lixs --test run frozen at 2.92 s; penguins had it too] */
                extern void vclock_advance(double ms);
                if (me != 0 && parts[0].state == P_BLOCK && !parts[0].timed && !det_satisfied(0))
                    vclock_advance(ms > 50 ? 50.0 : (double)ms);
#endif
                break;
            }
        }
        pthread_mutex_unlock(&klock);
        return r < 0 ? 0x102 : r;
    }
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    if (ms != 0xffffffffu) {
        until.tv_sec += ms / 1000;
        until.tv_nsec += (long)(ms % 1000) * 1000000L;
        if (until.tv_nsec >= 1000000000L) { until.tv_sec++; until.tv_nsec -= 1000000000L; }
    }
    pthread_mutex_lock(&klock);
    for (;;) {
        if (all) {
            int ok = 1;
            for (int i = 0; i < n; i++)
                ok &= signalled_locked(hs[i], self);
            if (ok) {
                int ab = 0;
                for (int i = 0; i < n; i++)
                    ab |= acquire_locked(hs[i], self);
                pthread_mutex_unlock(&klock);
                return ab ? 0x80 : 0;
            }
        } else {
            for (int i = 0; i < n; i++)
                if (signalled_locked(hs[i], self)) {
                    int ab = acquire_locked(hs[i], self);
                    pthread_mutex_unlock(&klock);
                    return ab ? 0x80 + i : i;
                }
        }
        if (ms == 0) break;
        int r = ms == 0xffffffffu ? rt_cond_wait(&kcond, &klock)
                                  : rt_cond_timedwait(&kcond, &klock, &until);
        if (r == ETIMEDOUT) break;
    }
    pthread_mutex_unlock(&klock);
    return 0x102;                         /* WAIT_TIMEOUT */
}

int wait_handle(uint32_t h, uint32_t ms) { return wait_handles(1, &h, 0, ms); }

static void kick(void) { pthread_cond_broadcast(&kcond); }

/* an event for the runtime (WSACreateEvent) */
uint32_t event_create(int manual, int initial)
{
    Event *e = calloc(1, sizeof *e);
    e->manual = manual;
    e->signalled = initial;
    return handle_new(H_EVENT, e);
}

API(KERNEL32, CreateEventA, 4)
{
    uint32_t h = event_create(ARG(1) != 0, ARG(2) != 0);
    LOG(LOG_THREAD, "CreateEventA(manual=%d, initial=%d, %s) -> %x", ARG(1) != 0, ARG(2) != 0,
        ARG(3) ? gstr(ARG(3)) : "unnamed", h);
    set_last_error(0);
    return h;
}

/* events are not named: one by name is never there */
API(KERNEL32, OpenEventW, 3)
{
    char b[256];
    LOG(LOG_THREAD, "OpenEventW(\"%s\") -> not found", gwstr(ARG(2), b, sizeof b));
    set_last_error(2);
    return 0;
}

/* PulseEvent: releases the waiting threads and leaves the event reset. An auto-reset event
   acts as SetEvent (the one released waiter resets it; with none waiting it stays set, which
   Windows would not do [guess: harmless]); a manual-reset one is set, the waiters woken, and
   reset once they had a moment to run. */
API(KERNEL32, PulseEvent, 1)
{
    pthread_mutex_lock(&klock);
    Event *e = handle_get(ARG(0), H_EVENT);
    if (e) {
        e->signalled = 1;
        kick();
    }
    pthread_mutex_unlock(&klock);
    if (e && e->manual) {
        sched_yield();
        pthread_mutex_lock(&klock);
        e->signalled = 0;
        pthread_mutex_unlock(&klock);
    }
    return e != NULL;
}

API(KERNEL32, SetEvent, 1)
{
    pthread_mutex_lock(&klock);
    Event *e = handle_get(ARG(0), H_EVENT);
    if (e) {
        e->signalled = 1;
        kick();
    }
    pthread_mutex_unlock(&klock);
    LOG(LOG_THREAD, "SetEvent(%x)", ARG(0));
    return e != NULL;
}

static uint32_t create_mutex(int owned, const char *name)
{
    Mutex *m = calloc(1, sizeof *m);
    if (owned) {
        m->owner = current_cpu();
        m->count = 1;
    }
    uint32_t h = handle_new(H_MUTEX, m);
    LOG(LOG_THREAD, "CreateMutex(owned=%d, %s) -> %x", owned, name ? name : "unnamed", h);
    set_last_error(0);                   /* the game treats any error here as "already running" */
    return h;
}

API(KERNEL32, CreateMutexA, 3) { return create_mutex(ARG(1) != 0, gstr(ARG(2))); }
API(KERNEL32, CreateMutexW, 3)
{
    char b[256];
    return create_mutex(ARG(1) != 0, ARG(2) ? gwstr(ARG(2), b, sizeof b) : NULL);
}

API(KERNEL32, ReleaseMutex, 1)
{
    pthread_mutex_lock(&klock);
    Mutex *m = handle_get(ARG(0), H_MUTEX);
    int ok = m && m->owner == current_cpu();
    if (ok && --m->count == 0) {
        m->owner = NULL;
        kick();
    }
    pthread_mutex_unlock(&klock);
    return ok;
}

API(KERNEL32, WaitForSingleObject, 2)
{
    LOG(LOG_THREAD, "WaitForSingleObject(%x, %d)", ARG(0), (int)ARG(1));
    int r = wait_handle(ARG(0), ARG(1));
    LOG(LOG_THREAD, "WaitForSingleObject(%x) -> %x", ARG(0), r);
    return r;
}

API(KERNEL32, WaitForMultipleObjects, 4)
{
    uint32_t n = ARG(0), hs[64];
    if (n > 64) n = 64;
    for (uint32_t i = 0; i < n; i++)
        hs[i] = R32(ARG(1) + 4 * i);
    LOG(LOG_THREAD, "WaitForMultipleObjects(%u, all=%d, %d)", n, ARG(2) != 0, (int)ARG(3));
    return wait_handles(n, hs, ARG(2) != 0, ARG(3));
}

/* ------------------------------------------------------------------ threads */
/* how many threads of the program other than `me` have not ended (klock held) */
static int threads_alive_locked(Thread *me)
{
    int n = 0;
    for (Thread *th = all_threads; th; th = th->all_next)
        if (th != me && !th->finished)
            n++;
    return n;
}

/* A THREAD ENDS BY ITSELF: it called ExitThread, or its start routine returned (Windows' thread start
   then calls ExitThread with the return value). The first thread is a thread like the others here.
   What Windows documents for ExitThread: the entry point of every DLL is called with
   DLL_THREAD_DETACH, the thread's object becomes signalled with the exit code, and "if the thread is
   the last thread in the process when this function is called, the thread's process is also
   terminated"; a process ends when its last thread does, not when its first does.
   - Not the last thread: DLL_THREAD_DETACH (tls_thread_end), its mutexes abandoned, its stack, TEB
     and TLS given to the next thread, the handle signalled; the caller then ends the host thread.
   - The last thread: ExitProcess(code) in its place, i.e. DLL_PROCESS_DETACH and no thread call, the
     process's exit code the thread's. (That kernel32's ExitThread calls ExitProcess for the last
     thread is from the ReactOS and Wine sources as remembered, not verified on Windows; documented
     is only that the process ends.)
   - The other threads ended while this one made its detach calls (each saw the other alive): the
     process ends here with this thread's code and no further DLL call, as the kernel ends a process
     whose last thread has gone. */
static void thread_ends(CPU *self, Thread *t, uint32_t code)
{
    extern void process_exit_detach(CPU *c, int code) __attribute__((noreturn));
    extern void cpu_release(CPU *c);
    pthread_mutex_lock(&klock);
    int others = threads_alive_locked(t);
    pthread_mutex_unlock(&klock);
    if (!others) {
        LOG(LOG_ALWAYS, "thread %d ended as the last thread of the process (exit code %u): ExitProcess in its place",
            self->thread_index, code);
        process_exit_detach(self, (int)code);
    }
    if (t == &main_thread_rec)
        LOG(LOG_ALWAYS, "ExitThread(%u) on the first thread: it ends alone, the process goes on with %d other thread(s)",
            code, others);
    tls_thread_end(self);               /* DLL_THREAD_DETACH: TLS callbacks and DllMain (tls.c) */
    pthread_mutex_lock(&klock);
    mutexes_abandon_locked(self);
    cpu_release(self);                  /* (its stack, TEB, TLS for the next thread: before the others' turn,
                                           so which thread gets them doesn't depend on timing) */
    t->exit_code = code;
    t->finished = 1;
    if (deterministic) {
        int me = det_me(self);
        parts[me].state = P_DONE;
        det_schedule(me, 1);
    }
    kick();
    others = threads_alive_locked(t);
    pthread_mutex_unlock(&klock);
    if (!others && !__atomic_load_n(&rt_stopping, __ATOMIC_SEQ_CST))
        game_exit((int)code);
}

static void *thread_main(void *arg)
{
    Thread *t = arg;
    thread_begins(t);
    pthread_mutex_lock(&klock);
    if (stop_wanted(t)) {               /* (made while the process was stopping: it never runs, as a thread
                                           made during ExitProcess never gets past the loader lock on Windows) */
        pthread_mutex_unlock(&klock);
        rt_stop_park();
    }
    while (t->suspended > 0)
        rt_cond_wait(&kcond, &klock);
    if (deterministic)
        det_wait_turn(det_me(t->cpu));
    pthread_mutex_unlock(&klock);
    set_current_cpu(t->cpu);
    fpu_activate(t->cpu);
    dlls_thread_notify(t->cpu, 2);      /* DLL_THREAD_ATTACH (the translated C runtimes' per-thread data) */
    LOG(LOG_THREAD, "thread %d starts at %08x(%08x)", t->cpu->thread_index, t->start, t->param);
    uint32_t r = t->host_start ? t->host_start(t->cpu, t->param) : guest_call(t->cpu, t->start, 1, t->param);
    thread_ends(t->cpu, t, r);
    LOG(LOG_THREAD, "thread %d returned %u", t->cpu->thread_index, r);
    return NULL;
}

/* A console control event (CTRL_C_EVENT 0, CTRL_BREAK_EVENT 1, CTRL_CLOSE_EVENT 2): as Windows, a new
   thread of the program (its CtrlRoutine) runs the handlers (kernel32x.c console_ctrl_dispatch). If none
   handles it, or for CTRL_CLOSE_EVENT (the process ends after its handlers either way), the default
   handler: ExitProcess(STATUS_CONTROL_C_EXIT). It is an ordinary thread of the program otherwise: its
   DLL_THREAD_ATTACH calls, and in --test its turns. */
static uint32_t ctrl_routine(CPU *c, uint32_t ev)
{
    extern int console_ctrl_dispatch(CPU *c, uint32_t ev);
    int handled = console_ctrl_dispatch(c, ev);
    LOG(LOG_ALWAYS, "console control event %u %s", ev, handled ? "handled by the program" :
        "not handled: the default handler, ExitProcess(0xc000013a)");
    if (!handled || ev == 2) {
        extern void process_exit_detach(CPU *c, int code) __attribute__((noreturn));
        process_exit_detach(c, (int)0xc000013au);   /* (ExitProcess: main.c) */
    }
    return 0;
}
/* A new thread of the program: listed and started under klock, so a process stop either finds it
   in the list with its pthread_t set, or it finds the stop when it starts (thread_main). */
static void thread_start_locked(Thread *t, void *(*fn)(void *))
{
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 8 << 20);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);   /* (nothing joins it: given back when it ends) */
    if (pthread_create(&t->pt, &at, fn, t) != 0) {
        LOG(LOG_ALWAYS, "a thread could not be started: %s", strerror(errno));
        t->finished = 1;                /* (no thread: nothing to stop) */
    } else {
        t->all_next = all_threads;
        all_threads = t;
    }
    pthread_attr_destroy(&at);
}

/* Called by a port (its SIGINT, on a host thread) or by GenerateConsoleCtrlEvent. Once a process stop
   has begun the event is dropped: nothing of the program's state is touched from here after that (the
   check, the new thread's stack and TEB, and its listing are all under klock, which the stop takes to
   begin). */
void console_ctrl_event(uint32_t ev)
{
    Thread *t = calloc(1, sizeof *t);
    pthread_mutex_lock(&klock);
    if (__atomic_load_n(&rt_stopping, __ATOMIC_SEQ_CST)) {
        pthread_mutex_unlock(&klock);
        free(t);
        LOG(LOG_ALWAYS, "console control event %u dropped: the process is exiting", ev);
        return;
    }
    t->cpu = cpu_new(STACK_RESERVE);
    t->cpu->thread = t;
    t->host_start = ctrl_routine;
    t->param = ev;
    if (deterministic && current_cpu()) {   /* (from a thread of the program: it takes turns, as CreateThread's) */
        det_me(current_cpu());
        parts[det_me(t->cpu)].state = P_WANT;
    }
    thread_start_locked(t, thread_main);
    pthread_mutex_unlock(&klock);
    handle_new(H_THREAD, t);
    LOG(LOG_THREAD, "console control event %u: thread %d", ev, t->cpu->thread_index);
}

API(KERNEL32, CreateThread, 6)
{
    Thread *t = calloc(1, sizeof *t);
    /* the stack: the program's own reserve (its PE header), or the size asked when that is a
       reservation (STACK_SIZE_PARAM_IS_A_RESERVATION) or more than the reserve, as Windows */
    uint32_t stack = (ARG(4) & 0x10000) && ARG(1) ? ARG(1) : ARG(1) > STACK_RESERVE ? ARG(1) : STACK_RESERVE;
    t->cpu = cpu_new(stack);
    t->cpu->thread = t;
    t->start = ARG(2);
    t->param = ARG(3);
    if (ARG(4) & 4)
        t->suspended = 1;               /* CREATE_SUSPENDED */
    if (deterministic) {                /* (it takes turns: det_yield) */
        pthread_mutex_lock(&klock);
        det_me(current_cpu());
        parts[det_me(t->cpu)].state = P_WANT;
        pthread_mutex_unlock(&klock);
    }
    uint32_t h = handle_new(H_THREAD, t);
    if (ARG(5))
        W32(ARG(5), R32(t->cpu->fs_base + 0x24));
    LOG(LOG_THREAD, "CreateThread(start=%08x, param=%08x, stack=%x) -> %x (thread %d)",
        t->start, t->param, ARG(1), h, t->cpu->thread_index);
    pthread_mutex_lock(&klock);
    thread_start_locked(t, thread_main);
    pthread_mutex_unlock(&klock);
    return h;
}

API(KERNEL32, ExitThread, 1)
{
    CPU *self = current_cpu();
    Thread *t = self->thread;
    LOG(LOG_THREAD, "ExitThread(%u) on thread %d", ARG(0), self->thread_index);
    if (!t && self == main_cpu)
        t = &main_thread_rec;           /* (the first thread: it ends alone, the process lives on while
                                           other threads run: thread_ends) */
    if (!t)
        game_exit((int)ARG(0));
    thread_ends(self, t, ARG(0));
    pthread_exit(NULL);
}

API(KERNEL32, SetThreadPriority, 2)
{
    LOG(LOG_THREAD, "SetThreadPriority(%x, %d)", ARG(0), (int)ARG(1));
    return 1;
}

API(KERNEL32, Sleep, 1)
{
    uint32_t ms = ARG(0);
    if (deterministic) {                /* (time is the virtual clock's: a turn for the others) */
#if defined(PORT_TEST_SCHEDULER) && PORT_TEST_SCHEDULER == 2
        extern void vclock_sleep(double ms);
        vclock_sleep(ms);               /* (the C++ line: the main thread's sleep moves the clock) */
#elif defined(PORT_TEST_SLEEP_MOVES_CLOCK)
        /* the main thread's Sleep(ms) moves the virtual clock by ms, Sleep(0) not at all (Hard
           Truck 2 times its clock against timeGetTime over a Sleep(2000) at start-up, 0x6035f0:
           with the clock standing still its game time was NaN) */
        extern void vclock_advance(double ms);
        if (current_cpu() == main_cpu && ms != 0xffffffffu)
            vclock_advance(ms);
#endif
        det_yield();
        return 0;
    }
    if (ms == 0) {
        /* a thread that does nothing but poll with Sleep(0) ran flat out, as it did on Windows
           (which gave it every idle cycle): from the fourth Sleep(0) in a row, each under 2 ms
           after the last, it sleeps a millisecond instead (pcrecomp, Theme Park World's pointer
           thread). <PORT_ENV>_SLEEP0=yield keeps every Sleep(0) a yield. */
        static int yield_only = -1;
        static __thread uint64_t last_us;
        static __thread unsigned run;
        if (yield_only < 0) {
            const char *e = port_getenv("SLEEP0");
            yield_only = e && !strcmp(e, "yield");
        }
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        uint64_t us = (uint64_t)now.tv_sec * 1000000u + (uint64_t)now.tv_nsec / 1000u;
        run = us - last_us < 2000 ? run + 1 : 0;
        last_us = us;
        if (run < 4 || yield_only) {
            sched_yield();
            return 0;
        }
        ms = 1;
    }
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    int d = rt_unlocked_begin();        /* (no lock held: a process stop takes the thread in its sleep) */
    while (nanosleep(&ts, &ts) && errno == EINTR) {}
    rt_unlocked_end(d);
    return 0;
}

API(KERNEL32, InterlockedExchange, 2)
{
    return __atomic_exchange_n((uint32_t *)gptr(ARG(0)), ARG(1), __ATOMIC_SEQ_CST);
}

/* (destination, exchange, comparand): the value before */
API(KERNEL32, InterlockedCompareExchange, 3)
{
    uint32_t expected = ARG(2);
    __atomic_compare_exchange_n((uint32_t *)gptr(ARG(0)), &expected, ARG(1), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}

API(KERNEL32, InterlockedExchangeAdd, 2)
{
    return __atomic_fetch_add((uint32_t *)gptr(ARG(0)), ARG(1), __ATOMIC_SEQ_CST);
}

/* ------------------------------------------------------------------ critical sections
   The program's CRITICAL_SECTION (24 bytes) keeps an index into our table at +0x10 and a
   marker at +0x14. */
#define CS_MAGIC 0x43534e4cu
#define MAXCS 1024
static pthread_mutex_t cs_tab[MAXCS];
static int ncs;

static pthread_mutex_t *cs_get(uint32_t cs)
{
    if (R32(cs + 0x14) != CS_MAGIC)
        fatal("critical section %08x used before InitializeCriticalSection", cs);
    return &cs_tab[R32(cs + 0x10)];
}

API(KERNEL32, InitializeCriticalSection, 1)
{
    uint32_t cs = ARG(0);
    pthread_mutex_lock(&klock);
    if (ncs >= MAXCS)
        fatal("too many critical sections");
    int i = ncs++;
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&cs_tab[i], &a);
    pthread_mutexattr_destroy(&a);
    pthread_mutex_unlock(&klock);
    memset(gptr(cs), 0, 24);
    W32(cs + 4, 0xffffffffu);            /* LockCount */
    W32(cs + 0x10, i);
    W32(cs + 0x14, CS_MAGIC);
    return 0;
}

/* (the spin count makes no difference here) */
API(KERNEL32, InitializeCriticalSectionAndSpinCount, 2)
{
    w_KERNEL32_InitializeCriticalSection_body(c);
    return 1;
}

API(KERNEL32, DeleteCriticalSection, 1)
{
    W32(ARG(0) + 0x14, 0);
    return 0;
}

API(KERNEL32, EnterCriticalSection, 1)
{
    pthread_mutex_t *m = cs_get(ARG(0));
    if (rt_exit_phase()) {
        /* PROCESS EXIT: the other threads are stopped, as Windows' ExitProcess terminated them wherever
           they were, so a critical section that is not free now is owned by a stopped thread (or by
           one stopped in the middle of taking it) and never will be. Windows since Vista ends the
           process at once when the exiting thread would wait for one (XP, and Wine, let it in
           instead): so here, with one log line (main.c) [verified: stub game, run.sh's
           exit_cs_held run; guess: the Vista rule and that XP and Wine let it in are as remembered
           from articles and the Wine sources, not checked on Windows]. Before the --test path
           below, which would wait for its turn for ever. */
        if (pthread_mutex_trylock(m) != 0) {
            extern void process_exit_abandoned(uint32_t cs) __attribute__((noreturn));
            process_exit_abandoned(ARG(0));
        }
        return 0;
    }
    if (deterministic) {                /* held by a thread waiting its turn: let it run */
        while (pthread_mutex_trylock(m) != 0)
            det_yield();
        return 0;
    }
    /* (a critical section is the program's lock, not the runtime's: a thread stopped by a process stop
       while it waits for one, or owning one, is as Windows leaves a terminated thread) */
    int d = rt_unlocked_begin();
    pthread_mutex_lock(m);
    rt_unlocked_end(d);
    return 0;
}

API(KERNEL32, TryEnterCriticalSection, 1)
{
    return pthread_mutex_trylock(cs_get(ARG(0))) == 0;
}

API(KERNEL32, LeaveCriticalSection, 1)
{
    pthread_mutex_unlock(cs_get(ARG(0)));
    return 0;
}

/* THE STOP. Every thread of the program but the caller stops for good, as Windows' ExitProcess
   terminates the process's other threads before DLL_PROCESS_DETACH (NtTerminateProcess(NULL)).
   The caller holds the loader lock (so no thread is inside a DllMain or TLS callback, as on Windows,
   whose ExitProcess takes the loader lock first).
   1. Under klock the stop flag is set and each other thread is sent STOP_SIGNAL. Its handler stops a
      thread that runs translated code at once; a thread inside the runtime stops when it leaves it or
      reaches a place where it holds no host lock (runtime.h); a thread waiting on a condition variable
      counts as stopped (rt_cond_wait).
   2. The caller waits until every other thread has confirmed (parked, waiting, or ended by itself),
      at most STOP_WAIT_MS; what is still missing then is logged by the caller (main.c) and the exit
      goes on (such a thread is inside a long host call, e.g. a name lookup, and stops when it leaves).
   3. The stopped threads then look as terminated threads do on Windows: their handles are signalled,
      their exit code is the process's (NtTerminateProcess gives each thread that status), and the
      mutexes they owned are abandoned (the next wait gets WAIT_ABANDONED).
   Returns how many threads were asked to stop; *missing = how many had not confirmed in time;
   *ms = how long the confirmations took. */
#define STOP_WAIT_MS 2000
#ifndef _WIN32
#define STOP_SIGNAL (SIGRTMIN + 7)
#endif
static void stop_signal(int sig)
{
    (void)sig;
    Thread *t = rt_self;
    if (!t || t == __atomic_load_n(&rt_exiter, __ATOMIC_SEQ_CST))
        return;                         /* (a host thread, or one not yet begun: thread_main sees the flag) */
    if (rt_depth > 0) {
        rt_stop_pending = 1;            /* (inside the runtime: at its next lock-free place) */
        return;
    }
    rt_stop_park();
}

/* ExitProcess (main.c process_exit_detach): 1 on the thread that is exiting the process already (a
   DllMain calling ExitProcess during DLL_PROCESS_DETACH) */
int threads_exit_reentered(void)
{
    Thread *t = rt_self;
    return t && t == __atomic_load_n(&rt_exiter, __ATOMIC_SEQ_CST);
}
/* ... the calling thread holds the loader lock: it is the exiting thread from now on. (A thread that
   calls ExitProcess while another is exiting waits for the loader lock, as on Windows, and the stop
   takes it there.) */
void threads_exit_claim(void)
{
    static Thread host_thread_rec;      /* (ExitProcess from a host thread: none does) */
    Thread *me = rt_self;
    if (!me) {
        me = &host_thread_rec;
        me->pt = pthread_self();
    }
    __atomic_store_n(&rt_exiter, me, __ATOMIC_SEQ_CST);
}
/* ... for its watchdog: 0 if a thread other than `pt` became the exiting one (`pt` was stopped) */
int threads_exit_by(pthread_t pt)
{
    Thread *e = __atomic_load_n(&rt_exiter, __ATOMIC_SEQ_CST);
    return !e || pthread_equal(e->pt, pt);
}

int threads_stop_others(uint32_t code, int *missing, double *ms)
{
    Thread *me = __atomic_load_n(&rt_exiter, __ATOMIC_SEQ_CST);
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int n = 0, left = 0;
    pthread_mutex_lock(&klock);
    __atomic_store_n(&rt_stopping, 1, __ATOMIC_SEQ_CST);
    for (Thread *th = all_threads; th; th = th->all_next)
        if (th != me && !th->finished && !th->parked) {
#ifndef _WIN32
            pthread_kill(th->pt, STOP_SIGNAL);
#endif
            n++;
        }
    pthread_mutex_unlock(&klock);
    for (;;) {
        left = 0;
        pthread_mutex_lock(&klock);
        for (Thread *th = all_threads; th; th = th->all_next)
            if (th != me && !th->finished && !__atomic_load_n(&th->parked, __ATOMIC_SEQ_CST) &&
                !__atomic_load_n(&th->blocked, __ATOMIC_SEQ_CST))
                left++;
        pthread_mutex_unlock(&klock);
        clock_gettime(CLOCK_MONOTONIC, &t);
        *ms = (t.tv_sec - t0.tv_sec) * 1000.0 + (t.tv_nsec - t0.tv_nsec) / 1e6;
        if (!left || *ms >= STOP_WAIT_MS)
            break;
        struct timespec nap = {0, 50000};
        nanosleep(&nap, NULL);
    }
    pthread_mutex_lock(&klock);
    for (Thread *th = all_threads; th; th = th->all_next)
        if (th != me && !th->finished) {
            th->finished = 1;
            th->exit_code = code;
            CPU *cpu = th == &main_thread_rec ? main_cpu : th->cpu;
            if (cpu)
                mutexes_abandon_locked(cpu);
            if (deterministic && cpu)   /* (--test: it takes no more turns, or a sleep in a DllMain of the
                                           detach could hand the turn to it and wait for ever) */
                for (int i = 0; i < nparts; i++)
                    if (parts[i].cpu == cpu)
                        parts[i].state = P_DONE;
        }
    kick();
    pthread_mutex_unlock(&klock);
    *missing = left;
    return n;
}

void sync_init(void)
{
    /* the main thread: a thread of the program like the others (its record has no CPU until its
       handle is duplicated; main_cpu is its CPU) */
    main_thread_rec.pt = pthread_self();
    pthread_mutex_lock(&klock);
    main_thread_rec.all_next = all_threads;
    all_threads = &main_thread_rec;
    pthread_mutex_unlock(&klock);
    thread_begins(&main_thread_rec);
#ifndef _WIN32
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = stop_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(STOP_SIGNAL, &sa, NULL);
#endif
}

/* In a forked child (the register audit's, fncheck's): the critical sections the forking thread
   held still name its kernel thread id as their owner, and the child's thread has another, so
   re-entering one (std::_Lockit taken again inside the audited call) failed for ever. They are
   given to the child's thread, as held by it. (glibc's recursive mutex keeps the owner's tid;
   elsewhere this does nothing.) */
void sync_fork_child(int old_tid)
{
#if defined(__linux__) && defined(__GLIBC__)
    int now = (int)gettid();
    for (int i = 0; i < ncs; i++)
        if (cs_tab[i].__data.__owner == old_tid)
            cs_tab[i].__data.__owner = now;
#else
    (void)old_tid;
#endif
}

/* ------------------------------------------------------------------ more objects (LA Rush) */
typedef struct { int count, max; } Semaphore;

int event_reset(uint32_t h)
{
    pthread_mutex_lock(&klock);
    Event *e = handle_get(h, H_EVENT);
    if (e)
        e->signalled = 0;
    pthread_mutex_unlock(&klock);
    return e != NULL;
}

API(KERNEL32, ResetEvent, 1) { return event_reset(ARG(0)); }

API(KERNEL32, CreateSemaphoreA, 4)
{
    Semaphore *s = calloc(1, sizeof *s);
    s->count = (int)ARG(1);
    s->max = (int)ARG(2);
    uint32_t h = handle_new(H_SEMAPHORE, s);
    LOG(LOG_THREAD, "CreateSemaphoreA(%d, %d) -> %x", s->count, s->max, h);
    return h;
}

API(KERNEL32, ReleaseSemaphore, 3)
{
    pthread_mutex_lock(&klock);
    Semaphore *s = handle_get(ARG(0), H_SEMAPHORE);
    int ok = s && s->count + (int)ARG(1) <= s->max;
    if (ok) {
        if (ARG(2)) W32(ARG(2), (uint32_t)s->count);
        s->count += (int)ARG(1);
        kick();
    }
    pthread_mutex_unlock(&klock);
    if (!ok) set_last_error(298);       /* ERROR_TOO_MANY_POSTS */
    return ok;
}

int semaphore_signalled_locked(uint32_t h) { Semaphore *s = handle_get(h, H_SEMAPHORE); return s && s->count > 0; }
void semaphore_take_locked(uint32_t h) { Semaphore *s = handle_get(h, H_SEMAPHORE); if (s) s->count--; }

/* A new handle to the same object, as Windows (SwARc 76e4a75): closing the original leaves the
   duplicate working. GetCurrentThread()'s 0xfffffffe becomes a real handle to the calling thread
   (it meant "the caller" to whichever thread used it later: a watchdog waiting on the main thread
   saw it signalled at once); the main thread gets a record of its own, signalled when that thread ends
   (ExitThread on it: thread_ends). Files
   and finds keep their one handle (their objects go when it is closed). DUPLICATE_CLOSE_SOURCE (1)
   closes the source. */
API(KERNEL32, DuplicateHandle, 7)
{
    uint32_t h = ARG(1), nh = h;
    int type = handle_type(h);
    if (h == 0xfffffffeu) {
        CPU *self = current_cpu();
        Thread *t = self ? self->thread : NULL;
        if (!t) {
            main_thread_rec.cpu = self;
            t = &main_thread_rec;
        }
        nh = handle_new(H_THREAD, t);
    } else if (type == H_EVENT || type == H_MUTEX || type == H_THREAD || type == H_SEMAPHORE || type == H_MISC) {
        nh = handle_new(type, handle_get(h, type));
        if (ARG(6) & 1)
            handle_close(h);
    }
    LOG(LOG_THREAD, "DuplicateHandle(%x) -> %x", h, nh);
    if (ARG(3)) W32(ARG(3), nh);
    return 1;
}

API(KERNEL32, SuspendThread, 1) { LOG(LOG_ALWAYS, "SuspendThread(%x) ignored", ARG(0)); return 0; }

/* only a thread created suspended can be resumed (suspending a running one is not done) */
API(KERNEL32, ResumeThread, 1)
{
    pthread_mutex_lock(&klock);
    Thread *t = handle_get(ARG(0), H_THREAD);
    uint32_t prev = t ? (uint32_t)t->suspended : 0xffffffffu;
    if (t && t->suspended > 0) {
        t->suspended--;
        kick();
    }
    pthread_mutex_unlock(&klock);
    return prev;
}
API(KERNEL32, GetExitCodeThread, 2)
{
    pthread_mutex_lock(&klock);
    Thread *t = handle_get(ARG(0), H_THREAD);
    if (t && ARG(1)) W32(ARG(1), t->finished ? t->exit_code : 259);       /* STILL_ACTIVE */
    pthread_mutex_unlock(&klock);
    if (!t && ARG(0) == 0xfffffffeu) { if (ARG(1)) W32(ARG(1), 259); return 1; }   /* the calling thread */
    if (!t) set_last_error(6);
    return t != NULL;
}

/* a host thread cannot be stopped from outside: refused, the thread runs on */
API(KERNEL32, TerminateThread, 2)
{
    LOG(LOG_ALWAYS, "TerminateThread(%x, %u) refused", ARG(0), ARG(1));
    set_last_error(5);
    return 0;
}

API(KERNEL32, GetCurrentThread, 0) { return 0xfffffffeu; }
API(KERNEL32, GetCurrentThreadId, 0) { return current_thread_id(); }
API(KERNEL32, GetCurrentProcessId, 0) { return 0x7d0u; }

uint32_t current_thread_id(void)
{
    CPU *c = current_cpu();
    return c ? R32(c->fs_base + 0x24) : 0x100u;
}

API(KERNEL32, InterlockedIncrement, 1)
{
    return __atomic_add_fetch((uint32_t *)gptr(ARG(0)), 1u, __ATOMIC_SEQ_CST);
}

API(KERNEL32, InterlockedDecrement, 1)
{
    return __atomic_sub_fetch((uint32_t *)gptr(ARG(0)), 1u, __ATOMIC_SEQ_CST);
}

/* ------------------------------------------------------------------ thread-local storage
   The slots live in the thread's TEB (TlsSlots at +0xe10), as on Windows. */
static uint8_t tls_used[64];

API(KERNEL32, TlsAlloc, 0)
{
    pthread_mutex_lock(&klock);
    for (int i = 0; i < 64; i++)
        if (!tls_used[i]) {
            tls_used[i] = 1;
            pthread_mutex_unlock(&klock);
            return (uint32_t)i;
        }
    pthread_mutex_unlock(&klock);
    return 0xffffffffu;
}

static void tls_clear_slot(CPU *t, void *arg)
{
    if (t->fs_base)
        W32(t->fs_base + 0xe10 + 4 * *(uint32_t *)arg, 0);
}

/* the slot is cleared in every thread, as Windows does, so an index handed out again starts at 0 in
   each (it kept the last owner's pointers); an index not allocated fails (SwARc 76e4a75) */
API(KERNEL32, TlsFree, 1)
{
    uint32_t i = ARG(0);
    pthread_mutex_lock(&klock);
    int ok = i < 64 && tls_used[i];
    if (ok) tls_used[i] = 0;
    pthread_mutex_unlock(&klock);
    if (!ok) { set_last_error(87); return 0; }
    extern int cpu_each(void (*fn)(CPU *c, void *arg), void *arg);
    cpu_each(tls_clear_slot, &i);
    return 1;
}

API(KERNEL32, TlsGetValue, 1)
{
    if (ARG(0) >= 64) { set_last_error(87); return 0; }
    set_last_error(0);
    return R32(c->fs_base + 0xe10 + 4 * ARG(0));
}

API(KERNEL32, TlsSetValue, 2)
{
    if (ARG(0) >= 64) { set_last_error(87); return 0; }
    W32(c->fs_base + 0xe10 + 4 * ARG(0), ARG(1));
    return 1;
}

/* SetEvent for the runtime (DirectSound's position notifications) */
int event_set(uint32_t h)
{
    pthread_mutex_lock(&klock);
    Event *e = handle_get(h, H_EVENT);
    if (e) {
        e->signalled = 1;
        if (deterministic && tok < 0 && nparts)  /* (everyone was waiting) */
            det_schedule(nparts - 1, 0);
        kick();
    }
    pthread_mutex_unlock(&klock);
    return e != NULL;
}

/* ------------------------------------------------------------------ gathered from the other ports (AntiStatic) */
/* (from etm-native) */
/* ------------------------------------------------------------------ completion routines (APCs)
   ReadFileEx completes at once (files.c) and queues its completion routine for the calling
   thread; Windows runs it at that thread's next alertable wait, and so do we. Only the thread
   itself queues (nothing calls QueueUserAPC), so an alertable wait with nothing queued is an
   ordinary wait. */
typedef struct Apc { struct Apc *next; uint32_t tid, fn, a, b, c; } Apc;
static Apc *apcs;
static pthread_mutex_t apc_lock = PTHREAD_MUTEX_INITIALIZER;

void apc_queue(uint32_t fn, uint32_t a, uint32_t b, uint32_t c)
{
    Apc *q = calloc(1, sizeof *q);
    q->tid = current_thread_id();
    q->fn = fn; q->a = a; q->b = b; q->c = c;
    pthread_mutex_lock(&apc_lock);
    Apc **pp = &apcs;
    while (*pp)
        pp = &(*pp)->next;
    *pp = q;
    pthread_mutex_unlock(&apc_lock);
}

/* run this thread's queued routines (stdcall, three arguments); the number run */
static int apc_run(CPU *c)
{
    uint32_t tid = current_thread_id();
    int n = 0;
    for (;;) {
        pthread_mutex_lock(&apc_lock);
        Apc **pp = &apcs, *q = NULL;
        for (; *pp; pp = &(*pp)->next)
            if ((*pp)->tid == tid) {
                q = *pp;
                *pp = q->next;
                break;
            }
        pthread_mutex_unlock(&apc_lock);
        if (!q)
            return n;
        guest_call(c, q->fn, 3, q->a, q->b, q->c);
        free(q);
        n++;
    }
}

/* (handle, ms, alertable): WAIT_IO_COMPLETION (0xc0) once queued routines ran */
API(KERNEL32, WaitForSingleObjectEx, 3)
{
    if (ARG(2) && apc_run(c))
        return 0xc0;
    return wait_handle(ARG(0), ARG(1));
}

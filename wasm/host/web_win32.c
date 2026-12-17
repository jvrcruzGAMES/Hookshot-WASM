/* Emscripten Win32 OS shim: threads, fibers, events, semaphores, condition variables,
   WaitOnAddress, guest memory helpers, and soft write-watch tracking. */
#define _GNU_SOURCE
#include <windows.h>
#include "a64.h"
#include "../host/hos.h"
#include <emscripten.h>
#include <emscripten/threading.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

/* ---- error state ---- */
static _Thread_local DWORD last_error;
DWORD GetLastError(void) { return last_error; }
void SetLastError(DWORD e) { last_error = e; }

/* ---- handle dispatch ---- */
enum {
    H_THREAD = 0x57480001,
    H_EVENT,
    H_SEMA,
    H_TIMER,
    H_FILE
};

typedef struct {
    int type;
} WObj;

int web_fs_is_handle(HANDLE h);
BOOL web_fs_close_handle(HANDLE h);

static int is_obj(HANDLE h, int type) {
    return h && h != INVALID_HANDLE_VALUE && (uintptr_t)h > 0x10000 && ((const WObj *)h)->type == type;
}

static struct timespec abs_after_ms(DWORD ms) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    return ts;
}

/* ---- critical sections & condition variables ---- */
void InitializeCriticalSection(CRITICAL_SECTION *cs) {
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(cs, &attr);
    pthread_mutexattr_destroy(&attr);
}

void WakeConditionVariable(CONDITION_VARIABLE *cv) {
    __atomic_add_fetch(&cv->seq, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&cv->waiters, __ATOMIC_SEQ_CST)) {
        emscripten_futex_wake((volatile void *)&cv->seq, 1);
    }
}

void WakeAllConditionVariable(CONDITION_VARIABLE *cv) {
    __atomic_add_fetch(&cv->seq, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&cv->waiters, __ATOMIC_SEQ_CST)) {
        emscripten_futex_wake((volatile void *)&cv->seq, 0x7fffffff);
    }
}

static BOOL cv_wait_impl(CONDITION_VARIABLE *cv, DWORD ms, void (*unlock)(void *),
                         void (*relock)(void *, ULONG), void *lock_ptr, ULONG flags) {
    const uint32_t seq = __atomic_load_n(&cv->seq, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&cv->waiters, 1, __ATOMIC_SEQ_CST);
    unlock(lock_ptr);
    const double timeout_ms = (ms == INFINITE) ? INFINITY : (double)ms;
    const int rc = emscripten_futex_wait((volatile void *)&cv->seq, seq, timeout_ms);
    __atomic_sub_fetch(&cv->waiters, 1, __ATOMIC_SEQ_CST);
    relock(lock_ptr, flags);
    if (rc == -ETIMEDOUT) {
        last_error = ERROR_TIMEOUT;
        return FALSE;
    }
    return TRUE;
}

static void srw_unlock_cb(void *l) { pthread_rwlock_unlock((pthread_rwlock_t *)l); }
static void srw_relock_cb(void *l, ULONG flags) {
    if (flags & CONDITION_VARIABLE_LOCKMODE_SHARED) pthread_rwlock_rdlock((pthread_rwlock_t *)l);
    else pthread_rwlock_wrlock((pthread_rwlock_t *)l);
}
static void cs_unlock_cb(void *l) { pthread_mutex_unlock((pthread_mutex_t *)l); }
static void cs_relock_cb(void *l, ULONG flags) { (void)flags; pthread_mutex_lock((pthread_mutex_t *)l); }

BOOL SleepConditionVariableSRW(CONDITION_VARIABLE *cv, SRWLOCK *l, DWORD ms, ULONG flags) {
    return cv_wait_impl(cv, ms, srw_unlock_cb, srw_relock_cb, l, flags);
}

BOOL SleepConditionVariableCS(CONDITION_VARIABLE *cv, CRITICAL_SECTION *cs, DWORD ms) {
    return cv_wait_impl(cv, ms, cs_unlock_cb, cs_relock_cb, cs, 0);
}

/* ---- WaitOnAddress / WakeByAddress ---- */
#define WOA_BUCKETS 128
typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
} WoaBucket;
static WoaBucket woa_buckets[WOA_BUCKETS];
static pthread_once_t woa_once = PTHREAD_ONCE_INIT;

static void woa_init(void) {
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    for (int i = 0; i < WOA_BUCKETS; i++) {
        pthread_mutex_init(&woa_buckets[i].mu, NULL);
        pthread_cond_init(&woa_buckets[i].cv, &ca);
    }
    pthread_condattr_destroy(&ca);
}

static WoaBucket *woa_bucket(const void *addr) {
    pthread_once(&woa_once, woa_init);
    uintptr_t v = (uintptr_t)addr;
    return &woa_buckets[((v >> 2) ^ (v >> 9)) & (WOA_BUCKETS - 1)];
}

static int woa_equal(volatile void *addr, void *compare, SIZE_T size) {
    switch (size) {
    case 1: return __atomic_load_n((volatile uint8_t *)addr, __ATOMIC_SEQ_CST) == *(uint8_t *)compare;
    case 2: return __atomic_load_n((volatile uint16_t *)addr, __ATOMIC_SEQ_CST) == *(uint16_t *)compare;
    case 4: return __atomic_load_n((volatile uint32_t *)addr, __ATOMIC_SEQ_CST) == *(uint32_t *)compare;
    case 8: return __atomic_load_n((volatile uint64_t *)addr, __ATOMIC_SEQ_CST) == *(uint64_t *)compare;
    default: return 0;
    }
}

BOOL WaitOnAddress(volatile void *addr, void *compare, SIZE_T size, DWORD ms) {
    if (!woa_equal(addr, compare, size)) return TRUE;
    WoaBucket *b = woa_bucket(addr);
    struct timespec until = abs_after_ms(ms);
    pthread_mutex_lock(&b->mu);
    BOOL ok = TRUE;
    while (woa_equal(addr, compare, size)) {
        if (ms == INFINITE) {
            pthread_cond_wait(&b->cv, &b->mu);
        } else if (pthread_cond_timedwait(&b->cv, &b->mu, &until) == ETIMEDOUT) {
            if (woa_equal(addr, compare, size)) {
                last_error = ERROR_TIMEOUT;
                ok = FALSE;
            }
            break;
        }
    }
    pthread_mutex_unlock(&b->mu);
    return ok;
}

void WakeByAddressSingle(void *addr) {
    WoaBucket *b = woa_bucket(addr);
    pthread_mutex_lock(&b->mu);
    pthread_cond_broadcast(&b->cv);
    pthread_mutex_unlock(&b->mu);
}

void WakeByAddressAll(void *addr) {
    WakeByAddressSingle(addr);
}

/* ---- time ---- */
void Sleep(DWORD ms) {
    if (ms == 0) {
        sched_yield();
        return;
    }
    struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

void GetSystemTimeAsFileTime(FILETIME *ft) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    uint64_t ticks = ((uint64_t)tv.tv_sec + 11644473600ULL) * 10000000ULL + (uint64_t)tv.tv_usec * 10ULL;
    ft->dwLowDateTime = (DWORD)(ticks & 0xFFFFFFFFu);
    ft->dwHighDateTime = (DWORD)(ticks >> 32);
}

/* ---- threads, events, semaphores, timers ---- */
typedef struct {
    int type;
    pthread_t pt;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    DWORD tid;
    DWORD exit_code;
    int done;
    int refs;
    int suspended;
    LPTHREAD_START_ROUTINE fn;
    void *arg;
    char name[64];
} WThread;

typedef struct {
    int type;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int manual;
    int signaled;
    int refs;
} WEvent;

typedef struct {
    int type;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    LONG count;
    LONG max_count;
    int refs;
} WSema;

typedef struct {
    int type;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int64_t due_ns;
    int armed;
    int refs;
} WTimer;

static volatile LONG next_tid = 100;
static _Thread_local DWORD self_tid = 0;
static _Thread_local WThread *self_thread = NULL;

static int64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void init_cond_mono(pthread_mutex_t *mu, pthread_cond_t *cv) {
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(cv, &ca);
    pthread_condattr_destroy(&ca);
    pthread_mutex_init(mu, NULL);
}

static void *thread_trampoline(void *p) {
    WThread *t = (WThread *)p;
    self_tid = t->tid;
    self_thread = t;
    pthread_mutex_lock(&t->mu);
    while (t->suspended) pthread_cond_wait(&t->cv, &t->mu);
    pthread_mutex_unlock(&t->mu);

    DWORD rc = t->fn(t->arg);

    pthread_mutex_lock(&t->mu);
    t->exit_code = rc;
    t->done = 1;
    pthread_cond_broadcast(&t->cv);
    const int release = (--t->refs == 0);
    pthread_mutex_unlock(&t->mu);
    if (release) {
        pthread_cond_destroy(&t->cv);
        pthread_mutex_destroy(&t->mu);
        free(t);
    }
    return NULL;
}

HANDLE CreateThread(void *attr, SIZE_T stack, LPTHREAD_START_ROUTINE fn, void *arg, DWORD flags, DWORD *id) {
    (void)attr;
    WThread *t = (WThread *)calloc(1, sizeof *t);
    if (!t) return NULL;
    t->type = H_THREAD;
    t->tid = (DWORD)InterlockedIncrement(&next_tid);
    t->refs = 2; /* caller + thread */
    t->suspended = (flags & CREATE_SUSPENDED) != 0;
    t->fn = fn;
    t->arg = arg;
    init_cond_mono(&t->mu, &t->cv);

    pthread_attr_t pa;
    pthread_attr_init(&pa);
    pthread_attr_setdetachstate(&pa, PTHREAD_CREATE_DETACHED);
    size_t want_stack = stack ? stack : (2u << 20);
    if (want_stack > (8u << 20)) want_stack = (8u << 20);
    if (want_stack < (512u << 10)) want_stack = (512u << 10);
    pthread_attr_setstacksize(&pa, want_stack);

    const int rc = pthread_create(&t->pt, &pa, thread_trampoline, t);
    pthread_attr_destroy(&pa);
    if (rc != 0) {
        pthread_cond_destroy(&t->cv);
        pthread_mutex_destroy(&t->mu);
        free(t);
        last_error = ERROR_NOT_ENOUGH_MEMORY;
        return NULL;
    }
    if (id) *id = t->tid;
    return (HANDLE)t;
}

void web_thread_named(HANDLE h, const char *name) {
    if (!is_obj(h, H_THREAD) || !name) return;
    WThread *t = (WThread *)h;
    snprintf(t->name, sizeof t->name, "%s", name);
}

HANDLE GetCurrentThread(void) {
    if (!self_thread) {
        WThread *t = (WThread *)calloc(1, sizeof *t);
        t->type = H_THREAD;
        t->pt = pthread_self();
        t->tid = self_tid ? self_tid : (self_tid = (DWORD)InterlockedIncrement(&next_tid));
        t->refs = 1;
        init_cond_mono(&t->mu, &t->cv);
        self_thread = t;
    }
    return (HANDLE)self_thread;
}

DWORD GetCurrentThreadId(void) {
    if (!self_tid) self_tid = (DWORD)InterlockedIncrement(&next_tid);
    return self_tid;
}

DWORD GetThreadId(HANDLE h) { return is_obj(h, H_THREAD) ? ((WThread *)h)->tid : 0; }
DWORD GetProcessId(HANDLE p) { (void)p; return 1; }
HANDLE OpenThread(DWORD access, BOOL inherit, DWORD id) { (void)access, (void)inherit, (void)id; return NULL; }

BOOL DuplicateHandle(HANDLE sp, HANDLE src, HANDLE tp, HANDLE *out, DWORD access, BOOL inherit, DWORD options) {
    (void)sp, (void)tp, (void)access, (void)inherit, (void)options;
    if (!out) return FALSE;
    if (is_obj(src, H_THREAD)) {
        WThread *t = (WThread *)src;
        pthread_mutex_lock(&t->mu);
        t->refs++;
        pthread_mutex_unlock(&t->mu);
        *out = src;
        return TRUE;
    }
    *out = NULL;
    return FALSE;
}

BOOL SetThreadPriority(HANDLE t, int p) { (void)t, (void)p; return TRUE; }
int GetThreadPriority(HANDLE t) { (void)t; return THREAD_PRIORITY_NORMAL; }
DWORD_PTR SetThreadAffinityMask(HANDLE t, DWORD_PTR mask) { (void)t, (void)mask; return 1; }
BOOL GetProcessAffinityMask(HANDLE p, DWORD_PTR *proc, DWORD_PTR *sys) {
    (void)p;
    if (proc) *proc = 0xF;
    if (sys) *sys = 0xF;
    return TRUE;
}
HRESULT SetThreadDescription(HANDLE t, PCWSTR name) { (void)t, (void)name; return S_OK; }
HRESULT GetThreadDescription(HANDLE t, PWSTR *name) { (void)t; if (name) *name = NULL; return E_FAIL; }
BOOL GetThreadTimes(HANDLE t, FILETIME *c, FILETIME *e, FILETIME *k, FILETIME *u) {
    (void)t;
    if (c) memset(c, 0, sizeof *c);
    if (e) memset(e, 0, sizeof *e);
    if (k) memset(k, 0, sizeof *k);
    if (u) memset(u, 0, sizeof *u);
    return TRUE;
}
DWORD SuspendThread(HANDLE t) { (void)t; return (DWORD)-1; }
DWORD ResumeThread(HANDLE h) {
    if (!is_obj(h, H_THREAD)) return (DWORD)-1;
    WThread *t = (WThread *)h;
    pthread_mutex_lock(&t->mu);
    const int was = t->suspended;
    if (was) {
        t->suspended = 0;
        pthread_cond_broadcast(&t->cv);
    }
    pthread_mutex_unlock(&t->mu);
    return (DWORD)(was ? 1 : 0);
}
BOOL GetExitCodeThread(HANDLE h, DWORD *code) {
    if (!is_obj(h, H_THREAD) || !code) return FALSE;
    WThread *t = (WThread *)h;
    pthread_mutex_lock(&t->mu);
    *code = t->done ? t->exit_code : STILL_ACTIVE;
    pthread_mutex_unlock(&t->mu);
    return TRUE;
}
void ExitThread(DWORD code) {
    if (self_thread) {
        pthread_mutex_lock(&self_thread->mu);
        self_thread->exit_code = code;
        self_thread->done = 1;
        pthread_cond_broadcast(&self_thread->cv);
        pthread_mutex_unlock(&self_thread->mu);
    }
    pthread_exit(NULL);
}
void ExitProcess(UINT code) { exit((int)code); }
BOOL TerminateProcess(HANDLE p, UINT code) { (void)p; exit((int)code); return TRUE; }

HANDLE CreateEventA(void *attr, BOOL manual, BOOL initial, LPCSTR name) {
    (void)attr, (void)name;
    WEvent *e = (WEvent *)calloc(1, sizeof *e);
    if (!e) return NULL;
    e->type = H_EVENT;
    e->manual = manual ? 1 : 0;
    e->signaled = initial ? 1 : 0;
    e->refs = 1;
    init_cond_mono(&e->mu, &e->cv);
    return (HANDLE)e;
}

HANDLE CreateEventW(void *attr, BOOL manual, BOOL initial, LPCWSTR name) {
    (void)name;
    return CreateEventA(attr, manual, initial, NULL);
}

BOOL SetEvent(HANDLE h) {
    if (!is_obj(h, H_EVENT)) return FALSE;
    WEvent *e = (WEvent *)h;
    pthread_mutex_lock(&e->mu);
    e->signaled = 1;
    if (e->manual) pthread_cond_broadcast(&e->cv);
    else pthread_cond_signal(&e->cv);
    pthread_mutex_unlock(&e->mu);
    return TRUE;
}

BOOL ResetEvent(HANDLE h) {
    if (!is_obj(h, H_EVENT)) return FALSE;
    WEvent *e = (WEvent *)h;
    pthread_mutex_lock(&e->mu);
    e->signaled = 0;
    pthread_mutex_unlock(&e->mu);
    return TRUE;
}

HANDLE CreateSemaphoreA(void *attr, LONG initial, LONG max, LPCSTR name) {
    (void)attr, (void)name;
    WSema *s = (WSema *)calloc(1, sizeof *s);
    if (!s) return NULL;
    s->type = H_SEMA;
    s->count = initial;
    s->max_count = max;
    s->refs = 1;
    init_cond_mono(&s->mu, &s->cv);
    return (HANDLE)s;
}

BOOL ReleaseSemaphore(HANDLE h, LONG n, LONG *prev) {
    if (!is_obj(h, H_SEMA) || n <= 0) return FALSE;
    WSema *s = (WSema *)h;
    pthread_mutex_lock(&s->mu);
    if (prev) *prev = s->count;
    if (s->count + n > s->max_count) {
        pthread_mutex_unlock(&s->mu);
        return FALSE;
    }
    s->count += n;
    for (LONG i = 0; i < n; i++) pthread_cond_signal(&s->cv);
    pthread_mutex_unlock(&s->mu);
    return TRUE;
}

HANDLE CreateWaitableTimerExW(void *attr, LPCWSTR name, DWORD flags, DWORD access) {
    (void)attr, (void)name, (void)flags, (void)access;
    WTimer *t = (WTimer *)calloc(1, sizeof *t);
    if (!t) return NULL;
    t->type = H_TIMER;
    t->refs = 1;
    init_cond_mono(&t->mu, &t->cv);
    return (HANDLE)t;
}

BOOL SetWaitableTimerEx(HANDLE h, const LARGE_INTEGER *due, LONG period, void *fn, void *arg, void *ctx, ULONG delay) {
    (void)period, (void)fn, (void)arg, (void)ctx, (void)delay;
    if (!is_obj(h, H_TIMER) || !due) return FALSE;
    WTimer *t = (WTimer *)h;
    const int64_t rel_ns = due->QuadPart < 0 ? (-due->QuadPart) * 100LL : 0;
    pthread_mutex_lock(&t->mu);
    t->due_ns = mono_ns() + rel_ns;
    t->armed = 1;
    pthread_cond_broadcast(&t->cv);
    pthread_mutex_unlock(&t->mu);
    return TRUE;
}

BOOL SetWaitableTimer(HANDLE h, const LARGE_INTEGER *due, LONG period, void *fn, void *arg, BOOL resume) {
    (void)resume;
    return SetWaitableTimerEx(h, due, period, fn, arg, NULL, 0);
}

DWORD WaitForSingleObject(HANDLE h, DWORD ms) {
    if (is_obj(h, H_EVENT)) {
        WEvent *e = (WEvent *)h;
        struct timespec until = abs_after_ms(ms);
        pthread_mutex_lock(&e->mu);
        DWORD res = WAIT_OBJECT_0;
        while (!e->signaled) {
            if (ms == INFINITE) pthread_cond_wait(&e->cv, &e->mu);
            else if (pthread_cond_timedwait(&e->cv, &e->mu, &until) == ETIMEDOUT) {
                if (!e->signaled) res = WAIT_TIMEOUT;
                break;
            }
        }
        if (res == WAIT_OBJECT_0 && !e->manual) e->signaled = 0;
        pthread_mutex_unlock(&e->mu);
        return res;
    }
    if (is_obj(h, H_SEMA)) {
        WSema *s = (WSema *)h;
        struct timespec until = abs_after_ms(ms);
        pthread_mutex_lock(&s->mu);
        DWORD res = WAIT_OBJECT_0;
        while (s->count <= 0) {
            if (ms == INFINITE) pthread_cond_wait(&s->cv, &s->mu);
            else if (pthread_cond_timedwait(&s->cv, &s->mu, &until) == ETIMEDOUT) {
                if (s->count <= 0) res = WAIT_TIMEOUT;
                break;
            }
        }
        if (res == WAIT_OBJECT_0) s->count--;
        pthread_mutex_unlock(&s->mu);
        return res;
    }
    if (is_obj(h, H_THREAD)) {
        WThread *t = (WThread *)h;
        struct timespec until = abs_after_ms(ms);
        pthread_mutex_lock(&t->mu);
        DWORD res = WAIT_OBJECT_0;
        while (!t->done) {
            if (ms == INFINITE) pthread_cond_wait(&t->cv, &t->mu);
            else if (pthread_cond_timedwait(&t->cv, &t->mu, &until) == ETIMEDOUT) {
                if (!t->done) res = WAIT_TIMEOUT;
                break;
            }
        }
        pthread_mutex_unlock(&t->mu);
        return res;
    }
    if (is_obj(h, H_TIMER)) {
        WTimer *t = (WTimer *)h;
        pthread_mutex_lock(&t->mu);
        const int64_t now = mono_ns();
        const int64_t wait_ns = t->armed && t->due_ns > now ? t->due_ns - now : 0;
        if (wait_ns > 0) {
            struct timespec until;
            clock_gettime(CLOCK_MONOTONIC, &until);
            until.tv_sec += (time_t)(wait_ns / 1000000000LL);
            until.tv_nsec += (long)(wait_ns % 1000000000LL);
            if (until.tv_nsec >= 1000000000L) {
                until.tv_sec++;
                until.tv_nsec -= 1000000000L;
            }
            pthread_cond_timedwait(&t->cv, &t->mu, &until);
        }
        t->armed = 0;
        pthread_mutex_unlock(&t->mu);
        return WAIT_OBJECT_0;
    }
    return WAIT_FAILED;
}

DWORD WaitForMultipleObjects(DWORD n, const HANDLE *hs, BOOL all, DWORD ms) {
    if (!n || !hs) return WAIT_FAILED;
    if (all) {
        const int64_t deadline = ms == INFINITE ? INT64_MAX : mono_ns() + (int64_t)ms * 1000000LL;
        for (DWORD i = 0; i < n; i++) {
            const int64_t rem = ms == INFINITE ? INFINITE : (deadline > mono_ns() ? (deadline - mono_ns()) / 1000000LL : 0);
            const DWORD r = WaitForSingleObject(hs[i], (DWORD)rem);
            if (r != WAIT_OBJECT_0) return r;
        }
        return WAIT_OBJECT_0;
    }
    const int64_t deadline = ms == INFINITE ? INT64_MAX : mono_ns() + (int64_t)ms * 1000000LL;
    for (;;) {
        for (DWORD i = 0; i < n; i++) {
            if (WaitForSingleObject(hs[i], 0) == WAIT_OBJECT_0) return WAIT_OBJECT_0 + i;
        }
        if (ms == 0 || mono_ns() >= deadline) return WAIT_TIMEOUT;
        Sleep(1);
    }
}

BOOL CloseHandle(HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE) return FALSE;
    if (web_fs_is_handle(h)) return web_fs_close_handle(h);
    if (is_obj(h, H_EVENT)) {
        WEvent *e = (WEvent *)h;
        pthread_cond_destroy(&e->cv);
        pthread_mutex_destroy(&e->mu);
        free(e);
        return TRUE;
    }
    if (is_obj(h, H_SEMA)) {
        WSema *s = (WSema *)h;
        pthread_cond_destroy(&s->cv);
        pthread_mutex_destroy(&s->mu);
        free(s);
        return TRUE;
    }
    if (is_obj(h, H_TIMER)) {
        WTimer *t = (WTimer *)h;
        pthread_cond_destroy(&t->cv);
        pthread_mutex_destroy(&t->mu);
        free(t);
        return TRUE;
    }
    if (is_obj(h, H_THREAD)) {
        WThread *t = (WThread *)h;
        pthread_mutex_lock(&t->mu);
        const int release = (--t->refs == 0);
        pthread_mutex_unlock(&t->mu);
        if (release) {
            pthread_cond_destroy(&t->cv);
            pthread_mutex_destroy(&t->mu);
            free(t);
        }
        return TRUE;
    }
    return FALSE;
}

void *LocalFree(void *p) { free(p); return NULL; }

/* ---- pthread-backed Win32 fibers ---- */
typedef struct WFib {
    int is_thread_fiber;
    LPFIBER_START_ROUTINE fn;
    void *param;
    pthread_t pt;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int run;
    int dead;
    struct WFib *caller;
} WFib;

static _Thread_local WFib *cur_fiber = NULL;

static void *fiber_thread_main(void *p) {
    WFib *f = (WFib *)p;
    pthread_mutex_lock(&f->mu);
    while (!f->run && !f->dead) pthread_cond_wait(&f->cv, &f->mu);
    pthread_mutex_unlock(&f->mu);
    if (!f->dead && f->fn) {
        cur_fiber = f;
        f->fn(f->param);
    }
    pthread_mutex_lock(&f->mu);
    f->dead = 1;
    WFib *back = f->caller;
    if (back) {
        pthread_mutex_lock(&back->mu);
        back->run = 1;
        pthread_cond_signal(&back->cv);
        pthread_mutex_unlock(&back->mu);
    }
    pthread_mutex_unlock(&f->mu);
    return NULL;
}

void *ConvertThreadToFiberEx(void *param, DWORD flags) {
    (void)flags;
    if (cur_fiber) return cur_fiber;
    WFib *f = (WFib *)calloc(1, sizeof *f);
    f->is_thread_fiber = 1;
    f->param = param;
    f->run = 1;
    pthread_mutex_init(&f->mu, NULL);
    pthread_cond_init(&f->cv, NULL);
    cur_fiber = f;
    return f;
}

void *ConvertThreadToFiber(void *param) { return ConvertThreadToFiberEx(param, 0); }

BOOL ConvertFiberToThread(void) {
    if (cur_fiber && cur_fiber->is_thread_fiber) {
        WFib *f = cur_fiber;
        cur_fiber = NULL;
        pthread_cond_destroy(&f->cv);
        pthread_mutex_destroy(&f->mu);
        free(f);
        return TRUE;
    }
    return FALSE;
}

void *CreateFiberEx(SIZE_T commit, SIZE_T reserve, DWORD flags, LPFIBER_START_ROUTINE fn, void *param) {
    (void)commit, (void)reserve, (void)flags;
    WFib *f = (WFib *)calloc(1, sizeof *f);
    if (!f) return NULL;
    f->fn = fn;
    f->param = param;
    pthread_mutex_init(&f->mu, NULL);
    pthread_cond_init(&f->cv, NULL);
    pthread_attr_t pa;
    pthread_attr_init(&pa);
    pthread_attr_setdetachstate(&pa, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&pa, 1u << 20);
    if (pthread_create(&f->pt, &pa, fiber_thread_main, f) != 0) {
        pthread_attr_destroy(&pa);
        pthread_cond_destroy(&f->cv);
        pthread_mutex_destroy(&f->mu);
        free(f);
        return NULL;
    }
    pthread_attr_destroy(&pa);
    return f;
}

void *CreateFiber(SIZE_T stack, LPFIBER_START_ROUTINE fn, void *param) {
    return CreateFiberEx(stack, stack, 0, fn, param);
}

void SwitchToFiber(void *fiber) {
    WFib *next = (WFib *)fiber;
    WFib *prev = cur_fiber;
    if (!next || next == prev) return;
    next->caller = prev;

    pthread_mutex_lock(&next->mu);
    next->run = 1;
    pthread_cond_signal(&next->cv);
    pthread_mutex_unlock(&next->mu);

    if (prev) {
        pthread_mutex_lock(&prev->mu);
        prev->run = 0;
        while (!prev->run && !prev->dead) pthread_cond_wait(&prev->cv, &prev->mu);
        pthread_mutex_unlock(&prev->mu);
        cur_fiber = prev;
    }
}

void DeleteFiber(void *fiber) {
    WFib *f = (WFib *)fiber;
    if (!f || f->is_thread_fiber) return;
    pthread_mutex_lock(&f->mu);
    f->dead = 1;
    pthread_cond_signal(&f->cv);
    pthread_mutex_unlock(&f->mu);
}

void *GetCurrentFiber(void) { return cur_fiber; }
void *GetFiberData(void) { return cur_fiber ? cur_fiber->param : NULL; }

/* ---- memory & soft write-watch ---- */
void *VirtualAlloc(void *addr, SIZE_T size, DWORD type, DWORD protect) {
    (void)type, (void)protect;
    if (addr && (uintptr_t)addr < hos_space_end) {
        if ((type & MEM_COMMIT) && size) {
            memset(addr, 0, size);
        }
        return addr;
    }
    return calloc(1, size ? size : 1);
}

BOOL VirtualFree(void *addr, SIZE_T size, DWORD type) {
    (void)type;
    if (addr && (uintptr_t)addr < hos_space_end) {
        if (size) memset(addr, 0, size);
        return TRUE;
    }
    if (type & MEM_RELEASE) free(addr);
    return TRUE;
}

BOOL VirtualProtect(void *addr, SIZE_T size, DWORD protect, DWORD *old) {
    (void)addr, (void)size, (void)protect;
    if (old) *old = PAGE_READWRITE;
    return TRUE;
}

SIZE_T VirtualQuery(const void *addr, MEMORY_BASIC_INFORMATION *mbi, SIZE_T size) {
    if (!mbi || size < sizeof *mbi) return 0;
    memset(mbi, 0, sizeof *mbi);
    uintptr_t a = (uintptr_t)addr;
    if (a < hos_space_end) {
        uintptr_t base = a & ~0xFFFULL;
        mbi->BaseAddress = (void *)base;
        mbi->AllocationBase = (void *)base;
        mbi->AllocationProtect = PAGE_READWRITE;
        mbi->RegionSize = (SIZE_T)(hos_space_end - base);
        mbi->State = MEM_COMMIT;
        mbi->Protect = PAGE_READWRITE;
        mbi->Type = MEM_PRIVATE;
        return sizeof *mbi;
    }
    return 0;
}

BOOL ReadProcessMemory(HANDLE p, LPCVOID from, void *to, SIZE_T n, SIZE_T *got) {
    (void)p;
    if (!from || !to) return FALSE;
    memcpy(to, from, n);
    if (got) *got = n;
    return TRUE;
}

void web_mark_written(const void *p, size_t n) {
#ifdef A64_WRITE_TRACK
    if (!p || !n) return;
    uintptr_t a = (uintptr_t)p;
    if (a >= hos_space_end) return;
    uint64_t p0 = (uint64_t)a >> 12;
    uint64_t p1 = ((uint64_t)a + n - 1) >> 12;
    if (p1 >= A64_DIRTY_PAGES) p1 = A64_DIRTY_PAGES - 1;
    for (uint64_t pg = p0; pg <= p1; pg++) {
        __atomic_store_n(&a64_dirty[pg], 1, __ATOMIC_RELEASE);
    }
#else
    (void)p, (void)n;
#endif
}

UINT GetWriteWatch(DWORD flags, PVOID base, SIZE_T size, PVOID *addrs, ULONG_PTR *count, PULONG gran) {
    if (gran) *gran = 4096;
    if (!count || !addrs) return 0;
#ifdef A64_WRITE_TRACK
    const ULONG_PTR cap = *count;
    ULONG_PTR found = 0;
    uint64_t p0 = (uint64_t)(uintptr_t)base >> 12;
    uint64_t p1 = ((uint64_t)(uintptr_t)base + size + 4095ULL) >> 12;
    if (p1 > A64_DIRTY_PAGES) p1 = A64_DIRTY_PAGES;
    const int reset = (flags & WRITE_WATCH_FLAG_RESET) != 0;
    for (uint64_t p = p0; p < p1 && found < cap; p++) {
        uint8_t dirty = reset ? __atomic_exchange_n(&a64_dirty[p], 0, __ATOMIC_ACQUIRE)
                              : __atomic_load_n(&a64_dirty[p], __ATOMIC_RELAXED);
        if (dirty) addrs[found++] = (PVOID)(uintptr_t)(p << 12);
    }
    *count = found;
#else
    (void)flags, (void)base, (void)size;
    *count = 0;
#endif
    return 0;
}

/* ---- modules & CPU/RAM telemetry ---- */
HMODULE LoadLibraryA(LPCSTR name) { (void)name; last_error = ERROR_FILE_NOT_FOUND; return NULL; }
const char *hos_load_error(void) { return "dynamic libraries are not used in WebAssembly"; }
BOOL FreeLibrary(HMODULE m) { (void)m; return TRUE; }
FARPROC GetProcAddress(HMODULE m, LPCSTR name) { (void)m, (void)name; return NULL; }
HMODULE GetModuleHandleA(LPCSTR name) { (void)name; return NULL; }
BOOL GetModuleHandleExA(DWORD flags, LPCSTR name, HMODULE *out) { (void)flags, (void)name; if (out) *out = NULL; return FALSE; }
DWORD GetModuleFileNameA(HMODULE m, LPSTR out, DWORD cap) {
    (void)m;
    if (!out || cap < 2) return 0;
    snprintf(out, cap, "/hookshot");
    return (DWORD)strlen(out);
}
BOOL SetCurrentDirectoryA(LPCSTR dir) { return chdir(dir) == 0; }
DWORD GetCurrentDirectoryA(DWORD cap, LPSTR out) {
    if (!out || !cap) return 0;
    return getcwd(out, cap) ? (DWORD)strlen(out) : 0;
}

int MultiByteToWideChar(UINT cp, DWORD flags, LPCSTR s, int n, LPWSTR w, int cap) {
    (void)cp, (void)flags;
    if (!s) return 0;
    int len = n < 0 ? (int)strlen(s) + 1 : n;
    if (!w || cap == 0) return len;
    int i = 0;
    for (; i < len && i < cap; i++) w[i] = (WCHAR)(unsigned char)s[i];
    return i;
}

int WideCharToMultiByte(UINT cp, DWORD flags, LPCWSTR w, int n, LPSTR s, int cap, LPCSTR def, BOOL *used) {
    (void)cp, (void)flags, (void)def;
    if (used) *used = FALSE;
    if (!w) return 0;
    int len = 0;
    if (n < 0) {
        while (w[len]) len++;
        len++;
    } else {
        len = n;
    }
    if (!s || cap == 0) return len;
    int i = 0;
    for (; i < len && i < cap; i++) s[i] = (CHAR)(w[i] & 0xFF);
    return i;
}

void OutputDebugStringA(LPCSTR s) { if (s) fprintf(stderr, "%s", s); }

void GetSystemInfo(SYSTEM_INFO *si) {
    memset(si, 0, sizeof *si);
    si->dwPageSize = 4096;
    si->dwAllocationGranularity = 65536;
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    si->dwNumberOfProcessors = cpus > 0 ? (DWORD)cpus : 4;
    si->dwActiveProcessorMask = (1u << (si->dwNumberOfProcessors > 31 ? 31 : si->dwNumberOfProcessors)) - 1u;
}

BOOL GetLogicalProcessorInformation(SYSTEM_LOGICAL_PROCESSOR_INFORMATION *info, DWORD *len) {
    (void)info;
    if (len) *len = 0;
    return FALSE;
}

BOOL GetSystemTimes(FILETIME *idle, FILETIME *kernel, FILETIME *user) {
    if (idle) memset(idle, 0, sizeof *idle);
    if (kernel) memset(kernel, 0, sizeof *kernel);
    if (user) memset(user, 0, sizeof *user);
    return FALSE;
}

BOOL GetProcessTimes(HANDLE p, FILETIME *c, FILETIME *e, FILETIME *k, FILETIME *u) {
    (void)p;
    if (c) memset(c, 0, sizeof *c);
    if (e) memset(e, 0, sizeof *e);
    if (k) memset(k, 0, sizeof *k);
    if (u) memset(u, 0, sizeof *u);
    return FALSE;
}

BOOL GlobalMemoryStatusEx(MEMORYSTATUSEX *ms) {
    if (!ms || ms->dwLength < sizeof *ms) return FALSE;
    memset(ms, 0, sizeof *ms);
    ms->dwLength = sizeof *ms;
    ms->ullTotalPhys = hos_space_end ? hos_space_end : (4ULL << 30);
    ms->ullAvailPhys = ms->ullTotalPhys / 2;
    ms->ullTotalVirtual = ms->ullTotalPhys;
    ms->ullAvailVirtual = ms->ullAvailPhys;
    return TRUE;
}

LSTATUS RegGetValueA(HKEY key, LPCSTR sub, LPCSTR value, DWORD flags, DWORD *type, void *data, DWORD *size) {
    (void)key, (void)sub, (void)flags;
    if (value && strcmp(value, "ProcessorNameString") == 0 && data && size && *size > 0) {
        if (type) *type = 1;
        snprintf((char *)data, *size, "WebAssembly Virtual CPU");
        *size = (DWORD)strlen((char *)data) + 1;
        return 0;
    }
    return ERROR_FILE_NOT_FOUND;
}

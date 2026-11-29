#include "com32.h"
// kernel32 for 32-bit guests: handles, synchronization, threads, files (with overlapped and ReadFileEx/APC I/O),
// memory, time, INI files.
#include "rt32.h"
#include <dlfcn.h>
#include <mach/mach_vm.h>
#include <sys/mman.h>
#include <ctype.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <dirent.h>
#include <fnmatch.h>
#include <wctype.h>
#include <strings.h>
#include <ctype.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <mach/mach_time.h>

#define ERROR_FILE_NOT_FOUND 2
#define ERROR_PATH_NOT_FOUND 3
#define ERROR_ACCESS_DENIED 5
#define ERROR_INVALID_HANDLE 6
#define ERROR_NO_MORE_FILES 18
#define ERROR_HANDLE_EOF 38
#define ERROR_ALREADY_EXISTS 183
#define ERROR_IO_PENDING 997
#define WAIT_TIMEOUT 0x102
#define WAIT_FAILED 0xFFFFFFFFu
#define INVALID_HANDLE 0xFFFFFFFFu

// ---------------- handles ----------------
enum { H_FREE, H_FILE, H_EVENT, H_SEM, H_MUTEX, H_THREAD, H_FIND };
typedef struct {
    int type;
    int fd;
    int manual, signaled;              // event
    int count, max;                    // semaphore
    uint32_t owner, recursion;         // mutex (owner tid)
    RtThread *thread; int done; uint32_t exit_code;
    DIR *dir; char pattern[256], dirpath[1024];
    int overlapped;
    char name[128];
    pthread_cond_t cv; int cv_init, waiters;   // single-object waiters sleep here
} Handle;
#define NHANDLES 8192
static Handle handles[NHANDLES];
static pthread_mutex_t h_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t h_cv = PTHREAD_COND_INITIALIZER;
static int multi_waiters;   // threads in WaitForMultipleObjects (they sleep on h_cv)   // broadcast whenever any waitable object changes
#define HVAL(i) (0x100u + 4u * (uint32_t)(i))
static Handle *hget(uint32_t h) {
    if (h < 0x100 || (h & 3)) return NULL;
    uint32_t i = (h - 0x100) / 4;
    return i < NHANDLES && handles[i].type != H_FREE ? &handles[i] : NULL;
}
static uint32_t hnew(int type) {
    pthread_mutex_lock(&h_mu);
    for (int i = 1; i < NHANDLES; i++) if (handles[i].type == H_FREE) {
        memset(&handles[i], 0, sizeof handles[i]);
        handles[i].type = type; handles[i].fd = -1;
        pthread_mutex_unlock(&h_mu);
        return HVAL(i);
    }
    pthread_mutex_unlock(&h_mu);
    rt_fatal("out of handles");
}
static Handle *hnamed(int type, const char *name) {
    if (!name || !*name) return NULL;
    for (int i = 1; i < NHANDLES; i++) if (handles[i].type == type && !strcmp(handles[i].name, name)) return &handles[i];
    return NULL;
}

// ---------------- waiting ----------------
static int signaled(Handle *o, uint32_t tid) {
    switch (o->type) {
    case H_EVENT: return o->signaled;
    case H_SEM: return o->count > 0;
    case H_MUTEX: return !o->owner || o->owner == tid;
    case H_THREAD: return o->done;
    default: return 1;
    }
}
static void acquire(Handle *o, uint32_t tid) {
    if (o->type == H_EVENT && !o->manual) o->signaled = 0;
    else if (o->type == H_SEM) o->count--;
    else if (o->type == H_MUTEX) { o->owner = tid; o->recursion++; }
}
static void deadline(struct timespec *ts, uint32_t ms) {
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += ms / 1000; ts->tv_nsec += (long)(ms % 1000) * 1000000;
    if (ts->tv_nsec >= 1000000000) { ts->tv_sec++; ts->tv_nsec -= 1000000000; }
}
void rt_run_apcs(void);
static int apc_pending(void);
static uint32_t wait_many(int n, const uint32_t *hs, int all, uint32_t ms, int alertable) {
    uint32_t tid = rt_thread() ? rt_thread()->tid : 0;
    struct timespec ts; if (ms != 0xFFFFFFFFu) deadline(&ts, ms);
    pthread_mutex_lock(&h_mu);
    for (;;) {
        Handle *o[64];
        for (int i = 0; i < n; i++) { o[i] = hget(hs[i]); if (!o[i]) { pthread_mutex_unlock(&h_mu); LAST_ERROR = ERROR_INVALID_HANDLE; return WAIT_FAILED; } }
        if (all) {
            int ok = 1; for (int i = 0; i < n; i++) ok &= signaled(o[i], tid);
            if (ok) { for (int i = 0; i < n; i++) acquire(o[i], tid); pthread_mutex_unlock(&h_mu); return 0; }
        } else {
            for (int i = 0; i < n; i++) if (signaled(o[i], tid)) { acquire(o[i], tid); pthread_mutex_unlock(&h_mu); return (uint32_t)i; }
        }
        if (alertable && apc_pending()) { pthread_mutex_unlock(&h_mu); rt_run_apcs(); return 0xC0; }   // WAIT_IO_COMPLETION
        if (ms == 0) { pthread_mutex_unlock(&h_mu); return WAIT_TIMEOUT; }
        pthread_cond_t *cv = &h_cv;
        if (n == 1) { if (!o[0]->cv_init) { pthread_cond_init(&o[0]->cv, NULL); o[0]->cv_init = 1; } cv = &o[0]->cv; o[0]->waiters++; }
        else multi_waiters++;
        int r = ms == 0xFFFFFFFFu ? pthread_cond_wait(cv, &h_mu) : pthread_cond_timedwait(cv, &h_mu, &ts);
        if (n == 1) o[0]->waiters--; else multi_waiters--;
        if (r == ETIMEDOUT) { pthread_mutex_unlock(&h_mu); return WAIT_TIMEOUT; }
    }
}
// an object changed state: wake its own waiters, and the multi-object waiters if there are any (h_mu held)
static void kick_obj(Handle *o) {
    if (o && o->cv_init && o->waiters) pthread_cond_broadcast(&o->cv);
    if (multi_waiters || !o) pthread_cond_broadcast(&h_cv);
}
static void kick(void) { kick_obj(NULL); }

// RT_TRACE_SYNC=<lo>-<hi> (hex guest addresses): log event / semaphore / wait calls made from code in that range
static int sync_traced(uint32_t from) {
    static int on = -1; static uint32_t lo, hi;
    if (on < 0) { const char *e = getenv("RT_TRACE_SYNC"); on = e != NULL; if (e) { lo = (uint32_t)strtoul(e, NULL, 16); const char *d = strchr(e, '-'); hi = d ? (uint32_t)strtoul(d + 1, NULL, 16) : 0xFFFFFFFFu; } }
    return on && from >= lo && from < hi;
}
#define SYNC_LOG(...) do { if (sync_traced(rd32(c->esp))) rt_log(__VA_ARGS__); } while (0)
SHIM(kernel32_WaitForSingleObject, 2) {
    uint32_t h = ARG(0), from = rd32(c->esp);
    SYNC_LOG("[sync] t%u wait 0x%x (%d ms) from 0x%x", rt_thread() ? rt_thread()->tid : 0, h, (int)ARG(1), from);
    uint32_t r = wait_many(1, &h, 0, ARG(1), 0);
    if (sync_traced(from)) rt_log("[sync] t%u wait 0x%x -> %u", rt_thread() ? rt_thread()->tid : 0, h, r);
    return r;
}
SHIM(kernel32_WaitForMultipleObjects, 4) {
    uint32_t n = ARG(0), hs[64];
    if (n > 64) n = 64;
    for (uint32_t i = 0; i < n; i++) hs[i] = rd32(ARG(1) + 4 * i);
    return wait_many((int)n, hs, ARG(2) != 0, ARG(3), 0);
}
SHIM(kernel32_CreateEventA, 4) {
    const char *name = STR(3);
    pthread_mutex_lock(&h_mu); Handle *ex = hnamed(H_EVENT, name); pthread_mutex_unlock(&h_mu);
    if (ex) { LAST_ERROR = ERROR_ALREADY_EXISTS; return HVAL(ex - handles); }
    uint32_t h = hnew(H_EVENT); Handle *o = hget(h);
    o->manual = ARG(1) != 0; o->signaled = ARG(2) != 0;
    SYNC_LOG("[sync] CreateEvent -> 0x%x (manual %d, initial %d) from 0x%x", h, o->manual, o->signaled, rd32(c->esp));
    if (name) snprintf(o->name, sizeof o->name, "%s", name);
    LAST_ERROR = 0;
    return h;
}
SHIM(kernel32_SetEvent, 1) { SYNC_LOG("[sync] t%u SetEvent 0x%x from 0x%x", rt_thread() ? rt_thread()->tid : 0, ARG(0), rd32(c->esp)); pthread_mutex_lock(&h_mu); Handle *o = hget(ARG(0)); if (o) { o->signaled = 1; kick_obj(o); } pthread_mutex_unlock(&h_mu); return o != NULL; }
SHIM(kernel32_ResetEvent, 1) { SYNC_LOG("[sync] t%u ResetEvent 0x%x from 0x%x", rt_thread() ? rt_thread()->tid : 0, ARG(0), rd32(c->esp)); pthread_mutex_lock(&h_mu); Handle *o = hget(ARG(0)); if (o) o->signaled = 0; pthread_mutex_unlock(&h_mu); return o != NULL; }
SHIM(kernel32_CreateSemaphoreA, 4) {
    uint32_t h = hnew(H_SEM); Handle *o = hget(h);
    o->count = (int)ARG(1); o->max = (int)ARG(2);
    SYNC_LOG("[sync] CreateSemaphore -> 0x%x (count %d, max %d) from 0x%x", h, o->count, o->max, rd32(c->esp));
    return h;
}
SHIM(kernel32_ReleaseSemaphore, 3) { SYNC_LOG("[sync] t%u ReleaseSemaphore 0x%x +%d from 0x%x", rt_thread() ? rt_thread()->tid : 0, ARG(0), (int)ARG(1), rd32(c->esp));
    pthread_mutex_lock(&h_mu);
    Handle *o = hget(ARG(0)); int ok = 0;
    if (o && o->type == H_SEM) {
        if (ARG(2)) wr32(ARG(2), (uint32_t)o->count);
        if (o->count + (int)ARG(1) <= o->max) { o->count += (int)ARG(1); ok = 1; kick_obj(o); }
    }
    pthread_mutex_unlock(&h_mu);
    return ok;
}
SHIM(kernel32_CreateMutexA, 3) {
    const char *name = STR(2);
    pthread_mutex_lock(&h_mu); Handle *ex = hnamed(H_MUTEX, name); pthread_mutex_unlock(&h_mu);
    if (ex) { LAST_ERROR = ERROR_ALREADY_EXISTS; return HVAL(ex - handles); }
    uint32_t h = hnew(H_MUTEX); Handle *o = hget(h);
    if (ARG(1)) { o->owner = rt_thread()->tid; o->recursion = 1; }
    if (name) snprintf(o->name, sizeof o->name, "%s", name);
    LAST_ERROR = 0;
    return h;
}
SHIM(kernel32_ReleaseMutex, 1) {
    pthread_mutex_lock(&h_mu);
    Handle *o = hget(ARG(0)); int ok = 0;
    if (o && o->type == H_MUTEX && o->owner == rt_thread()->tid) { if (!--o->recursion) o->owner = 0; ok = 1; kick_obj(o); }
    pthread_mutex_unlock(&h_mu);
    return ok;
}
SHIM(kernel32_CloseHandle, 1) {
    pthread_mutex_lock(&h_mu);
    Handle *o = hget(ARG(0));
    if (o) {
        if (o->fd >= 0) close(o->fd);
        if (o->dir) closedir(o->dir);
        if (o->type != H_THREAD || o->done) o->type = H_FREE;   // a running thread keeps its slot until it exits
    }
    pthread_mutex_unlock(&h_mu);
    return o != NULL;
}

// ---------------- critical sections ----------------
// The guest CRITICAL_SECTION (24 bytes) holds only what Windows keeps there -- DebugInfo, LockCount, RecursionCount,
// OwningThread, LockSemaphore (0), SpinCount -- because games read or overlap those fields (RE HD's objects embed one
// whose LockSemaphore overlaps a list link that must stay 0). The host mutex is found in a table keyed by the
// guest address: lock-free lookups, inserts under a lock, entries never removed (a re-initialized section at the
// same address reuses its mutex).
#define CSN (1u << 17)
static struct { uint32_t key; pthread_mutex_t *m; } cs_tab[CSN];
static pthread_mutex_t cs_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t *cs_get(uint32_t cs) {
    uint32_t i = ((cs >> 2) * 2654435761u) & (CSN - 1);
    for (;;) {
        uint32_t k = __atomic_load_n(&cs_tab[i].key, __ATOMIC_ACQUIRE);
        if (k == cs) return cs_tab[i].m;
        if (k == 0) {
            pthread_mutex_lock(&cs_mu);
            if (__atomic_load_n(&cs_tab[i].key, __ATOMIC_ACQUIRE) == 0) {
                pthread_mutex_t *m = malloc(sizeof *m);
                pthread_mutexattr_t a; pthread_mutexattr_init(&a); pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
                pthread_mutex_init(m, &a);
                cs_tab[i].m = m;
                __atomic_store_n(&cs_tab[i].key, cs, __ATOMIC_RELEASE);
                pthread_mutex_unlock(&cs_mu);
                return m;
            }
            pthread_mutex_unlock(&cs_mu);
            continue;   // someone filled this slot: look at it again
        }
        i = (i + 1) & (CSN - 1);
    }
}
static void cs_init_fields(uint32_t cs) {
    wr32(cs + 0x00, 0xFFFFFFFFu);   // DebugInfo: -1, "no debug info" (Windows 8+)
    wr32(cs + 0x04, 0xFFFFFFFFu);   // LockCount
    wr32(cs + 0x08, 0); wr32(cs + 0x0C, 0); wr32(cs + 0x10, 0); wr32(cs + 0x14, 0);
}
SHIM(kernel32_InitializeCriticalSection, 1) { cs_init_fields(ARG(0)); cs_get(ARG(0)); return 0; }
SHIM(kernel32_DeleteCriticalSection, 1) { return 0; }
SHIM(kernel32_EnterCriticalSection, 1) {
    uint32_t cs = ARG(0); pthread_mutex_lock(cs_get(cs));
    wr32(cs + 0x0C, rt_thread()->tid); wr32(cs + 0x08, rd32(cs + 0x08) + 1);
    return 0;
}
SHIM(kernel32_TryEnterCriticalSection, 1) {
    uint32_t cs = ARG(0);
    if (pthread_mutex_trylock(cs_get(cs))) return 0;
    wr32(cs + 0x0C, rt_thread()->tid); wr32(cs + 0x08, rd32(cs + 0x08) + 1);
    return 1;
}
SHIM(kernel32_LeaveCriticalSection, 1) {
    uint32_t cs = ARG(0);
    uint32_t r = rd32(cs + 0x08) - 1; wr32(cs + 0x08, r);
    if (!r) wr32(cs + 0x0C, 0);
    pthread_mutex_unlock(cs_get(cs));
    return 0;
}
SHIM(kernel32_InitializeSListHead, 1) { wr64(ARG(0), 0); return 0; }

// ---------------- threads ----------------
RtThread *rt_thread_new(uint32_t stack_size);
void rt_thread_attach(RtThread *t);
typedef struct { RtThread *t; uint32_t start, param, h; int suspended; pthread_mutex_t mu; pthread_cond_t cv; } ThreadStart;
static __thread uint32_t cur_thread_handle;   // this guest thread's own handle (CreateThread's result)
// the thread is done: its handle becomes signaled with the exit code (Windows does this however the thread ends)
static void thread_finished(uint32_t h, uint32_t code) {
    void rt_user32_thread_exit(void); rt_user32_thread_exit();   // as on Windows, a thread's windows end with it
    pthread_mutex_lock(&h_mu);
    Handle *o = h ? hget(h) : NULL;
    if (o && o->type == H_THREAD) { o->done = 1; o->exit_code = code; }
    kick_obj(o);
    pthread_mutex_unlock(&h_mu);
}
void rt_thread_exit_now(uint32_t code) {   // ExitThread / _endthreadex: finish the handle, then end the host thread
    rt_log("[k32] thread 0x%x exits (%u)", cur_thread_handle, code);
    thread_finished(cur_thread_handle, code);
    pthread_exit(NULL);
}
static void *thread_main(void *p) {
    ThreadStart *s = p;
    cur_thread_handle = s->h;
    rt_thread_attach(s->t);
    pthread_mutex_lock(&s->mu);
    while (s->suspended) pthread_cond_wait(&s->cv, &s->mu);
    pthread_mutex_unlock(&s->mu);
    uint32_t r = guest_call(s->t->cpu, s->start, 1, &s->param);
    if (getenv("RT_TRACE_THREADS")) rt_log("[k32] thread 0x%x returned (%u)", s->h, r);
    thread_finished(s->h, r);
    return NULL;
}
static ThreadStart *thread_starts[NHANDLES];
SHIM(kernel32_CreateThread, 6) {
    uint32_t stack = ARG(1), start = ARG(2), param = ARG(3), flags = ARG(4), tidp = ARG(5);
    RtThread *t = rt_thread_new(stack ? stack : 0x100000);
    uint32_t h = hnew(H_THREAD);
    Handle *o = hget(h); o->thread = t; t->handle = h;
    ThreadStart *s = calloc(1, sizeof *s);
    s->t = t; s->start = start; s->param = param; s->h = h; s->suspended = (flags & 4) != 0;
    pthread_mutex_init(&s->mu, NULL); pthread_cond_init(&s->cv, NULL);
    thread_starts[(h - 0x100) / 4] = s;
    if (tidp) wr32(tidp, t->tid);
    pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setstacksize(&a, 64u << 20);   // host stack: translated frames are big
    pthread_create(&t->pt, &a, thread_main, s);
    if (rt_verbose) rt_log("[k32] CreateThread start=0x%x param=0x%x tid=%u%s", start, param, t->tid, s->suspended ? " (suspended)" : "");
    return h;
}
SHIM(kernel32_ResumeThread, 1) {
    uint32_t h = ARG(0);
    Handle *o = hget(h);
    if (!o || o->type != H_THREAD) return 0xFFFFFFFFu;
    ThreadStart *s = thread_starts[(h - 0x100) / 4];
    uint32_t prev = 0;
    if (s) { pthread_mutex_lock(&s->mu); prev = s->suspended; s->suspended = 0; pthread_cond_signal(&s->cv); pthread_mutex_unlock(&s->mu); }
    return prev;
}
SHIM(kernel32_GetExitCodeThread, 2) {
    Handle *o = hget(ARG(0));
    if (!o || o->type != H_THREAD) return 0;
    wr32(ARG(1), o->done ? o->exit_code : 259);   // STILL_ACTIVE
    return 1;
}
SHIM(kernel32_SetThreadPriority, 2) { return 1; }
SHIM(kernel32_SetThreadIdealProcessor, 2) { return 0; }
SHIM(kernel32_GetCurrentThreadId, 0) { return rt_thread()->tid; }
SHIM(kernel32_GetCurrentProcessId, 0) { return 0x10; }
SHIM(kernel32_GetCurrentProcess, 0) { return 0xFFFFFFFFu; }
SHIM(kernel32_Sleep, 1) {
    uint32_t ms = ARG(0);
    if (!ms) sched_yield();
    else {
        static int dbg = -1; if (dbg < 0) dbg = getenv("RT_TRACE_SLEEP") != NULL;   // overslept Sleep() calls
        struct timespec a, b; if (dbg) clock_gettime(CLOCK_MONOTONIC, &a);
        usleep(ms * 1000u);
        if (dbg) { clock_gettime(CLOCK_MONOTONIC, &b); double got = (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6;
                   static int n; if (got > ms * 2 + 2 && n++ < 200) rt_log("[k32] Sleep(%u) took %.1f ms", ms, got); }
    }
    return 0;
}

// APCs (ReadFileEx completion routines): run on the issuing thread when it waits alertably
typedef struct Apc { struct Apc *next; uint32_t fn, a0, a1, a2; } Apc;
static _Thread_local Apc *apc_head, *apc_tail;
static int apc_pending(void) { return apc_head != NULL; }
static void apc_queue(uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2) {
    Apc *p = malloc(sizeof *p); *p = (Apc){NULL, fn, a0, a1, a2};
    if (apc_tail) apc_tail->next = p; else apc_head = p;
    apc_tail = p;
}
void rt_run_apcs(void) {
    while (apc_head) {
        Apc *p = apc_head; apc_head = p->next; if (!apc_head) apc_tail = NULL;
        uint32_t args[3] = {p->a0, p->a1, p->a2};
        guest_call(rt_cpu(), p->fn, 3, args);
        free(p);
    }
}
SHIM(kernel32_SleepEx, 2) {
    uint32_t ms = ARG(0);
    if (ARG(1) && apc_pending()) { rt_run_apcs(); return 0xC0; }
    if (!ms) sched_yield(); else usleep(ms * 1000u);
    if (ARG(1) && apc_pending()) { rt_run_apcs(); return 0xC0; }
    return 0;
}

// ---------------- files ----------------
static uint32_t file_error(void) {
    switch (errno) {
    case ENOENT: return ERROR_FILE_NOT_FOUND;
    case ENOTDIR: return ERROR_PATH_NOT_FOUND;
    case EACCES: case EPERM: return ERROR_ACCESS_DENIED;
    case EEXIST: return 80;   // ERROR_FILE_EXISTS
    default: return 31;       // ERROR_GEN_FAILURE
    }
}
static int trace_files = -1;
SHIM(kernel32_CreateFileA, 7) {
    if (trace_files < 0) trace_files = getenv("RT_TRACE_FILES") != NULL;
    char p[1024]; rt_host_path(STR(0), p, sizeof p);
    uint32_t access = ARG(1), disp = ARG(4), flags = ARG(5);
    int o = (access & 0x40000000u) ? ((access & 0x80000000u) ? O_RDWR : O_WRONLY) : O_RDONLY;
    switch (disp) {
    case 1: o |= O_CREAT | O_EXCL; break;    // CREATE_NEW
    case 2: o |= O_CREAT | O_TRUNC; break;   // CREATE_ALWAYS
    case 4: o |= O_CREAT; break;             // OPEN_ALWAYS
    case 5: o |= O_TRUNC; break;             // TRUNCATE_EXISTING
    default: break;                          // OPEN_EXISTING
    }
    int fd = open(p, o, 0644);
    if (fd < 0) {
        if (trace_files) {
            char st[256] = ""; size_t o = 0;   // code addresses on the stack: the callers, roughly
            for (int k = 1; k < 64 && o < 230; k++) { uint32_t v = rd32(c->esp + 4u * (uint32_t)k); if (v >= gimage_base + 0x1000 && v < gimage_base + 0xcd0000) o += (size_t)snprintf(st + o, sizeof st - o, " %x", v); }
            rt_log("[file] CreateFileA \"%s\" (%s) -> %s (from 0x%x;%s)", STR(0), p, strerror(errno), rd32(c->esp), st);
        }
        LAST_ERROR = file_error(); return INVALID_HANDLE;
    }
    uint32_t h = hnew(H_FILE); Handle *hd = hget(h);
    hd->fd = fd; hd->overlapped = (flags & 0x40000000u) != 0;
    if (trace_files) rt_log("[file] CreateFileA %s -> 0x%x%s", p, h, hd->overlapped ? " (overlapped)" : "");
    LAST_ERROR = (disp == 2 || disp == 4) ? 0 : 0;
    return h;
}
// OVERLAPPED (20 bytes): Internal(status), InternalHigh(bytes), Offset, OffsetHigh, hEvent
static int64_t ov_offset(uint32_t ov) { return (int64_t)(((uint64_t)rd32(ov + 12) << 32) | rd32(ov + 8)); }
static void ov_done(uint32_t ov, uint32_t status, uint32_t bytes) {
    wr32(ov + 0, status); wr32(ov + 4, bytes);
    uint32_t ev = rd32(ov + 16);
    if (ev) { pthread_mutex_lock(&h_mu); Handle *e = hget(ev); if (e) { e->signaled = 1; kick_obj(e); } pthread_mutex_unlock(&h_mu); }
}
SHIM(kernel32_ReadFile, 5) {
    Handle *f = hget(ARG(0));
    uint32_t buf = ARG(1), n = ARG(2), outp = ARG(3), ov = ARG(4);
    if (!f || f->type != H_FILE) { LAST_ERROR = ERROR_INVALID_HANDLE; return 0; }
    WATCH_BULK(buf, n, "ReadFile");
    if (trace_files > 0) rt_log("[file] ReadFile h=0x%x n=%u ov=%s off=%lld event=0x%x (from 0x%x)", ARG(0), n, ov ? "yes" : "no",
                                ov ? (long long)ov_offset(ov) : -1ll, ov ? rd32(ov + 16) : 0, rd32(c->esp));
    ssize_t r = ov ? pread(f->fd, G2H(buf), n, ov_offset(ov)) : read(f->fd, G2H(buf), n);
    if (r < 0) { LAST_ERROR = file_error(); return 0; }
    if (outp) wr32(outp, (uint32_t)r);
    if (ov) {
        ov_done(ov, r == 0 && n ? 0xC0000011u : 0, (uint32_t)r);   // STATUS_END_OF_FILE
        if (r == 0 && n) { LAST_ERROR = ERROR_HANDLE_EOF; return 0; }
    }
    return 1;
}
SHIM(kernel32_ReadFileEx, 5) {
    Handle *f = hget(ARG(0));
    uint32_t buf = ARG(1), n = ARG(2), ov = ARG(3), done = ARG(4);
    if (!f || f->type != H_FILE) { LAST_ERROR = ERROR_INVALID_HANDLE; return 0; }
    WATCH_BULK(buf, n, "ReadFileEx");
    if (trace_files > 0) rt_log("[file] ReadFileEx h=0x%x n=%u off=%lld (from 0x%x)", ARG(0), n, (long long)ov_offset(ov), rd32(c->esp));
    ssize_t r = pread(f->fd, G2H(buf), n, ov_offset(ov));
    uint32_t err = r < 0 ? file_error() : (r == 0 && n ? ERROR_HANDLE_EOF : 0);
    wr32(ov + 0, err ? 0xC0000011u : 0); wr32(ov + 4, r > 0 ? (uint32_t)r : 0);
    apc_queue(done, err, r > 0 ? (uint32_t)r : 0, ov);
    LAST_ERROR = 0;
    return 1;
}
SHIM(kernel32_GetOverlappedResult, 4) {
    if (trace_files > 0) rt_log("[file] GetOverlappedResult h=0x%x wait=%u -> %u bytes", ARG(0), ARG(3), rd32(ARG(1) + 4));
    uint32_t ov = ARG(1);
    if (ARG(2)) wr32(ARG(2), rd32(ov + 4));
    if (rd32(ov) == 0xC0000011u) { LAST_ERROR = ERROR_HANDLE_EOF; return 0; }
    return 1;
}
SHIM(kernel32_WriteFile, 5) {
    Handle *f = hget(ARG(0));
    uint32_t buf = ARG(1), n = ARG(2), outp = ARG(3), ov = ARG(4);
    int fd = f && f->type == H_FILE ? f->fd : (ARG(0) == 0xFFFFFFF5u || ARG(0) == 0xFFFFFFF4u ? 2 : -1);
    if (fd < 0) { LAST_ERROR = ERROR_INVALID_HANDLE; return 0; }
    ssize_t r = ov ? pwrite(fd, G2H(buf), n, ov_offset(ov)) : write(fd, G2H(buf), n);
    if (r < 0) { LAST_ERROR = file_error(); return 0; }
    if (outp) wr32(outp, (uint32_t)r);
    if (ov) ov_done(ov, 0, (uint32_t)r);
    return 1;
}
SHIM(kernel32_SetFilePointer, 4) {
    Handle *f = hget(ARG(0));
    if (!f || f->type != H_FILE) { LAST_ERROR = ERROR_INVALID_HANDLE; return 0xFFFFFFFFu; }
    int64_t off = (int32_t)ARG(1);
    if (ARG(2)) off = (int64_t)(((uint64_t)rd32(ARG(2)) << 32) | ARG(1));
    off_t r = lseek(f->fd, off, ARG(3) == 0 ? SEEK_SET : ARG(3) == 1 ? SEEK_CUR : SEEK_END);
    if (r < 0) { LAST_ERROR = 131; return 0xFFFFFFFFu; }
    if (ARG(2)) wr32(ARG(2), (uint32_t)((uint64_t)r >> 32));
    LAST_ERROR = 0;
    return (uint32_t)r;
}
SHIM(kernel32_SetEndOfFile, 1) {
    Handle *f = hget(ARG(0));
    if (!f || f->type != H_FILE) return 0;
    return ftruncate(f->fd, lseek(f->fd, 0, SEEK_CUR)) == 0;
}
SHIM(kernel32_GetFileSize, 2) {
    Handle *f = hget(ARG(0)); struct stat st;
    if (!f || f->type != H_FILE || fstat(f->fd, &st)) { LAST_ERROR = ERROR_INVALID_HANDLE; return 0xFFFFFFFFu; }
    if (ARG(1)) wr32(ARG(1), (uint32_t)((uint64_t)st.st_size >> 32));
    return (uint32_t)st.st_size;
}
static uint32_t attrs_of(struct stat *st) { return S_ISDIR(st->st_mode) ? 0x10 : 0x80; }   // DIRECTORY / NORMAL
SHIM(kernel32_GetFileAttributesA, 1) {
    char p[1024]; struct stat st;
    if (trace_files < 0) trace_files = getenv("RT_TRACE_FILES") != NULL;
    if (stat(rt_host_path(STR(0), p, sizeof p), &st)) {
        if (trace_files) rt_log("[file] GetFileAttributes %s (\"%s\") -> %s", p, STR(0), strerror(errno));
        LAST_ERROR = file_error(); return 0xFFFFFFFFu;
    }
    if (trace_files) rt_log("[file] GetFileAttributes %s -> 0x%x", p, attrs_of(&st));
    return attrs_of(&st);
}
int rt_may_modify(const char *host, const char *what);   // imports.c
SHIM(kernel32_DeleteFileA, 1) { char p[1024]; rt_host_path(STR(0), p, sizeof p); if (!rt_may_modify(p, "delete")) { LAST_ERROR = 5; return 0; } if (unlink(p)) { LAST_ERROR = file_error(); return 0; } return 1; }
SHIM(kernel32_CreateDirectoryA, 2) {
    char p[1024];
    if (mkdir(rt_host_path(STR(0), p, sizeof p), 0755)) { LAST_ERROR = errno == EEXIST ? ERROR_ALREADY_EXISTS : file_error(); return 0; }
    return 1;
}
SHIM(kernel32_RemoveDirectoryA, 1) { char p[1024]; rt_host_path(STR(0), p, sizeof p); if (!rt_may_modify(p, "remove directory")) { LAST_ERROR = 5; return 0; } if (rmdir(p)) { LAST_ERROR = file_error(); return 0; } return 1; }
SHIM(kernel32_MoveFileA, 2) {
    char a[1024], b[1024]; rt_host_path(STR(0), a, sizeof a); rt_host_path(STR(1), b, sizeof b);
    if (!rt_may_modify(a, "move from") || !rt_may_modify(b, "move to")) { LAST_ERROR = 5; return 0; }
    if (rename(a, b)) { LAST_ERROR = file_error(); return 0; }
    return 1;
}
SHIM(kernel32_CopyFileA, 3) {
    char a[1024], b[1024];
    rt_host_path(STR(0), a, sizeof a); rt_host_path(STR(1), b, sizeof b);
    if (ARG(2) && access(b, F_OK) == 0) { LAST_ERROR = 80; return 0; }
    int in = open(a, O_RDONLY); if (in < 0) { LAST_ERROR = file_error(); return 0; }
    int out = open(b, O_WRONLY | O_CREAT | O_TRUNC, 0644); if (out < 0) { close(in); LAST_ERROR = file_error(); return 0; }
    char buf[65536]; ssize_t r;
    while ((r = read(in, buf, sizeof buf)) > 0) write(out, buf, (size_t)r);
    close(in); close(out);
    return 1;
}
SHIM(kernel32_GetDiskFreeSpaceA, 5) {
    struct statfs s; if (statfs(rt_data_dir[0] ? rt_data_dir : ".", &s)) return 0;
    uint64_t freeb = (uint64_t)s.f_bavail * s.f_bsize, tot = (uint64_t)s.f_blocks * s.f_bsize;
    uint32_t spc = 8, bps = 512, cl = spc * bps;
    if (ARG(1)) wr32(ARG(1), spc);
    if (ARG(2)) wr32(ARG(2), bps);
    if (ARG(3)) wr32(ARG(3), (uint32_t)(freeb / cl > 0xFFFFFFFFull ? 0xFFFFFFFFu : freeb / cl));
    if (ARG(4)) wr32(ARG(4), (uint32_t)(tot / cl > 0xFFFFFFFFull ? 0xFFFFFFFFu : tot / cl));
    return 1;
}
// WIN32_FIND_DATAA: attrs, 3 FILETIMEs, sizeHigh, sizeLow, 2 reserved, cFileName[260], cAlternateFileName[14]
static void unix_to_filetime(time_t t, uint32_t ft) { uint64_t v = ((uint64_t)t + 11644473600ull) * 10000000ull; wr32(ft, (uint32_t)v); wr32(ft + 4, (uint32_t)(v >> 32)); }
static int find_next(Handle *f, uint32_t fd) {
    struct dirent *e;
    while ((e = readdir(f->dir))) {
        if (fnmatch(f->pattern, e->d_name, FNM_CASEFOLD)) continue;
        char full[1400]; struct stat st;
        snprintf(full, sizeof full, "%s/%s", f->dirpath, e->d_name);
        if (stat(full, &st)) continue;
        memset(G2H(fd), 0, 320);
        wr32(fd, attrs_of(&st));
        unix_to_filetime(st.st_birthtime, fd + 4); unix_to_filetime(st.st_atime, fd + 12); unix_to_filetime(st.st_mtime, fd + 20);
        wr32(fd + 28, (uint32_t)((uint64_t)st.st_size >> 32)); wr32(fd + 32, (uint32_t)st.st_size);
        snprintf((char *)G2H(fd + 44), 260, "%s", e->d_name);
        return 1;
    }
    return 0;
}
SHIM(kernel32_FindFirstFileA, 2) {
    char p[1024]; rt_host_path(STR(0), p, sizeof p);
    char *slash = strrchr(p, '/');
    uint32_t h = hnew(H_FIND); Handle *f = hget(h);
    if (slash) { *slash = 0; snprintf(f->dirpath, sizeof f->dirpath, "%s", *p ? p : "/"); snprintf(f->pattern, sizeof f->pattern, "%s", slash + 1); }
    else { snprintf(f->dirpath, sizeof f->dirpath, "."); snprintf(f->pattern, sizeof f->pattern, "%s", p); }
    if (!strcmp(f->pattern, "*.*")) strcpy(f->pattern, "*");
    f->dir = opendir(f->dirpath);
    if (!f->dir || !find_next(f, ARG(1))) { f->type = H_FREE; if (f->dir) closedir(f->dir); f->dir = NULL; LAST_ERROR = ERROR_FILE_NOT_FOUND; return INVALID_HANDLE; }
    return h;
}
SHIM(kernel32_FindNextFileA, 2) {
    Handle *f = hget(ARG(0));
    if (!f || f->type != H_FIND) return 0;
    if (!find_next(f, ARG(1))) { LAST_ERROR = ERROR_NO_MORE_FILES; return 0; }
    return 1;
}
SHIM(kernel32_FindClose, 1) {
    Handle *f = hget(ARG(0));
    if (!f || f->type != H_FIND) return 0;
    if (f->dir) closedir(f->dir);
    f->dir = NULL; f->type = H_FREE;
    return 1;
}
static char cwd_win[260];
SHIM(kernel32_GetCurrentDirectoryA, 2) {
    if (!cwd_win[0]) snprintf(cwd_win, sizeof cwd_win, "%s", rt_game.win_dir);
    uint32_t n = (uint32_t)strlen(cwd_win);
    if (ARG(0) <= n) return n + 1;
    memcpy(G2H(ARG(1)), cwd_win, n + 1);
    return n;
}
SHIM(kernel32_SetCurrentDirectoryA, 1) { snprintf(cwd_win, sizeof cwd_win, "%s", STR(0)); return 1; }

// ---------------- INI files ----------------
static int ini_find(FILE *f, const char *sec, const char *key, char *out, size_t n) {
    char line[1024]; int in = 0;
    while (fgets(line, sizeof line, f)) {
        char *s = line; while (*s == ' ' || *s == '\t') s++;
        s[strcspn(s, "\r\n")] = 0;
        if (*s == '[') { char *e = strchr(s, ']'); if (e) *e = 0; in = !strcasecmp(s + 1, sec); continue; }
        if (!in) continue;
        char *eq = strchr(s, '='); if (!eq) continue;
        *eq = 0; char *k = s; char *ke = eq; while (ke > k && (ke[-1] == ' ' || ke[-1] == '\t')) *--ke = 0;
        if (!strcasecmp(k, key)) { char *v = eq + 1; while (*v == ' ') v++; snprintf(out, n, "%s", v); return 1; }
    }
    return 0;
}
SHIM(kernel32_GetPrivateProfileStringA, 6) {
    const char *sec = STR(0), *key = STR(1), *def = STR(2);
    uint32_t out = ARG(3), n = ARG(4);
    char p[1024], v[1024] = "";
    rt_host_path(STR(5), p, sizeof p);
    FILE *f = fopen(p, "r");
    if (trace_files < 0) trace_files = getenv("RT_TRACE_FILES") != NULL;
    if (trace_files) rt_log("[file] GetPrivateProfileString [%s] %s in %s (%s)", sec ? sec : "", key ? key : "", STR(5), f ? "found file" : strerror(errno));
    int found = f && sec && key && ini_find(f, sec, key, v, sizeof v);
    if (f) fclose(f);
    if (!found) snprintf(v, sizeof v, "%s", def ? def : "");
    // as Windows does: a value in matching quotes comes back without them (key="value" -> value)
    size_t vl = strlen(v);
    if (found && vl >= 2 && (v[0] == '"' || v[0] == '\'') && v[vl - 1] == v[0]) { memmove(v, v + 1, vl - 2); v[vl - 2] = 0; }
    if (!n) return 0;
    size_t len = strlen(v); if (len > n - 1) len = n - 1;
    memcpy(G2H(out), v, len); wr8(out + (uint32_t)len, 0);
    return (uint32_t)len;
}
SHIM(kernel32_WritePrivateProfileStringA, 4) {
    const char *sec = STR(0), *key = STR(1), *val = STR(2);
    char p[1024]; rt_host_path(STR(3), p, sizeof p);
    if (trace_files < 0) trace_files = getenv("RT_TRACE_FILES") != NULL;
    if (trace_files) rt_log("[file] WritePrivateProfileString [%s] %s=%s in %s -> %s", sec ? sec : "", key ? key : "", val ? val : "", STR(3), p);
    FILE *f = fopen(p, "r");
    char *buf = NULL; size_t len = 0;
    if (f) { fseek(f, 0, SEEK_END); len = (size_t)ftell(f); fseek(f, 0, SEEK_SET); buf = malloc(len + 1); len = fread(buf, 1, len, f); buf[len] = 0; fclose(f); }
    FILE *o = fopen(p, "w"); if (!o) { free(buf); return 0; }
    int in = 0, done = 0, seen_sec = 0;
    char *save = NULL;
    for (char *line = buf ? strtok_r(buf, "\n", &save) : NULL; line; line = strtok_r(NULL, "\n", &save)) {
        char *s = line; s[strcspn(s, "\r")] = 0;
        if (*s == '[') {
            if (in && !done && key && val) { fprintf(o, "%s=%s\r\n", key, val); done = 1; }
            char name[256]; snprintf(name, sizeof name, "%s", s + 1); char *e = strchr(name, ']'); if (e) *e = 0;
            in = !strcasecmp(name, sec); if (in) seen_sec = 1;
            if (in && !key) continue;
        } else if (in && key) {
            char *eq = strchr(s, '=');
            if (eq) { char k[256]; snprintf(k, sizeof k, "%.*s", (int)(eq - s), s); if (!strcasecmp(k, key)) { if (val && !done) fprintf(o, "%s=%s\r\n", key, val); done = 1; continue; } }
        } else if (in && !key) continue;
        fprintf(o, "%s\r\n", s);
    }
    if (!done && key && val) { if (!seen_sec || !in) fprintf(o, "[%s]\r\n", sec); fprintf(o, "%s=%s\r\n", key, val); }
    fclose(o); free(buf);
    return 1;
}

// ---------------- memory ----------------
int gvm_taken(uint32_t addr, uint32_t size);
SHIM(kernel32_VirtualAlloc, 4) {
    // MEM_RESERVE at a given address fails when anything is there, the exe's own image included. Fallout: New Vegas's
    // MemoryPool::PlatformReserveHeap tries 0x1000000, 0x2000000, ... until one fails to be taken; accepting
    // 0x1000000 put its pools inside the 16 MiB image's .rdata
    if (ARG(0) && (ARG(2) & 0x2000) && gvm_taken(ARG(0), ARG(1))) { LAST_ERROR = 487; return 0; }   // ERROR_INVALID_ADDRESS
    uint32_t a = gvm_alloc(ARG(0), ARG(1), (ARG(2) & 0x1000) != 0, ARG(3));
    if (!a) LAST_ERROR = 8;   // ERROR_NOT_ENOUGH_MEMORY
    return a;
}
SHIM(kernel32_VirtualFree, 3) {
    if (ARG(2) & 0x8000) return gvm_free(ARG(0));   // MEM_RELEASE
    return 1;                                      // MEM_DECOMMIT: keep the pages
}
SHIM(kernel32_HeapAlloc, 3) {
    uint32_t p = (ARG(1) & 8) ? gcalloc(1, ARG(2)) : gmalloc(ARG(2));   // HEAP_ZERO_MEMORY
    return p;
}
SHIM(kernel32_HeapFree, 3) { gfree(ARG(2)); return 1; }
SHIM(kernel32_GetProcessHeap, 0) { return rt_process_heap; }
SHIM(kernel32_GlobalAlloc, 2) { return (ARG(0) & 0x40) ? gcalloc(1, ARG(1)) : gmalloc(ARG(1)); }
SHIM(kernel32_GlobalFree, 1) { gfree(ARG(0)); return 0; }
SHIM(kernel32_GlobalLock, 1) { return ARG(0); }
SHIM(kernel32_GlobalUnlock, 1) { return 1; }

// ---------------- time ----------------
SHIM(kernel32_QueryPerformanceFrequency, 1) { wr64(ARG(0), 10000000ull); return 1; }
SHIM(kernel32_QueryPerformanceCounter, 1) {
    static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb);
    uint64_t ns = mach_absolute_time() * tb.numer / tb.denom;
    wr64(ARG(0), ns / 100);
    return 1;
}
SHIM(kernel32_GetSystemTimeAsFileTime, 1) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t v = ((uint64_t)ts.tv_sec + 11644473600ull) * 10000000ull + (uint64_t)ts.tv_nsec / 100;
    wr64(ARG(0), v);
    return 0;
}
SHIM(kernel32_FileTimeToLocalFileTime, 2) {
    uint64_t v = rd64(ARG(0)); time_t t = (time_t)(v / 10000000ull - 11644473600ull);
    struct tm lt; localtime_r(&t, &lt);
    wr64(ARG(1), v + (uint64_t)((int64_t)lt.tm_gmtoff * 10000000ll));
    return 1;
}
SHIM(kernel32_FileTimeToSystemTime, 2) {
    uint64_t v = rd64(ARG(0)); time_t t = (time_t)(v / 10000000ull - 11644473600ull);
    struct tm g; gmtime_r(&t, &g);
    uint32_t st = ARG(1);
    wr16(st, (uint16_t)(g.tm_year + 1900)); wr16(st + 2, (uint16_t)(g.tm_mon + 1)); wr16(st + 4, (uint16_t)g.tm_wday);
    wr16(st + 6, (uint16_t)g.tm_mday); wr16(st + 8, (uint16_t)g.tm_hour); wr16(st + 10, (uint16_t)g.tm_min);
    wr16(st + 12, (uint16_t)g.tm_sec); wr16(st + 14, (uint16_t)((v / 10000) % 1000));
    return 1;
}

// ---------------- process / system ----------------
static uint32_t cmdline_a;
extern char rt_cmdline[1024];
SHIM(kernel32_GetCommandLineA, 0) { if (!cmdline_a) cmdline_a = gstrdup(rt_cmdline); return cmdline_a; }
static int dll_known(const char *n); static uint32_t dll_load(const char *n);   // below (batch 2)
SHIM(kernel32_GetModuleHandleA, 1) {
    const char *n = STR(0);
    if (!n || !strcasecmp(n, rt_game.exe)) return gimage_base;
    if (dll_known(n)) return dll_load(n);   // system DLLs are always "loaded"
    LAST_ERROR = 126; return 0;
}
SHIM(kernel32_GetModuleHandleW, 1) {
    char n[260]; if (!ARG(0)) return gimage_base;
    w_to_utf8(WSTR(0), n, sizeof n);
    if (!strcasecmp(n, rt_game.exe)) return gimage_base;
    if (dll_known(n)) return dll_load(n);
    LAST_ERROR = 126; return 0;
}
SHIM(kernel32_K32GetModuleFileNameExA, 4) {
    char p[512]; snprintf(p, sizeof p, "%s\\%s", rt_game.win_dir, rt_game.exe);
    uint32_t n = ARG(3); size_t len = strlen(p); if (len >= n) len = n - 1;
    memcpy(G2H(ARG(2)), p, len); wr8(ARG(2) + (uint32_t)len, 0);
    return (uint32_t)len;
}
SHIM(kernel32_GetStartupInfoW, 1) { memset(G2H(ARG(0)), 0, 68); wr32(ARG(0), 68); return 0; }
SHIM(kernel32_GetSystemInfo, 1) {
    uint32_t s = ARG(0); memset(G2H(s), 0, 36);
    wr16(s, 0);                // PROCESSOR_ARCHITECTURE_INTEL
    wr32(s + 4, 0x1000);       // page size
    wr32(s + 8, 0x10000); wr32(s + 12, 0x7FFEFFFF);
    wr32(s + 16, 0xFF);        // active processor mask
    wr32(s + 20, 8);           // processors
    wr32(s + 24, 586);
    wr32(s + 28, 0x10000);     // allocation granularity
    wr16(s + 32, 6); wr16(s + 34, 0x2A07);
    return 0;
}
SHIM(kernel32_IsProcessorFeaturePresent, 1) {
    switch (ARG(0)) {
    case 1: case 2: case 3: case 6: case 7: case 8: case 10: case 13: case 23: return 1;   // FP, MMX, XMMI, XMMI64, SSE3, fastfail...
    default: return 0;
    }
}
SHIM(kernel32_SetUnhandledExceptionFilter, 1) { return 0; }
SHIM(kernel32_DebugBreak, 0) { rt_log("[k32] DebugBreak from guest"); return 0; }
SHIM(kernel32_GetLastError, 0) { return LAST_ERROR; }
SHIM(kernel32_GetUserDefaultLangID, 0) { return 0x0409; }
// (OSVERSIONINFOEXA *, DWORD typeMask, DWORDLONG conditionMask): the 64-bit mask takes two stack slots
SHIM(kernel32_VerifyVersionInfoA, 4) { return 1; }   // "at least" checks: we are a modern Windows
RAWSHIM(kernel32_VerSetConditionMask) {   // (ULONGLONG mask, DWORD type, BYTE cond) -> ULONGLONG, stdcall 16 bytes
    uint64_t m = ARG64(0); uint32_t type = ARG(2); uint8_t cond = (uint8_t)ARG(3);
    for (int k = 0; k < 8; k++) if (type & (1u << k)) m |= (uint64_t)(cond & 7) << (3 * k);
    c->eax = (uint32_t)m; c->edx = (uint32_t)(m >> 32); c->esp += 16;
}
SHIM(kernel32_ExitProcess, 1) { rt_log("[k32] ExitProcess(%u)", ARG(0)); com_callsites_dump(); fflush(NULL); _exit((int)ARG(0)); }
SHIM(kernel32_CreateProcessA, 10) { LAST_ERROR = 2; return 0; }
SHIM(kernel32_MultiByteToWideChar, 6) {
    uint32_t src = ARG(2), dst = ARG(4); int32_t sl = (int32_t)ARG(3), dl = (int32_t)ARG(5);
    const char *s = gp(src); if (!s) return 0;
    size_t n = sl < 0 ? strlen(s) + 1 : (size_t)sl;
    uint16_t *tmp = malloc((n + 1) * 2 + 8);
    // CP_ACP/1252 and UTF-8: decode UTF-8 when it's valid, else Latin-1
    char *z = malloc(n + 1); memcpy(z, s, n); z[n] = 0;
    size_t k = 0;
    if (ARG(0) == 65001) { utf8_to_w(z, tmp, n + 2); k = w_len(tmp); if (sl < 0 || (n && !s[n - 1])) k++; }
    else { for (size_t i = 0; i < n; i++) tmp[k++] = (uint8_t)s[i]; }
    free(z);
    if (!dl) { free(tmp); return (uint32_t)k; }
    if ((size_t)dl < k) { free(tmp); LAST_ERROR = 122; return 0; }
    memcpy(G2H(dst), tmp, k * 2);
    free(tmp);
    return (uint32_t)k;
}

// ---------------- added for MSVC 2012 (v110) games: Blacklight: Retribution ----------------
SHIM(kernel32_EncodePointer, 1) { return ARG(0); }   // no pointer obfuscation: decode is the identity too
SHIM(kernel32_DecodePointer, 1) { return ARG(0); }
SHIM(kernel32_IsDebuggerPresent, 0) { return 0; }
SHIM(kernel32_SetLastError, 1) { LAST_ERROR = ARG(0); return 0; }
SHIM(kernel32_GetTickCount, 0) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000ull + ts.tv_nsec / 1000000);
}
SHIM(kernel32_GetCurrentThread, 0) { return 0xFFFFFFFEu; }   // pseudo handle, as on Windows
SHIM(kernel32_SetErrorMode, 1) { return 0; }
SHIM(kernel32_SetCriticalSectionSpinCount, 2) { return 0; }
SHIM(kernel32_SetThreadAffinityMask, 2) { return 1; }
SHIM(kernel32_GetStdHandle, 1) { return 0xFFFFFFFFu; }   // no console: INVALID_HANDLE_VALUE
// FILE_TYPE_DISK for an open file: the MSVC CRT's _sopen (fopen) closes the handle and fails when the type is
// FILE_TYPE_UNKNOWN (Fallout: New Vegas opens its BSA archives with fopen_s). Other handles: unknown, no error
SHIM(kernel32_GetFileType, 1) {
    Handle *h = hget(ARG(0));
    if (h && h->type == H_FILE) return 1;          // FILE_TYPE_DISK
    if (!h) LAST_ERROR = ERROR_INVALID_HANDLE;
    else LAST_ERROR = 0;
    return 0;                                      // FILE_TYPE_UNKNOWN
}

// interlocked operations on guest memory (guest threads are host threads, so these must be real atomics)
#define GATOM(a) ((uint32_t *)G2H(a))
SHIM(kernel32_InterlockedIncrement, 1) { return __atomic_add_fetch(GATOM(ARG(0)), 1, __ATOMIC_SEQ_CST); }
SHIM(kernel32_InterlockedDecrement, 1) { return __atomic_sub_fetch(GATOM(ARG(0)), 1, __ATOMIC_SEQ_CST); }
SHIM(kernel32_InterlockedExchange, 2) { return __atomic_exchange_n(GATOM(ARG(0)), (uint32_t)ARG(1), __ATOMIC_SEQ_CST); }
SHIM(kernel32_InterlockedExchangeAdd, 2) { return __atomic_fetch_add(GATOM(ARG(0)), (uint32_t)ARG(1), __ATOMIC_SEQ_CST); }
SHIM(kernel32_InterlockedCompareExchange, 3) {   // (dest, exchange, comparand) -> the initial value
    uint32_t expected = (uint32_t)ARG(2);
    __atomic_compare_exchange_n(GATOM(ARG(0)), &expected, (uint32_t)ARG(1), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}

// thread-local storage: every guest thread runs on its own host thread
#define TLS_SLOTS 1088
static uint8_t tls_used[TLS_SLOTS];
static pthread_mutex_t tls_mu = PTHREAD_MUTEX_INITIALIZER;
static __thread uint32_t tls_val[TLS_SLOTS];
static uint32_t tls_gen[TLS_SLOTS];   // see TlsGetValue
SHIM(kernel32_TlsAlloc, 0) {
    pthread_mutex_lock(&tls_mu);
    for (uint32_t i = 0; i < TLS_SLOTS; i++) if (!tls_used[i]) { tls_used[i] = 1; __atomic_add_fetch(&tls_gen[i], 1, __ATOMIC_RELEASE); pthread_mutex_unlock(&tls_mu); return i; }
    pthread_mutex_unlock(&tls_mu);
    return 0xFFFFFFFFu;   // TLS_OUT_OF_INDEXES
}
SHIM(kernel32_TlsFree, 1) { uint32_t i = ARG(0); if (i >= TLS_SLOTS) return 0; tls_used[i] = 0; return 1; }
// Windows clears a slot in every thread when it is freed (a reallocated index reads NULL everywhere): each slot has a
// generation, bumped by TlsAlloc; a thread's value counts only if it was stored under the slot's current generation
static __thread uint32_t tls_val_gen[TLS_SLOTS];
SHIM(kernel32_TlsGetValue, 1) {
    uint32_t i = ARG(0); if (i >= TLS_SLOTS) { LAST_ERROR = 87; return 0; }
    LAST_ERROR = 0;
    static int nogen = -1; if (nogen < 0) nogen = getenv("RT_TLS_NOGEN") != NULL;   // debugging: old behaviour
    if (nogen) return tls_val[i];
    return tls_val_gen[i] == __atomic_load_n(&tls_gen[i], __ATOMIC_ACQUIRE) ? tls_val[i] : 0;
}
SHIM(kernel32_TlsSetValue, 2) {
    uint32_t i = ARG(0); if (i >= TLS_SLOTS) { LAST_ERROR = 87; return 0; }
    tls_val[i] = ARG(1); tls_val_gen[i] = __atomic_load_n(&tls_gen[i], __ATOMIC_ACQUIRE);
    return 1;
}

SHIM(kernel32_lstrlenA, 1) { const char *s = STR(0); return s ? (uint32_t)strlen(s) : 0; }
SHIM(kernel32_lstrlenW, 1) { return (uint32_t)w_len(WSTR(0)); }
SHIM(kernel32_GetCommandLineW, 0) {
    static uint32_t w;
    if (!w) { size_t n = strlen(rt_cmdline) + 1; w = gcalloc((uint32_t)n, 2); utf8_to_w(rt_cmdline, G2H(w), n); }
    return w;
}
SHIM(kernel32_WideCharToMultiByte, 8) {   // (cp, flags, wsrc, wlen, dst, dlen, defchar, useddef): UTF-8, else Latin-1
    const uint16_t *s = WSTR(2); if (!s) return 0;
    int32_t sl = (int32_t)ARG(3), dl = (int32_t)ARG(5);
    size_t n = sl < 0 ? w_len(s) + 1 : (size_t)sl;
    char *tmp = malloc(n * 4 + 8); size_t k = 0;
    if (ARG(0) == 65001) {
        uint16_t *z = malloc((n + 1) * 2); memcpy(z, s, n * 2); z[n] = 0;
        w_to_utf8(z, tmp, n * 4 + 8); k = strlen(tmp); if (sl < 0 || (n && !s[n - 1])) k++;
        free(z);
    } else for (size_t i = 0; i < n; i++) tmp[k++] = s[i] < 256 ? (char)s[i] : '?';
    if (ARG(7)) wr32(ARG(7), 0);
    if (!dl) { free(tmp); return (uint32_t)k; }
    if ((size_t)dl < k) { free(tmp); LAST_ERROR = 122; return 0; }
    memcpy(G2H(ARG(4)), tmp, k); free(tmp);
    return (uint32_t)k;
}
SHIM(kernel32_GetVersionExW, 1) {   // OSVERSIONINFO(EX)W: report Windows 7 SP1 (6.1.7601)
    uint32_t p = ARG(0); if (!p) return 0;
    wr32(p + 4, 6); wr32(p + 8, 1); wr32(p + 12, 7601); wr32(p + 16, 2);
    memset(G2H(p + 20), 0, 256); utf8_to_w("Service Pack 1", G2H(p + 20), 128);
    if (rd32(p) >= 284) { wr16(p + 276, 1); wr16(p + 278, 0); wr16(p + 280, 0x0100); wr8(p + 282, 1); }   // SP 1.0, workstation
    return 1;
}
SHIM(kernel32_OutputDebugStringW, 1) { char b[1024]; w_to_utf8(WSTR(0), b, sizeof b); rt_log("[dbg] %s", b); return 0; }
SHIM(kernel32_GlobalMemoryStatusEx, 1) {   // MEMORYSTATUSEX, sized for a 32-bit large-address-aware process
    uint32_t p = ARG(0); if (!p) return 0;
    wr32(p + 4, 30);
    wr64(p + 8, 16ull << 30); wr64(p + 16, 12ull << 30);      // physical
    wr64(p + 24, 32ull << 30); wr64(p + 32, 24ull << 30);     // page file
    wr64(p + 40, 4ull << 30); wr64(p + 48, 3ull << 30);       // virtual address space
    wr64(p + 56, 0);
    return 1;
}
static void systemtime(uint32_t p, int local) {   // SYSTEMTIME: 8 WORDs
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    struct tm t; time_t s = ts.tv_sec; if (local) localtime_r(&s, &t); else gmtime_r(&s, &t);
    wr16(p, (uint16_t)(t.tm_year + 1900)); wr16(p + 2, (uint16_t)(t.tm_mon + 1)); wr16(p + 4, (uint16_t)t.tm_wday);
    wr16(p + 6, (uint16_t)t.tm_mday); wr16(p + 8, (uint16_t)t.tm_hour); wr16(p + 10, (uint16_t)t.tm_min);
    wr16(p + 12, (uint16_t)t.tm_sec); wr16(p + 14, (uint16_t)(ts.tv_nsec / 1000000));
}
SHIM(kernel32_GetLocalTime, 1) { if (ARG(0)) systemtime(ARG(0), 1); return 0; }
SHIM(kernel32_GetSystemTime, 1) { if (ARG(0)) systemtime(ARG(0), 0); return 0; }
SHIM(kernel32_GetTimeZoneInformation, 1) { if (ARG(0)) memset(G2H(ARG(0)), 0, 172); return 0; }   // TIME_ZONE_ID_UNKNOWN, UTC

// ---------------- batch 2 (Blacklight: Retribution): modules, wide-string files/paths, misc ----------------
// DLLs: a DLL is "loadable" when the runtime implements some of its exports (GetProcAddress resolves through the
// same shim tables); anything else (d3d11, dxgi, nvapi, atiadlxx, PhysXLoader...) fails like a missing DLL, so the
// game takes its fallback path. RT_DLL_TRACE=1 logs every request.
static char dll_names[64][64]; static int ndlls;
const RtModule *rt_module_find(const char *name); const RtModule *rt_module_at(uint32_t base);   // rt32.c
uint32_t rt_module_export(const RtModule *m, const char *name, uint32_t ord);
static int dll_known(const char *n) {
    if (rt_module_find(n)) return 1;
    static const char *ok[] = {"kernel32", "user32", "gdi32", "advapi32", "shell32", "ole32", "oleaut32", "winmm",
        "ws2_32", "wsock32", "dinput8", "xinput1_3", "xinput1_4", "xinput9_1_0", "d3d9", "d3dx9_43", "steam_api",
        "dsound", "imm32", "iphlpapi", "psapi", "dbghelp", "msvcr110", "msvcp110", "x3daudio1_7", "xapofx1_5", "wininet",
        "dxgi", "d3d11", "opengl32", "physxloader", 0};   // the last four: delay-loaded, functions that fail politely (misc.c)
    char b[64]; snprintf(b, sizeof b, "%s", n);
    char *s = strrchr(b, '\\'); if (s) memmove(b, s + 1, strlen(s + 1) + 1);
    size_t l = strlen(b); if (l > 4 && !strcasecmp(b + l - 4, ".dll")) b[l - 4] = 0;
    for (int i = 0; ok[i]; i++) if (!strcasecmp(b, ok[i])) return 1;
    return 0;
}
static uint32_t dll_load(const char *n) {
    static int trace = -1; if (trace < 0) trace = getenv("RT_DLL_TRACE") != NULL;
    if (!n) { LAST_ERROR = 87; return 0; }
    // a full path into the system folder means the system DLL even when a game DLL of that name is loaded (a proxy
    // dinput8.dll loads the real one from there)
    int system = strcasestr(n, "\\system32\\") || strcasestr(n, "\\syswow64\\");
    if (system) { const char *b = strrchr(n, '\\'); n = b ? b + 1 : n; }
    if (!system) { const RtModule *m = rt_module_find(n); if (m) { if (trace) rt_log("[dll] LoadLibrary %s -> module at 0x%x", n, m->base); return m->base; } }
    if (!dll_known(n)) { if (trace) rt_log("[dll] LoadLibrary %s -> not available", n); LAST_ERROR = 126; return 0; }
    for (int i = 0; i < ndlls; i++) if (!strcasecmp(dll_names[i], n)) return 0x7FF00000u + 0x10000u * (uint32_t)i;
    if (ndlls >= 64) { LAST_ERROR = 8; return 0; }
    snprintf(dll_names[ndlls], 64, "%s", n);
    if (trace) rt_log("[dll] LoadLibrary %s -> handle %d", n, ndlls);
    return 0x7FF00000u + 0x10000u * (uint32_t)ndlls++;
}
SHIM(kernel32_LoadLibraryA, 1) { return dll_load(STR(0)); }
SHIM(kernel32_LoadLibraryExA, 3) { return dll_load(STR(0)); }
SHIM(kernel32_LoadLibraryW, 1) { char n[260]; if (!ARG(0)) return 0; w_to_utf8(WSTR(0), n, sizeof n); return dll_load(n); }
SHIM(kernel32_FreeLibrary, 1) { return 1; }
SHIM(kernel32_GetProcAddress, 2) {
    uint32_t h = ARG(0), name = ARG(1);
    const char *dll = NULL;
    if (h >= 0x7FF00000u && (h - 0x7FF00000u) / 0x10000u < (uint32_t)ndlls) dll = dll_names[(h - 0x7FF00000u) / 0x10000u];
    { const RtModule *m = rt_module_at(h);
      if (m) {   // a recompiled DLL: its export (by name or ordinal)
          uint32_t va = name < 0x10000u ? rt_module_export(m, NULL, name) : rt_module_export(m, (const char *)G2H(name), 0);
          if (!va) LAST_ERROR = 127;
          return va;
      } }
    if (name < 0x10000u) { LAST_ERROR = 127; return 0; }   // by ordinal: not supported
    const char *n = G2H(name);
    gfn f = rt_import_by_name(dll, n);
    if (!f && dll) {   // any shim the runtime has (I_<dll>_<name>), even if the game itself never imports it
        char sym[256], d[64]; snprintf(d, sizeof d, "%s", dll);
        char *dot = strrchr(d, '.'); if (dot && !strcasecmp(dot, ".dll")) *dot = 0;
        for (char *p = d; *p; p++) *p = (char)tolower(*p);
        int crt = !strncmp(d, "msvcr", 5) || !strncmp(d, "msvcp", 5) || !strncmp(d, "ucrtbase", 8) || !strncmp(d, "vcruntime", 9) || !strncmp(d, "api-ms-win-crt-", 15);
        snprintf(sym, sizeof sym, "I_%s_%s", crt ? "crt" : d, n);
        for (char *p = sym; *p; p++) if (!isalnum((unsigned char)*p) && *p != '_') *p = '_';
        f = (gfn)dlsym(RTLD_DEFAULT, sym);
    }
    if (!f) { static int trace = -1; if (trace < 0) trace = getenv("RT_DLL_TRACE") != NULL;
              if (trace) rt_log("[dll] GetProcAddress %s!%s -> not found", dll ? dll : "?", n);
              LAST_ERROR = 127; return 0; }
    return rt_host_fn(f, n);
}
SHIM(kernel32_GetModuleFileNameW, 3) {   // (module, buf, size): the exe (or a recompiled DLL) in the Windows install folder
    const RtModule *m = ARG(0) ? rt_module_at(ARG(0)) : NULL;
    char p[512]; snprintf(p, sizeof p, "%s\\%s", rt_game.win_dir, m ? m->name : rt_game.exe);
    uint16_t w[512]; utf8_to_w(p, w, 512);
    uint32_t n = ARG(2), len = (uint32_t)w_len(w); if (!n) return 0;
    if (len >= n) { len = n - 1; LAST_ERROR = 122; }
    memcpy(G2H(ARG(1)), w, len * 2); wr16(ARG(1) + 2 * len, 0);
    return len;
}

// run another shim with its own argument frame below ours (the caller's return address and arguments stay intact)
static uint32_t call_a(CPU *c, void (*fn)(CPU *), int n, const uint32_t *args) {
    uint32_t sp = c->esp; c->esp = sp - 4u * (uint32_t)(n + 1);
    wr32(c->esp, rd32(sp));
    for (int i = 0; i < n; i++) wr32(c->esp + 4 + 4u * (uint32_t)i, args[i]);
    fn(c); c->esp = sp; return c->eax;
}
// W -> A forwarding: convert the listed string arguments into guest scratch, patch them into the stack slots and
// run the A shim (which pops the same arguments), then free the copies
static void fwd_w(CPU *c, void (*a_fn)(CPU *), int nstr, const int *idx) {
    uint32_t tmp[4] = {0};
    for (int k = 0; k < nstr; k++) {
        uint32_t slot = c->esp + 4 + 4 * (uint32_t)idx[k], w = rd32(slot);
        if (!w) continue;
        size_t n = w_len(G2H(w)); char *b = malloc(n * 4 + 1); w_to_utf8(G2H(w), b, n * 4 + 1);
        tmp[k] = gstrdup(b); free(b); wr32(slot, tmp[k]);
    }
    a_fn(c);
    for (int k = 0; k < nstr; k++) if (tmp[k]) gfree(tmp[k]);
}
void I_kernel32_CreateFileA(CPU *); void I_kernel32_GetFileAttributesA(CPU *); void I_kernel32_DeleteFileA(CPU *);
void I_kernel32_CreateDirectoryA(CPU *); void I_kernel32_RemoveDirectoryA(CPU *); void I_kernel32_MoveFileA(CPU *);
void I_kernel32_CopyFileA(CPU *); void I_kernel32_SetCurrentDirectoryA(CPU *);
#define FWD_W(name, ...) void I_kernel32_##name##W(CPU *c) { static const int ix[] = {__VA_ARGS__}; \
    fwd_w(c, I_kernel32_##name##A, (int)(sizeof ix / sizeof ix[0]), ix); }
FWD_W(CreateFile, 0) FWD_W(GetFileAttributes, 0) FWD_W(DeleteFile, 0) FWD_W(CreateDirectory, 0)
FWD_W(RemoveDirectory, 0) FWD_W(MoveFile, 0, 1) FWD_W(CopyFile, 0, 1) FWD_W(SetCurrentDirectory, 0)
SHIM(kernel32_SetFileAttributesW, 2) { return 1; }
SHIM(kernel32_FlushFileBuffers, 1) { return 1; }
SHIM(kernel32_GetFileSizeEx, 2) {   // via GetFileSize(h, &high)
    void I_kernel32_GetFileSize(CPU *);
    uint32_t h = ARG(0), out = ARG(1), hi = gcalloc(1, 4);
    uint32_t a[2] = {h, hi}; uint32_t lo = call_a(c, I_kernel32_GetFileSize, 2, a); uint32_t high = rd32(hi); gfree(hi);
    if (lo == 0xFFFFFFFFu && LAST_ERROR) return 0;
    wr32(out, lo); wr32(out + 4, high); return 1;
}
SHIM(kernel32_GetCurrentDirectoryW, 2) {
    void I_kernel32_GetCurrentDirectoryA(CPU *);
    uint32_t n = ARG(0), buf = ARG(1), tmp = gmalloc(1024);
    uint32_t a[2] = {1024, tmp}; call_a(c, I_kernel32_GetCurrentDirectoryA, 2, a);
    uint16_t w[1024]; utf8_to_w(G2H(tmp), w, 1024); gfree(tmp);
    uint32_t len = (uint32_t)w_len(w);
    if (n <= len) return len + 1;
    memcpy(G2H(buf), w, (len + 1) * 2); return len;
}
static uint32_t full_path(const char *in, char *out, size_t cap) {   // relative -> under the current directory
    void I_kernel32_GetCurrentDirectoryA(CPU *);
    if (!in) return 0;
    if ((in[0] && in[1] == ':') || in[0] == '\\' || in[0] == '/') snprintf(out, cap, "%s", in);
    else {
        CPU *c = rt_cpu(); uint32_t tmp = gmalloc(1024);
        uint32_t a[2] = {1024, tmp}, ea = c->eax; call_a(c, I_kernel32_GetCurrentDirectoryA, 2, a); c->eax = ea;
        snprintf(out, cap, "%s\\%s", (char *)G2H(tmp), in); gfree(tmp);
    }
    for (char *p = out; *p; p++) if (*p == '/') *p = '\\';
    return (uint32_t)strlen(out);
}
SHIM(kernel32_GetFullPathNameA, 4) {
    char p[1024]; uint32_t len = full_path(STR(0), p, sizeof p);
    if (ARG(1) <= len) return len + 1;
    memcpy(G2H(ARG(2)), p, len + 1);
    if (ARG(3)) { char *s = strrchr(G2H(ARG(2)), '\\'); wr32(ARG(3), s ? hg(s + 1) : ARG(2)); }
    return len;
}
SHIM(kernel32_GetFullPathNameW, 4) {
    char a[1024], p[1024]; if (!ARG(0)) return 0; w_to_utf8(WSTR(0), a, sizeof a);
    full_path(a, p, sizeof p);
    uint16_t w[1024]; utf8_to_w(p, w, 1024); uint32_t len = (uint32_t)w_len(w);
    if (ARG(1) <= len) return len + 1;
    memcpy(G2H(ARG(2)), w, (len + 1) * 2);
    if (ARG(3)) { uint32_t last = 0; for (uint32_t i = 0; i < len; i++) if (w[i] == '\\') last = i + 1; wr32(ARG(3), ARG(2) + 2 * last); }
    return len;
}
SHIM(kernel32_GetTempPathW, 2) {
    uint16_t w[64]; utf8_to_w("C:\\Temp\\", w, 64); uint32_t len = (uint32_t)w_len(w);
    if (ARG(0) <= len) return len + 1;
    memcpy(G2H(ARG(1)), w, (len + 1) * 2); return len;
}
SHIM(kernel32_GetEnvironmentVariableW, 3) { LAST_ERROR = 203; return 0; }   // ERROR_ENVVAR_NOT_FOUND
SHIM(kernel32_ExpandEnvironmentStringsA, 3) {
    const char *s = STR(0); uint32_t n = (uint32_t)strlen(s) + 1;
    if (ARG(2) >= n) memcpy(G2H(ARG(1)), s, n);
    return n;
}
SHIM(kernel32_GetComputerNameW, 2) {
    uint16_t w[16]; utf8_to_w("MAC", w, 16); uint32_t len = 3;
    if (rd32(ARG(1)) <= len) { wr32(ARG(1), len + 1); LAST_ERROR = 111; return 0; }
    memcpy(G2H(ARG(0)), w, 8); wr32(ARG(1), len); return 1;
}
SHIM(kernel32_GetProcessId, 1) { return 1000; }
SHIM(kernel32_GetLocaleInfoW, 4) {   // English (US) for whatever is asked; enough for locale-name probes
    uint16_t w[16]; utf8_to_w("en-US", w, 16); uint32_t len = 6;
    if (!ARG(3)) return len;
    if (ARG(3) < len) { LAST_ERROR = 122; return 0; }
    memcpy(G2H(ARG(2)), w, len * 2); return len;
}
SHIM(kernel32_CompareStringA, 6) {   // (lcid, flags, s1, n1, s2, n2) -> 1 less, 2 equal, 3 greater
    const char *a = STR(2), *b = STR(4); int32_t na = (int32_t)ARG(3), nb = (int32_t)ARG(5);
    size_t la = na < 0 ? strlen(a) : (size_t)na, lb = nb < 0 ? strlen(b) : (size_t)nb;
    int r = (ARG(1) & 1) ? strncasecmp(a, b, la < lb ? la : lb) : strncmp(a, b, la < lb ? la : lb);
    if (!r) r = (la > lb) - (la < lb);
    return r < 0 ? 1 : r > 0 ? 3 : 2;
}
SHIM(kernel32_FormatMessageA, 7) { return 0; }
SHIM(kernel32_FormatMessageW, 7) { return 0; }
SHIM(kernel32_LocalFree, 1) { return 0; }
// [addr, addr+n) readable in this process (guest memory is a reservation: most of it faults)
#include <mach/mach.h>
static int host_readable(const void *addr, size_t n) {
    mach_vm_address_t a = (mach_vm_address_t)(uintptr_t)addr; mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info; mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64; mach_port_t obj;
    if (mach_vm_region(mach_task_self(), &a, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &cnt, &obj) != KERN_SUCCESS) return 0;
    return a <= (mach_vm_address_t)(uintptr_t)addr && (mach_vm_address_t)(uintptr_t)addr + n <= a + size && (info.protection & VM_PROT_READ);
}
SHIM(kernel32_RaiseException, 4) {   // (code, flags, nargs, args)
    if (ARG(0) == 0x406D1388u) {        // MSVC SetThreadName: only a debugger catches it; name the host thread and go on
        uint32_t a = ARG(3);
        if (a && ARG(2) >= 3 && rd32(a) == 0x1000 && rd32(a + 4)) {
            char name[64]; snprintf(name, sizeof name, "%s", (const char *)G2H(rd32(a + 4)));
            uint32_t tid = rd32(a + 8);
            { void rt_hitch_thread_name(uint32_t tid, const char *name); rt_hitch_thread_name(tid == 0xFFFFFFFFu ? rt_thread()->tid : tid, name); }
            if (tid == 0xFFFFFFFFu || tid == rt_thread()->tid) pthread_setname_np(name);
            rt_log("[k32] thread 0x%x is \"%s\"", tid == 0xFFFFFFFFu ? rt_thread()->tid : tid, name);
        }
        return 0;
    }
    {   // the error text is usually somewhere on the stack (Unreal's appErrorf passes its message down): log any
        // pointer there to a readable string, UTF-16 or 8-bit
        int shown = 0;
        for (int k = 0; k < 512 && shown < 8; k++) {
            uint32_t v = rd32(c->esp + 4u * (uint32_t)k);
            if (v < 0x10000u || v >= 0xFFFF0000u) continue;
            if (!host_readable(G2H(v), 400)) continue;
            const uint16_t *w = (const uint16_t *)G2H(v); char t[200]; size_t n = 0;
            while (n < 190 && w[n] >= 32 && w[n] < 127) { t[n] = (char)w[n]; n++; }
            if (n >= 12 && w[n] == 0) { t[n] = 0; rt_log("[rt]   stack string (UTF-16) at 0x%x: %s", v, t); shown++; continue; }
            const char *a8 = (const char *)G2H(v); n = 0;
            while (n < 190 && a8[n] >= 32 && a8[n] < 127) n++;
            if (n >= 16 && a8[n] == 0) { rt_log("[rt]   stack string at 0x%x: %.190s", v, a8); shown++; }
        }
    }
    rt_fatal("RaiseException(code 0x%x, flags 0x%x) from 0x%x", ARG(0), ARG(1), rd32(c->esp));
}
SHIM(kernel32_RtlCaptureStackBackTrace, 4) { return 0; }
SHIM(kernel32_RtlCaptureContext, 1) { return 0; }
SHIM(kernel32_SuspendThread, 1) { return 0; }
SHIM(kernel32_WaitForMultipleObjectsEx, 5) {
    void I_kernel32_WaitForMultipleObjects(CPU *);
    uint32_t a[4] = {ARG(0), ARG(1), ARG(2), ARG(3)};   // the 4-argument version, without "alertable"
    return call_a(c, I_kernel32_WaitForMultipleObjects, 4, a);
}
SHIM(kernel32_PulseEvent, 1) { return 1; }
SHIM(kernel32_CreateEventW, 4) {
    void I_kernel32_CreateEventA(CPU *);
    uint32_t nm = 0; if (ARG(3)) { char b[260]; w_to_utf8(WSTR(3), b, sizeof b); nm = gstrdup(b); }
    uint32_t a[4] = {ARG(0), ARG(1), ARG(2), nm}; uint32_t h = call_a(c, I_kernel32_CreateEventA, 4, a);
    if (nm) gfree(nm); return h;
}
SHIM(kernel32_OpenEventW, 3) { LAST_ERROR = 2; return 0; }
SHIM(kernel32_OpenProcess, 3) { LAST_ERROR = 5; return 0; }
SHIM(kernel32_GetExitCodeProcess, 2) { if (ARG(1)) wr32(ARG(1), 0); return 1; }
SHIM(kernel32_CreateProcessW, 10) { LAST_ERROR = 2; return 0; }
SHIM(kernel32_PeekNamedPipe, 6) { return 0; }
SHIM(kernel32_VerifyVersionInfoW, 4) { return 1; }
SHIM(kernel32_GetFileTime, 4) { for (int i = 1; i <= 3; i++) if (ARG(i)) wr64(ARG(i), 0); return 1; }
SHIM(kernel32_SystemTimeToFileTime, 2) {
    uint32_t s = ARG(0); struct tm t = {0};
    t.tm_year = rd16(s) - 1900; t.tm_mon = rd16(s + 2) - 1; t.tm_mday = rd16(s + 6);
    t.tm_hour = rd16(s + 8); t.tm_min = rd16(s + 10); t.tm_sec = rd16(s + 12);
    int64_t secs = (int64_t)timegm(&t);
    wr64(ARG(1), (uint64_t)(secs + 11644473600ll) * 10000000ull + rd16(s + 14) * 10000ull);
    return 1;
}
// resources of the exe (module 0 or the image base): the .rsrc tree is type -> name -> language, each level an
// IMAGE_RESOURCE_DIRECTORY (16 bytes; named count at +12, id count at +14) followed by 8-byte entries
// {name or id, offset}; a high bit in the offset means "subdirectory", in the name "string at this offset"
// (u16 length + UTF-16). The HRSRC returned is the guest address of the IMAGE_RESOURCE_DATA_ENTRY {rva, size, ...}.
static uint32_t rsrc_root(uint32_t mod) {
    uint32_t base = rd32(rt_peb + 0x08);
    if (mod && mod != base) return 0;
    uint32_t pe = base + rd32(base + 0x3C);
    if (rd32(pe) != 0x4550) return 0;
    uint32_t rva = rd32(pe + 0x18 + 0x60 + 2 * 8);   // optional header (PE32) data directory 2: resources
    return rva ? base + rva : 0;
}
static uint32_t rsrc_find(uint32_t root, uint32_t dir, uint32_t key) {   // -> the matching entry's offset field, or 0
    uint32_t named = rd16(dir + 12), ids = rd16(dir + 14);
    int is_id = (key >> 16) == 0; uint32_t id = key;
    const uint16_t *w = is_id ? NULL : (const uint16_t *)G2H(key);
    if (w && w[0] == '#') { id = 0; for (w++; *w >= '0' && *w <= '9'; w++) id = id * 10 + (*w - '0'); is_id = 1; }
    for (uint32_t i = 0; i < named + ids; i++) {
        uint32_t e = dir + 16 + i * 8, n = rd32(e);
        if (is_id) { if (!(n & 0x80000000u) && n == id) return rd32(e + 4); continue; }
        if (!(n & 0x80000000u)) continue;
        uint32_t str = root + (n & 0x7FFFFFFFu), len = rd16(str), k = 0;
        for (; k < len && w[k] && towupper(w[k]) == towupper(rd16(str + 2 + k * 2)); k++) {}
        if (k == len && !w[k]) return rd32(e + 4);
    }
    return 0;
}
SHIM(kernel32_FindResourceW, 3) {   // (module, name, type)
    uint32_t root = rsrc_root(ARG(0)), o;
    if (!root) { LAST_ERROR = 1812; return 0; }                                       // ERROR_RESOURCE_DATA_NOT_FOUND
    if (!((o = rsrc_find(root, root, ARG(2))) & 0x80000000u)) { LAST_ERROR = 1813; return 0; }   // ERROR_RESOURCE_TYPE_NOT_FOUND
    if (!((o = rsrc_find(root, root + (o & 0x7FFFFFFFu), ARG(1))) & 0x80000000u)) { LAST_ERROR = 1814; return 0; }   // ..._NAME_NOT_FOUND
    uint32_t lang = root + (o & 0x7FFFFFFFu);
    if (rd16(lang + 12) + rd16(lang + 14) == 0) { LAST_ERROR = 1815; return 0; }
    o = rd32(lang + 16 + 4);                                                           // the first language
    if (o & 0x80000000u) { LAST_ERROR = 1815; return 0; }
    return root + o;
}
SHIM(kernel32_LoadResource, 2) { return ARG(1) ? rd32(rt_peb + 0x08) + rd32(ARG(1)) : 0; }   // (module, HRSRC) -> the data
SHIM(kernel32_LockResource, 1) { return ARG(0); }
SHIM(kernel32_SizeofResource, 2) { return ARG(1) ? rd32(ARG(1) + 4) : 0; }
// FindFirstFileW/FindNextFileW: forward to the A versions, then widen the WIN32_FIND_DATA name fields
void I_kernel32_FindFirstFileA(CPU *); void I_kernel32_FindNextFileA(CPU *);
static void find_widen(uint32_t a, uint32_t w) {   // WIN32_FIND_DATAA (320 bytes) -> W (592 bytes)
    memmove(G2H(w), G2H(a), 44);
    uint16_t n[260], alt[14]; char nm[260], al[14];
    memcpy(nm, G2H(a + 44), 260); memcpy(al, G2H(a + 304), 14); nm[259] = 0; al[13] = 0;
    utf8_to_w(nm, n, 260); utf8_to_w(al, alt, 14);
    memcpy(G2H(w + 44), n, 520); memcpy(G2H(w + 564), alt, 28);
}
SHIM(kernel32_FindFirstFileW, 2) {
    char p[1024]; w_to_utf8(WSTR(0), p, sizeof p);
    uint32_t ps = gstrdup(p), a = gcalloc(1, 320), w = ARG(1);
    uint32_t args[2] = {ps, a}; uint32_t h = call_a(c, I_kernel32_FindFirstFileA, 2, args); if (h != 0xFFFFFFFFu) find_widen(a, w);
    gfree(ps); gfree(a); return h;
}
SHIM(kernel32_FindNextFileW, 2) {
    uint32_t a = gcalloc(1, 320), w = ARG(1);
    uint32_t args[2] = {ARG(0), a}; uint32_t r = call_a(c, I_kernel32_FindNextFileA, 2, args); if (r) find_widen(a, w);
    gfree(a); return r;
}
// consoles: the game has none
SHIM(kernel32_SetConsoleCtrlHandler, 2) { return 1; }
SHIM(kernel32_WriteConsoleW, 5) { char b[2048]; uint32_t n = ARG(2) < 1000 ? ARG(2) : 1000; uint16_t w[1001];
    memcpy(w, G2H(ARG(1)), n * 2); w[n] = 0; w_to_utf8(w, b, sizeof b); fprintf(stderr, "%s", b);
    if (ARG(3)) wr32(ARG(3), ARG(2)); return 1; }
SHIM(kernel32_SetConsoleTextAttribute, 2) { return 1; }
SHIM(kernel32_SetConsoleTitleW, 1) { return 1; }
SHIM(kernel32_FreeConsole, 0) { return 1; }
SHIM(kernel32_AllocConsole, 0) { return 0; }
SHIM(kernel32_SetConsoleScreenBufferSize, 2) { return 0; }
SHIM(kernel32_GetConsoleScreenBufferInfo, 2) { return 0; }
SHIM(kernel32_GetConsoleWindow, 0) { return 0; }
SHIM(kernel32_SetStdHandle, 2) { return 1; }

// ---------------- reached through GetProcAddress (Blacklight: Retribution) ----------------
void rt_register_export(const char *dll, const char *name, gfn fn);   // imports.c
SHIM(kernel32_InitializeCriticalSectionAndSpinCount, 2) { cs_init_fields(ARG(0)); cs_get(ARG(0)); return 1; }
SHIM(kernel32_IsWow64Process, 2) { if (ARG(1)) wr32(ARG(1), 0); return 1; }   // a plain 32-bit Windows
__attribute__((constructor)) static void register_k32_extras(void) {
    rt_register_export("kernel32", "InitializeCriticalSectionAndSpinCount", I_kernel32_InitializeCriticalSectionAndSpinCount);
    rt_register_export("kernel32", "IsWow64Process", I_kernel32_IsWow64Process);
}

// ---------------- batch 7 (Blacklight: Retribution's DLLs): what the VC 2008/2010 CRTs and their DLLs call ----------------
SHIM(kernel32_DisableThreadLibraryCalls, 1) { return 1; }
SHIM(kernel32_ExitThread, 1) { rt_thread_exit_now(ARG(0)); return 0; }
SHIM(kernel32_TerminateThread, 2) { return 0; }
SHIM(kernel32_TerminateProcess, 2) { rt_log("[k32] TerminateProcess(%u) from 0x%x", ARG(1), rd32(c->esp)); fflush(NULL); _exit((int)ARG(1)); }
SHIM(kernel32_UnhandledExceptionFilter, 1) { return 0; }   // EXCEPTION_CONTINUE_SEARCH
SHIM(kernel32_RtlUnwind, 4) { return 0; }                   // no SEH frames are ever unwound here
SHIM(kernel32_GetVersion, 0) { return 0x1DB10106u; }        // 6.1 build 7601
SHIM(kernel32_GetVersionExA, 1) {   // OSVERSIONINFO(EX)A
    uint32_t p = ARG(0); if (!p) return 0;
    wr32(p + 4, 6); wr32(p + 8, 1); wr32(p + 12, 7601); wr32(p + 16, 2);
    memset(G2H(p + 20), 0, 128); memcpy(G2H(p + 20), "Service Pack 1", 15);
    if (rd32(p) >= 156) { wr16(p + 148, 1); wr16(p + 150, 0); wr16(p + 152, 0x0100); wr8(p + 154, 1); }
    return 1;
}
SHIM(kernel32_GlobalMemoryStatus, 1) {   // MEMORYSTATUS: 32-bit counts, capped as on a 32-bit process
    uint32_t p = ARG(0); wr32(p, 32); wr32(p + 4, 30);
    wr32(p + 8, 0x7FFFFFFFu); wr32(p + 12, 0x60000000u); wr32(p + 16, 0x7FFFFFFFu); wr32(p + 20, 0x60000000u);
    wr32(p + 24, 0x7FFE0000u); wr32(p + 28, 0x60000000u); return 0;
}
SHIM(kernel32_GetModuleFileNameA, 3) {
    const RtModule *m = ARG(0) ? rt_module_at(ARG(0)) : NULL;
    char p[512]; snprintf(p, sizeof p, "%s\\%s", rt_game.win_dir, m ? m->name : rt_game.exe);
    uint32_t n = ARG(2), len = (uint32_t)strlen(p); if (!n) return 0;
    if (len >= n) { len = n - 1; LAST_ERROR = 122; }
    memcpy(G2H(ARG(1)), p, len); wr8(ARG(1) + len, 0); return len;
}
SHIM(kernel32_GetStartupInfoA, 1) { memset(G2H(ARG(0)), 0, 68); wr32(ARG(0), 68); return 0; }
SHIM(kernel32_SetHandleCount, 1) { return ARG(0); }
// environment: empty
static uint32_t env_block(void) { static uint32_t b; if (!b) b = gcalloc(1, 8); return b; }
SHIM(kernel32_GetEnvironmentStrings, 0) { return env_block(); }
SHIM(kernel32_GetEnvironmentStringsW, 0) { return env_block(); }
SHIM(kernel32_FreeEnvironmentStringsA, 1) { return 1; }
SHIM(kernel32_FreeEnvironmentStringsW, 1) { return 1; }
// code pages and locale: Windows-1252, US English
SHIM(kernel32_GetACP, 0) { return 1252; }
SHIM(kernel32_GetOEMCP, 0) { return 437; }
SHIM(kernel32_IsValidCodePage, 1) { return 1; }
SHIM(kernel32_GetCPInfo, 2) { uint32_t p = ARG(1); memset(G2H(p), 0, 20); wr32(p, 1); wr8(p + 4, '?'); return 1; }
SHIM(kernel32_GetLocaleInfoA, 4) {
    const char *v = "en-US"; uint32_t len = 6;
    if (!ARG(3)) return len;
    if (ARG(3) < len) { LAST_ERROR = 122; return 0; }
    memcpy(G2H(ARG(2)), v, len); return len;
}
static uint16_t ctype1(uint32_t ch) {
    if (ch >= 128) return ch >= 0xC0 ? 0x100 | 0x2 : 0;
    uint16_t f = 0;
    if (isupper((int)ch)) f |= 0x1; if (islower((int)ch)) f |= 0x2; if (isdigit((int)ch)) f |= 0x4; if (isspace((int)ch)) f |= 0x8;
    if (ispunct((int)ch)) f |= 0x10; if (iscntrl((int)ch)) f |= 0x20; if (ch == ' ' || ch == '\t') f |= 0x40; if (isxdigit((int)ch)) f |= 0x80;
    if (isalpha((int)ch)) f |= 0x100;
    return f;
}
SHIM(kernel32_GetStringTypeW, 4) {   // (CT_CTYPE1, src, n, out WORD[])
    const uint16_t *s = WSTR(1); int32_t n = (int32_t)ARG(2); if (n < 0) n = (int32_t)w_len(s) + 1;
    for (int32_t i = 0; i < n; i++) wr16(ARG(3) + 2u * (uint32_t)i, ARG(0) == 1 ? ctype1(s[i]) : 0);
    return 1;
}
SHIM(kernel32_GetStringTypeA, 5) {   // (lcid, CT_CTYPE1, src, n, out)
    const uint8_t *s = G2H(ARG(2)); int32_t n = (int32_t)ARG(3); if (n < 0) n = (int32_t)strlen((const char *)s) + 1;
    for (int32_t i = 0; i < n; i++) wr16(ARG(4) + 2u * (uint32_t)i, ARG(1) == 1 ? ctype1(s[i]) : 0);
    return 1;
}
SHIM(kernel32_LCMapStringW, 6) {   // (lcid, flags, src, n, dst, dstn): LCMAP_LOWERCASE 0x100 / UPPERCASE 0x200, else a copy
    const uint16_t *s = WSTR(2); int32_t n = (int32_t)ARG(3); if (n < 0) n = (int32_t)w_len(s) + 1;
    if (!ARG(5)) return (uint32_t)n;
    if ((int32_t)ARG(5) < n) { LAST_ERROR = 122; return 0; }
    for (int32_t i = 0; i < n; i++) { uint16_t ch = s[i];
        if (ch < 128) { if (ARG(1) & 0x100) ch = (uint16_t)tolower(ch); if (ARG(1) & 0x200) ch = (uint16_t)toupper(ch); }
        wr16(ARG(4) + 2u * (uint32_t)i, ch); }
    return (uint32_t)n;
}
SHIM(kernel32_LCMapStringA, 6) {
    const char *s = STR(2); int32_t n = (int32_t)ARG(3); if (n < 0) n = (int32_t)strlen(s) + 1;
    if (!ARG(5)) return (uint32_t)n;
    if ((int32_t)ARG(5) < n) { LAST_ERROR = 122; return 0; }
    for (int32_t i = 0; i < n; i++) { int ch = (uint8_t)s[i];
        if (ARG(1) & 0x100) ch = tolower(ch); if (ARG(1) & 0x200) ch = toupper(ch);
        wr8(ARG(4) + (uint32_t)i, (uint8_t)ch); }
    return (uint32_t)n;
}
// heaps: one heap underneath (HeapAlloc already ignores which)
SHIM(kernel32_HeapCreate, 3) { return 0x00360000u; }
SHIM(kernel32_HeapDestroy, 1) { return 1; }
SHIM(kernel32_HeapReAlloc, 4) {   // (heap, flags, ptr, size); HEAP_ZERO_MEMORY zeroes the grown part
    uint32_t old = ARG(2) ? gmsize(ARG(2)) : 0, p = grealloc(ARG(2), ARG(3));
    if (p && (ARG(1) & 8) && ARG(3) > old) memset(G2H(p + old), 0, ARG(3) - old);
    return p;
}
SHIM(kernel32_HeapSize, 3) { return ARG(2) ? gmsize(ARG(2)) : 0xFFFFFFFFu; }
SHIM(kernel32_HeapValidate, 3) { return 1; }
SHIM(kernel32_HeapWalk, 2) { LAST_ERROR = 259; return 0; }
// file mappings: not provided (callers fall back to reading)
SHIM(kernel32_CreateFileMappingA, 6) { LAST_ERROR = 50; return 0; }
SHIM(kernel32_MapViewOfFile, 5) { LAST_ERROR = 50; return 0; }
SHIM(kernel32_UnmapViewOfFile, 1) { return 1; }
// consoles
SHIM(kernel32_GetConsoleCP, 0) { return 437; }
SHIM(kernel32_GetConsoleOutputCP, 0) { return 437; }
SHIM(kernel32_GetConsoleMode, 2) { return 0; }
SHIM(kernel32_FlushConsoleInputBuffer, 1) { return 1; }
SHIM(kernel32_WriteConsoleA, 5) { fwrite(G2H(ARG(1)), 1, ARG(2), stderr); if (ARG(3)) wr32(ARG(3), ARG(2)); return 1; }

// ---- more kernel32 for BLR Classic (v1.40) and its connection patch ----
SHIM(kernel32_GetSystemDirectoryW, 2) {
    static const char sys[] = "C:\\Windows\\system32"; uint32_t n = ARG(1), len = sizeof sys - 1;
    if (n <= len) return len + 1;
    for (uint32_t i = 0; i <= len; i++) wr16(ARG(0) + 2 * i, (uint8_t)sys[i]);
    return len;
}
SHIM(kernel32_GetSystemDirectoryA, 2) {
    static const char sys[] = "C:\\Windows\\system32"; uint32_t n = ARG(1), len = sizeof sys - 1;
    if (n <= len) return len + 1;
    memcpy(G2H(ARG(0)), sys, len + 1); return len;
}
// profiles (.ini): the W versions read the same files as GetPrivateProfileStringA
static int profile_read(const char *file, const char *sec, const char *key, char *v, size_t n) {
    char p[1024]; rt_host_path(file, p, sizeof p);
    FILE *f = fopen(p, "r"); if (!f) return 0;
    int found = sec && key && ini_find(f, sec, key, v, n);
    fclose(f); return found;
}
SHIM(kernel32_GetPrivateProfileStringW, 6) {
    char sec[256] = "", key[256] = "", def[1024] = "", file[1024] = "", v[1024] = "";
    if (ARG(0)) w_to_utf8(WSTR(0), sec, sizeof sec);
    if (ARG(1)) w_to_utf8(WSTR(1), key, sizeof key);
    if (ARG(2)) w_to_utf8(WSTR(2), def, sizeof def);
    if (ARG(5)) w_to_utf8(WSTR(5), file, sizeof file);
    if (!ARG(0) || !ARG(1) || !profile_read(file, sec, key, v, sizeof v)) snprintf(v, sizeof v, "%s", def);
    uint32_t n = ARG(4); if (!n) return 0;
    uint16_t w[1024]; utf8_to_w(v, w, 1024);
    uint32_t len = (uint32_t)w_len(w); if (len > n - 1) len = n - 1;
    memcpy(G2H(ARG(3)), w, 2 * len); wr16(ARG(3) + 2 * len, 0);
    return len;
}
SHIM(kernel32_GetPrivateProfileIntW, 4) {
    char sec[256] = "", key[256] = "", file[1024] = "", v[64] = "";
    if (ARG(0)) w_to_utf8(WSTR(0), sec, sizeof sec);
    if (ARG(1)) w_to_utf8(WSTR(1), key, sizeof key);
    if (ARG(3)) w_to_utf8(WSTR(3), file, sizeof file);
    return profile_read(file, sec, key, v, sizeof v) ? (uint32_t)strtol(v, NULL, 0) : ARG(2);
}
SHIM(kernel32_GetPrivateProfileIntA, 4) {
    char v[64] = "";
    return profile_read(STR(3), STR(0), STR(1), v, sizeof v) ? (uint32_t)strtol(v, NULL, 0) : ARG(2);
}
static int wcmp(const uint16_t *a, const uint16_t *b, int fold) {
    for (;; a++, b++) {
        uint16_t x = *a, y = *b;
        if (fold) { if (x >= 'A' && x <= 'Z') x += 32; if (y >= 'A' && y <= 'Z') y += 32; }
        if (x != y || !x) return x < y ? -1 : x > y;
    }
}
SHIM(kernel32_lstrcmpW, 2) { return (uint32_t)wcmp(WSTR(0), WSTR(1), 0); }
SHIM(kernel32_lstrcmpiW, 2) { return (uint32_t)wcmp(WSTR(0), WSTR(1), 1); }
SHIM(kernel32_MulDiv, 3) { int64_t d = (int32_t)ARG(2); if (!d) return 0xFFFFFFFFu; return (uint32_t)(int32_t)(((int64_t)(int32_t)ARG(0) * (int32_t)ARG(1)) / d); }
SHIM(kernel32_GetProcessAffinityMask, 3) { if (ARG(1)) wr32(ARG(1), 0xFF); if (ARG(2)) wr32(ARG(2), 0xFF); return 1; }
SHIM(kernel32_SetProcessAffinityMask, 2) { return 1; }
SHIM(kernel32_CreateIoCompletionPort, 4) { LAST_ERROR = 120; return 0; }   // not implemented
SHIM(kernel32_GetQueuedCompletionStatus, 5) { LAST_ERROR = 120; return 0; }
SHIM(kernel32_FlushInstructionCache, 3) { return 1; }

// ---- VirtualProtect, and code patches a DLL makes to the game ----
// Guest memory is always readable and writable. A DLL that patches the game's code at run time (a "proxy" DLL that
// rewrites instructions in DllMain) has no effect on translated code, which was made from the original bytes. With
// RT_CODE_PATCHES=<file>, every change to the image's code made between VirtualProtect calls is written there as
// "address hex-bytes" lines: the translator's --patch applies them before translating. Claude Opus - 2026-11-28
static struct { uint32_t addr, size; uint8_t *orig; } vp_regions[64]; static int vp_n;
static void vp_report(void) {
    const char *out = getenv("RT_CODE_PATCHES"); if (!out || !vp_n) return;
    FILE *f = fopen(out, "w"); if (!f) return;
    int lines = 0;
    for (int i = 0; i < vp_n; i++) {
        const uint8_t *now = (const uint8_t *)G2H(vp_regions[i].addr);
        for (uint32_t k = 0; k < vp_regions[i].size; ) {
            if (now[k] == vp_regions[i].orig[k]) { k++; continue; }
            uint32_t e = k; while (e < vp_regions[i].size && (now[e] != vp_regions[i].orig[e] || (e + 1 < vp_regions[i].size && now[e + 1] != vp_regions[i].orig[e + 1]))) e++;
            fprintf(f, "0x%x ", vp_regions[i].addr + k);
            for (uint32_t j = k; j < e; j++) fprintf(f, "%02x", now[j]);
            fputc('\n', f); lines++; k = e;
        }
    }
    fclose(f);
    rt_log("[rt] code patches: %d written to %s", lines, out);
}
SHIM(kernel32_VirtualProtect, 4) {   // (addr, size, new protection, old protection*)
    uint32_t a = ARG(0), n = ARG(1);
    if (ARG(3)) wr32(ARG(3), 0x40);   // PAGE_EXECUTE_READWRITE
    if (a >= gimage_base && a < gimage_base + gimage_size && n && n < 0x100000) {
        int known = 0;
        for (int i = 0; i < vp_n; i++) if (vp_regions[i].addr == a && vp_regions[i].size == n) known = 1;
        if (!known && vp_n < 64) {   // the first time: remember the bytes as they were
            vp_regions[vp_n].addr = a; vp_regions[vp_n].size = n;
            vp_regions[vp_n].orig = malloc(n); memcpy(vp_regions[vp_n].orig, G2H(a), n); vp_n++;
            rt_log("[rt] VirtualProtect 0x%x (%u bytes) in the game's image: code patched at run time?", a, n);
        }
        vp_report();
    }
    return 1;
}
SHIM(kernel32_CompareStringW, 6) {   // (lcid, flags, s1, n1, s2, n2): CSTR_LESS_THAN 1 / EQUAL 2 / GREATER 3
    int32_t n1 = (int32_t)ARG(3), n2 = (int32_t)ARG(5); const uint16_t *a = WSTR(2), *b = WSTR(4);
    if (n1 < 0) n1 = (int32_t)w_len(a); if (n2 < 0) n2 = (int32_t)w_len(b);
    int fold = (ARG(1) & 1) != 0;
    for (int32_t i = 0; i < n1 && i < n2; i++) {
        uint16_t x = a[i], y = b[i]; if (fold) { if (x >= 'A' && x <= 'Z') x += 32; if (y >= 'A' && y <= 'Z') y += 32; }
        if (x != y) return x < y ? 1 : 3;
    }
    return n1 < n2 ? 1 : n1 > n2 ? 3 : 2;
}
SHIM(kernel32_EnumSystemLocalesA, 2) { return 1; }
SHIM(kernel32_IsValidLocale, 2) { return 1; }
SHIM(kernel32_GetUserDefaultLCID, 0) { return 0x409; }
SHIM(kernel32_GetDateFormatA, 6) { return 0; }
SHIM(kernel32_GetTimeFormatA, 6) { return 0; }
SHIM(kernel32_FatalAppExitA, 2) { rt_fatal("FatalAppExit: %s", STR(1) ? STR(1) : ""); }
SHIM(kernel32_OutputDebugStringA, 1) { if (getenv("RT_DEBUG_STRINGS")) rt_log("[debug] %s", STR(0) ? STR(0) : ""); return 0; }
SHIM(kernel32_SetEnvironmentVariableA, 2) { return 1; }
SHIM(kernel32_SwitchToThread, 0) { sched_yield(); return 1; }
SHIM(kernel32_LocalAlloc, 2) { return (ARG(0) & 0x40) ? gcalloc(1, ARG(1) ? ARG(1) : 1) : gmalloc(ARG(1) ? ARG(1) : 1); }
// interlocked singly linked lists: SLIST_HEADER {next entry, depth:16 sequence:16}; one lock serves them all
static pthread_mutex_t slist_mu = PTHREAD_MUTEX_INITIALIZER;
SHIM(kernel32_InterlockedPushEntrySList, 2) {
    pthread_mutex_lock(&slist_mu);
    uint32_t h = ARG(0), e = ARG(1), old = rd32(h);
    wr32(e, old); wr32(h, e); wr16(h + 4, (uint16_t)(rd16(h + 4) + 1)); wr16(h + 6, (uint16_t)(rd16(h + 6) + 1));
    pthread_mutex_unlock(&slist_mu); return old;
}
SHIM(kernel32_InterlockedPopEntrySList, 1) {
    pthread_mutex_lock(&slist_mu);
    uint32_t h = ARG(0), e = rd32(h);
    if (e) { wr32(h, rd32(e)); wr16(h + 4, (uint16_t)(rd16(h + 4) - 1)); wr16(h + 6, (uint16_t)(rd16(h + 6) + 1)); }
    pthread_mutex_unlock(&slist_mu); return e;
}
SHIM(kernel32_InterlockedFlushSList, 1) {
    pthread_mutex_lock(&slist_mu);
    uint32_t h = ARG(0), e = rd32(h); wr32(h, 0); wr16(h + 4, 0);
    pthread_mutex_unlock(&slist_mu); return e;
}

// ---- more of kernel32 (Fallout: New Vegas) ----
SHIM(kernel32_lstrcpyA, 2) { if (ARG(0) && ARG(1)) memmove(G2H(ARG(0)), STR(1), strlen(STR(1)) + 1); return ARG(0); }
SHIM(kernel32_lstrcatA, 2) {   // FNV builds its plugin search pattern with it ("Data\\" + "*.esm")
    if (!ARG(0) || !ARG(1)) return 0;
    size_t k = strlen((char *)G2H(ARG(0)));
    memmove((char *)G2H(ARG(0)) + k, STR(1), strlen(STR(1)) + 1);
    return ARG(0);
}
SHIM(kernel32_CompareFileTime, 2) {
    uint64_t a = rd32(ARG(0)) | (uint64_t)rd32(ARG(0) + 4) << 32, b = rd32(ARG(1)) | (uint64_t)rd32(ARG(1) + 4) << 32;
    return a < b ? 0xFFFFFFFFu : a > b ? 1 : 0;
}
SHIM(kernel32_GetDriveTypeA, 1) { return 3; }   // DRIVE_FIXED
// SetFilePointerEx(h, LARGE_INTEGER distance (2 slots), PLARGE_INTEGER newpos, method)
SHIM(kernel32_SetFilePointerEx, 5) {
    Handle *f = hget(ARG(0));
    if (!f || f->type != H_FILE) { LAST_ERROR = ERROR_INVALID_HANDLE; return 0; }
    int64_t off = (int64_t)((uint64_t)ARG(2) << 32 | ARG(1));
    off_t r = lseek(f->fd, off, ARG(4) == 0 ? SEEK_SET : ARG(4) == 1 ? SEEK_CUR : SEEK_END);
    if (r < 0) { LAST_ERROR = 131; return 0; }   // ERROR_NEGATIVE_SEEK
    if (ARG(3)) { wr32(ARG(3), (uint32_t)r); wr32(ARG(3) + 4, (uint32_t)((uint64_t)r >> 32)); }
    return 1;
}
// MEMORY_BASIC_INFORMATION: BaseAddress, AllocationBase, AllocationProtect, RegionSize, State, Protect, Type
SHIM(kernel32_VirtualQuery, 3) {
    uint32_t base, size, state, prot, p = ARG(1);
    if (!p || ARG(2) < 28 || !gvm_query(ARG(0), &base, &size, &state, &prot)) return 0;
    wr32(p, base); wr32(p + 4, state == 0x10000 ? 0 : base); wr32(p + 8, state == 0x10000 ? 0 : prot); wr32(p + 12, size);
    wr32(p + 16, state); wr32(p + 20, state == 0x10000 ? 0 : prot); wr32(p + 24, state == 0x10000 ? 0 : 0x20000);   // MEM_PRIVATE
    return 28;
}
SHIM(kernel32_SystemTimeToTzSpecificLocalTime, 3) {   // the host's local time zone, whatever the one asked for
    if (!ARG(1) || !ARG(2)) return 0;
    struct tm t = {0};
    t.tm_year = rd16(ARG(1)) - 1900; t.tm_mon = rd16(ARG(1) + 2) - 1; t.tm_mday = rd16(ARG(1) + 6);
    t.tm_hour = rd16(ARG(1) + 8); t.tm_min = rd16(ARG(1) + 10); t.tm_sec = rd16(ARG(1) + 12);
    time_t s = timegm(&t); struct tm l; localtime_r(&s, &l);
    uint32_t o = ARG(2);
    wr16(o, (uint16_t)(l.tm_year + 1900)); wr16(o + 2, (uint16_t)(l.tm_mon + 1)); wr16(o + 4, (uint16_t)l.tm_wday); wr16(o + 6, (uint16_t)l.tm_mday);
    wr16(o + 8, (uint16_t)l.tm_hour); wr16(o + 10, (uint16_t)l.tm_min); wr16(o + 12, (uint16_t)l.tm_sec); wr16(o + 14, rd16(ARG(1) + 14));
    return 1;
}
SHIM(kernel32_GetWindowsDirectoryA, 2) {   // (buffer, size): length without the terminator, or the size needed
    const char *w = "C:\\Windows"; uint32_t n = (uint32_t)strlen(w);
    if (!ARG(0) || ARG(1) <= n) return n + 1;
    memcpy(G2H(ARG(0)), w, n + 1); return n;
}

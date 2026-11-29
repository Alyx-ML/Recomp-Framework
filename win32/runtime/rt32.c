// win32 runtime core: the guest address space, image loader, import binding, indirect dispatch, guest heap,
// threads/TEB, CPU helpers (CPUID, x87/SSE rounding, 80-bit floats) and crash reporting.
#include "rt32.h"
#include <sys/mman.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <execinfo.h>
#include <dlfcn.h>
#include <strings.h>
#include <ctype.h>

int rt_verbose;
static pthread_mutex_t log_mu = PTHREAD_MUTEX_INITIALIZER;
void rt_log(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    pthread_mutex_lock(&log_mu);
    vfprintf(stderr, fmt, ap); fputc('\n', stderr);
    pthread_mutex_unlock(&log_mu);
    va_end(ap);
}
void rt_fatal(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    fprintf(stderr, "[rt] fatal: "); vfprintf(stderr, fmt, ap); fputc('\n', stderr);
    va_end(ap);
    if (rt_game_on_fatal) rt_game_on_fatal();   // the game project can print what the game knew (an error message buffer)
    abort();
}

// ---------------- guest address space ----------------
// The whole 4 GiB window is reserved PROT_NONE at GUEST_BASE. vm_* hands out 64 KiB-granular regions of it, the
// way VirtualAlloc does; everything the guest allocates (heap, stacks, TEBs) comes from there.
// The window is never re-mmapped after startup (only mprotect and madvise): a GPU buffer wrapping guest memory
// (rt_guest_window_hook, e.g. a Metal renderer's newBufferWithBytesNoCopy) would keep seeing the old pages. Released
// regions are marked dirty and zeroed when they are handed out again.
#define VM_GRAN   0x10000u
#define VM_LO     0x01000000u            // above a typical image (0x400000 + ~10 MB); larger images are reserved at load
#define VM_HI     0xFF000000u            // host-function trampolines live above
#define VM_UNITS  ((VM_HI - VM_LO) / VM_GRAN)
static uint32_t vm_owner[VM_UNITS];      // unit -> first unit of its allocation + 1 (0 = free)
static uint32_t vm_len[VM_UNITS];        // at the first unit: allocation length in units
static uint8_t  vm_commit_prot[VM_UNITS];
static uint8_t  vm_dirty[VM_UNITS];      // released since its last use: zero it before handing it out
static pthread_mutex_t vm_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t vm_hint = 0;

static int host_prot(uint32_t p) {
    switch (p & 0xFF) {
    case 0x01: return PROT_NONE;                       // PAGE_NOACCESS
    case 0x02: case 0x10: case 0x20: return PROT_READ;  // READONLY, EXECUTE, EXECUTE_READ
    default:   return PROT_READ | PROT_WRITE;          // READWRITE, EXECUTE_READWRITE, WRITECOPY...
    }
}

uint32_t gvm_alloc(uint32_t addr, uint32_t size, int commit, uint32_t prot) {
    if (!size) return 0;
    uint32_t units = (uint32_t)(((uint64_t)size + VM_GRAN - 1) / VM_GRAN);
    pthread_mutex_lock(&vm_mu);
    uint32_t first = 0;
    if (addr) {
        uint32_t u = (addr & ~(VM_GRAN - 1)) < VM_LO ? 0 : ((addr & ~(VM_GRAN - 1)) - VM_LO) / VM_GRAN;
        if (addr >= VM_LO && u < VM_UNITS && vm_owner[u]) {
            // commit inside an existing reservation
            uint32_t a0 = addr & ~0xFFFu, a1 = (uint32_t)(((uint64_t)addr + size + 0xFFF) & ~0xFFFull);
            if (commit) mprotect(G2H(a0), a1 - a0, host_prot(prot));
            pthread_mutex_unlock(&vm_mu);
            return addr & ~0xFFFu;
        }
        if (addr < VM_LO || u + units > VM_UNITS) { pthread_mutex_unlock(&vm_mu); return 0; }
        for (uint32_t k = 0; k < units; k++) if (vm_owner[u + k]) { pthread_mutex_unlock(&vm_mu); return 0; }
        first = u;
    } else {
        uint32_t run = 0, u = vm_hint, scanned = 0;
        for (; scanned < VM_UNITS; scanned++, u++) {
            if (u >= VM_UNITS) { u = 0; run = 0; }
            if (vm_owner[u]) { run = 0; continue; }
            if (++run == units) { first = u + 1 - units; break; }
        }
        if (run != units) { pthread_mutex_unlock(&vm_mu); return 0; }
        vm_hint = first + units;
    }
    for (uint32_t k = 0; k < units; k++) vm_owner[first + k] = first + 1;
    vm_len[first] = units;
    vm_commit_prot[first] = (uint8_t)prot;
    uint32_t ga = VM_LO + first * VM_GRAN;
    // fresh memory reads as zero, like VirtualAlloc's
    for (uint32_t k = 0; k < units; k++)
        if (vm_dirty[first + k]) {
            uint8_t *h = G2H(ga + k * VM_GRAN);
            mprotect(h, VM_GRAN, PROT_READ | PROT_WRITE);
            madvise(h, VM_GRAN, MADV_FREE_REUSE);       // pages marked reusable can otherwise still be discarded later
            memset(h, 0, VM_GRAN); mprotect(h, VM_GRAN, PROT_NONE);
            vm_dirty[first + k] = 0;
        }
    if (commit) mprotect(G2H(ga), (size_t)units * VM_GRAN, host_prot(prot));
    pthread_mutex_unlock(&vm_mu);
    return ga;
}

// any of [addr, addr + size) already allocated or reserved (the image included): a MEM_RESERVE there fails on Windows
int gvm_taken(uint32_t addr, uint32_t size) {
    if (addr < VM_LO) return 1;   // below the allocator's range: the image, the PEB, nothing a reservation may get
    uint64_t end = (uint64_t)addr + (size ? size : 1);
    if (end > VM_HI) return 1;
    uint32_t u0 = (addr - VM_LO) / VM_GRAN, u1 = (uint32_t)((end - VM_LO + VM_GRAN - 1) / VM_GRAN);
    pthread_mutex_lock(&vm_mu);
    int taken = 0;
    for (uint32_t u = u0; u < u1 && !taken; u++) taken = vm_owner[u] != 0;
    pthread_mutex_unlock(&vm_mu);
    return taken;
}

int gvm_free(uint32_t addr) {
    if (addr < VM_LO || addr >= VM_HI) return 0;
    pthread_mutex_lock(&vm_mu);
    uint32_t u = (addr - VM_LO) / VM_GRAN;
    if (!vm_owner[u] || vm_owner[u] != u + 1) { pthread_mutex_unlock(&vm_mu); return 0; }
    uint32_t n = vm_len[u];
    for (uint32_t k = 0; k < n; k++) { vm_owner[u + k] = 0; vm_dirty[u + k] = 1; }
    mprotect(G2H(addr), (size_t)n * VM_GRAN, PROT_READ | PROT_WRITE);
    madvise(G2H(addr), (size_t)n * VM_GRAN, MADV_FREE_REUSABLE);    // give the pages back; zeroed on reuse
    mprotect(G2H(addr), (size_t)n * VM_GRAN, PROT_NONE);
    if (u < vm_hint) vm_hint = u;
    pthread_mutex_unlock(&vm_mu);
    return 1;
}

// Mark [lo, hi) as one taken region so nothing is ever allocated there: the loaded image can reach above VM_LO
// (Blacklight: Retribution's ends at 0x1dc1000), and a stack or heap block placed on it would overwrite its data
static void gvm_reserve(uint32_t lo, uint32_t hi) {
    if (hi <= VM_LO) return;
    if (lo < VM_LO) lo = VM_LO;
    uint32_t u0 = (lo - VM_LO) / VM_GRAN, u1 = (uint32_t)(((uint64_t)hi - VM_LO + VM_GRAN - 1) / VM_GRAN);
    if (u1 > VM_UNITS) u1 = VM_UNITS;
    pthread_mutex_lock(&vm_mu);
    for (uint32_t u = u0; u < u1; u++) vm_owner[u] = u0 + 1;
    vm_len[u0] = u1 - u0;
    vm_commit_prot[u0] = 0x04;   // PAGE_READWRITE (the image is mapped read/write)
    if (vm_hint < u1) vm_hint = u1;
    pthread_mutex_unlock(&vm_mu);
}

int gvm_protect(uint32_t addr, uint32_t size, uint32_t prot) {
    uint32_t a0 = addr & ~0xFFFu;
    uint64_t a1 = ((uint64_t)addr + size + 0xFFF) & ~0xFFFull;
    return mprotect(G2H(a0), (size_t)(a1 - a0), host_prot(prot)) == 0;
}

int gvm_query(uint32_t addr, uint32_t *base, uint32_t *size, uint32_t *state, uint32_t *prot) {
    if (addr < VM_LO || addr >= VM_HI) { *base = addr & ~0xFFFFu; *size = VM_GRAN; *state = 0x10000; *prot = 1; return 1; }   // MEM_FREE
    uint32_t u = (addr - VM_LO) / VM_GRAN;
    if (!vm_owner[u]) {
        uint32_t e = u; while (e < VM_UNITS && !vm_owner[e]) e++;
        *base = VM_LO + u * VM_GRAN; *size = (e - u) * VM_GRAN; *state = 0x10000; *prot = 1; return 1;
    }
    uint32_t f = vm_owner[u] - 1;
    *base = VM_LO + f * VM_GRAN; *size = vm_len[f] * VM_GRAN; *state = 0x1000; *prot = vm_commit_prot[f] ? vm_commit_prot[f] : 4;
    return 1;
}

// ---------------- guest heap ----------------
// Size classes of 16-byte steps up to 1 KiB, then powers of two up to 256 KiB, carved from 4 MiB arenas; larger
// blocks are their own vm regions. Each block has an 8-byte header {size class or 0xFFFF, size}.
#define NCLASS 80
static uint32_t heap_free[NCLASS];
static uint32_t arena_cur, arena_end;
static pthread_mutex_t heap_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t class_size(int k) { return k < 64 ? 16u * (uint32_t)(k + 1) : 1024u << (k - 63); }
static int size_class(uint32_t n) {
    if (n <= 1024) return n ? (int)((n + 15) / 16) - 1 : 0;
    int k = 64; uint32_t s = 2048;
    while (s < n) { s <<= 1; k++; }
    return k < NCLASS ? k : -1;
}
// gheap.c: the mimalloc heap, tried first
int gheap_on(void); int gheap_owns(uint32_t p); uint32_t gheap_malloc(uint32_t n); void gheap_free(uint32_t p);
uint32_t gheap_size(uint32_t p); uint32_t gheap_realloc(uint32_t p, uint32_t n);
static uint32_t cls_malloc(uint32_t n);
uint32_t gmalloc(uint32_t n) {
    if (gheap_on()) { uint32_t p = gheap_malloc(n); if (p) return p; }
    return cls_malloc(n);
}
static uint32_t cls_malloc(uint32_t n) {
    int k = size_class(n);
    if (k < 0 || class_size(k) > 256 * 1024) {
        uint32_t a = gvm_alloc(0, n + 16, 1, 4);
        if (!a) return 0;
        wrs32(a + 8, 0xFFFF); wrs32(a + 12, n);   // same header slots (p-8, p-4) as class blocks
        return a + 16;   // 16-byte aligned like the x86 CRT
    }
    uint32_t cs = class_size(k);
    pthread_mutex_lock(&heap_mu);
    uint32_t p = heap_free[k];
    if (p) heap_free[k] = rds32(p);
    else {
        uint32_t need = cs + 16;
        if (arena_cur + need > arena_end) {
            uint32_t a = gvm_alloc(0, 4u << 20, 1, 4);
            if (!a) { pthread_mutex_unlock(&heap_mu); return 0; }
            arena_cur = a; arena_end = a + (4u << 20);
        }
        p = arena_cur + 16;
        arena_cur += need;
    }
    pthread_mutex_unlock(&heap_mu);
    wrs32(p - 8, (uint32_t)k); wrs32(p - 4, n);
    return p;
}
uint32_t gmsize(uint32_t p) { return !p ? 0 : gheap_owns(p) ? gheap_size(p) : rds32(p - 4); }
void gfree(uint32_t p) {
    if (!p) return;
    if (gheap_owns(p)) { gheap_free(p); return; }
    uint32_t k = rds32(p - 8);
    if (k == 0xFFFF) { gvm_free(p - 16); return; }
    if (k >= NCLASS) { rt_log("[heap] free of bad pointer 0x%x", p); return; }
    pthread_mutex_lock(&heap_mu);
    wrs32(p, heap_free[k]); heap_free[k] = p;
    pthread_mutex_unlock(&heap_mu);
}
uint32_t gcalloc(uint32_t n, uint32_t sz) {
    uint64_t t = (uint64_t)n * sz;
    if (t > 0xFFFFFFF0u) return 0;
    uint32_t p = gmalloc((uint32_t)t);
    if (p) memset(G2H(p), 0, (size_t)t);
    return p;
}
uint32_t grealloc(uint32_t p, uint32_t n) {
    if (!p) return gmalloc(n);
    if (!n) { gfree(p); return 0; }
    if (gheap_owns(p)) { uint32_t q = gheap_realloc(p, n); if (q) return q; }
    uint32_t old = gmsize(p);
    uint32_t k = gheap_owns(p) ? 0xFFFFFFFFu : rds32(p - 8);
    if (k < NCLASS && n <= class_size((int)k)) { wrs32(p - 4, n); return p; }
    uint32_t q = gmalloc(n);
    if (!q) return 0;
    memcpy(G2H(q), G2H(p), old < n ? old : n);
    gfree(p);
    return q;
}
uint32_t gstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    uint32_t p = gmalloc((uint32_t)n);
    memcpy(G2H(p), s, n);
    return p;
}

// ---------------- host functions callable from the guest ----------------
// Import shims and runtime callbacks get synthetic guest addresses in [HOSTFN_BASE, +16*NHOSTFN): calling one
// (an IAT slot, a GetProcAddress result) dispatches to the native function.
#define HOSTFN_BASE 0xFF000000u
#define NHOSTFN 65536
static gfn hostfns[NHOSTFN];
static void (*hostfns_ctx[NHOSTFN])(CPU *, uintptr_t);
static uintptr_t hostctx[NHOSTFN];
static const char *hostnames[NHOSTFN];
static int nhostfn;
uint32_t rt_host_fn_ctx(void (*f)(CPU *, uintptr_t), uintptr_t ctx, const char *name) {
    int i = __atomic_fetch_add(&nhostfn, 1, __ATOMIC_SEQ_CST);
    if (i >= NHOSTFN) rt_fatal("too many host functions");
    hostfns_ctx[i] = f; hostctx[i] = ctx; hostnames[i] = name;
    return HOSTFN_BASE + 16u * (uint32_t)i;
}
uint32_t rt_host_fn(gfn f, const char *name) {
    for (int i = 0; i < nhostfn; i++) if (hostfns[i] == f) return HOSTFN_BASE + 16u * (uint32_t)i;
    int i = __atomic_fetch_add(&nhostfn, 1, __ATOMIC_SEQ_CST);
    if (i >= NHOSTFN) rt_fatal("too many host functions");
    hostfns[i] = f; hostnames[i] = name;
    return HOSTFN_BASE + 16u * (uint32_t)i;
}


// ---------------- DLL modules (recompiled with the game: translator --module, rt_modules in modgen/modules.c) ----------------
// Each DLL is loaded from the game folder at the base it was translated for, with its base relocations applied the
// same way, so its data matches the code. Imports between modules (and the exe's imports from them) are bound to
// the exporting module's code; everything else goes to the shims. DllMain runs (DLL_PROCESS_ATTACH) before the
// exe's entry point, in rt_modules order.
__attribute__((weak)) const RtModule *const rt_modules[] = {0};
static const RtModule *mod_containing(uint32_t a) {
    for (int i = 0; rt_modules[i]; i++) if (a >= rt_modules[i]->base && a < rt_modules[i]->base + rt_modules[i]->size) return rt_modules[i];
    return NULL;
}
static int name_is(const char *full, const char *dll) {   // "C:\x\PhysXCore.dll" / "physxcore" / "PHYSXCORE.DLL" vs "PhysXCore.dll"
    const char *b = full; for (const char *q = full; *q; q++) if (*q == '\\' || *q == '/') b = q + 1;
    size_t n = strlen(b), m = strlen(dll);
    if (n == m && !strcasecmp(b, dll)) return 1;
    return m > 4 && n == m - 4 && !strncasecmp(b, dll, n) && !strcasecmp(dll + n, ".dll");
}
const RtModule *rt_module_find(const char *name) {
    if (!name) return NULL;
    for (int i = 0; rt_modules[i]; i++) if (name_is(name, rt_modules[i]->name)) return rt_modules[i];
    return NULL;
}
const RtModule *rt_module_at(uint32_t base) { for (int i = 0; rt_modules[i]; i++) if (rt_modules[i]->base == base) return rt_modules[i]; return NULL; }
uint32_t rt_module_export(const RtModule *m, const char *name, uint32_t ord) {
    for (int i = 0; i < m->nexports; i++)
        if (name ? (m->exports[i].name && !strcmp(m->exports[i].name, name)) : m->exports[i].ord == ord) return m->exports[i].va;
    return 0;
}
static void load_module(const RtModule *m) {
    char p[1300]; snprintf(p, sizeof p, "%s/%s", rt_game_dir, m->name);
    int fd = open(p, O_RDONLY);
    if (fd < 0) rt_fatal("can't open the DLL %s: %s", p, strerror(errno));
    mprotect(G2H(m->base), (m->size + 0xFFF) & ~0xFFFu, PROT_READ | PROT_WRITE);
    gvm_reserve(m->base, m->base + m->size);
    pread(fd, G2H(m->base), 0x1000, 0);
    for (int i = 0; i < m->nsections; i++) {
        const GSection *s = &m->sections[i];
        uint32_t n = s->fsize < s->vsize ? s->fsize : s->vsize; if (!s->vsize) n = s->fsize;
        if (n && pread(fd, G2H(s->va), n, s->foff) != (ssize_t)n) rt_fatal("short read of %s in %s", s->name, m->name);
    }
    close(fd);
    uint32_t pe = m->base + rd32(m->base + 0x3C), delta = m->base - m->pref_base, n = 0;
    wr32(pe + 24 + 28, m->base);   // ImageBase
    uint32_t rrva = rd32(pe + 24 + 96 + 5 * 8), rsize = rd32(pe + 24 + 96 + 5 * 8 + 4);
    if (delta && rrva) {
        for (uint32_t q = m->base + rrva, end = q + rsize; q + 8 <= end; ) {
            uint32_t page = rd32(q), bs = rd32(q + 4);
            if (bs < 8) break;
            for (uint32_t k = 0; k < (bs - 8) / 2; k++) {
                uint16_t ent = rd16(q + 8 + 2 * k);
                if (ent >> 12 == 3) { uint32_t a = m->base + page + (ent & 0xFFF); wr32(a, rd32(a) + delta); n++; }
            }
            q += bs;
        }
    }
    rt_log("[rt] module %s at 0x%x (%d functions, %u relocations)", m->name, m->base, m->nfuncs, n);
}
static void bind_one(const GImport *im, int host_too) {
    char dll[64]; const char *bang = strchr(im->name, '!');
    size_t k = bang ? (size_t)(bang - im->name) : 0; if (k >= sizeof dll) k = sizeof dll - 1;
    memcpy(dll, im->name, k); dll[k] = 0;
    const RtModule *t = rt_module_find(dll);
    if (t) {
        const char *n = bang + 1;
        uint32_t va = n[0] == '#' ? rt_module_export(t, NULL, (uint32_t)atoi(n + 1)) : rt_module_export(t, n, 0);
        if (va) { wr32(im->slot, va); return; }
        rt_log("[rt] %s: no such export in %s (left to the shim)", im->name, t->name);
    }
    if (host_too) wr32(im->slot, rt_host_fn(im->fn, im->name));
}
static void bind_modules(void) {
    if (!rt_modules[0]) return;
    for (int i = 0; i < ngimports; i++) bind_one(&gimports[i], 0);                  // the exe's imports from modules
    void rt_bind_crt_data_tab(const GImport *im, int n);   // crt.c: CRT variables (_acmdln, _adjust_fdiv...)
    for (int j = 0; rt_modules[j]; j++) {
        for (int i = 0; i < rt_modules[j]->nimports; i++) bind_one(&rt_modules[j]->imports[i], 1);
        rt_bind_crt_data_tab(rt_modules[j]->imports, rt_modules[j]->nimports);
    }
}
// DllMains run dependencies first, as Windows does: a DLL's static constructors may call into the DLLs it imports
// (PhysXCore into cudart, whose CRT must be up first). Claude Opus - 2026-11-28
static void attach_one(CPU *c, int i, uint8_t *state) {   // state: 0 not yet, 1 in progress (an import cycle), 2 done
    if (state[i]) return;
    state[i] = 1;
    const RtModule *m = rt_modules[i];
    for (int k = 0; k < m->nimports; k++) {
        char dll[128]; snprintf(dll, sizeof dll, "%.*s", (int)strcspn(m->imports[k].name, "!"), m->imports[k].name);
        for (int j = 0; rt_modules[j]; j++) if (j != i && name_is(dll, rt_modules[j]->name)) attach_one(c, j, state);
    }
    state[i] = 2;
    if (!m->entry || m->entry == m->base) return;
    uint32_t a[3] = {m->base, 1, 0};   // DLL_PROCESS_ATTACH
    uint32_t r = guest_call(c, m->entry, 3, a);
    rt_log("[rt] %s DllMain(PROCESS_ATTACH) -> %u", m->name, r);
}
static void attach_modules(CPU *c) {
    uint8_t state[256] = {0};
    for (int i = 0; rt_modules[i] && i < 256; i++) attach_one(c, i, state);
}
static int mod_dispatch(CPU *c, uint32_t t) {   // an indirect call into a module's code
    const RtModule *m = mod_containing(t); if (!m) return 0;
    int lo = 0, hi = m->nfuncs - 1;
    while (lo <= hi) { int k = (lo + hi) / 2; if (m->funcs[k].addr == t) { m->funcs[k].fn(c); return 1; } if (m->funcs[k].addr < t) lo = k + 1; else hi = k - 1; }
    return 0;
}

// ---------------- dispatch ----------------
gfn *rt_fast_tab; uint32_t rt_fast_lo, rt_fast_n;

static const char *func_name(uint32_t a, char *buf, size_t n) {
    if (a >= HOSTFN_BASE && a < HOSTFN_BASE + 16u * NHOSTFN) {
        const char *s = hostnames[(a - HOSTFN_BASE) / 16];
        snprintf(buf, n, "%s", s ? s : "host fn"); return buf;
    }
    const RtModule *md = mod_containing(a);
    if (md) {
        int lo = 0, hi = md->nfuncs - 1, best = -1;
        while (lo <= hi) { int m = (lo + hi) / 2; if (md->funcs[m].addr <= a) { best = m; lo = m + 1; } else hi = m - 1; }
        if (best < 0) snprintf(buf, n, "%s!0x%x", md->name, a);
        else snprintf(buf, n, "%s!F_%x+0x%x", md->name, md->funcs[best].addr, a - md->funcs[best].addr);
        return buf;
    }
    int lo = 0, hi = ngfuncs - 1, best = -1;
    while (lo <= hi) { int m = (lo + hi) / 2; if (gfuncs[m].addr <= a) { best = m; lo = m + 1; } else hi = m - 1; }
    if (best < 0) snprintf(buf, n, "0x%x", a);
    else snprintf(buf, n, "F_%x+0x%x", gfuncs[best].addr, a - gfuncs[best].addr);
    return buf;
}

void guest_backtrace(CPU *c) {
    char b[96];
    fprintf(stderr, "[rt]   in %s  eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x\n",
            func_name(c->fn, b, sizeof b), c->eax, c->ecx, c->edx, c->ebx, c->esp, c->ebp, c->esi, c->edi);
    fprintf(stderr, "[rt]   stack:");
    for (int k = 0; k < 24; k++) {
        uint32_t a = c->esp + 4 * k;
        if (a < c->stack_lo || a + 4 > c->stack_hi) break;
        uint32_t v = rds32(a);
        if ((v >= gimage_base && v < gimage_base + gimage_size) || mod_containing(v)) fprintf(stderr, " [%d]%s", k, func_name(v, b, sizeof b));
    }
    fprintf(stderr, "\n");
}

void call_ind_slow(CPU *c, uint32_t t) {
    if (t >= HOSTFN_BASE && t < HOSTFN_BASE + 16u * NHOSTFN && (hostfns[(t - HOSTFN_BASE) / 16] || hostfns_ctx[(t - HOSTFN_BASE) / 16])) {
        uint32_t i = (t - HOSTFN_BASE) / 16;
        if (hostfns[i]) hostfns[i](c); else hostfns_ctx[i](c, hostctx[i]);
        c->esp += 4;   // the guest `ret` of a native function: pop the return address the caller pushed
        return;
    }
    int lo = 0, hi = ngfuncs - 1;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        if (gfuncs[m].addr == t) { gfuncs[m].fn(c); return; }
        if (gfuncs[m].addr < t) lo = m + 1; else hi = m - 1;
    }
    if (mod_dispatch(c, t)) return;
    char b[96];
    fprintf(stderr, "[rt] indirect call/jump to unknown address 0x%x (return address %s)\n", t, func_name(rds32(c->esp), b, sizeof b));
    guest_backtrace(c);
    // after the game asked to quit (PostQuitMessage): a call through an object its teardown already freed, which
    // Windows' heap usually lets slip by (freed memory keeps its contents for a while): end the process cleanly
    extern volatile int rt_quitting;
    if (rt_quitting && !(t >= gimage_base && t < gimage_base + gimage_size)) { fprintf(stderr, "[rt] the game is shutting down: exiting\n"); exit(0); }
    abort();
}

void bad_insn(CPU *c, uint32_t a, const char *what) {
    char b[96];
    fprintf(stderr, "[rt] unsupported instruction at 0x%x (%s): %s\n", a, func_name(a, b, sizeof b), what);
    guest_backtrace(c);
    abort();
}
void bad_jump(CPU *c, uint32_t t, uint32_t from) {
    fprintf(stderr, "[rt] bad jump to 0x%x at 0x%x\n", t, from); guest_backtrace(c); abort();
}
void missing_func(CPU *c, uint32_t t, uint32_t from) {
    // not found by the translator's discovery: try the dispatch table (a start found only at run time is a bug
    // to report, so the translator can learn its pattern)
    char b[96];
    fprintf(stderr, "[rt] call to untranslated code 0x%x from 0x%x (%s)\n", t, from, func_name(from, b, sizeof b));
    guest_backtrace(c);
    abort();
}
void cpu_int(CPU *c, uint32_t a, int n) {
    if (n == 0x29) { fprintf(stderr, "[rt] __fastfail(%u) at 0x%x\n", c->ecx, a); guest_backtrace(c); abort(); }
    fprintf(stderr, "[rt] int 0x%x at 0x%x\n", n, a); guest_backtrace(c); abort();
}

static int lax = -1;
void unimpl_import(CPU *c, const char *name) {
    if (lax < 0) lax = getenv("RT_STRICT") == NULL;
    char b[96];
    if (!lax) {
        fprintf(stderr, "[rt] unimplemented import %s (called from %s)\n", name, func_name(rds32(c->esp), b, sizeof b));
        guest_backtrace(c);
        abort();
    }
    static const char *seen[2048]; static int nseen;
    for (int i = 0; i < nseen; i++) if (seen[i] == name) { c->eax = 0; return; }
    if (nseen < 2048) seen[nseen++] = name;
    fprintf(stderr, "[lax] %s (from %s) -> 0   (stdcall arguments are NOT popped)\n", name, func_name(rds32(c->esp), b, sizeof b));
    c->eax = 0;
}

// ---------------- CPU helpers ----------------
void cpu_cpuid(CPU *c) {
    uint32_t leaf = c->eax, a = 0, b = 0, cc = 0, d = 0;
    switch (leaf) {
    case 0: a = 1; b = 0x756e6547; d = 0x49656e69; cc = 0x6c65746e; break;   // "GenuineIntel", max leaf 1
    case 1:
        a = 0x000206A7;                    // family 6 model 42 (a Sandy Bridge-class part, before AVX use)
        b = (8u << 16) | (1u << 8);        // 8 logical processors, clflush 8*8
        cc = (1u << 0) | (1u << 9) | (1u << 13);   // SSE3, SSSE3, CMPXCHG16B
        d = (1u << 0) | (1u << 4) | (1u << 8) | (1u << 15) | (1u << 19) | (1u << 23) | (1u << 24) | (1u << 25) | (1u << 26);
        break;                             // FPU TSC CX8 CMOV CLFSH MMX FXSR SSE SSE2 (no SSE4/AVX: the translator doesn't do them)
    case 0x80000000: a = 0x80000004; break;
    case 0x80000002: case 0x80000003: case 0x80000004: {
        static const char brand[48] = "Apple Silicon (recompiled)";
        const uint32_t *w = (const uint32_t *)(brand + 16 * (leaf - 0x80000002));
        a = w[0]; b = w[1]; cc = w[2]; d = w[3];
        break;
    }
    default: break;
    }
    c->eax = a; c->ebx = b; c->ecx = cc; c->edx = d;
}

double fpu_round(CPU *c, double v) {
    switch ((c->fcw >> 10) & 3) {
    case 0: return nearbyint(v);
    case 1: return floor(v);
    case 2: return ceil(v);
    default: return trunc(v);
    }
}
double sse_round(CPU *c, double v) {
    switch ((c->mxcsr >> 13) & 3) {
    case 0: return nearbyint(v);
    case 1: return floor(v);
    case 2: return ceil(v);
    default: return trunc(v);
    }
}
double rd80(uint32_t a) {
    uint64_t m = rds64(a); uint16_t se = rds16(a + 8);
    int s = se >> 15, e = se & 0x7FFF;
    if (!e && !m) return s ? -0.0 : 0.0;
    if (e == 0x7FFF) return (m << 1) ? NAN : (s ? -INFINITY : INFINITY);
    double v = ldexp((double)m, e - 16383 - 63);
    return s ? -v : v;
}
void wr80(uint32_t a, double v) {
    uint16_t se = signbit(v) ? 0x8000 : 0; uint64_t m = 0;
    if (v != v) { se |= 0x7FFF; m = 0xC000000000000000ull; }
    else if (isinf(v)) { se |= 0x7FFF; m = 0x8000000000000000ull; }
    else if (v != 0) {
        int e; double f = frexp(fabs(v), &e);   // f in [0.5, 1)
        m = (uint64_t)ldexp(f, 64);
        se |= (uint16_t)(e - 1 + 16383);
    }
    wrs64(a, m); wrs16(a + 8, se);
}

// ---------------- debugging ----------------
uint32_t rt_watch_addr;
void rt_watch_bulk(uint32_t dst, uint32_t n, const char *who) {
    if (rt_watch_addr - dst < n) {
        CPU *c = rt_cpu(); char b[96];
        rt_log("[watch] %s writes 0x%x..0x%x over 0x%x (called from %s)", who, dst, dst + n, rt_watch_addr,
               c ? func_name(rds32(c->esp), b, sizeof b) : "?");
    }
}

// a place for debugger breakpoints: probes call it (e.g. when an object of interest is constructed)
__attribute__((noinline)) void rt_debug_hook(uint32_t a) { __asm__ volatile("" ::: "memory"); (void)a; }

// ---------------- threads and TEBs ----------------
static pthread_key_t thread_key;
uint32_t rt_peb, rt_process_heap;
static uint32_t next_tid = 0x100;
RtThread *rt_thread(void) { return pthread_getspecific(thread_key); }
CPU *rt_cpu(void) { RtThread *t = rt_thread(); return t ? t->cpu : NULL; }

// Static TLS (__declspec(thread)): the image's TLS directory names a template (initialized data + zero fill) and the
// variable that receives the module's TLS index. Every thread gets its own copy of the template in slot 0 of the
// array at TEB+0x2C; the exe's index is 0. TLS callbacks are not run (logged if an image has any).
static uint32_t tls_start, tls_end, tls_zero;
static void rt_tls_init(void) {
    uint32_t pe = gimage_base + rd32(gimage_base + 0x3C);
    if (rd16(pe + 0x18) != 0x10B) return;                       // PE32 optional header
    uint32_t rva = rd32(pe + 0x18 + 96 + 9 * 8), size = rd32(pe + 0x18 + 96 + 9 * 8 + 4);
    if (!rva || !size) return;
    uint32_t d = gimage_base + rva;
    tls_start = rd32(d); tls_end = rd32(d + 4); tls_zero = rd32(d + 16);
    uint32_t index = rd32(d + 8), callbacks = rd32(d + 12);
    if (index) wr32(index, 0);
    if (callbacks && rd32(callbacks)) rt_log("[rt] the image has TLS callbacks (first 0x%x): not run", rd32(callbacks));
    if (rt_verbose) rt_log("[rt] static TLS: template 0x%x-0x%x + %u zero bytes, index at 0x%x", tls_start, tls_end, tls_zero, index);
}
static void rt_tls_thread_block(uint32_t array) {
    uint32_t data = tls_end > tls_start ? tls_end - tls_start : 0, n = data + tls_zero;
    if (!n) return;
    uint32_t blk = gcalloc(1, (n + 15) & ~15u);
    if (data) memcpy(G2H(blk), G2H(tls_start), data);
    wr32(array, blk);
}

uint32_t rt_teb_alloc(RtThread *t, uint32_t stack_lo, uint32_t stack_hi) {
    uint32_t teb = gvm_alloc(0, 0x2000, 1, 4);
    wr32(teb + 0x00, 0xFFFFFFFFu);        // ExceptionList: end of the SEH chain
    wr32(teb + 0x04, stack_hi);           // StackBase
    wr32(teb + 0x08, stack_lo);           // StackLimit
    wr32(teb + 0x18, teb);                // Self
    wr32(teb + 0x20, 0x10);               // ClientId.UniqueProcess
    wr32(teb + 0x24, t->tid);             // ClientId.UniqueThread
    wr32(teb + 0x2C, teb + 0x1000);       // ThreadLocalStoragePointer: static TLS array, slot 0 = the exe's block
    rt_tls_thread_block(teb + 0x1000);
    wr32(teb + 0x30, rt_peb);             // ProcessEnvironmentBlock
    t->teb = teb;
    return teb;
}

RtThread *rt_thread_new(uint32_t stack_size) {
    RtThread *t = calloc(1, sizeof *t);
    CPU *c = calloc(1, sizeof *c);
    if (stack_size < 0x10000) stack_size = 0x100000;
    uint32_t stk = gvm_alloc(0, stack_size, 1, 4);
    if (!stk) rt_fatal("out of guest memory for a %u-byte stack", stack_size);
    c->stack_lo = stk; c->stack_hi = stk + stack_size;
    c->esp = c->stack_hi - 64;
    c->fcw = 0x27F;       // MSVC CRT default: double precision, round to nearest, all exceptions masked
    c->mxcsr = 0x1F80;
    c->thread = t;
    t->cpu = c;
    t->tid = __atomic_fetch_add(&next_tid, 4, __ATOMIC_SEQ_CST);
    c->fsbase = rt_teb_alloc(t, c->stack_lo, c->stack_hi);
    return t;
}
// ---- RT_HITCH_TRACE=<ms> (default 40): a profiler for stalled frames only. While no Present has happened for that
// long, the game's main thread and its rendering thread are sampled every millisecond (a signal; the handler stores the
// call stack); every 20 s and at exit the totals are printed: where the stalls' time went, by innermost function
// ("self") and by runtime function anywhere on the stack ("incl": import shims I_*, runtime helpers).
#include <dlfcn.h>
_Atomic uint64_t rt_last_present_ns;   // time of the last Present (d3d9_bridge.cpp calls rt_note_present)
void rt_note_present(void) { rt_last_present_ns = clock_gettime_nsec_np(CLOCK_MONOTONIC); }
static pthread_t hitch_threads[128]; static uint32_t hitch_tids[128]; static uint8_t hitch_sampled[128]; static _Atomic int n_hitch_threads;
// a thread got its name (kernel32.c, the SetThreadName exception): the rendering thread is sampled too
void rt_hitch_thread_name(uint32_t tid, const char *name) {
    for (int i = 0; i < n_hitch_threads && i < 128; i++) if (hitch_tids[i] == tid) hitch_sampled[i] = !strncmp(name, "RenderingThread", 15);
}
#define HS_DEPTH 28
#define HS_MAX 1500000
static struct { uint8_t thread, n; void *pc[HS_DEPTH]; } *hs; static _Atomic int n_hs;
static pthread_t hitch_host[3];   // DXVK's submit, queue and command-stream threads (found by name)
static pthread_t hitch_other[96]; static int n_hitch_other;   // every other host thread (DXVK's compiler workers, GCD workers)
#include <mach/mach.h>
static void hitch_find_host_threads(void) {
    thread_act_array_t list; mach_msg_type_number_t n = 0;
    if (task_threads(mach_task_self(), &list, &n) != KERN_SUCCESS) return;
    static const char *names[3] = {"dxvk-submit", "dxvk-queue", "dxvk-cs"};
    for (mach_msg_type_number_t i = 0; i < n; i++) {
        pthread_t p = pthread_from_mach_thread_np(list[i]); char nm[64] = "";
        if (!p || pthread_equal(p, pthread_self())) { mach_port_deallocate(mach_task_self(), list[i]); continue; }
        int known = 0;
        if (!pthread_getname_np(p, nm, sizeof nm)) for (int k = 0; k < 3; k++) if (!strcmp(nm, names[k])) { hitch_host[k] = p; known = 1; }
        for (int k = 0; k < n_hitch_threads && k < 128; k++) if (pthread_equal(hitch_threads[k], p)) known = 1;
        if (!known && n_hitch_other < 96 && strncmp(nm, "dxvk-shader", 11) == 0) hitch_other[n_hitch_other++] = p;
        mach_port_deallocate(mach_task_self(), list[i]);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)list, n * sizeof *list);
}
static void hitch_handler(int sig) {
    (void)sig;
    int i = n_hs++; if (i >= HS_MAX) { n_hs = HS_MAX; return; }
    void *bt[HS_DEPTH + 2]; int n = backtrace(bt, HS_DEPTH + 2);
    int self = 1; pthread_t me = pthread_self();
    if (pthread_equal(hitch_threads[0], me)) self = 0;
    else { for (int k = 0; k < 3; k++) if (hitch_host[k] && pthread_equal(hitch_host[k], me)) self = 2 + k;
           for (int k = 0; k < n_hitch_other; k++) if (pthread_equal(hitch_other[k], me)) self = 5; }
    // bt[0] is this handler, bt[1] the signal trampoline, bt[2] the interrupted code
    hs[i].thread = (uint8_t)self; hs[i].n = (uint8_t)(n > 2 ? n - 2 : 0);
    for (int k = 2; k < n; k++) hs[i].pc[k - 2] = bt[k];
}
typedef struct { const char *name; int self, incl; } HitchSym;
static int hitch_cmp_self(const void *a, const void *b) { return ((const HitchSym *)b)->self - ((const HitchSym *)a)->self; }
static int hitch_cmp_incl(const void *a, const void *b) { return ((const HitchSym *)b)->incl - ((const HitchSym *)a)->incl; }
static int hitch_stalls; static double hitch_ms;
static void hitch_report(void) {
    static const char *gname[6] = {"main", "render", "dxvk-submit", "dxvk-queue", "dxvk-cs", "dxvk-shader workers"};
    static HitchSym *tab; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    if (!tab) tab = calloc(8192, sizeof *tab);
    int n = n_hs; if (n > HS_MAX) n = HS_MAX;
    fprintf(stderr, "[hitch] ===== %d stalled frames, %.0f ms beyond the threshold (cumulative)\n", hitch_stalls, hitch_ms);
    for (int g = 0; g < 6; g++) {
        int ntab = 0, total = 0;
        for (int i = 0; i < n; i++) {
            if (hs[i].thread != g) continue;
            total++;
            const char *seen[HS_DEPTH]; int nseen = 0;
            for (int k = 0; k < hs[i].n; k++) {
                Dl_info d; const char *nm = dladdr(hs[i].pc[k], &d) && d.dli_sname ? d.dli_sname : "?";
                int dup = 0; for (int q = 0; q < nseen; q++) if (seen[q] == nm) dup = 1;
                if (k && dup) continue;
                if (nseen < HS_DEPTH) seen[nseen++] = nm;
                int t = 0; while (t < ntab && tab[t].name != nm) t++;
                if (t == ntab) { if (ntab == 8192) continue; tab[ntab].name = nm; tab[ntab].self = tab[ntab].incl = 0; ntab++; }
                if (k == 0) tab[t].self++;
                tab[t].incl++;
            }
        }
        if (!total) continue;
        qsort(tab, (size_t)ntab, sizeof *tab, hitch_cmp_self);
        fprintf(stderr, "[hitch] %s (%d samples) self:", gname[g], total);
        for (int i = 0; i < ntab && i < 14 && tab[i].self * 100 >= total; i++) fprintf(stderr, " %.60s=%d", tab[i].name, tab[i].self);
        fprintf(stderr, "\n");
        qsort(tab, (size_t)ntab, sizeof *tab, hitch_cmp_incl);
        fprintf(stderr, "[hitch] %s incl:", gname[g]);
        for (int i = 0, shown = 0; i < ntab && shown < 22 && tab[i].incl * 100 >= total * 2; i++) {
            const char *nm = tab[i].name;
            if (nm[0] == 'F' && nm[1] == '_') continue;                      // guest functions: see "self"
            if (!strcmp(nm, "thread_start") || !strcmp(nm, "_pthread_start") || !strcmp(nm, "thread_main") || !strcmp(nm, "guest_call") ||
                !strcmp(nm, "game_main") || !strcmp(nm, "game_thread") || !strcmp(nm, "call_ind_slow") || !strcmp(nm, "trampoline")) continue;
            fprintf(stderr, " %.60s=%d", nm, tab[i].incl); shown++;
        }
        fprintf(stderr, "\n");
    }
    pthread_mutex_unlock(&mu);
}
static void *hitch_main(void *arg) {
    double thr = atof(getenv("RT_HITCH_TRACE")); if (thr <= 0) thr = 40;
    uint64_t stalled = 0, last_report = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    for (;;) {
        usleep(1000);
        uint64_t last = rt_last_present_ns, now = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        if (last && (double)(now - last) / 1e6 >= thr && (double)(now - last) / 1e9 < 20) {
            if (stalled != last) { stalled = last; hitch_stalls++; }
            hitch_ms += 1;
            for (int i = 0; i < n_hitch_threads; i++) {
                if (i && !hitch_sampled[i]) continue;
                pthread_kill(hitch_threads[i], SIGUSR2);
            }
            if (!hitch_host[0]) hitch_find_host_threads();
            for (int k = 0; k < 3; k++) if (hitch_host[k]) pthread_kill(hitch_host[k], SIGUSR2);
            for (int k = 0; k < n_hitch_other; k++) pthread_kill(hitch_other[k], SIGUSR2);
        }
        if (now - last_report > 20000000000ull) { last_report = now; hitch_report(); }
    }
    return NULL;
}
// Debugging: a file "threads.req" in RT_SHOT_DIR makes every guest thread log its call stack (host frames, which
// name the translated guest functions F_<addr>), e.g. to see where a thread waits. Signal SIGUSR1, handled per thread.
static pthread_t dump_pt[256]; static uint32_t dump_tid[256]; static int n_dump;
static void dump_handler(int sig) {
    (void)sig;
    void *bt[28]; int n = backtrace(bt, 28);
    char line[1400]; size_t o = 0;
    RtThread *t = pthread_getspecific(thread_key);
    o += (size_t)snprintf(line + o, sizeof line - o, "[threads] t%u:", t ? t->tid : 0);
    for (int i = 2; i < n && o < sizeof line - 60; i++) {   // skip the handler and the signal trampoline
        Dl_info d; if (!dladdr(bt[i], &d) || !d.dli_sname) continue;
        if (!strncmp(d.dli_sname, "_sigtramp", 9)) continue;
        o += (size_t)snprintf(line + o, sizeof line - o, " %s+%lx", d.dli_sname, (unsigned long)((char *)bt[i] - (char *)d.dli_saddr));
    }
    rt_log("%s", line);
}
static void *dump_watch(void *dir) {
    char req[1100]; snprintf(req, sizeof req, "%s/threads.req", (const char *)dir);
    for (;;) {
        usleep(500000);
        if (access(req, F_OK)) continue;
        unlink(req);
        rt_log("[threads] %d guest threads:", n_dump);
        for (int i = 0; i < n_dump; i++) { pthread_kill(dump_pt[i], SIGUSR1); usleep(20000); }
    }
    return NULL;
}
void rt_thread_attach(RtThread *t) {
    pthread_setspecific(thread_key, t);
    {
        static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
        pthread_mutex_lock(&mu);
        if (n_dump < 256) { dump_pt[n_dump] = pthread_self(); dump_tid[n_dump] = t->tid; n_dump++; }
        if (n_dump == 1 && getenv("RT_SHOT_DIR")) {
            struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_handler = dump_handler; sa.sa_flags = SA_RESTART;
            sigaction(SIGUSR1, &sa, NULL);
            pthread_t th; pthread_create(&th, NULL, dump_watch, (void *)getenv("RT_SHOT_DIR"));
        }
        pthread_mutex_unlock(&mu);
    }
    if (getenv("RT_HITCH_TRACE")) {
        int i = n_hitch_threads++;
        if (i < 128) { hitch_threads[i] = pthread_self(); hitch_tids[i] = t->tid; } else n_hitch_threads = 128;
        if (i == 0) {
            hs = calloc(HS_MAX, sizeof *hs);
            struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_handler = hitch_handler; sa.sa_flags = SA_RESTART;
            sigaction(SIGUSR2, &sa, NULL);
            atexit(hitch_report);
            pthread_t th; pthread_create(&th, NULL, hitch_main, NULL);
        }
    }
}

uint32_t guest_call(CPU *c, uint32_t addr, int nargs, const uint32_t *args) {
    uint32_t esp0 = c->esp;
    for (int i = nargs - 1; i >= 0; i--) PUSH(c, args[i]);
    PUSH(c, 0xFFFFFFF0u);   // return address nobody returns to (the C call returns instead)
    call_ind(c, addr);
    c->esp = esp0;          // cdecl or stdcall alike
    return c->eax;
}

// ---------------- crash reporting ----------------
// Which guest instruction faulted: atos maps the host pc to a line of the generated C (debug builds), and every
// translated line ends with the x86 address it came from (/*@addr*/). RT_ATOS=0 skips this.
#include <mach-o/dyld.h>
#include <sys/ucontext.h>
static void crash_guest_pc(void *uc) {
    if (!uc || (getenv("RT_ATOS") && !strcmp(getenv("RT_ATOS"), "0"))) return;
    uintptr_t pc = (uintptr_t)((ucontext_t *)uc)->uc_mcontext->__ss.__pc;
    char exe[1024]; uint32_t n = sizeof exe; if (_NSGetExecutablePath(exe, &n)) return;
    char cmd[1400], out[512] = "";
    snprintf(cmd, sizeof cmd, "atos -o '%s' -arch arm64 0x%lx 2>/dev/null", exe, (unsigned long)(pc - (uintptr_t)_dyld_get_image_vmaddr_slide(0)));
    FILE *f = popen(cmd, "r"); if (!f) return;
    if (!fgets(out, sizeof out, f)) out[0] = 0;
    pclose(f);
    out[strcspn(out, "\n")] = 0;
    fprintf(stderr, "[rt]   host pc: %s\n", out);
    char *lp = strrchr(out, '('), *colon = lp ? strrchr(lp, ':') : NULL;   // "... (code_0096.c:1234)"
    if (!lp || !colon) return;
    *colon = 0; int line = atoi(colon + 1);
    char path[1200], *slash = strrchr(exe, '/'); if (slash) *slash = 0;
    snprintf(path, sizeof path, "%s/../gen/%s", exe, lp + 1);   // dev build: build/<binary>, sources in gen/
    unsigned fa = 0; const char *fn = strstr(out, "F_");      // code of a recompiled DLL: modgen/<dll>/
    if (fn && sscanf(fn + 2, "%x", &fa) == 1) {
        const RtModule *md = mod_containing(fa);
        if (md) {
            char cn[64]; size_t k = 0;   // the module's folder: its file name, lower case, without ".dll"
            for (const char *q = md->name; *q && *q != '.' && k < sizeof cn - 1; q++) cn[k++] = isalnum((unsigned char)*q) ? (char)tolower((unsigned char)*q) : '_';
            cn[k] = 0;
            snprintf(path, sizeof path, "%s/../modgen/%s/%s", exe, cn, lp + 1);
        }
    }
    FILE *g = fopen(path, "r"); if (!g) return;
    static char buf[4096]; char tag[32] = ""; int k = 0;
    while (fgets(buf, sizeof buf, g) && ++k <= line) {   // the last tag at or before the line
        char *t = strstr(buf, "/*@");
        if (t) { char *e = strstr(t, "*/"); if (e && e - t - 3 < 30) { memcpy(tag, t + 3, (size_t)(e - t - 3)); tag[e - t - 3] = 0; } }
    }
    fclose(g);
    if (tag[0]) fprintf(stderr, "[rt]   faulting guest instruction: 0x%s\n", tag);
}
static void crash_handler(int sig, siginfo_t *si, void *uc) {
    uintptr_t fa = (uintptr_t)si->si_addr;
    CPU *c = rt_cpu();
    fprintf(stderr, "\n[rt] signal %d at host address %p", sig, si->si_addr);
    if (fa >= GUEST_BASE && fa < GUEST_BASE + (1ull << 32)) fprintf(stderr, " (guest 0x%x)", (uint32_t)(fa - GUEST_BASE));
    fprintf(stderr, "\n");
    crash_guest_pc(uc);
    if (c) guest_backtrace(c);
    void *bt[32]; int n = backtrace(bt, 32); backtrace_symbols_fd(bt, n, 2);
    signal(sig, SIG_DFL);
    raise(sig);
}

// ---------------- image loading ----------------
static void build_dispatch(void) {
    uint32_t lo = 0xFFFFFFFFu, hi = 0;
    for (int i = 0; i < ngsections; i++) if (gsections[i].flags & 0x20000000) {
        if (gsections[i].va < lo) lo = gsections[i].va;
        if (gsections[i].va + gsections[i].vsize > hi) hi = gsections[i].va + gsections[i].vsize;
    }
    rt_fast_lo = lo; rt_fast_n = (hi - lo + 15) / 16;
    rt_fast_tab = calloc(rt_fast_n, sizeof(gfn));
    int unaligned = 0;
    for (int i = 0; i < ngfuncs; i++) {
        uint32_t off = gfuncs[i].addr - lo;
        if (!(off & 15) && off / 16 < rt_fast_n) rt_fast_tab[off / 16] = gfuncs[i].fn; else unaligned++;
    }
    if (rt_verbose) rt_log("[rt] dispatch: %d functions, %d off the 16-byte grid", ngfuncs, unaligned);
}

void rt_bind_imports(void);   // imports.c: IAT slots -> host trampolines

static void load_image(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) rt_fatal("can't open the game image %s: %s", path, strerror(errno));
    // header page (the CRT and Steam read the PE header through GetModuleHandle(NULL))
    mprotect(G2H(gimage_base), (gimage_size + 0xFFF) & ~0xFFFu, PROT_READ | PROT_WRITE);   // untouched: reads as zero
    pread(fd, G2H(gimage_base), 0x1000, 0);
    for (int i = 0; i < ngsections; i++) {
        const GSection *s = &gsections[i];
        uint32_t n = s->fsize < s->vsize ? s->fsize : s->vsize;
        if (!s->vsize) n = s->fsize;
        if (n && pread(fd, G2H(s->va), n, s->foff) != (ssize_t)n) rt_fatal("short read of section %s", s->name);
    }
    close(fd);
    gvm_reserve(gimage_base, gimage_base + gimage_size);   // keep stacks and heap blocks off the image
    rt_tls_init();
}

static void process_init(void) {
    // PEB: BeingDebugged = 0, ImageBaseAddress, ProcessHeap, OS version 6.1 (Windows 7) for VerifyVersionInfo paths
    rt_peb = gvm_alloc(0, 0x1000, 1, 4);
    wr32(rt_peb + 0x08, gimage_base);
    rt_process_heap = 0x00350000u;   // a handle value; HeapAlloc ignores which heap
    wr32(rt_peb + 0x18, rt_process_heap);
    wr32(rt_peb + 0xA4, 6); wr32(rt_peb + 0xA8, 1); wr16(rt_peb + 0xAC, 7601);
}

char rt_game_dir[1024], rt_data_dir[1024], rt_exe_dir[1024];
// Launched from Finder or by Steam (stderr isn't a terminal): the log goes to ~/Library/Logs/<name>.log, with the
// previous sessions' logs kept as <name>.prev.log to .prev4.log (as the 64-bit runtime does); RT_LOG_STDERR=1 keeps it
// on stderr
void rt_log_to_file(const char *name) {
    if (isatty(2) || getenv("RT_LOG_STDERR")) return;   // RT_LOG_STDERR=1: scripts reading the output keep it
    char log[1100], a[1100], b[1100];
    snprintf(log, sizeof log, "%s/Library/Logs/%s.log", getenv("HOME") ? getenv("HOME") : "/tmp", name);
    int stem = (int)(strlen(log) - 4);
    for (int k = 4; k >= 2; k--) {   // prev3 -> prev4, prev2 -> prev3, prev -> prev2
        if (k == 2) snprintf(a, sizeof a, "%.*s.prev.log", stem, log);
        else snprintf(a, sizeof a, "%.*s.prev%d.log", stem, log, k - 1);
        snprintf(b, sizeof b, "%.*s.prev%d.log", stem, log, k);
        rename(a, b);
    }
    snprintf(a, sizeof a, "%.*s.prev.log", stem, log);
    rename(log, a);
    if (freopen(log, "w", stderr)) setvbuf(stderr, NULL, _IONBF, 0);
}
void (*rt_guest_window_hook)(void *base, uint64_t size);
int rt_game_main(int argc, char **argv);   // game.c: settings, then rt_run

#include <mach-o/dyld.h>
#include <libgen.h>
void rt_init(const char *image_path) {
    if (getenv("RT_WATCH")) rt_watch_addr = (uint32_t)strtoul(getenv("RT_WATCH"), NULL, 16);
    pthread_key_create(&thread_key, NULL);
    { char exe[1024]; uint32_t n = sizeof exe; if (_NSGetExecutablePath(exe, &n) == 0) snprintf(rt_exe_dir, sizeof rt_exe_dir, "%s", dirname(exe)); }
    char found[2048];
    if (!image_path) {   // rt_game.image: app bundle Resources, next to the binary, one folder up (build/<binary>)
        const char *rel[] = {"/../Resources/", "/", "/../"};
        for (int i = 0; i < 3 && !image_path; i++) {
            snprintf(found, sizeof found, "%s%s%s", rt_exe_dir, rel[i], rt_game.image);
            if (access(found, R_OK) == 0) image_path = found;
        }
        if (!image_path) rt_fatal("the game image %s was not found next to %s (build it with the game project's Makefile)", rt_game.image, rt_exe_dir);
    }
    void *want = (void *)(uintptr_t)GUEST_BASE;
    // mapped read/write (lazily, nothing is committed) so a GPU API can wrap it, then protected
    void *m = mmap(want, 1ull << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (m != want) rt_fatal("couldn't reserve the guest address space at %p (got %p)", want, m);
    if (rt_guest_window_hook) rt_guest_window_hook(m, 1ull << 32);
    mprotect(m, 1ull << 32, PROT_NONE);
    struct sigaction sa = {0};
    sa.sa_sigaction = crash_handler; sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL); sigaction(SIGILL, &sa, NULL); sigaction(SIGFPE, &sa, NULL);
    // the working directory is the exe's folder, as when Windows starts a game: relative paths ("..\\..\\FoxGame",
    // "*.*") must resolve inside the game, never in whatever folder the binary was started from
    if (rt_game_dir[0] && chdir(rt_game_dir)) rt_log("[rt] can't enter the game folder %s", rt_game_dir);
    load_image(image_path);
    for (int i = 0; rt_modules[i]; i++) load_module(rt_modules[i]);   // before anything allocates guest memory
    build_dispatch();
    process_init();
    rt_bind_imports();
    bind_modules();
}

void rt_cocoa_run(void (*fn)(void));
static void game_main(void);
void rt_run(void) { rt_cocoa_run(game_main); }   // AppKit keeps the main thread; the guest runs on a game thread
static void game_main(void) {
    RtThread *t = rt_thread_new(0x400000);   // 4 MiB main stack (the exe's SizeOfStackReserve is 1 MiB; be generous)
    rt_thread_attach(t);
    CPU *c = t->cpu;
    attach_modules(c);
    if (rt_verbose) rt_log("[rt] entering guest entry point 0x%x", gentry);
    guest_call(c, gentry, 0, NULL);
    rt_log("[rt] guest entry point returned 0x%x", c->eax);
    exit((int)c->eax);
}

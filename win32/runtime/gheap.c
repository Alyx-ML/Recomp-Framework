// The guest heap on mimalloc (third_party/mimalloc, MIT): an exclusive arena carved from the guest window, a heap per
// thread (no global lock: games allocate from many threads at once), freed memory returned to the system. Blocks are
// guest memory like any other; gmalloc/gfree/grealloc/gmsize (rt32.c) come here first and fall back to the simple
// size-class heap if the arena is full. RT_HEAP=0: the size-class heap only; RT_HEAP_MB: the arena's size
// (default 1536 MiB).
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include "rt32.h"
#include "mimalloc.h"

static int on = -1; static mi_arena_id_t arena; static uint32_t lo, hi;
static pthread_once_t once = PTHREAD_ONCE_INIT;
static __thread mi_heap_t *th;
uint32_t gvm_alloc(uint32_t addr, uint32_t size, int commit, uint32_t prot);

static void init(void) {
    const char *e = getenv("RT_HEAP");
    if (e && *e == '0') { on = 0; rt_log("[heap] mimalloc off (RT_HEAP=0)"); return; }
    uint32_t mb = getenv("RT_HEAP_MB") ? (uint32_t)atoi(getenv("RT_HEAP_MB")) : 1536;
    if (mb < 64) mb = 64;
    size_t size = (size_t)mb << 20, align = 32u << 20;   // mimalloc's arena blocks are 32 MiB, aligned
    uint32_t g = gvm_alloc(0, (uint32_t)(size + align), 1, 0x04);
    if (!g) { on = 0; rt_log("[heap] no room for a %u MiB arena: size-class heap only", mb); return; }
    uintptr_t h = (uintptr_t)G2H(g), a = (h + align - 1) & ~(uintptr_t)(align - 1);
    mi_option_set(mi_option_purge_decommits, 0);   // purge with madvise only: the window stays mapped read/write
    if (!mi_manage_os_memory_ex((void *)a, size, true, false, true, -1, true, &arena)) {
        on = 0; rt_log("[heap] mimalloc rejected the arena: size-class heap only"); return;
    }
    lo = H2G((void *)a); hi = lo + (uint32_t)size; on = 1;
    rt_log("[heap] mimalloc arena 0x%08x-0x%08x (%u MiB)", lo, hi, mb);
}
static mi_heap_t *heap(void) {
    if (!th) th = mi_heap_new_in_arena(arena);   // mimalloc deletes a thread's heaps when it exits (their blocks live on)
    return th;
}
int gheap_on(void) { if (on < 0) pthread_once(&once, init); return on; }
int gheap_owns(uint32_t p) { return on > 0 && p >= lo && p < hi; }
uint32_t gheap_malloc(uint32_t n) {
    mi_heap_t *h = heap();
    void *p = h ? mi_heap_malloc(h, n ? n : 1) : NULL;
    return p ? H2G(p) : 0;
}
void gheap_free(uint32_t p) { mi_free(G2H(p)); }
uint32_t gheap_size(uint32_t p) { return (uint32_t)mi_usable_size(G2H(p)); }
uint32_t gheap_realloc(uint32_t p, uint32_t n) {   // 0: not moved into the arena (the caller copies)
    mi_heap_t *h = heap();
    void *q = h ? mi_heap_realloc(h, G2H(p), n ? n : 1) : NULL;
    return q ? H2G(q) : 0;
}

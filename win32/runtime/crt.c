#include "com32.h"
// Universal CRT / VC runtime for 32-bit guests (api-ms-win-crt-*, vcruntime140, msvcp140): startup tables,
// heap, strings, stdio on host files, printf/scanf over guest va_lists, and the x87 / SSE2 math entry points.
#include "rt32.h"
#include <ctype.h>
#include <strings.h>
#include <time.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

char rt_cmdline[1024] = "game.exe";   // the game project sets the real one

// ---------------- startup ----------------
static uint32_t atexit_fns[1024]; static int natexit;
static pthread_mutex_t atexit_mu = PTHREAD_MUTEX_INITIALIZER;
static void add_atexit(uint32_t f) { pthread_mutex_lock(&atexit_mu); if (natexit < 1024) atexit_fns[natexit++] = f; pthread_mutex_unlock(&atexit_mu); }
static void run_atexit(void) {
    CPU *c = rt_cpu();
    while (natexit > 0) { uint32_t f = atexit_fns[--natexit]; if (f && c) guest_call(c, f, 0, NULL); }
}
CSHIM(crt__initterm) {
    for (uint32_t p = ARG(0); p < ARG(1); p += 4) { uint32_t f = rd32(p); if (f) guest_call(c, f, 0, NULL); }
    return 0;
}
CSHIM(crt__initterm_e) {
    for (uint32_t p = ARG(0); p < ARG(1); p += 4) {
        uint32_t f = rd32(p);
        if (f) { uint32_t r = guest_call(c, f, 0, NULL); if (r) return r; }
    }
    return 0;
}
CSHIM(crt__initialize_onexit_table) { if (ARG(0)) memset(G2H(ARG(0)), 0, 12); return 0; }
CSHIM(crt__register_onexit_function) { add_atexit(ARG(1)); return 0; }
CSHIM(crt__crt_atexit) { add_atexit(ARG(0)); return 0; }
CSHIM(crt__register_thread_local_exe_atexit_callback) { return 0; }
CSHIM(crt__initialize_narrow_environment) { return 0; }
CSHIM(crt__configure_narrow_argv) { return 0; }
CSHIM(crt__get_narrow_winmain_command_line) {
    static uint32_t s;
    if (!s) {
        const char *p = rt_cmdline;
        if (*p == '"') { p++; while (*p && *p != '"') p++; if (*p) p++; } else while (*p && *p != ' ') p++;
        while (*p == ' ') p++;
        s = gstrdup(p);
    }
    return s;
}
CSHIM(crt__set_app_type) { return 0; }
CSHIM(crt__set_fmode) { return 0; }
CSHIM(crt___p__commode) { static uint32_t p; if (!p) p = gcalloc(1, 4); return p; }
CSHIM(crt__set_new_mode) { return 0; }
CSHIM(crt__configthreadlocale) { return 1; }
CSHIM(crt___setusermatherr) { return 0; }
CSHIM(crt__controlfp_s) {
    // (unsigned *current, unsigned new, unsigned mask): the game only sets precision/rounding; report the default
    uint32_t cur = 0x0009001Fu;
    uint32_t nw = ARG(1), mask = ARG(2);
    if (mask & 0x300) {   // _MCW_RC: rounding -> x87 and SSE control
        uint32_t rc = (nw >> 8) & 3;   // _RC_NEAR 0, _RC_DOWN 0x100, _RC_UP 0x200, _RC_CHOP 0x300
        c->fcw = (uint16_t)((c->fcw & ~0xC00u) | (rc << 10));
        c->mxcsr = (c->mxcsr & ~0x6000u) | (rc << 13);
    }
    if (ARG(0)) wr32(ARG(0), cur);
    return 0;
}
CSHIM(crt__seh_filter_exe) { return 0; }
CSHIM(crt__except_handler4_common) { return 1; }   // ExceptionContinueSearch: no SEH is ever raised
CSHIM(crt___current_exception) { static uint32_t p; if (!p) p = gcalloc(1, 8); return p; }
CSHIM(crt___current_exception_context) { static uint32_t p; if (!p) p = gcalloc(1, 8); return p; }
CSHIM(crt_terminate) { rt_fatal("terminate() called by the game"); }
CSHIM(crt__purecall) { rt_fatal("pure virtual function call"); }
CSHIM(crt__Xlength_error_std__YAXPBD_Z) { rt_fatal("std::length_error: %s", STR(0) ? STR(0) : "?"); }
CSHIM(crt__cexit) { rt_log("[crt] _cexit from 0x%x", rd32(c->esp)); run_atexit(); return 0; }
CSHIM(crt__c_exit) { return 0; }
CSHIM(crt_exit) { rt_log("[crt] exit(%d) from 0x%x", (int)ARG(0), rd32(c->esp)); run_atexit(); com_callsites_dump(); fflush(NULL); _exit((int)ARG(0)); }
CSHIM(crt__exit) { rt_log("[crt] _exit(%d) from 0x%x", (int)ARG(0), rd32(c->esp)); com_callsites_dump(); fflush(NULL); _exit((int)ARG(0)); }
CSHIM(crt__errno) {
    uint32_t teb = c->fsbase;
    return teb + 0xF00;   // a per-thread int inside the TEB page
}

// ---------------- heap ----------------
CSHIM(crt_malloc) { return gmalloc(ARG(0)); }
CSHIM(crt_calloc) { return gcalloc(ARG(0), ARG(1)); }
CSHIM(crt_realloc) { return grealloc(ARG(0), ARG(1)); }
CSHIM(crt_free) { gfree(ARG(0)); return 0; }

// ---------------- memory / strings ----------------
CSHIM(crt_memcpy) { WATCH_BULK(ARG(0), ARG(2), "memcpy"); if (ARG(2)) memmove(G2H(ARG(0)), G2H(ARG(1)), ARG(2)); return ARG(0); }
CSHIM(crt_memmove) { WATCH_BULK(ARG(0), ARG(2), "memmove"); if (ARG(2)) memmove(G2H(ARG(0)), G2H(ARG(1)), ARG(2)); return ARG(0); }
CSHIM(crt_memset) { WATCH_BULK(ARG(0), ARG(2), "memset"); if (ARG(2)) memset(G2H(ARG(0)), (int)ARG(1), ARG(2)); return ARG(0); }
CSHIM(crt_memcmp) { return ARG(2) ? (uint32_t)memcmp(G2H(ARG(0)), G2H(ARG(1)), ARG(2)) : 0; }
CSHIM(crt_memchr) { void *p = ARG(2) ? memchr(G2H(ARG(0)), (int)ARG(1), ARG(2)) : NULL; return hg(p); }
CSHIM(crt_strchr) { return hg(strchr(STR(0), (int)ARG(1))); }
CSHIM(crt_strrchr) { return hg(strrchr(STR(0), (int)ARG(1))); }
CSHIM(crt_strstr) { return hg(strstr(STR(0), STR(1))); }
CSHIM(crt_wcsstr) {
    const uint16_t *h = WSTR(0), *n = WSTR(1);
    size_t nl = w_len(n);
    if (!nl) return ARG(0);
    // character by character: a memcmp of the needle's length would read past the haystack's terminator, and a
    // string that ends at the end of a mapping faults there
    for (; *h; h++) { size_t k = 0; while (k < nl && h[k] == n[k]) k++; if (k == nl) return hg(h); }
    return 0;
}
CSHIM(crt_strncpy) { strncpy(G2H(ARG(0)), STR(1), ARG(2)); return ARG(0); }
CSHIM(crt_strncat) { strncat(G2H(ARG(0)), STR(1), ARG(2)); return ARG(0); }
CSHIM(crt_strncmp) { return (uint32_t)strncmp(STR(0), STR(1), ARG(2)); }
CSHIM(crt__stricmp) { return (uint32_t)strcasecmp(STR(0), STR(1)); }
CSHIM(crt__strnicmp) { return (uint32_t)strncasecmp(STR(0), STR(1), ARG(2)); }
CSHIM(crt__strupr) { for (char *p = G2H(ARG(0)); *p; p++) *p = (char)toupper((unsigned char)*p); return ARG(0); }
CSHIM(crt_tolower) { return (uint32_t)tolower((int)ARG(0)); }
CSHIM(crt_toupper) { return (uint32_t)toupper((int)ARG(0)); }
CSHIM(crt_isdigit) { return (uint32_t)(ARG(0) < 256 && isdigit((int)ARG(0))); }
CSHIM(crt_isupper) { return (uint32_t)(ARG(0) < 256 && isupper((int)ARG(0))); }
static _Thread_local uint32_t strtok_next;
CSHIM(crt_strtok) {
    uint32_t s = ARG(0) ? ARG(0) : strtok_next;
    const char *d = STR(1);
    if (!s) return 0;
    char *p = G2H(s);
    p += strspn(p, d);
    if (!*p) { strtok_next = 0; return 0; }
    char *e = p + strcspn(p, d);
    if (*e) { *e = 0; strtok_next = H2G(e + 1); } else strtok_next = 0;
    return H2G(p);
}
CSHIM(crt_atoi) { return (uint32_t)atoi(STR(0)); }
CSHIM(crt_strtol) {
    char *end; long v = strtol(STR(0), &end, (int)ARG(2));
    if (ARG(1)) wr32(ARG(1), H2G(end));
    if (v > INT32_MAX) v = INT32_MAX; if (v < INT32_MIN) v = INT32_MIN;
    return (uint32_t)(int32_t)v;
}
RAWSHIM(crt_atof) { FPUSH(c, atof(STR(0))); }
CSHIM(crt_mbstowcs) {
    const char *s = STR(1); size_t n = strlen(s);
    if (!ARG(0)) return (uint32_t)n;
    uint32_t k = 0;
    for (; k < ARG(2) && k <= n; k++) wr16(ARG(0) + 2 * k, (uint8_t)s[k]);
    return k > n ? (uint32_t)n : k;
}
static _Thread_local uint32_t rand_state = 1;
CSHIM(crt_rand) { rand_state = rand_state * 214013u + 2531011u; return (rand_state >> 16) & 0x7FFF; }
// qsort: the comparator must only ever see pointers into the guest's array (host qsort may sort through a
// temporary host buffer), so sort in place in guest memory: quicksort with insertion sort for short ranges.
static int q_cmp(CPU *c, uint32_t cmp, uint32_t a, uint32_t b) { uint32_t args[2] = {a, b}; return (int32_t)guest_call(c, cmp, 2, args); }
static void q_swap(uint32_t a, uint32_t b, uint32_t w) {
    if (a == b) return;
    uint8_t *x = G2H(a), *y = G2H(b), t;
    for (uint32_t i = 0; i < w; i++) { t = x[i]; x[i] = y[i]; y[i] = t; }
}
static void q_sort(CPU *c, uint32_t base, uint32_t n, uint32_t w, uint32_t cmp) {
    while (n > 8) {
        uint32_t mid = base + (n / 2) * w, last = base + (n - 1) * w;
        // median of three to the front, then Hoare-style partition around it
        if (q_cmp(c, cmp, mid, base) < 0) q_swap(mid, base, w);
        if (q_cmp(c, cmp, last, base) < 0) q_swap(last, base, w);
        if (q_cmp(c, cmp, last, mid) < 0) q_swap(last, mid, w);
        q_swap(base, mid, w);   // pivot at base
        uint32_t i = 1, j = n - 1;
        for (;;) {
            while (i <= j && q_cmp(c, cmp, base + i * w, base) < 0) i++;
            while (j >= i && q_cmp(c, cmp, base + j * w, base) > 0) j--;
            if (i >= j) break;
            q_swap(base + i * w, base + j * w, w); i++; j--;
        }
        q_swap(base, base + j * w, w);
        // recurse into the smaller half, loop on the larger
        if (j < n - j - 1) { q_sort(c, base, j, w, cmp); base += (j + 1) * w; n -= j + 1; }
        else { q_sort(c, base + (j + 1) * w, n - j - 1, w, cmp); n = j; }
    }
    for (uint32_t i = 1; i < n; i++)
        for (uint32_t k = i; k > 0 && q_cmp(c, cmp, base + (k - 1) * w, base + k * w) > 0; k--) q_swap(base + (k - 1) * w, base + k * w, w);
}
CSHIM(crt_qsort) {
    if (ARG(1) > 1 && ARG(2)) q_sort(c, ARG(0), ARG(1), ARG(2), ARG(3));
    return 0;
}

// ---------------- time ----------------
RAWSHIM(crt__time64) {
    int64_t t = (int64_t)time(NULL);
    if (ARG(0)) wr64(ARG(0), (uint64_t)t);
    c->eax = (uint32_t)t; c->edx = (uint32_t)((uint64_t)t >> 32);
}
static uint32_t tm_buf(void) { return rt_cpu()->fsbase + 0xF40; }   // per-thread struct tm (9 ints) in the TEB page
CSHIM(crt__localtime64) {
    time_t t = (time_t)(int64_t)rd64(ARG(0)); struct tm lt;
    if (!localtime_r(&t, &lt)) return 0;
    uint32_t b = tm_buf();
    int v[9] = {lt.tm_sec, lt.tm_min, lt.tm_hour, lt.tm_mday, lt.tm_mon, lt.tm_year, lt.tm_wday, lt.tm_yday, lt.tm_isdst};
    for (int k = 0; k < 9; k++) wr32(b + 4 * k, (uint32_t)v[k]);
    return b;
}
RAWSHIM(crt__mktime64) {
    uint32_t b = ARG(0); struct tm lt = {0};
    lt.tm_sec = (int)rd32(b); lt.tm_min = (int)rd32(b + 4); lt.tm_hour = (int)rd32(b + 8); lt.tm_mday = (int)rd32(b + 12);
    lt.tm_mon = (int)rd32(b + 16); lt.tm_year = (int)rd32(b + 20); lt.tm_isdst = (int)rd32(b + 32);
    int64_t t = (int64_t)mktime(&lt);
    c->eax = (uint32_t)t; c->edx = (uint32_t)((uint64_t)t >> 32);
}

// ---------------- stdio ----------------
#define NFILES 256
static FILE *files[NFILES];
#define FILE_G(i) (0x7FFE0000u + 0x40u * (uint32_t)(i))   // FILE* values the guest sees (never dereferenced)
static FILE *fget(uint32_t g) {
    if (g < 0x7FFE0000u) return NULL;
    uint32_t i = (g - 0x7FFE0000u) / 0x40;
    return i < NFILES ? files[i] : NULL;
}
CSHIM(crt_fopen) {
    char p[1024]; rt_host_path(STR(0), p, sizeof p);
    char mode[16]; snprintf(mode, sizeof mode, "%s", STR(1));
    for (char *m = mode; *m; m++) if (*m == 't') *m = 'b';
    FILE *f = fopen(p, mode);
    if (getenv("RT_TRACE_FILES")) rt_log("[file] fopen %s (%s) -> %s", p, mode, f ? "ok" : "fail");
    if (!f) return 0;
    for (int i = 1; i < NFILES; i++) if (!files[i]) { files[i] = f; return FILE_G(i); }
    fclose(f); return 0;
}
CSHIM(crt_fclose) {
    FILE *f = fget(ARG(0)); if (!f) return (uint32_t)-1;
    files[(ARG(0) - 0x7FFE0000u) / 0x40] = NULL;
    return (uint32_t)fclose(f);
}
CSHIM(crt_fread) { WATCH_BULK(ARG(0), ARG(1) * ARG(2), "fread"); FILE *f = fget(ARG(3)); return f ? (uint32_t)fread(G2H(ARG(0)), ARG(1), ARG(2), f) : 0; }
CSHIM(crt_fseek) { FILE *f = fget(ARG(0)); return f ? (uint32_t)fseeko(f, (int32_t)ARG(1), (int)ARG(2)) : (uint32_t)-1; }
CSHIM(crt__fseeki64) { FILE *f = fget(ARG(0)); return f ? (uint32_t)fseeko(f, (off_t)(int64_t)ARG64(1), (int)ARG(3)) : (uint32_t)-1; }
CSHIM(crt_ftell) { FILE *f = fget(ARG(0)); return f ? (uint32_t)ftello(f) : (uint32_t)-1; }
int rt_may_modify(const char *host, const char *what);   // imports.c
CSHIM(crt_rename) { char a[1024], b[1024]; rt_host_path(STR(0), a, sizeof a); rt_host_path(STR(1), b, sizeof b); if (!rt_may_modify(a, "rename from") || !rt_may_modify(b, "rename to")) return 0xFFFFFFFFu; return (uint32_t)rename(a, b); }
CSHIM(crt_remove) { char a[1024]; rt_host_path(STR(0), a, sizeof a); if (!rt_may_modify(a, "delete")) return 0xFFFFFFFFu; return (uint32_t)remove(a); }

// ---------------- printf / scanf over guest va_lists ----------------
typedef struct { char *buf; size_t cap, len; } Out;
static void out_put(Out *o, const char *s, size_t n) {
    if (o->len + n + 1 > o->cap) { o->cap = (o->len + n + 1) * 2; o->buf = realloc(o->buf, o->cap); }
    memcpy(o->buf + o->len, s, n); o->len += n; o->buf[o->len] = 0;
}
// format into a host UTF-8 buffer; wide: the guest's %s/%c are UTF-16 (and %hs/%S narrow)
static char *gfmt(const char *fmt, uint32_t ap, int wide) {
    Out o = {0};
    out_put(&o, "", 0);
    for (const char *p = fmt; *p; ) {
        if (*p != '%') { const char *q = strchr(p, '%'); size_t n = q ? (size_t)(q - p) : strlen(p); out_put(&o, p, n); p += n; continue; }
        if (p[1] == '%') { out_put(&o, "%", 1); p += 2; continue; }
        char spec[64]; int k = 0; spec[k++] = *p++;
        while (*p && strchr("-+ #0", *p) && k < 40) spec[k++] = *p++;
        if (*p == '*') { k += snprintf(spec + k, 12, "%d", (int32_t)rd32(ap)); ap += 4; p++; } else while (isdigit((unsigned char)*p) && k < 40) spec[k++] = *p++;
        if (*p == '.') { spec[k++] = *p++; if (*p == '*') { k += snprintf(spec + k, 12, "%d", (int32_t)rd32(ap)); ap += 4; p++; } else while (isdigit((unsigned char)*p) && k < 50) spec[k++] = *p++; }
        int len64 = 0, lng = 0, shrt = 0;
        for (;;) {
            if (p[0] == 'I' && p[1] == '6' && p[2] == '4') { len64 = 1; p += 3; }
            else if (p[0] == 'I' && p[1] == '3' && p[2] == '2') { p += 3; }
            else if (*p == 'l' && p[1] == 'l') { len64 = 1; p += 2; }
            else if (*p == 'l' || *p == 'w') { lng = 1; p++; }
            else if (*p == 'h') { shrt = 1; p++; }
            else if (*p == 'L' || *p == 'z' || *p == 'j' || *p == 't' || *p == 'I') { if (*p == 'j') len64 = 1; p++; }
            else break;
        }
        char t = *p ? *p++ : 0; char tmp[512];
        switch (t) {
        case 'd': case 'i': case 'u': case 'o': case 'x': case 'X': {
            if (len64) { uint64_t v = rd64(ap); ap += 8; spec[k++] = 'l'; spec[k++] = 'l'; spec[k++] = t; spec[k] = 0; snprintf(tmp, sizeof tmp, spec, v); }
            else { uint32_t v = rd32(ap); ap += 4; spec[k++] = t; spec[k] = 0;
                   if (t == 'd' || t == 'i') snprintf(tmp, sizeof tmp, spec, shrt ? (int)(int16_t)v : (int)(int32_t)v);
                   else snprintf(tmp, sizeof tmp, spec, shrt ? (unsigned)(uint16_t)v : v); }
            out_put(&o, tmp, strlen(tmp)); break;
        }
        case 'p': { uint32_t v = rd32(ap); ap += 4; snprintf(tmp, sizeof tmp, "%08X", v); out_put(&o, tmp, strlen(tmp)); break; }
        case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': case 'a': case 'A': {
            double v = rdd(ap); ap += 8; spec[k++] = t; spec[k] = 0; snprintf(tmp, sizeof tmp, spec, v); out_put(&o, tmp, strlen(tmp)); break;
        }
        case 'c': case 'C': {
            uint32_t v = rd32(ap); ap += 4;
            int w = (t == 'C') ? !wide : (wide ? !shrt : lng);
            char u[8]; uint16_t ws[2] = {(uint16_t)v, 0};
            if (w) w_to_utf8(ws, u, sizeof u); else { u[0] = (char)v; u[1] = 0; }
            spec[k++] = 's'; spec[k] = 0; snprintf(tmp, sizeof tmp, spec, u); out_put(&o, tmp, strlen(tmp)); break;
        }
        case 's': case 'S': {
            uint32_t v = rd32(ap); ap += 4;
            int w = (t == 'S') ? !wide : (wide ? !shrt : lng);
            const char *s = "(null)"; char *heap = NULL;
            if (v) {
                if (w) { size_t n = w_len(G2H(v)); heap = malloc(n * 4 + 1); w_to_utf8(G2H(v), heap, n * 4 + 1); s = heap; }
                else s = G2H(v);
            }
            spec[k++] = 's'; spec[k] = 0;
            int n = snprintf(NULL, 0, spec, s); char *b = malloc((size_t)n + 1); snprintf(b, (size_t)n + 1, spec, s);
            out_put(&o, b, (size_t)n); free(b); free(heap);
            break;
        }
        case 'n': { uint32_t v = rd32(ap); ap += 4; if (v) wr32(v, (uint32_t)o.len); break; }
        default: out_put(&o, spec, (size_t)k); if (t) out_put(&o, &t, 1); break;
        }
    }
    return o.buf;
}
static uint32_t put_narrow(uint32_t buf, uint32_t cap, const char *s, int std_behavior) {
    size_t n = strlen(s);
    if (!buf || !cap) return (uint32_t)n;
    size_t w = n < cap - 1 ? n : cap - 1;
    memcpy(G2H(buf), s, w); wr8(buf + (uint32_t)w, 0);
    return (n >= cap && !std_behavior) ? 0xFFFFFFFFu : (uint32_t)n;
}
// __stdio_common_vsprintf(u64 options, char *buf, size_t count, const char *fmt, locale, va_list)
CSHIM(crt___stdio_common_vsprintf) {
    char *s = gfmt(STR(4), ARG(6), 0);
    uint32_t r = put_narrow(ARG(2), ARG(3), s, (ARG(0) & 2) != 0);
    free(s); return r;
}
// __stdio_common_vsnprintf_s(u64 options, char *buf, size_t size, size_t count, const char *fmt, locale, va_list)
CSHIM(crt___stdio_common_vsnprintf_s) {
    char *s = gfmt(STR(5), ARG(7), 0);
    uint32_t size = ARG(3), count = ARG(4), buf = ARG(2);
    size_t n = strlen(s), lim = count == 0xFFFFFFFFu ? size - 1 : (count < size - 1 ? count : size - 1);
    size_t w = n < lim ? n : lim;
    if (buf && size) { memcpy(G2H(buf), s, w); wr8(buf + (uint32_t)w, 0); }
    free(s);
    return n > lim ? 0xFFFFFFFFu : (uint32_t)n;
}
// __stdio_common_vswprintf(u64 options, wchar_t *buf, size_t count, const wchar_t *fmt, locale, va_list)
CSHIM(crt___stdio_common_vswprintf) {
    size_t fl = w_len(WSTR(4)); char *f8 = malloc(fl * 4 + 1); w_to_utf8(WSTR(4), f8, fl * 4 + 1);
    char *s = gfmt(f8, ARG(6), 1); free(f8);
    size_t n8 = strlen(s); uint16_t *w = malloc((n8 + 2) * 2); utf8_to_w(s, w, n8 + 2); free(s);
    size_t n = w_len(w); uint32_t buf = ARG(2), cap = ARG(3), r;
    if (!buf || !cap) r = (uint32_t)n;
    else { size_t k = n < cap - 1 ? n : cap - 1; memcpy(G2H(buf), w, k * 2); wr16(buf + 2 * (uint32_t)k, 0); r = (n >= cap && !(ARG(0) & 2)) ? 0xFFFFFFFFu : (uint32_t)n; }
    free(w); return r;
}
// (in all __stdio_common_* entry points the u64 options take stack slots 0-1, so the buffer is ARG(2))

// scanf: conversions write through guest pointers taken from the va_list (an array of pointers)
static int gscan(const char *in, const char *fmt, uint32_t ap, int wide_args) {
    const char *s = in; int assigned = 0;
    for (const char *p = fmt; *p; ) {
        if (isspace((unsigned char)*p)) { while (isspace((unsigned char)*s)) s++; p++; continue; }
        if (*p != '%') { if (*s != *p) break; s++; p++; continue; }
        p++;
        if (*p == '%') { if (*s != '%') break; s++; p++; continue; }
        int suppress = 0, width = 0, len64 = 0, shrt = 0, lng = 0;
        if (*p == '*') { suppress = 1; p++; }
        while (isdigit((unsigned char)*p)) width = width * 10 + (*p++ - '0');
        for (;;) {
            if (p[0] == 'I' && p[1] == '6' && p[2] == '4') { len64 = 1; p += 3; }
            else if (*p == 'l' && p[1] == 'l') { len64 = 1; p += 2; }
            else if (*p == 'l' || *p == 'L') { lng = 1; p++; }
            else if (*p == 'h') { shrt = 1; p++; }
            else break;
        }
        char t = *p++;
        if (t != 'c' && t != '[' && t != 'n') while (isspace((unsigned char)*s)) s++;
        if (!*s && t != 'n') break;
        char field[512]; size_t fl = 0;
        size_t maxw = width ? (size_t)width : sizeof field - 1;
        if (t == 'n') { if (!suppress) { wr32(rd32(ap), (uint32_t)(s - in)); ap += 4; } continue; }
        if (t == 'c') {
            size_t n = width ? (size_t)width : 1;
            if (strlen(s) < n) break;
            if (!suppress) { uint32_t dst = rd32(ap); ap += 4; for (size_t i = 0; i < n; i++) { if (wide_args && !shrt) wr16(dst + 2 * (uint32_t)i, (uint8_t)s[i]); else wr8(dst + (uint32_t)i, (uint8_t)s[i]); } assigned++; }
            s += n; continue;
        }
        if (t == 's' || t == '[') {
            char set[256] = {0}; int neg = 0;
            if (t == '[') {
                if (*p == '^') { neg = 1; p++; }
                if (*p == ']') { set[']'] = 1; p++; }
                while (*p && *p != ']') { if (p[1] == '-' && p[2] && p[2] != ']') { for (int ch = (unsigned char)p[0]; ch <= (unsigned char)p[2]; ch++) set[ch] = 1; p += 3; } else set[(unsigned char)*p++] = 1; }
                if (*p == ']') p++;
            }
            while (*s && fl < maxw && (t == 's' ? !isspace((unsigned char)*s) : (set[(unsigned char)*s] ^ neg))) field[fl++] = *s++;
            if (!fl) break;
            field[fl] = 0;
            if (!suppress) {
                uint32_t dst = rd32(ap); ap += 4;
                if ((wide_args && !shrt) || lng) { for (size_t i = 0; i <= fl; i++) wr16(dst + 2 * (uint32_t)i, (uint8_t)field[i]); }
                else memcpy(G2H(dst), field, fl + 1);
                assigned++;
            }
            continue;
        }
        // numbers
        while (*s && fl < maxw && fl < sizeof field - 1 && (isalnum((unsigned char)*s) || strchr("+-.", *s))) field[fl++] = *s++;
        field[fl] = 0;
        char *end = field;
        if (t == 'f' || t == 'e' || t == 'g' || t == 'E' || t == 'G' || t == 'a') {
            double v = strtod(field, &end);
            if (end == field) break;
            if (!suppress) { uint32_t dst = rd32(ap); ap += 4; if (lng) wrd(dst, v); else wrf(dst, (float)v); assigned++; }
        } else {
            int base = t == 'x' || t == 'X' ? 16 : t == 'o' ? 8 : t == 'i' ? 0 : 10;
            long long v = (t == 'u' || t == 'x' || t == 'X' || t == 'o') ? (long long)strtoull(field, &end, base) : strtoll(field, &end, base);
            if (end == field) break;
            if (!suppress) {
                uint32_t dst = rd32(ap); ap += 4;
                if (len64) wr64(dst, (uint64_t)v); else if (shrt) wr16(dst, (uint16_t)v); else wr32(dst, (uint32_t)v);
                assigned++;
            }
        }
        s -= fl - (size_t)(end - field);   // give back what the number didn't use
    }
    return assigned;
}
// __stdio_common_vsscanf(u64 options, const char *buf, size_t count, const char *fmt, locale, va_list)
CSHIM(crt___stdio_common_vsscanf) { return (uint32_t)gscan(STR(2), STR(4), ARG(6), 0); }
CSHIM(crt___stdio_common_vswscanf) {
    size_t a = w_len(WSTR(2)), b = w_len(WSTR(4));
    char *in = malloc(a * 4 + 1), *f = malloc(b * 4 + 1);
    w_to_utf8(WSTR(2), in, a * 4 + 1); w_to_utf8(WSTR(4), f, b * 4 + 1);
    int r = gscan(in, f, ARG(6), 1);
    free(in); free(f);
    return (uint32_t)r;
}

// ---------------- math ----------------
// __libm_sse2_*: argument(s) and result in xmm0 (xmm1 second), the SSE2 calling convention of MSVC's libm
#define SSE2D(name, expr) RAWSHIM(crt___libm_sse2_##name) { double x = c->xmm[0].d[0], y = c->xmm[1].d[0]; (void)y; c->xmm[0].d[0] = (expr); }
#define SSE2F(name, expr) RAWSHIM(crt___libm_sse2_##name) { float x = c->xmm[0].f[0], y = c->xmm[1].f[0]; (void)y; c->xmm[0].f[0] = (expr); }
SSE2D(sin, sin(x)) SSE2D(cos, cos(x)) SSE2D(pow, pow(x, y)) SSE2D(atan2, atan2(x, y)) SSE2D(log, log(x)) SSE2D(log10, log10(x))
SSE2F(sinf, sinf(x)) SSE2F(cosf, cosf(x)) SSE2F(tanf, tanf(x)) SSE2F(acosf, acosf(x)) SSE2F(asinf, asinf(x)) SSE2F(atanf, atanf(x))
SSE2F(expf, expf(x)) SSE2F(logf, logf(x)) SSE2F(log10f, log10f(x)) SSE2F(powf, powf(x, y))
// _CI*: x87 intrinsic forms, argument(s) on the x87 stack, result in st0
#define CI1(name, expr) RAWSHIM(crt__CI##name) { double x = ST(0); ST(0) = (expr); }
#define CI2(name, expr) RAWSHIM(crt__CI##name) { double y = ST(0), x = ST(1); FPOP(c); ST(0) = (expr); }
CI1(sin, sin(x)) CI1(cos, cos(x)) CI1(acos, acos(x)) CI1(atan, atan(x)) CI1(sqrt, sqrt(x)) CI1(exp, exp(x)) CI1(log, log(x))
CI2(pow, pow(x, y)) CI2(fmod, fmod(x, y))
// cdecl doubles on the stack, result in st0
RAWSHIM(crt_sin) { FPUSH(c, sin(ARGD(0))); }
RAWSHIM(crt_cos) { FPUSH(c, cos(ARGD(0))); }
RAWSHIM(crt_floor) { FPUSH(c, floor(ARGD(0))); }
RAWSHIM(crt_ceil) { FPUSH(c, ceil(ARGD(0))); }
RAWSHIM(crt_ldexp) { FPUSH(c, ldexp(ARGD(0), (int)ARG(2))); }
CSHIM(crt__finite) { return isfinite(ARGD(0)) ? 1 : 0; }
CSHIM(crt__isnan) { return isnan(ARGD(0)) ? 1 : 0; }

// ---------------- MSVCR110 (Visual C++ 2012) startup: Blacklight: Retribution ----------------
CSHIM(crt___set_app_type) { return 0; }
CSHIM(crt___crtGetShowWindowMode) { return 10; }   // SW_SHOWDEFAULT
CSHIM(crt___crtSetUnhandledExceptionFilter) { return 0; }
CSHIM(crt__XcptFilter) { return 0; }                // EXCEPTION_CONTINUE_SEARCH
CSHIM(crt__amsg_exit) { rt_fatal("CRT runtime error R60%02d (_amsg_exit)", (int)ARG(0)); }
CSHIM(crt___crtTerminateProcess) { rt_fatal("__crtTerminateProcess(%u)", ARG(0)); }
CSHIM(crt___crtUnhandledException) { rt_fatal("unhandled exception (record 0x%x)", ARG(0)); }
CSHIM(crt__crt_debugger_hook) { return 0; }
CSHIM(crt__invoke_watson) { rt_fatal("CRT invalid parameter (_invoke_watson)"); }
CSHIM(crt__terminate__YAXXZ) { rt_fatal("terminate() called by the game"); }
CSHIM(crt__set_invalid_parameter_handler) { return 0; }   // previous handler: none
CSHIM(crt__set_purecall_handler) { return 0; }
CSHIM(crt__set_abort_behavior) { return 0; }
CSHIM(crt__calloc_crt) { return gcalloc(ARG(0), ARG(1)); }
CSHIM(crt__onexit) { add_atexit(ARG(0)); return ARG(0); }
CSHIM(crt___dllonexit) { add_atexit(ARG(0)); return ARG(0); }   // (func, pbegin, pend): one shared table here
static pthread_mutex_t crt_locks[64];
static pthread_once_t crt_locks_once = PTHREAD_ONCE_INIT;
static void crt_locks_init(void) {
    pthread_mutexattr_t a; pthread_mutexattr_init(&a); pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    for (int i = 0; i < 64; i++) pthread_mutex_init(&crt_locks[i], &a);
}
CSHIM(crt__lock) { pthread_once(&crt_locks_once, crt_locks_init); pthread_mutex_lock(&crt_locks[ARG(0) & 63]); return 0; }
CSHIM(crt__unlock) { pthread_once(&crt_locks_once, crt_locks_init); pthread_mutex_unlock(&crt_locks[ARG(0) & 63]); return 0; }
CSHIM(crt___getmainargs) {   // (int *argc, char ***argv, char ***envp, int expand, _startupinfo *): split rt_cmdline
    static uint32_t argv, envp; static int argc;
    if (!argv) {
        char buf[1024]; snprintf(buf, sizeof buf, "%s", rt_cmdline);
        uint32_t ptrs[64]; char *p = buf;
        while (*p && argc < 63) {
            while (*p == ' ') p++;
            if (!*p) break;
            char *start = p;
            if (*p == '"') { start = ++p; while (*p && *p != '"') p++; } else while (*p && *p != ' ') p++;
            if (*p) *p++ = 0;
            ptrs[argc++] = gstrdup(start);
        }
        argv = gcalloc(argc + 1, 4);
        for (int i = 0; i < argc; i++) wr32(argv + 4 * i, ptrs[i]);
        envp = gcalloc(1, 4);
    }
    if (ARG(0)) wr32(ARG(0), argc);
    if (ARG(1)) wr32(ARG(1), argv);
    if (ARG(2)) wr32(ARG(2), envp);
    return 0;
}
static uint32_t iob;   // FILE[3]: stdin, stdout, stderr (__iob_func, _iob)
// data exports (_acmdln, _commode, _fmode): their IAT slots must hold a variable's address, not a function's
void rt_bind_crt_data(void) {
    for (int i = 0; i < ngimports; i++) {
        const char *bang = strchr(gimports[i].name, '!'); if (!bang) continue;
        const char *n = bang + 1;
        if (strncasecmp(gimports[i].name, "msvcr", 5)) continue;
        uint32_t var = 0;
        if (!strcmp(n, "_acmdln")) { var = gcalloc(1, 4); wr32(var, gstrdup(rt_cmdline)); }
        else if (!strcmp(n, "_commode") || !strcmp(n, "_fmode") || !strcmp(n, "_adjust_fdiv")) var = gcalloc(1, 4);
        else if (!strcmp(n, "_iob")) { if (!iob) iob = gcalloc(3, 32); var = iob; }   // MSVCR90: FILE _iob[3]
        if (var) wr32(gimports[i].slot, var);
    }
}

// ---------------- batch 2 (Blacklight: Retribution): MSVCR110/MSVCP110 ----------------
static uint32_t crt_call(CPU *c, void (*fn)(CPU *), int n, const uint32_t *args) {   // run a shim on its own frame
    uint32_t sp = c->esp; c->esp = sp - 4u * (uint32_t)(n + 1);
    wr32(c->esp, rd32(sp));
    for (int i = 0; i < n; i++) wr32(c->esp + 4 + 4u * (uint32_t)i, args[i]);
    fn(c); c->esp = sp; return c->eax;
}
// stdin/stdout/stderr: MSVCR110's __iob_func returns FILE[3], 32 bytes each, that the game indexes itself
CSHIM(crt___iob_func) { if (!iob) iob = gcalloc(3, 32); return iob; }
static FILE *ffile(uint32_t g) {
    if (iob && g >= iob && g < iob + 96) return (g - iob) / 32 == 0 ? stdin : (g - iob) / 32 == 1 ? stdout : stderr;
    return fget(g);
}
// printf family (cdecl varargs: the va_list is the stack right after the fixed arguments)
#define VA_AT(i) (c->esp + 4 + 4 * (i))
static uint32_t put_legacy(uint32_t buf, uint32_t count, const char *s) {   // _vsnprintf: -1 when it doesn't fit
    size_t n = strlen(s);
    if (n < count) { memcpy(G2H(buf), s, n + 1); return (uint32_t)n; }
    if (count) memcpy(G2H(buf), s, count);
    return n == count ? (uint32_t)n : 0xFFFFFFFFu;
}
static uint32_t put_s(uint32_t buf, uint32_t size, uint32_t count, const char *s) {   // the _s forms: truncate or fail
    size_t n = strlen(s), lim = count == 0xFFFFFFFFu ? size - 1 : (count < size - 1 ? count : size - 1);
    size_t w = n < lim ? n : lim;
    if (buf && size) { memcpy(G2H(buf), s, w); wr8(buf + (uint32_t)w, 0); }
    return n > lim ? 0xFFFFFFFFu : (uint32_t)n;
}
CSHIM(crt_sprintf) { char *s = gfmt(STR(1), VA_AT(2), 0); size_t n = strlen(s); memcpy(G2H(ARG(0)), s, n + 1); free(s); return (uint32_t)n; }
CSHIM(crt_sprintf_s) { char *s = gfmt(STR(2), VA_AT(3), 0); uint32_t r = put_s(ARG(0), ARG(1), 0xFFFFFFFFu, s); free(s); return r; }
CSHIM(crt__vsnprintf) { char *s = gfmt(STR(2), ARG(3), 0); uint32_t r = put_legacy(ARG(0), ARG(1), s); free(s); return r; }
CSHIM(crt__vsnprintf_s) { char *s = gfmt(STR(3), ARG(4), 0); uint32_t r = put_s(ARG(0), ARG(1), ARG(2), s); free(s); return r; }
CSHIM(crt_printf) { char *s = gfmt(STR(0), VA_AT(1), 0); fputs(s, stdout); size_t n = strlen(s); free(s); return (uint32_t)n; }
CSHIM(crt_fprintf) { FILE *f = ffile(ARG(0)); char *s = gfmt(STR(1), VA_AT(2), 0); size_t n = strlen(s); if (f) fputs(s, f); free(s); return (uint32_t)n; }
// wide printf: format in UTF-8, then back to UTF-16
static char *wfmt(uint32_t wfmt_, uint32_t ap) {
    size_t fl = w_len(G2H(wfmt_)); char *f8 = malloc(fl * 4 + 1); w_to_utf8(G2H(wfmt_), f8, fl * 4 + 1);
    char *s = gfmt(f8, ap, 1); free(f8); return s;
}
static uint32_t put_w(uint32_t buf, uint32_t size, uint32_t count, const char *s8, int legacy) {
    size_t n8 = strlen(s8); uint16_t *w = malloc((n8 + 2) * 2); utf8_to_w(s8, w, n8 + 2);
    size_t n = w_len(w); uint32_t r;
    if (legacy) {   // _vsnwprintf(buf, count, ...)
        if (n < size) { memcpy(G2H(buf), w, (n + 1) * 2); r = (uint32_t)n; }
        else { if (size) memcpy(G2H(buf), w, size * 2); r = n == size ? (uint32_t)n : 0xFFFFFFFFu; }
    } else {
        size_t lim = count == 0xFFFFFFFFu ? size - 1 : (count < size - 1 ? count : size - 1), k = n < lim ? n : lim;
        if (buf && size) { memcpy(G2H(buf), w, k * 2); wr16(buf + 2 * (uint32_t)k, 0); }
        r = n > lim ? 0xFFFFFFFFu : (uint32_t)n;
    }
    free(w); return r;
}
CSHIM(crt__vsnwprintf) { char *s = wfmt(ARG(2), ARG(3)); uint32_t r = put_w(ARG(0), ARG(1), 0, s, 1); free(s); return r; }
CSHIM(crt__vsnwprintf_s) { char *s = wfmt(ARG(3), ARG(4)); uint32_t r = put_w(ARG(0), ARG(1), ARG(2), s, 0); free(s); return r; }
CSHIM(crt_swprintf_s) { char *s = wfmt(ARG(2), VA_AT(3)); uint32_t r = put_w(ARG(0), ARG(1), 0xFFFFFFFFu, s, 0); free(s); return r; }
CSHIM(crt_wprintf) { char *s = wfmt(ARG(0), VA_AT(1)); fputs(s, stdout); free(s); return 0; }
// scanf: the stack arguments after the format are the pointer array gscan expects.
// ⚠ the _s forms take a buffer size after each %s/%c/%[ pointer; gscan does not skip those yet
CSHIM(crt_sscanf) { return (uint32_t)gscan(STR(0), STR(1), VA_AT(2), 0); }
CSHIM(crt_sscanf_s) { return (uint32_t)gscan(STR(0), STR(1), VA_AT(2), 0); }
CSHIM(crt_swscanf_s) {
    size_t a = w_len(WSTR(0)), b = w_len(WSTR(1)); char *in = malloc(a * 4 + 1), *f = malloc(b * 4 + 1);
    w_to_utf8(WSTR(0), in, a * 4 + 1); w_to_utf8(WSTR(1), f, b * 4 + 1);
    int r = gscan(in, f, VA_AT(2), 1); free(in); free(f); return (uint32_t)r;
}
// stdio on FILE handles
CSHIM(crt_fputs) { FILE *f = ffile(ARG(1)); return f ? (uint32_t)fputs(STR(0), f) : 0xFFFFFFFFu; }
CSHIM(crt_fputc) { FILE *f = ffile(ARG(1)); return f ? (uint32_t)fputc((int)ARG(0), f) : 0xFFFFFFFFu; }
CSHIM(crt_fwrite) { FILE *f = ffile(ARG(3)); return f ? (uint32_t)fwrite(G2H(ARG(0)), ARG(1), ARG(2), f) : 0; }
CSHIM(crt_fflush) { FILE *f = ARG(0) ? ffile(ARG(0)) : NULL; return (uint32_t)fflush(f); }
CSHIM(crt_fgets) { FILE *f = ffile(ARG(2)); return f && fgets(G2H(ARG(0)), (int)ARG(1), f) ? ARG(0) : 0; }
CSHIM(crt_rewind) { FILE *f = ffile(ARG(0)); if (f) rewind(f); return 0; }
CSHIM(crt__wfopen_s) {   // (FILE **pf, const wchar_t *path, const wchar_t *mode)
    void I_crt_fopen(CPU *);
    char p[1024], m[16]; w_to_utf8(WSTR(1), p, sizeof p); w_to_utf8(WSTR(2), m, sizeof m);
    uint32_t a[2] = {gstrdup(p), gstrdup(m)}; uint32_t f = crt_call(c, I_crt_fopen, 2, a);
    gfree(a[0]); gfree(a[1]);
    if (ARG(0)) wr32(ARG(0), f);
    return f ? 0 : 2;   // ENOENT
}
// low-level file descriptors: host fds, flags translated
static int oflags(uint32_t w) {
    int f = (w & 3) == 1 ? O_WRONLY : (w & 3) == 2 ? O_RDWR : O_RDONLY;
    if (w & 0x8) f |= O_APPEND; if (w & 0x100) f |= O_CREAT; if (w & 0x200) f |= O_TRUNC; if (w & 0x400) f |= O_EXCL;
    return f;
}
CSHIM(crt__open) { char p[1024]; rt_host_path(STR(0), p, sizeof p); return (uint32_t)open(p, oflags(ARG(1)), 0644); }
CSHIM(crt__close) { return (uint32_t)close((int)ARG(0)); }
CSHIM(crt__read) { return (uint32_t)read((int)ARG(0), G2H(ARG(1)), ARG(2)); }
CSHIM(crt__write) { return (uint32_t)write((int)ARG(0), G2H(ARG(1)), ARG(2)); }
CSHIM(crt__lseek) { return (uint32_t)lseek((int)ARG(0), (off_t)(int32_t)ARG(1), (int)ARG(2)); }
// stat structures (32-bit MSVC): _stat64i32 = 48 bytes (32-bit size), _stat64 = 56 bytes (64-bit size)
static void put_stat(uint32_t b, const struct stat *st, int size64) {
    memset(G2H(b), 0, size64 ? 56 : 48);
    uint16_t mode = (S_ISDIR(st->st_mode) ? 0x4000 : 0x8000) | 0x100 | 0x80 | (S_ISDIR(st->st_mode) ? 0x40 : 0);
    wr16(b + 6, mode); wr16(b + 8, 1);
    if (size64) { wr64(b + 24, (uint64_t)st->st_size); wr64(b + 32, (uint64_t)st->st_atime); wr64(b + 40, (uint64_t)st->st_mtime); wr64(b + 48, (uint64_t)st->st_ctime); }
    else { wr32(b + 20, (uint32_t)st->st_size); wr64(b + 24, (uint64_t)st->st_atime); wr64(b + 32, (uint64_t)st->st_mtime); wr64(b + 40, (uint64_t)st->st_ctime); }
}
static uint32_t do_stat(const char *win, uint32_t b, int size64) {
    char p[1024]; struct stat st; rt_host_path(win, p, sizeof p);
    if (stat(p, &st)) return 0xFFFFFFFFu;
    put_stat(b, &st, size64); return 0;
}
static uint32_t do_wstat(const uint16_t *w, uint32_t b, int size64) { char a[1024]; w_to_utf8(w, a, sizeof a); return do_stat(a, b, size64); }
CSHIM(crt__stat64i32) { return do_stat(STR(0), ARG(1), 0); }
CSHIM(crt__wstat64i32) { return do_wstat(WSTR(0), ARG(1), 0); }
CSHIM(crt__wstat64) { return do_wstat(WSTR(0), ARG(1), 1); }
CSHIM(crt__fstat64i32) { struct stat st; if (fstat((int)ARG(0), &st)) return 0xFFFFFFFFu; put_stat(ARG(1), &st, 0); return 0; }
CSHIM(crt__wmkdir) { char a[1024], p[1024]; w_to_utf8(WSTR(0), a, sizeof a); return (uint32_t)mkdir(rt_host_path(a, p, sizeof p), 0755); }
CSHIM(crt__wutime64) { return 0; }
// strings
CSHIM(crt_strcpy_s) { const char *s = STR(2); size_t n = strlen(s); if (n >= ARG(1)) { if (ARG(1)) wr8(ARG(0), 0); return 34; } memcpy(G2H(ARG(0)), s, n + 1); return 0; }
CSHIM(crt_strcat_s) { char *d = G2H(ARG(0)); size_t a = strlen(d), n = strlen(STR(2)); if (a + n >= ARG(1)) return 34; memcpy(d + a, STR(2), n + 1); return 0; }
CSHIM(crt_strncpy_s) {   // (dst, size, src, count); count _TRUNCATE (-1) truncates
    const char *s = STR(2); size_t n = strnlen(s, ARG(3) == 0xFFFFFFFFu ? ARG(1) : ARG(3));
    if (n >= ARG(1)) { if (ARG(3) != 0xFFFFFFFFu) { if (ARG(1)) wr8(ARG(0), 0); return 34; } n = ARG(1) - 1; }
    memcpy(G2H(ARG(0)), s, n); wr8(ARG(0) + (uint32_t)n, 0); return ARG(3) == 0xFFFFFFFFu && strlen(s) > n ? 80 : 0;
}
static size_t wnlen(const uint16_t *s, size_t m) { size_t n = 0; while (n < m && s[n]) n++; return n; }
CSHIM(crt_wcscpy_s) { const uint16_t *s = WSTR(2); size_t n = w_len(s); if (n >= ARG(1)) { if (ARG(1)) wr16(ARG(0), 0); return 34; } memcpy(G2H(ARG(0)), s, (n + 1) * 2); return 0; }
CSHIM(crt_wcscat_s) { uint16_t *d = G2H(ARG(0)); size_t a = w_len(d), n = w_len(WSTR(2)); if (a + n >= ARG(1)) return 34; memcpy(d + a, WSTR(2), (n + 1) * 2); return 0; }
CSHIM(crt_wcsncpy_s) {
    const uint16_t *s = WSTR(2); size_t n = wnlen(s, ARG(3) == 0xFFFFFFFFu ? ARG(1) : ARG(3));
    if (n >= ARG(1)) { if (ARG(3) != 0xFFFFFFFFu) { if (ARG(1)) wr16(ARG(0), 0); return 34; } n = ARG(1) - 1; }
    memcpy(G2H(ARG(0)), s, n * 2); wr16(ARG(0) + 2 * (uint32_t)n, 0); return 0;
}
CSHIM(crt_wcsncat_s) {   // (dst, size, src, count)
    uint16_t *d = G2H(ARG(0)); size_t a = w_len(d), n = wnlen(WSTR(2), ARG(3) == 0xFFFFFFFFu ? ARG(1) : ARG(3));
    if (a + n >= ARG(1)) { if (ARG(3) != 0xFFFFFFFFu) return 34; n = ARG(1) - 1 - a; }
    memcpy(d + a, WSTR(2), n * 2); d[a + n] = 0; return 0;
}
CSHIM(crt_strtok_s) {   // (str, delim, context)
    char *s = ARG(0) ? (char *)G2H(ARG(0)) : (rd32(ARG(2)) ? (char *)G2H(rd32(ARG(2))) : NULL);
    if (!s) return 0;
    const char *d = STR(1); s += strspn(s, d);
    if (!*s) { wr32(ARG(2), 0); return 0; }
    char *e = s + strcspn(s, d);
    if (*e) { *e = 0; wr32(ARG(2), hg(e + 1)); } else wr32(ARG(2), hg(e));
    return hg(s);
}
CSHIM(crt__strdup) { return ARG(0) ? gstrdup(STR(0)) : 0; }
CSHIM(crt_strcspn) { return (uint32_t)strcspn(STR(0), STR(1)); }
CSHIM(crt_strspn) { return (uint32_t)strspn(STR(0), STR(1)); }
CSHIM(crt_strerror) { static uint32_t s[160]; uint32_t e = ARG(0) < 160 ? ARG(0) : 0; if (!s[e]) s[e] = gstrdup(strerror((int)e)); return s[e]; }
CSHIM(crt___sys_nerr) { static uint32_t p; if (!p) { p = gcalloc(1, 4); wr32(p, 43); } return p; }
CSHIM(crt__itoa_s) {   // (value, buf, size, radix)
    char b[40]; int32_t v = (int32_t)ARG(0); uint32_t r = ARG(3), u = (r == 10 && v < 0) ? (uint32_t)-v : (uint32_t)v; int k = 0;
    do { uint32_t d = u % r; b[k++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); u /= r; } while (u && k < 38);
    if (r == 10 && v < 0) b[k++] = '-';
    if ((uint32_t)k >= ARG(2)) return 34;
    for (int i = 0; i < k; i++) wr8(ARG(1) + (uint32_t)i, (uint8_t)b[k - 1 - i]);
    wr8(ARG(1) + (uint32_t)k, 0); return 0;
}
CSHIM(crt_getenv) { return 0; }   // the game sees an empty environment
CSHIM(crt_getenv_s) { if (ARG(0)) wr32(ARG(0), 0); if (ARG(1) && ARG(2)) wr8(ARG(1), 0); return 0; }
// wide strings
CSHIM(crt_wcschr) { const uint16_t *s = WSTR(0); for (;; s++) { if (*s == (uint16_t)ARG(1)) return hg(s); if (!*s) return 0; } }
CSHIM(crt_wcsrchr) { const uint16_t *s = WSTR(0), *r = NULL; for (;; s++) { if (*s == (uint16_t)ARG(1)) r = s; if (!*s) return hg(r); } }
CSHIM(crt_wcsncmp) { const uint16_t *a = WSTR(0), *b = WSTR(1); for (uint32_t i = 0; i < ARG(2); i++) { if (a[i] != b[i]) return a[i] < b[i] ? 0xFFFFFFFFu : 1; if (!a[i]) break; } return 0; }
static uint16_t wlow(uint16_t ch) { return ch < 128 ? (uint16_t)tolower(ch) : ch; }
static int32_t wicmp(const uint16_t *a, const uint16_t *b, size_t n) {
    for (size_t i = 0; i < n; i++) { uint16_t x = wlow(a[i]), y = wlow(b[i]); if (x != y) return x < y ? -1 : 1; if (!x) break; }
    return 0;
}
CSHIM(crt__wcsicmp) { return (uint32_t)wicmp(WSTR(0), WSTR(1), (size_t)-1); }
CSHIM(crt__wcsnicmp) { return (uint32_t)wicmp(WSTR(0), WSTR(1), ARG(2)); }
CSHIM(crt__wcsicoll) { return (uint32_t)wicmp(WSTR(0), WSTR(1), (size_t)-1); }
CSHIM(crt_wcscoll) { const uint16_t *a = WSTR(0), *b = WSTR(1); while (*a && *a == *b) { a++; b++; } return *a == *b ? 0 : *a < *b ? 0xFFFFFFFFu : 1; }
// character classes (the C locale)
#define CTYPE(name) CSHIM(crt_##name) { return (uint32_t)(ARG(0) < 256 && name((int)ARG(0))); }
CTYPE(isalpha) CTYPE(isalnum) CTYPE(isspace) CTYPE(isxdigit) CTYPE(isprint) CTYPE(isgraph) CTYPE(islower)
CSHIM(crt_iswpunct) { return (uint32_t)(ARG(0) < 128 && ispunct((int)ARG(0))); }
CSHIM(crt__ismbblead) { return 0; }   // single-byte code page
// numbers
RAWSHIM(crt_strtod) { char *e; double v = strtod(STR(0), &e); if (ARG(1)) wr32(ARG(1), hg(e)); FPUSH(c, v); }
CSHIM(crt_strtoul) { char *e; unsigned long v = strtoul(STR(0), &e, (int)ARG(2)); if (ARG(1)) wr32(ARG(1), hg(e)); return (uint32_t)v; }
RAWSHIM(crt__strtoi64) { char *e; long long v = strtoll(STR(0), &e, (int)ARG(2)); if (ARG(1)) wr32(ARG(1), hg(e)); c->eax = (uint32_t)v; c->edx = (uint32_t)((uint64_t)v >> 32); }
RAWSHIM(crt__strtoui64) { char *e; unsigned long long v = strtoull(STR(0), &e, (int)ARG(2)); if (ARG(1)) wr32(ARG(1), hg(e)); c->eax = (uint32_t)v; c->edx = (uint32_t)(v >> 32); }
static char *w8(const uint16_t *w) { size_t n = w ? w_len(w) : 0; char *s = malloc(n * 4 + 1); if (w) w_to_utf8(w, s, n * 4 + 1); else *s = 0; return s; }
CSHIM(crt__wtoi) { char *s = w8(WSTR(0)); int v = atoi(s); free(s); return (uint32_t)v; }
RAWSHIM(crt__wtoi64) { char *s = w8(WSTR(0)); long long v = atoll(s); free(s); c->eax = (uint32_t)v; c->edx = (uint32_t)((uint64_t)v >> 32); }
RAWSHIM(crt__wtof) { char *s = w8(WSTR(0)); double v = atof(s); free(s); FPUSH(c, v); }
// wcsto*: the end pointer is counted in UTF-16 units (ASCII digits only, so bytes = units)
CSHIM(crt_wcstoul) { char *s = w8(WSTR(0)), *e; unsigned long v = strtoul(s, &e, (int)ARG(2)); if (ARG(1)) wr32(ARG(1), ARG(0) + 2 * (uint32_t)(e - s)); free(s); return (uint32_t)v; }
RAWSHIM(crt_wcstod) { char *s = w8(WSTR(0)), *e; double v = strtod(s, &e); if (ARG(1)) wr32(ARG(1), ARG(0) + 2 * (uint32_t)(e - s)); free(s); FPUSH(c, v); }
RAWSHIM(crt__wcstoui64) { char *s = w8(WSTR(0)), *e; unsigned long long v = strtoull(s, &e, (int)ARG(2)); if (ARG(1)) wr32(ARG(1), ARG(0) + 2 * (uint32_t)(e - s)); free(s); c->eax = (uint32_t)v; c->edx = (uint32_t)(v >> 32); }
CSHIM(crt_srand) { rand_state = ARG(0); return 0; }
// math
RAWSHIM(crt_frexp) { int e; double v = frexp(ARGD(0), &e); if (ARG(2)) wr32(ARG(2), (uint32_t)e); FPUSH(c, v); }
RAWSHIM(crt_modf) { double ip; double v = modf(ARGD(0), &ip); if (ARG(2)) { uint64_t u; memcpy(&u, &ip, 8); wr64(ARG(2), u); } FPUSH(c, v); }
CSHIM(crt__fpclass) {   // _FPCLASS_* bits
    double x = ARGD(0); int neg = signbit(x) != 0;
    switch (fpclassify(x)) {
    case FP_NAN: return 2; case FP_INFINITE: return neg ? 4 : 0x200; case FP_ZERO: return neg ? 0x20 : 0x40;
    case FP_SUBNORMAL: return neg ? 0x10 : 0x80; default: return neg ? 8 : 0x100;
    }
}
CI1(asin, asin(x)) CI2(atan2, atan2(x, y))
// _libm_sse2_*_precise: same xmm0/xmm1 convention as __libm_sse2_*
#define SSE2P(name, expr) RAWSHIM(crt__libm_sse2_##name##_precise) { double x = c->xmm[0].d[0], y = c->xmm[1].d[0]; (void)y; c->xmm[0].d[0] = (expr); }
SSE2P(sin, sin(x)) SSE2P(cos, cos(x)) SSE2P(tan, tan(x)) SSE2P(sqrt, sqrt(x)) SSE2P(pow, pow(x, y)) SSE2P(acos, acos(x))
SSE2P(asin, asin(x)) SSE2P(atan, atan(x)) SSE2P(exp, exp(x)) SSE2P(log, log(x))
// aligned heap: over-allocate, keep the real block just below the aligned pointer
CSHIM(crt__aligned_malloc) {
    uint32_t a = ARG(1) < 4 ? 4 : ARG(1), p = gmalloc(ARG(0) + a + 4); if (!p) return 0;
    uint32_t r = (p + 4 + a - 1) & ~(a - 1); wr32(r - 4, p); return r;
}
CSHIM(crt__aligned_free) { if (ARG(0)) gfree(rd32(ARG(0) - 4)); return 0; }
CSHIM(crt_abort) { rt_fatal("abort() called by the game (from 0x%x)", rd32(c->esp)); }
// threads: _beginthreadex has CreateThread's arguments in the same order
CSHIM(crt__beginthreadex) {
    void I_kernel32_CreateThread(CPU *);
    uint32_t a[6] = {ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5)};
    return crt_call(c, I_kernel32_CreateThread, 6, a);
}
void rt_thread_exit_now(uint32_t code);   // kernel32.c: marks the thread's handle finished
CSHIM(crt__endthreadex) { rt_thread_exit_now(ARG(0)); return 0; }
// time
static void put_tm(uint32_t b, const struct tm *t) {
    int v[9] = {t->tm_sec, t->tm_min, t->tm_hour, t->tm_mday, t->tm_mon, t->tm_year, t->tm_wday, t->tm_yday, t->tm_isdst};
    for (int i = 0; i < 9; i++) wr32(b + 4 * (uint32_t)i, (uint32_t)v[i]);
}
CSHIM(crt__gmtime64) { time_t s = (time_t)(int64_t)rd64(ARG(0)); struct tm t; gmtime_r(&s, &t); uint32_t b = tm_buf(); put_tm(b, &t); return b; }
CSHIM(crt__gmtime64_s) { time_t s = (time_t)(int64_t)rd64(ARG(1)); struct tm t; gmtime_r(&s, &t); put_tm(ARG(0), &t); return 0; }
CSHIM(crt__ftime64) {   // struct __timeb64 { __time64_t time; unsigned short millitm; short timezone, dstflag; }
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    wr64(ARG(0), (uint64_t)ts.tv_sec); wr16(ARG(0) + 8, (uint16_t)(ts.tv_nsec / 1000000)); wr16(ARG(0) + 10, 0); wr16(ARG(0) + 12, 0);
    return 0;
}
static uint32_t wtime_fmt(uint32_t buf, uint32_t n, const char *fmt) {
    time_t s = time(NULL); struct tm t; localtime_r(&s, &t); char b[16]; strftime(b, sizeof b, fmt, &t);
    if (n < 9) return 34; uint16_t w[16]; utf8_to_w(b, w, 16); memcpy(G2H(buf), w, 18); return 0;
}
CSHIM(crt__wstrtime_s) { return wtime_fmt(ARG(0), ARG(1), "%H:%M:%S"); }
CSHIM(crt__wstrdate_s) { return wtime_fmt(ARG(0), ARG(1), "%m/%d/%y"); }
// C++ exceptions and SEH: nothing is ever caught; a throw ends the game with the exception's type name
CSHIM(crt___CxxFrameHandler3) { return 1; }   // ExceptionContinueSearch
CSHIM(crt__except_handler3) { return 1; }
void guest_backtrace(CPU *c);   // rt32.c
// ---- C++ exceptions (MSVC x86 FuncInfo model) ----
// A throw walks the SEH chain (fs:[0]): {next, handler, state}, with ebp = registration + 12. A C++ frame's handler
// is a stub "mov eax, offset FuncInfo; jmp __CxxFrameHandler3". FuncInfo: {magic, maxState, unwind map {toState,
// action}[], nTryBlocks, try map {tryLow, tryHigh, catchHigh, nCatches, handlers {adjectives, type, dispCatchObj,
// handler}[]}[]}. For the first try block covering the frame's state with a handler matching one of the thrown
// object's catchable types: store the object in the frame, run the destructors (unwind funclets) of the states
// being left, call the catch funclet (ebp = the frame; it returns the continuation address), restore esp from
// [ebp-0x10] and longjmp to the generated wrapper of that function (RtEh, cpu32.h). Frames passed over get their
// destructors run. Not handled: rethrow (throw;), copy constructors for by-value catches, SEH __except filters.
__thread RtEh *rt_eh_top;
static uint32_t eh_funcinfo(uint32_t handler) {
    if (!handler || handler >= 0xFF000000u) return 0;
    const uint8_t *p = G2H(handler);
    for (int i = 0; i < 40; i++)
        if (p[i] == 0xB8 && p[i + 5] == 0xE9) { uint32_t fi; memcpy(&fi, p + i + 1, 4); if (fi && (rd32(fi) & 0xFFFFFFF0u) == 0x19930520u) return fi; }
    return 0;
}
static uint32_t eh_call(CPU *c, uint32_t fn, uint32_t ebp) {   // a funclet: runs on the current stack with the frame's ebp
    uint32_t save = c->ebp; c->ebp = ebp;
    uint32_t r = guest_call(c, fn, 0, NULL);
    c->ebp = save;
    return r;
}
static void eh_unwind(CPU *c, uint32_t fi, uint32_t reg, int32_t target) {
    uint32_t nstate = rd32(fi + 4), umap = rd32(fi + 8);
    int32_t st = (int32_t)rd32(reg + 8);
    for (int guard = 0; st != target && st >= 0 && (uint32_t)st < nstate && umap && guard < 4096; guard++) {
        uint32_t action = rd32(umap + 8 * (uint32_t)st + 4);
        st = (int32_t)rd32(umap + 8 * (uint32_t)st);
        wr32(reg + 8, (uint32_t)st);
        if (action) eh_call(c, action, reg + 12);
    }
    wr32(reg + 8, (uint32_t)st);
}
CSHIM(crt__CxxThrowException) {   // (object, ThrowInfo *{attributes, unwind fn, forward compat, CatchableTypeArray *})
    uint32_t obj = ARG(0), ti = ARG(1), from = rd32(c->esp);
    const char *type = "?";
    uint32_t cta = ti ? rd32(ti + 12) : 0, ntypes = cta ? rd32(cta) : 0;
    if (ntypes) { uint32_t ct = rd32(cta + 4), td = ct ? rd32(ct + 4) : 0; if (td) type = G2H(td + 8); }
    char msg[1024] = "";   // a thrown string (wchar_t * / char *, e.g. Unreal's appThrowf)
    if (obj && (!strcmp(type, ".PA_W") || !strcmp(type, ".PB_W"))) {
        uint32_t sp = rd32(obj); size_t k = 0;
        if (sp) for (const uint16_t *w = G2H(sp); *w && k + 1 < sizeof msg; w++) msg[k++] = *w < 0x80 ? (char)*w : '?';
        msg[k] = 0;
    } else if (obj && (!strcmp(type, ".PAD") || !strcmp(type, ".PBD"))) { uint32_t sp = rd32(obj); if (sp) snprintf(msg, sizeof msg, "%s", (char *)G2H(sp)); }
    static int trace = -1; if (trace < 0) trace = getenv("RT_TRACE_EH") != NULL;
    if (!ti) { guest_backtrace(c); rt_fatal("C++ rethrow (throw;) from 0x%x: not supported", from); }
    for (uint32_t reg = rd32(c->fsbase); reg && reg != 0xFFFFFFFFu; reg = rd32(reg)) {
        uint32_t fi = eh_funcinfo(rd32(reg + 4));
        if (!fi) continue;   // an SEH frame (__try): its filter would not take a C++ exception
        int32_t state = (int32_t)rd32(reg + 8);
        uint32_t ntry = rd32(fi + 12), tmap = rd32(fi + 16), ebp = reg + 12;
        for (uint32_t k = 0; k < ntry && tmap; k++) {
            uint32_t tb = tmap + 20 * k;
            if (state < (int32_t)rd32(tb) || state > (int32_t)rd32(tb + 4)) continue;
            uint32_t ncatch = rd32(tb + 12), harr = rd32(tb + 16);
            for (uint32_t j = 0; j < ncatch; j++) {
                uint32_t h = harr + 16 * j, adj = rd32(h), htd = rd32(h + 4), disp = rd32(h + 8), fn = rd32(h + 12);
                uint32_t match = 0; int all = !htd || !*(const char *)G2H(htd + 8);
                for (uint32_t q = 0; !all && q < ntypes; q++) {
                    uint32_t ct = rd32(cta + 4 + 4 * q), td = ct ? rd32(ct + 4) : 0;
                    if (td && (td == htd || !strcmp(G2H(td + 8), G2H(htd + 8)))) { match = ct; break; }
                }
                if (!all && !match) continue;
                // CatchableType: {properties, type, this displacement {mdisp, pdisp, vdisp}, size, copy ctor}
                if (match && disp) {
                    uint32_t src = obj + rd32(match + 8);
                    if (adj & 8) wr32(ebp + disp, src);                                   // caught by reference
                    else memmove(G2H(ebp + disp), G2H(src), rd32(match + 20));             // by value (bitwise)
                }
                if (trace) rt_log("[eh] %s%s%s thrown at 0x%x: caught by the frame at ebp 0x%x (state %d, handler 0x%x)", type, msg[0] ? ": " : "", msg, from, ebp, state, fn);
                eh_unwind(c, fi, reg, (int32_t)rd32(tb));
                wr32(reg + 8, rd32(tb + 4) + 1);          // the catch block's own state range starts after tryHigh
                wr32(c->fsbase, reg);                     // inner frames are gone
                uint32_t cont = eh_call(c, fn, ebp);
                RtEh *f = rt_eh_top;
                while (f && f->esp <= reg) f = f->prev;   // the innermost wrapper whose call holds this registration
                if (!f) rt_fatal("C++ exception (%s) caught at ebp 0x%x, but no host frame for it (thrown from 0x%x)", type, ebp, from);
                c->ebp = ebp; c->esp = rd32(ebp - 0x10);
                rt_eh_top = f; f->cont = cont;
                _longjmp(f->jb, 1);
            }
        }
        eh_unwind(c, fi, reg, -1);   // not caught here: this frame's objects are destroyed on the way out
    }
    if (msg[0]) fprintf(stderr, "[crt] thrown message: %s\n", msg);
    guest_backtrace(c);
    rt_fatal("C++ exception thrown (%s) from 0x%x: no handler", type, from);
}
CSHIM(crt__setjmp3) { return 0; }   // ⚠ longjmp back into it is not supported
CSHIM(crt_longjmp) { rt_fatal("longjmp from 0x%x (not supported)", rd32(c->esp)); }
CSHIM(crt___1type_info__UAE_XZ) { return 0; }
// MSVCP110 error helpers
CSHIM(crt___Xbad_alloc_std__YAXXZ) { rt_fatal("std::bad_alloc"); }
CSHIM(crt___Xlength_error_std__YAXPBD_Z) { rt_fatal("std::length_error: %s", STR(0) ? STR(0) : "?"); }
CSHIM(crt___Xout_of_range_std__YAXPBD_Z) { rt_fatal("std::out_of_range: %s", STR(0) ? STR(0) : "?"); }
CSHIM(crt___Syserror_map_std__YAPBDH_Z) { static uint32_t s; if (!s) s = gstrdup("unknown error"); return s; }
CSHIM(crt___Winerror_map_std__YAPBDH_Z) { static uint32_t s; if (!s) s = gstrdup("unknown error"); return s; }

// ---------------- batch 7 (Blacklight: Retribution's DLLs): MSVCR90 / MSVCR100 ----------------
CSHIM(crt__malloc_crt) { return gmalloc(ARG(0)); }
CSHIM(crt__encode_pointer) { return ARG(0); }
CSHIM(crt__decode_pointer) { return ARG(0); }
CSHIM(crt__encoded_null) { return 0; }
CSHIM(crt___CppXcptFilter) { return 0; }
CSHIM(crt___clean_type_info_names_internal) { return 0; }
CSHIM(crt_strcmp) { return (uint32_t)strcmp(STR(0), STR(1)); }
CSHIM(crt_signal) { return 0; }   // SIG_DFL
CSHIM(crt_raise) { rt_log("[crt] raise(%d) from 0x%x", (int)ARG(0), rd32(c->esp)); return 0; }
CSHIM(crt_perror) { rt_log("[crt] perror: %s", STR(0) ? STR(0) : ""); return 0; }
CSHIM(crt__getch) { return 0; }
CSHIM(crt__chmod) { return 0; }
CSHIM(crt__setmode) { return 0x4000; }   // previous mode: _O_TEXT
static uint32_t file_handle(FILE *f) {   // a host FILE* -> the guest's FILE value
    if (!f) return 0;
    for (int i = 1; i < NFILES; i++) if (!files[i]) { files[i] = f; return FILE_G(i); }
    fclose(f); return 0;
}
CSHIM(crt__fdopen) { char m[16]; snprintf(m, sizeof m, "%s", STR(1)); for (char *q = m; *q; q++) if (*q == 't') *q = 'b'; return file_handle(fdopen((int)ARG(0), m)); }
CSHIM(crt__fileno) { FILE *f = ffile(ARG(0)); return f ? (uint32_t)fileno(f) : 0xFFFFFFFFu; }
CSHIM(crt_feof) { FILE *f = ffile(ARG(0)); return f ? (uint32_t)feof(f) : 0; }
CSHIM(crt_ferror) { FILE *f = ffile(ARG(0)); return f ? (uint32_t)ferror(f) : 0; }
CSHIM(crt__wfopen) {
    void I_crt_fopen(CPU *);
    char p[1024], m[16]; w_to_utf8(WSTR(0), p, sizeof p); w_to_utf8(WSTR(1), m, sizeof m);
    uint32_t a[2] = {gstrdup(p), gstrdup(m)}; uint32_t f = crt_call(c, I_crt_fopen, 2, a);
    gfree(a[0]); gfree(a[1]); return f;
}
CSHIM(crt_vfprintf) { FILE *f = ffile(ARG(0)); char *s = gfmt(STR(1), ARG(2), 0); size_t n = strlen(s); if (f) fputs(s, f); free(s); return (uint32_t)n; }
// data exports (bound by rt_bind_crt_data*): the rest of what the DLL CRTs reach as variables
void rt_bind_crt_data_tab(const GImport *im, int n) {
    for (int i = 0; i < n && im[i].name; i++) {
        const char *bang = strchr(im[i].name, '!'); if (!bang || strncasecmp(im[i].name, "msvcr", 5)) continue;
        const char *nm = bang + 1; uint32_t var = 0;
        if (!strcmp(nm, "_acmdln")) { var = gcalloc(1, 4); wr32(var, gstrdup(rt_cmdline)); }
        else if (!strcmp(nm, "_commode") || !strcmp(nm, "_fmode") || !strcmp(nm, "_adjust_fdiv")) var = gcalloc(1, 4);
        else if (!strcmp(nm, "_iob")) { if (!iob) iob = gcalloc(3, 32); var = iob; }   // MSVCR90: FILE _iob[3]
        if (var) wr32(im[i].slot, var);
    }
}

// localeconv() -> struct lconv * ("C" locale). MSVCR110 layout: ten char * (decimal_point, thousands_sep, grouping,
// int_curr_symbol, currency_symbol, mon_decimal_point, mon_thousands_sep, mon_grouping, positive_sign, negative_sign),
// eight chars (int_frac_digits .. n_sign_posn, CHAR_MAX = 127), then ten wchar_t * (_W_decimal_point ..).
CSHIM(crt_localeconv) {
    static uint32_t lc;
    if (!lc) {
        lc = gcalloc(1, 128);
        uint32_t dot = gstrdup("."), empty = gstrdup("");
        uint32_t wdot = gcalloc(2, 2), wempty = gcalloc(1, 2); wr16(wdot, '.');
        for (int i = 0; i < 10; i++) wr32(lc + 4u * (uint32_t)i, i == 0 ? dot : empty);
        for (int i = 0; i < 8; i++) wr8(lc + 40 + (uint32_t)i, 127);
        for (int i = 0; i < 10; i++) wr32(lc + 48 + 4u * (uint32_t)i, i == 0 ? wdot : wempty);
    }
    return lc;
}

// ---------------- batch 3 (BLR Classic, Visual C++ 2008): MSVCR90 ----------------
// What the 2008 runtime adds to the earlier batches: its startup (__p__fmode), the std::exception family MSVCP90
// builds on, the locale queries MSVCP90's facets make, and a few older file and string functions.
// Claude Opus - 2026-11-28
CSHIM(crt___p__fmode) { static uint32_t p; if (!p) p = gcalloc(1, 4); return p; }
CSHIM(crt__set_SSE2_enable) { return 1; }
CSHIM(crt__invalid_parameter_noinfo) { return 0; }
CSHIM(crt___uncaught_exception) { return 0; }
CSHIM(crt__flushall) { fflush(NULL); return 0; }
// operator new / delete
CSHIM(crt___2_YAPAXI_Z) { return gmalloc(ARG(0) ? ARG(0) : 1); }
CSHIM(crt___3_YAXPAX_Z) { gfree(ARG(0)); return 0; }
CSHIM(crt____V_YAXPAX_Z) { gfree(ARG(0)); return 0; }
CSHIM(crt___set_new_handler__YAP6AHI_ZP6AHI_Z_Z) { return 0; }
CSHIM(crt__realloc_crt) { return grealloc(ARG(0), ARG(1)); }
// std::exception {vtable, const char *what, int owns}; bad_cast derives from it with its own vtable
static uint32_t exc_vt, badcast_vt;
static void exc_free(uint32_t self) { if (rd32(self + 8) && rd32(self + 4)) gfree(rd32(self + 4)); wr32(self + 4, 0); wr32(self + 8, 0); }
static void exc_set(uint32_t self, uint32_t vt, uint32_t what, int copy) {
    wr32(self, vt);
    if (copy && what) { wr32(self + 4, gstrdup((const char *)G2H(what))); wr32(self + 8, 1); }
    else { wr32(self + 4, what); wr32(self + 8, 0); }
}
static void exc_what(CPU *c) {   // virtual const char *what() const (thiscall)
    static uint32_t unknown; if (!unknown) unknown = gstrdup("Unknown exception");
    uint32_t w = rd32(c->ecx + 4); c->eax = w ? w : unknown; c->esp += 4;
}
static void exc_vdtor(CPU *c) {  // virtual void *`scalar deleting destructor'(unsigned flags) (thiscall)
    uint32_t self = c->ecx, flags = rd32(c->esp + 4);
    exc_free(self); if (flags & 1) gfree(self);
    c->eax = self; c->esp += 8;
}
static uint32_t vt_of(uint32_t *vt) {
    if (!*vt) { *vt = gcalloc(2, 4); wr32(*vt, rt_host_fn(exc_vdtor, "std::exception::~exception")); wr32(*vt + 4, rt_host_fn(exc_what, "std::exception::what")); }
    return *vt;
}
SHIM(crt___0exception_std__QAE_XZ, 0) { exc_set(c->ecx, vt_of(&exc_vt), 0, 0); return c->ecx; }
SHIM(crt___0exception_std__QAE_ABQBD_Z, 1) { exc_set(c->ecx, vt_of(&exc_vt), rd32(ARG(0)), 1); return c->ecx; }
SHIM(crt___0exception_std__QAE_ABQBDH_Z, 2) { exc_set(c->ecx, vt_of(&exc_vt), rd32(ARG(0)), 0); return c->ecx; }
SHIM(crt___0exception_std__QAE_ABV01__Z, 1) { exc_set(c->ecx, vt_of(&exc_vt), rd32(ARG(0) + 4), rd32(ARG(0) + 8) != 0); return c->ecx; }
SHIM(crt___1exception_std__UAE_XZ, 0) { exc_free(c->ecx); return 0; }
SHIM(crt__what_exception_std__UBEPBDXZ, 0) { static uint32_t u; if (!u) u = gstrdup("Unknown exception"); uint32_t w = rd32(c->ecx + 4); return w ? w : u; }
SHIM(crt___0bad_cast_std__QAE_PBD_Z, 1) { exc_set(c->ecx, vt_of(&badcast_vt), ARG(0), 1); return c->ecx; }
SHIM(crt___0bad_cast_std__QAE_ABV01__Z, 1) { exc_set(c->ecx, vt_of(&badcast_vt), rd32(ARG(0) + 4), rd32(ARG(0) + 8) != 0); return c->ecx; }
SHIM(crt___1bad_cast_std__UAE_XZ, 0) { exc_free(c->ecx); return 0; }
SHIM(crt___type_info_dtor_internal_method_type_info__QAEXXZ, 0) { return 0; }
// __RTDynamicCast(object, vfptr offset, source type, target type, is a reference): MSVC RTTI. The complete object
// locator before the vtable gives the complete object and its class hierarchy; the target is the base whose type
// descriptor matches (by pointer, else by decorated name)
CSHIM(crt___RTDynamicCast) {
    uint32_t obj = ARG(0), target = ARG(3);
    if (!obj) return 0;
    uint32_t col = rd32(rd32(obj) - 4); if (!col) return 0;
    uint32_t complete = obj - rd32(col + 4);
    uint32_t chd = rd32(col + 16), n = rd32(chd + 8), arr = rd32(chd + 12);
    const char *tname = (const char *)G2H(target + 8);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t bcd = rd32(arr + 4 * i), td = rd32(bcd);
        if (td != target && strcmp((const char *)G2H(td + 8), tname)) continue;
        int32_t mdisp = (int32_t)rd32(bcd + 8), pdisp = (int32_t)rd32(bcd + 12), vdisp = (int32_t)rd32(bcd + 16);
        uint32_t r = complete + (uint32_t)mdisp;
        if (pdisp >= 0) r = complete + (uint32_t)pdisp + rd32(rd32(complete + (uint32_t)pdisp) + (uint32_t)vdisp) + (uint32_t)mdisp;
        return r;
    }
    return 0;
}
// locale: the "C" locale, code page 1252
CSHIM(crt____lc_codepage_func) { return 1252; }
CSHIM(crt____lc_collate_cp_func) { return 1252; }
CSHIM(crt____lc_handle_func) { static uint32_t h; if (!h) h = gcalloc(6, 4); return h; }
CSHIM(crt____mb_cur_max_func) { return 1; }
CSHIM(crt____mb_cur_max_l_func) { return 1; }
CSHIM(crt___pctype_func) {   // classification table for 0..255 (_UPPER 1, _LOWER 2, _DIGIT 4, _SPACE 8, _PUNCT 16, _CONTROL 32, _BLANK 64, _HEX 128, alpha 0x100)
    static uint32_t t;
    if (!t) {
        t = gcalloc(257, 2);
        for (int ch = 0; ch < 256; ch++) {
            uint16_t f = 0;
            if (ch < 128) {
                if (isupper(ch)) f |= 0x101; if (islower(ch)) f |= 0x102; if (isdigit(ch)) f |= 4; if (isspace(ch)) f |= 8;
                if (ispunct(ch)) f |= 16; if (iscntrl(ch)) f |= 32; if (ch == ' ' || ch == '\t') f |= 64; if (isxdigit(ch)) f |= 128;
            }
            wr16(t + 2u * (uint32_t)ch, f);
        }
    }
    return t;
}
CSHIM(crt__create_locale) { uint32_t l = gcalloc(1, 8); wr32(l, gcalloc(1, 0x100)); wr32(l + 4, gcalloc(1, 0x200)); return l; }
CSHIM(crt__free_locale) { return 0; }
CSHIM(crt_setlocale) { static uint32_t cl; if (!cl) cl = gstrdup("C"); return cl; }
static uint32_t map_case(uint32_t flags, uint32_t ch) { return (flags & 0x100) ? (uint32_t)tolower((int)ch) : (flags & 0x200) ? (uint32_t)toupper((int)ch) : ch; }
// __crtLCMapStringA(locale, lcid, flags, src, n, dst, ndst, code page, error)
CSHIM(crt___crtLCMapStringA) {
    uint32_t flags = ARG(2), src = ARG(3), dst = ARG(5), nd = ARG(6); int32_t n = (int32_t)ARG(4);
    if (n < 0) n = (int32_t)strlen((const char *)G2H(src)) + 1;
    if (!nd) return (uint32_t)n;
    int32_t k = n < (int32_t)nd ? n : (int32_t)nd;
    for (int32_t i = 0; i < k; i++) wr8(dst + (uint32_t)i, (uint8_t)map_case(flags, rd8(src + (uint32_t)i)));
    return (uint32_t)k;
}
// __crtLCMapStringW(locale name or lcid, flags, src, n, dst, ndst)
CSHIM(crt___crtLCMapStringW) {
    uint32_t flags = ARG(1), src = ARG(2), dst = ARG(4), nd = ARG(5); int32_t n = (int32_t)ARG(3);
    if (n < 0) n = (int32_t)w_len(G2H(src)) + 1;
    if (!nd) return (uint32_t)n;
    int32_t k = n < (int32_t)nd ? n : (int32_t)nd;
    for (int32_t i = 0; i < k; i++) { uint16_t ch = rd16(src + 2u * (uint32_t)i); wr16(dst + 2u * (uint32_t)i, ch < 128 ? (uint16_t)map_case(flags, ch) : ch); }
    return (uint32_t)k;
}
static uint32_t cmp3(int r) { return r < 0 ? 1 : r > 0 ? 3 : 2; }   // CSTR_LESS_THAN / EQUAL / GREATER_THAN
// __crtCompareStringA(locale, lcid, flags, s1, n1, s2, n2, code page)
CSHIM(crt___crtCompareStringA) {
    int32_t n1 = (int32_t)ARG(4), n2 = (int32_t)ARG(6);
    const char *a = STR(3), *b = STR(5);
    if (n1 < 0) n1 = (int32_t)strlen(a); if (n2 < 0) n2 = (int32_t)strlen(b);
    int r = (ARG(2) & 1) ? strncasecmp(a, b, (size_t)(n1 < n2 ? n1 : n2)) : memcmp(a, b, (size_t)(n1 < n2 ? n1 : n2));
    return cmp3(r ? r : n1 - n2);
}
// __crtCompareStringW(locale name or lcid, flags, s1, n1, s2, n2)
CSHIM(crt___crtCompareStringW) {
    int32_t n1 = (int32_t)ARG(3), n2 = (int32_t)ARG(5);
    const uint16_t *a = WSTR(2), *b = WSTR(4);
    if (n1 < 0) n1 = (int32_t)w_len(a); if (n2 < 0) n2 = (int32_t)w_len(b);
    for (int32_t i = 0; i < n1 && i < n2; i++) if (a[i] != b[i]) return cmp3(a[i] < b[i] ? -1 : 1);
    return cmp3(n1 - n2);
}
// __crtGetStringTypeW(locale, info type, src, n, out types, code page, lcid): CT_CTYPE1 flags
CSHIM(crt___crtGetStringTypeW) {
    uint32_t src = ARG(2), out = ARG(4); int32_t n = (int32_t)ARG(3);
    if (n < 0) n = (int32_t)w_len(G2H(src)) + 1;
    for (int32_t i = 0; i < n; i++) {
        uint16_t ch = rd16(src + 2u * (uint32_t)i), f = 0;
        if (ch < 128) { if (isupper(ch)) f |= 0x101; if (islower(ch)) f |= 0x102; if (isdigit(ch)) f |= 4; if (isspace(ch)) f |= 8;
                        if (ispunct(ch)) f |= 16; if (iscntrl(ch)) f |= 32; if (ch == ' ' || ch == '\t') f |= 64; if (isxdigit(ch)) f |= 128; }
        else f = 0x100;
        wr16(out + 2u * (uint32_t)i, f);
    }
    return 1;
}
// time names for std::time_get/put: ":Sun:Sunday:...", and a zeroed __lc_time_data
CSHIM(crt__Getdays) { return gstrdup(":Sun:Sunday:Mon:Monday:Tue:Tuesday:Wed:Wednesday:Thu:Thursday:Fri:Friday:Sat:Saturday"); }
CSHIM(crt__Getmonths) { return gstrdup(":Jan:January:Feb:February:Mar:March:Apr:April:May:May:Jun:June:Jul:July:Aug:August:Sep:September:Oct:October:Nov:November:Dec:December"); }
CSHIM(crt__Gettnames) { return gcalloc(1, 0x200); }
CSHIM(crt__Strftime) {   // (buf, size, format, struct tm *, time names)
    struct tm t; memset(&t, 0, sizeof t); uint32_t g = ARG(3);
    t.tm_sec = (int)rd32(g); t.tm_min = (int)rd32(g + 4); t.tm_hour = (int)rd32(g + 8); t.tm_mday = (int)rd32(g + 12);
    t.tm_mon = (int)rd32(g + 16); t.tm_year = (int)rd32(g + 20); t.tm_wday = (int)rd32(g + 24); t.tm_yday = (int)rd32(g + 28);
    return (uint32_t)strftime(G2H(ARG(0)), ARG(1), STR(2), &t);
}
// files
CSHIM(crt__getcwd) {   // (buf, size): the game's current directory
    void I_kernel32_GetCurrentDirectoryA(CPU *);
    uint32_t buf = ARG(0), n = ARG(1); if (!buf) { n = n ? n : 1024; buf = gmalloc(n); }
    uint32_t a[2] = {n, buf}; uint32_t len = crt_call(c, I_kernel32_GetCurrentDirectoryA, 2, a);
    return len && len < n ? buf : 0;
}
CSHIM(crt__mkdir) { char p[1024]; return (uint32_t)mkdir(rt_host_path(STR(0), p, sizeof p), 0755); }
CSHIM(crt__stat64) { return do_stat(STR(0), ARG(1), 1); }
CSHIM(crt__fstat64) { struct stat st; if (fstat((int)ARG(0), &st)) return 0xFFFFFFFFu; put_stat(ARG(1), &st, 1); return 0; }
CSHIM(crt__lseeki64) { off_t r = lseek((int)ARG(0), (off_t)(int64_t)(ARG(1) | (uint64_t)ARG(2) << 32), (int)ARG(3)); c->edx = (uint32_t)((uint64_t)r >> 32); return (uint32_t)r; }
CSHIM(crt_fopen_s) {   // (FILE **pf, path, mode) -> errno
    void I_crt_fopen(CPU *);
    uint32_t a[2] = {ARG(1), ARG(2)}; uint32_t f = crt_call(c, I_crt_fopen, 2, a);
    if (ARG(0)) wr32(ARG(0), f);
    return f ? 0 : 2;
}
CSHIM(crt__wfsopen) { void I_crt__wfopen(CPU *); uint32_t a[2] = {ARG(0), ARG(1)}; return crt_call(c, I_crt__wfopen, 2, a); }
CSHIM(crt_fgetc) { FILE *f = ffile(ARG(0)); return f ? (uint32_t)fgetc(f) : 0xFFFFFFFFu; }
CSHIM(crt_ungetc) { FILE *f = ffile(ARG(1)); return f ? (uint32_t)ungetc((int)ARG(0), f) : 0xFFFFFFFFu; }
CSHIM(crt_fgetwc) { FILE *f = ffile(ARG(0)); if (!f) return 0xFFFF; int a = fgetc(f); if (a == EOF) return 0xFFFF; int b = fgetc(f); return b == EOF ? 0xFFFF : (uint32_t)(a | b << 8); }
CSHIM(crt_fputwc) { FILE *f = ffile(ARG(1)); if (!f) return 0xFFFF; fputc((int)(ARG(0) & 0xFF), f); fputc((int)(ARG(0) >> 8 & 0xFF), f); return ARG(0) & 0xFFFF; }
CSHIM(crt_ungetwc) { FILE *f = ffile(ARG(1)); if (!f) return 0xFFFF; fseeko(f, -2, SEEK_CUR); return ARG(0) & 0xFFFF; }
CSHIM(crt_setvbuf) { return 0; }
CSHIM(crt_fgetpos) { FILE *f = ffile(ARG(0)); if (!f) return 0xFFFFFFFFu; wr64(ARG(1), (uint64_t)ftello(f)); return 0; }
CSHIM(crt_fsetpos) { FILE *f = ffile(ARG(0)); if (!f) return 0xFFFFFFFFu; return (uint32_t)fseeko(f, (off_t)rd64(ARG(1)), SEEK_SET); }
// strings and numbers
CSHIM(crt_strlen) { return (uint32_t)strlen(STR(0)); }
CSHIM(crt_wcslen) { return (uint32_t)w_len(WSTR(0)); }
CSHIM(crt_wcsnlen) { uint32_t n = 0; const uint16_t *s = WSTR(0); while (n < ARG(1) && s[n]) n++; return n; }
CSHIM(crt_atol) { return (uint32_t)atol(STR(0)); }
CSHIM(crt_towlower) { uint32_t ch = ARG(0) & 0xFFFF; return ch < 128 ? (uint32_t)tolower((int)ch) : ch; }
CSHIM(crt_towupper) { uint32_t ch = ARG(0) & 0xFFFF; return ch < 128 ? (uint32_t)toupper((int)ch) : ch; }
CSHIM(crt__itoa) {   // (value, buf, radix)
    char b[40]; int32_t v = (int32_t)ARG(0); uint32_t radix = ARG(2);
    if (radix == 10) snprintf(b, sizeof b, "%d", v);
    else { uint32_t u = (uint32_t)v; char t[40]; int k = 0; do { t[k++] = "0123456789abcdefghijklmnopqrstuvwxyz"[u % radix]; u /= radix; } while (u && k < 39); for (int i = 0; i < k; i++) b[i] = t[k - 1 - i]; b[k] = 0; }
    memcpy(G2H(ARG(1)), b, strlen(b) + 1); return ARG(1);
}
CSHIM(crt__ui64toa_s) {   // (value lo, hi, buf, size, radix)
    uint64_t v = ARG(0) | (uint64_t)ARG(1) << 32; uint32_t radix = ARG(4); char t[72]; int k = 0;
    do { t[k++] = "0123456789abcdefghijklmnopqrstuvwxyz"[v % radix]; v /= radix; } while (v && k < 70);
    if ((uint32_t)k + 1 > ARG(3)) return 34;
    for (int i = 0; i < k; i++) wr8(ARG(2) + (uint32_t)i, (uint8_t)t[k - 1 - i]); wr8(ARG(2) + (uint32_t)k, 0);
    return 0;
}
CSHIM(crt_memcpy_s) { if (ARG(3) > ARG(1)) return 34; if (ARG(3)) memmove(G2H(ARG(0)), G2H(ARG(2)), ARG(3)); return 0; }
CSHIM(crt_memmove_s) { if (ARG(3) > ARG(1)) return 34; if (ARG(3)) memmove(G2H(ARG(0)), G2H(ARG(2)), ARG(3)); return 0; }
CSHIM(crt_mbstowcs_s) {   // (size_t *converted, wchar_t *dst, size_t dst size, const char *src, size_t count)
    const char *s = STR(3); size_t n = strlen(s), lim = ARG(4) < n ? ARG(4) : n;
    if (ARG(1)) { if (lim + 1 > ARG(2)) lim = ARG(2) ? ARG(2) - 1 : 0; for (size_t i = 0; i < lim; i++) wr16(ARG(1) + 2 * (uint32_t)i, (uint8_t)s[i]); if (ARG(2)) wr16(ARG(1) + 2 * (uint32_t)lim, 0); }
    if (ARG(0)) wr32(ARG(0), (uint32_t)lim + 1);
    return 0;
}
CSHIM(crt_rand_s) { if (ARG(0)) wr32(ARG(0), arc4random()); return 0; }
CSHIM(crt_vsprintf_s) { char *s = gfmt(STR(2), ARG(3), 0); uint32_t r = put_s(ARG(0), ARG(1), 0xFFFFFFFFu, s); free(s); return r; }
CSHIM(crt_vswprintf_s) { char *s = wfmt(ARG(2), ARG(3)); uint32_t r = put_w(ARG(0), ARG(1), 0xFFFFFFFFu, s, 0); free(s); return r; }
CSHIM(crt__vswprintf_c_l) { char *s = wfmt(ARG(2), ARG(4)); uint32_t r = put_w(ARG(0), ARG(1), 0xFFFFFFFFu, s, 0); free(s); return r; }
// math: cdecl doubles in, result in st0
RAWSHIM(crt_atan2) { FPUSH(c, atan2(ARGD(0), ARGD(2))); }
RAWSHIM(crt_pow) { FPUSH(c, pow(ARGD(0), ARGD(2))); }
RAWSHIM(crt_exp) { FPUSH(c, exp(ARGD(0))); }
RAWSHIM(crt_log) { FPUSH(c, log(ARGD(0))); }
RAWSHIM(crt_sqrt) { FPUSH(c, sqrt(ARGD(0))); }
RAWSHIM(crt_tan) { FPUSH(c, tan(ARGD(0))); }
CI1(tan, tan(x))

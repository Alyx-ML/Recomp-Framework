// Native replacement switch for the win32 target (see rt32.h: natives, CALL_ORIG).
#include <stdlib.h>
#include <string.h>
#include "rt32.h"

// RT_NATIVE_OFF=all or a comma list of guest addresses (hex): those replacements are switched off and the
// translated guest code (F_<addr>__orig) runs instead. For A/B testing a native against the original.
int rt_native_enabled(uint32_t a) {
    const char *e = getenv("RT_NATIVE_OFF");
    if (!e || !*e) return 1;
    if (!strcmp(e, "all")) { rt_log("[native] 0x%x: using the translated code", a); return 0; }
    for (const char *p = e; *p;) {
        char *end; unsigned long v = strtoul(p, &end, 16);
        if (end == p) break;
        if (v == a) { rt_log("[native] 0x%x: using the translated code", a); return 0; }
        p = *end ? end + 1 : end;
    }
    return 1;
}

// ---- MSVC CRT math (Visual C++ 2008 era): natives for a game's statically linked math functions ----
// The CRT's x87 paths branch on flags its helpers return across a call (call _load_CW; je ...), which translated
// code doesn't keep, and its SSE2 paths (__xxx_pentium4) are hand-written: as natives they are exact and fast.
// The cdecl entries take doubles on the stack and return in st0; the _CIxxx entries (the compiler's inline calls)
// take st0 (pow: st1 = x, st0 = y) and leave the result in st0. Map a game's addresses in its native.txt.
#include <math.h>
#define ST0 (c->st[c->top & 7])
#define ST1 (c->st[(c->top + 1) & 7])
#define CRT1(name, expr) \
    void N_crt_##name(CPU *c) { double x = ARGD(0); FPUSH(c, expr); } \
    void N_crt_CI##name(CPU *c) { double x = ST0; ST0 = expr; }
CRT1(sin, sin(x)) CRT1(cos, cos(x)) CRT1(tan, tan(x)) CRT1(asin, asin(x)) CRT1(acos, acos(x)) CRT1(atan, atan(x))
CRT1(exp, exp(x)) CRT1(log, log(x)) CRT1(log10, log10(x)) CRT1(sqrt, sqrt(x))
void N_crt_floor(CPU *c) { FPUSH(c, floor(ARGD(0))); }
void N_crt_ceil(CPU *c) { FPUSH(c, ceil(ARGD(0))); }
void N_crt_pow(CPU *c) { FPUSH(c, pow(ARGD(0), ARGD(2))); }
void N_crt_CIpow(CPU *c) { double y = ST0, x = ST1; c->top = (c->top + 1) & 7; ST0 = pow(x, y); }

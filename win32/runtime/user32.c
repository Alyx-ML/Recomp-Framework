// user32 for 32-bit guests. Stage 1: windows exist as records (class, WndProc, rect, props) and messages flow through
// a per-process queue, so the game's window setup and message pump run; the Cocoa window and real input come
// with the Metal presenter (d3d9 layer), which attaches to the HWND the game passes to CreateDevice.
#include "rt32.h"
#include <strings.h>
#include <unistd.h>

typedef struct { char name[64]; uint32_t wndproc, style, icon, cursor; } WClass;
void *rt_cocoa_create_window(uint32_t hwnd, const char *title, int w, int h);
void rt_cocoa_set_size(uint32_t hwnd, int w, int h);
void rt_cocoa_screen_size(int *w, int *h);
extern uint8_t rt_keys[256];
extern int rt_mouse_x, rt_mouse_y;
typedef struct { int used; void *layer; uint32_t wndproc, style, exstyle, parent; int x, y, w, h; int visible; char title[128];
                 struct { char k[32]; uint32_t v; } props[16]; uint32_t userdata; pthread_t owner; } Wnd;
static WClass classes[64]; static int nclasses;
static Wnd wnds[64];
#define HWND_OF(i) (0x00010000u + 0x10u * (uint32_t)(i))
static Wnd *wget(uint32_t h) { uint32_t i = (h - 0x10000u) / 0x10; return (h >= 0x10000u && i < 64 && wnds[i].used) ? &wnds[i] : NULL; }
// A child window (WS_CHILD) has no Mac window of its own: its pixels are in its top-level ancestor's client area, as
// on Windows, so it presents through that window's layer. Fallout: New Vegas in windowed mode creates its Direct3D
// device on a child of its main window; with no layer for the child, every frame was dropped (a black window).
void *rt_window_layer(uint32_t h) {
    Wnd *w = wget(h);
    for (int depth = 0; w && !w->layer && (w->style & 0x40000000u) && depth < 64; depth++) w = wget(w->parent);
    return w ? w->layer : NULL;
}
void rt_window_size(uint32_t h, int *cw, int *ch) { Wnd *w = wget(h); *cw = w ? w->w : 0; *ch = w ? w->h : 0; }
int rt_screen_w = 1920, rt_screen_h = 1080;

// One queue, but a message belongs to the thread that created its window (as on Windows: a game's splash-screen
// thread and its main thread each pump their own messages); a message with no window goes to `to`, or to any
// thread when that is NULL.
typedef struct { uint32_t hwnd, msg, wp, lp; pthread_t to; } Msg;
static Msg queue[256]; static int nq;
static pthread_mutex_t q_mu = PTHREAD_MUTEX_INITIALIZER;
static void post_to(pthread_t to, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    Wnd *w = wget(hwnd);
    if (w) to = w->owner;
    pthread_mutex_lock(&q_mu);
    if (nq < 256) queue[nq++] = (Msg){hwnd, msg, wp, lp, to};
    pthread_mutex_unlock(&q_mu);
}
void rt_post_message(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) { post_to(NULL, hwnd, msg, wp, lp); }
static int q_take(Msg *out, int remove) {   // the calling thread's oldest message
    pthread_t me = pthread_self(); int got = 0;
    static int trace = -1; if (trace < 0) trace = getenv("RT_TRACE_MOUSE") != NULL;
    pthread_mutex_lock(&q_mu);
    for (int i = 0; i < nq; i++) if (!queue[i].to || pthread_equal(queue[i].to, me)) {
        *out = queue[i]; got = 1;
        if (remove) { memmove(&queue[i], &queue[i + 1], (size_t)(nq - i - 1) * sizeof(Msg)); nq--; }
        if (trace && remove && out->msg >= 0x0200 && out->msg <= 0x020A) { static int n; if (n++ < 30 || out->msg != 0x0200) rt_log("[user32] mouse msg 0x%x to 0x%x at %d,%d", out->msg, out->hwnd, (int)(out->lp & 0xFFFF), (int)(out->lp >> 16)); }
        break;
    }
    pthread_mutex_unlock(&q_mu);
    return got;
}
static int trace_msg = -1;
static uint32_t send(CPU *c, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    Wnd *w = wget(hwnd);
    if (trace_msg < 0) trace_msg = getenv("RT_TRACE_MSG") != NULL;
    if (trace_msg) rt_log("[user32] message 0x%04x wp=0x%x lp=0x%x -> hwnd 0x%x%s", msg, wp, lp, hwnd, w && w->wndproc ? "" : " (no window)");
    if (!w || !w->wndproc) return 0;
    uint32_t a[4] = {hwnd, msg, wp, lp};
    return guest_call(c, w->wndproc, 4, a);
}

static uint32_t register_class(CPU *c, uint32_t wc, int wide) {
    if (nclasses >= 64) return 0;
    WClass *k = &classes[nclasses];
    k->style = rd32(wc + 4); k->wndproc = rd32(wc + 8);
    uint32_t nm = rd32(wc + 40);
    if (nm < 0x10000) snprintf(k->name, sizeof k->name, "#%u", nm);
    else if (wide) w_to_utf8(G2H(nm), k->name, sizeof k->name);
    else snprintf(k->name, sizeof k->name, "%s", (char *)G2H(nm));
    if (rt_verbose) rt_log("[user32] RegisterClass %s wndproc=0x%x", k->name, k->wndproc);
    return 0xC000u + (uint32_t)nclasses++;
}
SHIM(user32_RegisterClassExA, 1) { return register_class(c, ARG(0), 0); }
SHIM(user32_RegisterClassExW, 1) { return register_class(c, ARG(0), 1); }

static uint32_t create_window(CPU *c, int wide) {
    uint32_t exst = ARG(0), cls = ARG(1), title = ARG(2), style = ARG(3);
    char cname[64] = "", t[128] = "";
    if (cls < 0x10000) snprintf(cname, sizeof cname, "#%u", cls);
    else if (wide) w_to_utf8(G2H(cls), cname, sizeof cname); else snprintf(cname, sizeof cname, "%s", (char *)G2H(cls));
    if (title) { if (wide) w_to_utf8(G2H(title), t, sizeof t); else snprintf(t, sizeof t, "%s", (char *)G2H(title)); }
    WClass *k = NULL;
    for (int i = 0; i < nclasses; i++) if (!strcasecmp(classes[i].name, cname) || (cls >= 0xC000u && cls < 0xC040u && (uint32_t)i == cls - 0xC000u)) k = &classes[i];
    int i = 1; while (i < 64 && wnds[i].used) i++;
    if (i == 64) return 0;
    Wnd *w = &wnds[i]; memset(w, 0, sizeof *w);
    w->used = 1; w->owner = pthread_self(); w->exstyle = exst; w->style = style; w->parent = ARG(8); w->wndproc = k ? k->wndproc : 0;
    w->x = (int32_t)ARG(4); w->y = (int32_t)ARG(5); w->w = (int32_t)ARG(6); w->h = (int32_t)ARG(7);
    if (w->w <= 0 || (uint32_t)w->w == 0x80000000u) w->w = 1280;
    if (w->h <= 0 || (uint32_t)w->h == 0x80000000u) w->h = 720;
    snprintf(w->title, sizeof w->title, "%s", t);
    uint32_t h = HWND_OF(i);
    rt_log("[user32] CreateWindow \"%s\" class %s %dx%d style 0x%x parent 0x%x -> 0x%x", t, cname, w->w, w->h, style, w->parent, h);
    if (!(style & 0x40000000u)) {   // top-level (not WS_CHILD)
        extern uint64_t rt_last_surface_hwnd;
        w->layer = rt_cocoa_create_window(h, t, w->w, w->h);
        rt_last_surface_hwnd = h;
    }
    // WM_NCCREATE / WM_CREATE with a CREATESTRUCT
    uint32_t cs = gcalloc(1, 48);
    wr32(cs + 0, ARG(11)); wr32(cs + 4, ARG(9)); wr32(cs + 8, ARG(10)); wr32(cs + 12, ARG(8));
    wr32(cs + 16, (uint32_t)w->h); wr32(cs + 20, (uint32_t)w->w); wr32(cs + 24, (uint32_t)w->y); wr32(cs + 28, (uint32_t)w->x);
    wr32(cs + 32, style); wr32(cs + 36, title); wr32(cs + 40, cls); wr32(cs + 44, exst);
    send(c, h, 0x0081, 0, cs);
    send(c, h, 0x0001, 0, cs);
    gfree(cs);
    return h;
}
SHIM(user32_CreateWindowExA, 12) { return create_window(c, 0); }
SHIM(user32_CreateWindowExW, 12) { return create_window(c, 1); }
void rt_cocoa_set_visible(uint32_t hwnd, int visible);   // cocoa32.m: orders the window out (or back in)
void rt_cocoa_close_window(uint32_t hwnd);               // cocoa32.m: closes it; the game's main window becomes key
static void drop_messages(uint32_t hwnd) {
    pthread_mutex_lock(&q_mu);
    int k = 0; for (int i = 0; i < nq; i++) if (queue[i].hwnd != hwnd) queue[k++] = queue[i];
    nq = k;
    pthread_mutex_unlock(&q_mu);
}
SHIM(user32_DestroyWindow, 1) {
    rt_log("[user32] DestroyWindow(0x%x) from 0x%x", ARG(0), rd32(c->esp));
    Wnd *w = wget(ARG(0));
    if (w) { send(c, ARG(0), 0x0002, 0, 0); w->used = 0; rt_cocoa_close_window(ARG(0)); drop_messages(ARG(0)); }
    return 1;
}
SHIM(user32_ShowWindow, 2) {   // SW_HIDE (0) orders the Mac window out; any other command shows it
    Wnd *w = wget(ARG(0)); int was = w && w->visible;
    if (w) { int v = ARG(1) != 0; if (v != w->visible) rt_cocoa_set_visible(ARG(0), v); w->visible = v; }
    return (uint32_t)was;
}
// a thread ended: Windows destroys the windows it created (a splash-screen thread's window goes away with it)
void rt_user32_thread_exit(void) {
    pthread_t me = pthread_self();
    for (int i = 0; i < 64; i++) if (wnds[i].used && pthread_equal(wnds[i].owner, me)) {
        uint32_t h = 0x10000u + 0x10u * (uint32_t)i;
        rt_log("[user32] window 0x%x closed with the thread that made it", h);
        wnds[i].used = 0; rt_cocoa_close_window(h); drop_messages(h);
    }
}
SHIM(user32_UpdateWindow, 1) { return 1; }
SHIM(user32_DefWindowProcA, 4) { return ARG(1) == 0x0081 ? 1 : 0; }
SHIM(user32_DefWindowProcW, 4) { return ARG(1) == 0x0081 ? 1 : 0; }
SHIM(user32_SetWindowLongA, 3) {
    Wnd *w = wget(ARG(0)); if (!w) return 0;
    int32_t i = (int32_t)ARG(1); uint32_t v = ARG(2), old = 0;
    if (i == -4) { old = w->wndproc; w->wndproc = v; }
    else if (i == -16) { old = w->style; w->style = v; }
    else if (i == -20) { old = w->exstyle; w->exstyle = v; }
    else if (i == -21) { old = w->userdata; w->userdata = v; }
    return old;
}
SHIM(user32_SetPropA, 3) {
    Wnd *w = wget(ARG(0)); if (!w) return 0;
    char k[32]; if (ARG(1) < 0x10000) snprintf(k, sizeof k, "#%u", ARG(1)); else snprintf(k, sizeof k, "%s", STR(1));
    for (int i = 0; i < 16; i++) if (!strcmp(w->props[i].k, k) || !w->props[i].k[0]) { snprintf(w->props[i].k, 32, "%s", k); w->props[i].v = ARG(2); return 1; }
    return 0;
}
SHIM(user32_GetPropA, 2) {
    Wnd *w = wget(ARG(0)); if (!w) return 0;
    char k[32]; if (ARG(1) < 0x10000) snprintf(k, sizeof k, "#%u", ARG(1)); else snprintf(k, sizeof k, "%s", STR(1));
    for (int i = 0; i < 16; i++) if (!strcmp(w->props[i].k, k)) return w->props[i].v;
    return 0;
}
SHIM(user32_RemovePropA, 2) {
    Wnd *w = wget(ARG(0)); if (!w) return 0;
    char k[32]; if (ARG(1) < 0x10000) snprintf(k, sizeof k, "#%u", ARG(1)); else snprintf(k, sizeof k, "%s", STR(1));
    for (int i = 0; i < 16; i++) if (!strcmp(w->props[i].k, k)) { uint32_t v = w->props[i].v; w->props[i].k[0] = 0; return v; }
    return 0;
}
static void wr_rect(uint32_t r, int l, int t, int rr, int b) { wr32(r, (uint32_t)l); wr32(r + 4, (uint32_t)t); wr32(r + 8, (uint32_t)rr); wr32(r + 12, (uint32_t)b); }
SHIM(user32_GetWindowRect, 2) { Wnd *w = wget(ARG(0)); if (!w) return 0; wr_rect(ARG(1), w->x, w->y, w->x + w->w, w->y + w->h); return 1; }
// the client size the game believes its window has (mouse coordinates are in it, whatever the back buffer's size)
void rt_wnd_set_client_size(uint32_t h, int cw, int ch) { Wnd *w = wget(h); if (w && cw > 0 && ch > 0) { w->x = w->y = 0; w->w = cw; w->h = ch; } }
int rt_wnd_client_size(uint32_t h, int *cw, int *ch) { Wnd *w = wget(h); if (!w || w->w <= 0 || w->h <= 0) return 0; *cw = w->w; *ch = w->h; return 1; }
SHIM(user32_GetClientRect, 2) { Wnd *w = wget(ARG(0)); if (!w) return 0; wr_rect(ARG(1), 0, 0, w->w, w->h); return 1; }
SHIM(user32_AdjustWindowRect, 3) { return 1; }
SHIM(user32_SetWindowPos, 7) {
    Wnd *w = wget(ARG(0)); if (!w) return 0;
    uint32_t fl = ARG(6);
    if (!(fl & 2)) { w->x = (int32_t)ARG(2); w->y = (int32_t)ARG(3); }
    if (!(fl & 1)) { w->w = (int32_t)ARG(4); w->h = (int32_t)ARG(5); if (w->layer) rt_cocoa_set_size(ARG(0), w->w, w->h); }
    return 1;
}
SHIM(user32_GetSystemMetrics, 1) {
    static int once; if (!once++) rt_cocoa_screen_size(&rt_screen_w, &rt_screen_h);
    switch (ARG(0)) { case 0: case 16: case 78: return (uint32_t)rt_screen_w; case 1: case 17: case 79: return (uint32_t)rt_screen_h; default: return 0; }
}
SHIM(user32_SystemParametersInfoA, 4) {
    if (ARG(0) == 0x30 && ARG(2)) { wr_rect(ARG(2), 0, 0, rt_screen_w, rt_screen_h); return 1; }   // SPI_GETWORKAREA
    return 1;
}
SHIM(user32_PeekMessageA, 5) {
    uint32_t m = ARG(0), rm = ARG(4) & 1;
    Msg x; if (!q_take(&x, (int)rm)) return 0;
    wr32(m, x.hwnd); wr32(m + 4, x.msg); wr32(m + 8, x.wp); wr32(m + 12, x.lp); wr32(m + 16, 0); wr32(m + 20, 0); wr32(m + 24, 0);
    return 1;
}
SHIM(user32_TranslateMessage, 1) { return 0; }
SHIM(user32_DispatchMessageW, 1) { uint32_t m = ARG(0); return send(c, rd32(m), rd32(m + 4), rd32(m + 8), rd32(m + 12)); }
SHIM(user32_SendMessageA, 4) { if (trace_msg > 0) rt_log("[user32] SendMessageA(0x%x) from 0x%x", ARG(1), rd32(c->esp)); return send(c, ARG(0), ARG(1), ARG(2), ARG(3)); }
SHIM(user32_SendMessageW, 4) { if (trace_msg > 0) rt_log("[user32] SendMessageW(0x%x) from 0x%x", ARG(1), rd32(c->esp)); return send(c, ARG(0), ARG(1), ARG(2), ARG(3)); }
volatile int rt_quitting;   // the game asked to quit (rt32.c: lenient about its teardown)
SHIM(user32_PostQuitMessage, 1) {
    // WM_QUIT for the calling thread; the game itself is quitting when that thread owns the first (game) window
    if (!wnds[0].used || pthread_equal(wnds[0].owner, pthread_self())) rt_quitting = 1;
    rt_log("[user32] PostQuitMessage(%d) from 0x%x%s", (int)ARG(0), rd32(c->esp), rt_quitting ? "" : " (a helper thread's window)");
    post_to(pthread_self(), 0, 0x0012, ARG(0), 0); return 0;
}
SHIM(user32_GetForegroundWindow, 0) { for (int i = 1; i < 64; i++) if (wnds[i].used) return HWND_OF(i); return 0; }
SHIM(user32_FindWindowW, 2) { return 0; }
SHIM(user32_IsIconic, 1) { return 0; }
SHIM(user32_GetWindowThreadProcessId, 2) { if (ARG(1)) wr32(ARG(1), 0x10); return 0x100; }
SHIM(user32_LoadIconA, 2) { return 0x20001; }
SHIM(user32_LoadIconW, 2) { return 0x20001; }
SHIM(user32_LoadCursorA, 2) { return 0x20002; }
SHIM(user32_LoadAcceleratorsA, 2) { return 0x20003; }
static uint32_t g_cursor = 0x10001;   // SetCursor's current cursor (GetCursorInfo reports it)
SHIM(user32_SetCursor, 1) {   // returns the previous cursor; NULL hides it
    void rt_cocoa_set_cursor_null(int null);
    uint32_t prev = g_cursor; g_cursor = ARG(0); uint32_t cur = g_cursor;
    static int logged; if ((logged < 2 || getenv("RT_TRACE_KEYS")) && (cur == 0) != (prev == 0)) { logged++; rt_log("[user32] SetCursor(%s)", cur ? "cursor" : "NULL: hidden"); }
    rt_cocoa_set_cursor_null(cur == 0);
    return prev;
}
int rt_cocoa_show_cursor(int show);
SHIM(user32_ShowCursor, 1) { return (uint32_t)rt_cocoa_show_cursor(ARG(0) != 0); }
static int trace_in(void) { static int v = -1; if (v < 0) v = getenv("RT_TRACE_KEYS") != NULL; return v; }
SHIM(user32_ClipCursor, 1) {
    if (trace_in()) { uint32_t r = ARG(0); if (r) rt_log("[user32] ClipCursor %d,%d-%d,%d", (int)rd32(r), (int)rd32(r + 4), (int)rd32(r + 8), (int)rd32(r + 12)); else rt_log("[user32] ClipCursor off"); }
    return 1;
}
SHIM(user32_GetCursorPos, 1) { wr32(ARG(0), (uint32_t)rt_mouse_x); wr32(ARG(0) + 4, (uint32_t)rt_mouse_y); return 1; }
SHIM(user32_ScreenToClient, 2) { return 1; }
SHIM(user32_ClientToScreen, 2) { return 1; }
SHIM(user32_GetAsyncKeyState, 1) { return rt_keys[ARG(0) & 0xFF] ? 0x8000u : 0; }
SHIM(user32_RegisterHotKey, 4) { return 1; }
SHIM(user32_UnregisterHotKey, 2) { return 1; }
SHIM(user32_GetSystemMenu, 2) { return 0x30001; }
SHIM(user32_DeleteMenu, 3) { return 1; }
SHIM(user32_EnableMenuItem, 3) { return 0; }
SHIM(user32_BeginPaint, 2) { memset(G2H(ARG(1)), 0, 64); return 0x40001; }
SHIM(user32_EndPaint, 2) { return 1; }
SHIM(user32_MessageBoxA, 4) { rt_log("[user32] MessageBox \"%s\": %s", STR(2) ? STR(2) : "", STR(1) ? STR(1) : ""); return 1; }
SHIM(user32_EmptyClipboard, 0) { return 1; }
SHIM(user32_SetClipboardData, 2) { return ARG(1); }
SHIM(user32_CloseClipboard, 0) { return 1; }

// ---------------- batch 4 (Blacklight: Retribution): wide-character and display/keyboard user32 ----------------
void I_user32_PeekMessageA(CPU *); void I_user32_SystemParametersInfoA(CPU *); void I_user32_SetWindowLongA(CPU *);
// same arguments as the A versions: run those
void I_user32_PeekMessageW(CPU *c) { I_user32_PeekMessageA(c); }
void I_user32_SystemParametersInfoW(CPU *c) { I_user32_SystemParametersInfoA(c); }
void I_user32_SetWindowLongW(CPU *c) { I_user32_SetWindowLongA(c); }
SHIM(user32_GetWindowLongW, 2) {
    Wnd *w = wget(ARG(0)); if (!w) return 0;
    switch ((int32_t)ARG(1)) { case -4: return w->wndproc; case -16: return w->style; case -20: return w->exstyle; case -21: return w->userdata; default: return 0; }
}
SHIM(user32_GetMessageW, 4) {   // blocks until a message arrives; 0 for WM_QUIT
    uint32_t m = ARG(0);
    for (;;) {
        Msg x;
        if (q_take(&x, 1)) {
            wr32(m, x.hwnd); wr32(m + 4, x.msg); wr32(m + 8, x.wp); wr32(m + 12, x.lp); wr32(m + 16, 0); wr32(m + 20, 0); wr32(m + 24, 0);
            return x.msg == 0x0012 ? 0 : 1;
        }
        usleep(1000);
    }
}
SHIM(user32_PostMessageW, 4) { rt_post_message(ARG(0), ARG(1), ARG(2), ARG(3)); return 1; }
SHIM(user32_PostThreadMessageW, 4) { rt_post_message(0, ARG(1), ARG(2), ARG(3)); return 1; }
SHIM(user32_CallWindowProcW, 5) { uint32_t a[4] = {ARG(1), ARG(2), ARG(3), ARG(4)}; return ARG(0) ? guest_call(c, ARG(0), 4, a) : 0; }
SHIM(user32_RegisterClassW, 1) {   // WNDCLASSW -> the WNDCLASSEX layout register_class reads
    uint32_t wc = ARG(0), ex = gcalloc(1, 48);
    wr32(ex, 48); wr32(ex + 4, rd32(wc)); wr32(ex + 8, rd32(wc + 4)); wr32(ex + 40, rd32(wc + 36));
    uint32_t r = register_class(c, ex, 1); gfree(ex); return r;
}
SHIM(user32_UnregisterClassW, 2) { return 1; }
SHIM(user32_AdjustWindowRectEx, 4) { return 1; }   // no frame: client rect = window rect
SHIM(user32_SetWindowTextW, 2) { Wnd *w = wget(ARG(0)); if (w && ARG(1)) w_to_utf8(WSTR(1), w->title, sizeof w->title); return 1; }
SHIM(user32_GetWindowInfo, 2) {
    Wnd *w = wget(ARG(0)); uint32_t p = ARG(1); if (!w || !p) return 0;
    memset(G2H(p), 0, 60); wr32(p, 60);
    wr_rect(p + 4, w->x, w->y, w->x + w->w, w->y + w->h); wr_rect(p + 20, w->x, w->y, w->x + w->w, w->y + w->h);
    wr32(p + 36, w->style); wr32(p + 40, w->exstyle); wr32(p + 44, 1);
    return 1;
}
SHIM(user32_GetWindowPlacement, 2) {
    Wnd *w = wget(ARG(0)); uint32_t p = ARG(1); if (!w || !p) return 0;
    memset(G2H(p), 0, 44); wr32(p, 44); wr32(p + 8, 1);   // SW_SHOWNORMAL
    wr_rect(p + 28, w->x, w->y, w->x + w->w, w->y + w->h); return 1;
}
SHIM(user32_SetWindowPlacement, 2) { return 1; }
SHIM(user32_InvalidateRect, 3) { return 1; }
SHIM(user32_MapWindowPoints, 4) { return 0; }
SHIM(user32_GetDC, 1) { return 0x40002; }
SHIM(user32_ReleaseDC, 2) { return 1; }
// monitors and display modes: the Mac's main screen
static void screen(void) { static int once; if (!once++) rt_cocoa_screen_size(&rt_screen_w, &rt_screen_h); }
SHIM(user32_MonitorFromWindow, 2) { return 0x50001; }
SHIM(user32_GetMonitorInfoW, 2) {   // MONITORINFO(EXW): rcMonitor, rcWork, primary flag, device name
    screen(); uint32_t p = ARG(1); uint32_t cb = rd32(p);
    wr_rect(p + 4, 0, 0, rt_screen_w, rt_screen_h); wr_rect(p + 20, 0, 0, rt_screen_w, rt_screen_h); wr32(p + 36, 1);
    if (cb >= 104) { uint16_t w[32]; utf8_to_w("\\\\.\\DISPLAY1", w, 32); memcpy(G2H(p + 40), w, 64); }
    return 1;
}
static const int modes[][2] = {{1280, 720}, {1280, 800}, {1366, 768}, {1440, 900}, {1600, 900}, {1680, 1050}, {1920, 1080},
                               {1920, 1200}, {2560, 1440}, {2560, 1600}, {3840, 2160}};
SHIM(user32_EnumDisplaySettingsW, 3) {   // (device, mode index, DEVMODEW): common modes up to the screen, then the screen
    screen(); uint32_t p = ARG(2); int32_t i = (int32_t)ARG(1); int w, h;
    if (i < 0) { w = rt_screen_w; h = rt_screen_h; }
    else {
        int k = 0, found = 0;
        for (unsigned j = 0; j < sizeof modes / sizeof modes[0]; j++)
            if (modes[j][0] <= rt_screen_w && modes[j][1] <= rt_screen_h && !(modes[j][0] == rt_screen_w && modes[j][1] == rt_screen_h)) {
                if (k++ == i) { w = modes[j][0]; h = modes[j][1]; found = 1; break; }
            }
        if (!found) { if (i == k) { w = rt_screen_w; h = rt_screen_h; } else return 0; }
    }
    memset(G2H(p + 64), 0, 156); wr16(p + 68, 220); wr32(p + 72, 0x5C0000);   // dmSize; fields: bpp, width, height, frequency
    wr32(p + 168, 32); wr32(p + 172, (uint32_t)w); wr32(p + 176, (uint32_t)h); wr32(p + 184, 60);
    return 1;
}
SHIM(user32_ChangeDisplaySettingsW, 2) { return 0; }   // DISP_CHANGE_SUCCESSFUL: the game stays in a window
SHIM(user32_EnumDisplayDevicesW, 4) {   // DISPLAY_DEVICEW: one adapter, attached and primary
    if (ARG(0) || ARG(1) != 0) return 0;
    uint32_t p = ARG(2); memset(G2H(p + 4), 0, 836);
    uint16_t w[128]; utf8_to_w("\\\\.\\DISPLAY1", w, 128); memcpy(G2H(p + 4), w, 64);
    utf8_to_w("Apple GPU", w, 128); memcpy(G2H(p + 68), w, 256);
    wr32(p + 324, 0x5);
    return 1;
}
// focus, capture, activation: the first window has them all
static uint32_t first_wnd(void) { for (int i = 1; i < 64; i++) if (wnds[i].used) return HWND_OF(i); return 0; }
SHIM(user32_GetFocus, 0) { return first_wnd(); }
SHIM(user32_SetFocus, 1) { return first_wnd(); }
SHIM(user32_GetActiveWindow, 0) { return first_wnd(); }
SHIM(user32_SetActiveWindow, 1) { return first_wnd(); }
SHIM(user32_SetForegroundWindow, 1) { return 1; }
SHIM(user32_GetTopWindow, 1) { return 0; }
static uint32_t capture;
SHIM(user32_GetCapture, 0) { return capture; }
SHIM(user32_SetCapture, 1) { uint32_t p = capture; capture = ARG(0); if (trace_in() && p != capture) rt_log("[user32] SetCapture %x", capture); return p; }
// While the game has hidden the cursor and the mouse is grabbed (play), a ReleaseCapture is ignored: BLR releases the
// mouse on every button-up and, taking it back on the next press, flushes its DirectInput mouse, losing that press
// (about half of all shots never fired). With the capture kept, the next press finds it captured already: no flush.
// Claude Opus - 2026-11-28
int rt_cocoa_mouse_grabbed(void);
void rt_user32_capture_lost(void) { capture = 0; }   // the grab ended (focus went elsewhere): Windows drops capture then
SHIM(user32_ReleaseCapture, 0) {
    if (capture && rt_cocoa_mouse_grabbed()) return 1;
    if (trace_in() && capture) rt_log("[user32] ReleaseCapture");
    capture = 0; return 1;
}
// cursor
SHIM(user32_SetCursorPos, 2) { rt_mouse_x = (int)ARG(0); rt_mouse_y = (int)ARG(1); return 1; }   // GetCursorPos reads it back (screen = client here)
// CURSORINFO: showing only while the ShowCursor count is >= 0, and the SetCursor cursor (NULL when hidden that way).
// Unreal Engine 3 asks this whether its cursor is up: "always showing" made BLR treat play as a menu, releasing the
// mouse on every button release and throwing away the next click as it took the mouse back. Claude Opus - 2026-11-28
int rt_cocoa_cursor_count(void);
SHIM(user32_GetCursorInfo, 1) { uint32_t p = ARG(0); wr32(p + 4, rt_cocoa_cursor_count() >= 0 ? 1 : 0); wr32(p + 8, g_cursor); wr32(p + 12, (uint32_t)rt_mouse_x); wr32(p + 16, (uint32_t)rt_mouse_y); return 1; }
SHIM(user32_GetClipCursor, 1) { screen(); wr_rect(ARG(0), 0, 0, rt_screen_w, rt_screen_h); return 1; }
SHIM(user32_LoadCursorW, 2) { return 0x20002; }
SHIM(user32_LoadImageW, 6) { return 0x20004; }
// keyboard: US layout
SHIM(user32_GetKeyState, 1) { return rt_keys[ARG(0) & 0xFF] ? 0xFF80u : 0; }
SHIM(user32_GetKeyboardState, 1) { for (int i = 0; i < 256; i++) wr8(ARG(0) + (uint32_t)i, rt_keys[i] ? 0x80 : 0); return 1; }
static const uint8_t vk_scan[256] = {   // VK -> set-1 scan code for the keys games name
    [0x08] = 0x0E, [0x09] = 0x0F, [0x0D] = 0x1C, [0x10] = 0x2A, [0x11] = 0x1D, [0x12] = 0x38, [0x13] = 0x45, [0x14] = 0x3A,
    [0x1B] = 0x01, [0x20] = 0x39, [0x21] = 0x49, [0x22] = 0x51, [0x23] = 0x4F, [0x24] = 0x47, [0x25] = 0x4B, [0x26] = 0x48,
    [0x27] = 0x4D, [0x28] = 0x50, [0x2D] = 0x52, [0x2E] = 0x53,
    ['0'] = 0x0B, ['1'] = 0x02, ['2'] = 0x03, ['3'] = 0x04, ['4'] = 0x05, ['5'] = 0x06, ['6'] = 0x07, ['7'] = 0x08, ['8'] = 0x09, ['9'] = 0x0A,
    ['A'] = 0x1E, ['B'] = 0x30, ['C'] = 0x2E, ['D'] = 0x20, ['E'] = 0x12, ['F'] = 0x21, ['G'] = 0x22, ['H'] = 0x23, ['I'] = 0x17,
    ['J'] = 0x24, ['K'] = 0x25, ['L'] = 0x26, ['M'] = 0x32, ['N'] = 0x31, ['O'] = 0x18, ['P'] = 0x19, ['Q'] = 0x10, ['R'] = 0x13,
    ['S'] = 0x1F, ['T'] = 0x14, ['U'] = 0x16, ['V'] = 0x2F, ['W'] = 0x11, ['X'] = 0x2D, ['Y'] = 0x15, ['Z'] = 0x2C,
    [0x70] = 0x3B, [0x71] = 0x3C, [0x72] = 0x3D, [0x73] = 0x3E, [0x74] = 0x3F, [0x75] = 0x40, [0x76] = 0x41, [0x77] = 0x42,
    [0x78] = 0x43, [0x79] = 0x44, [0x7A] = 0x57, [0x7B] = 0x58, [0xA0] = 0x2A, [0xA1] = 0x36, [0xA2] = 0x1D, [0xA3] = 0x1D,
    [0xBA] = 0x27, [0xBB] = 0x0D, [0xBC] = 0x33, [0xBD] = 0x0C, [0xBE] = 0x34, [0xBF] = 0x35, [0xC0] = 0x29, [0xDB] = 0x1A,
    [0xDC] = 0x2B, [0xDD] = 0x1B, [0xDE] = 0x28,
};
static uint32_t vk_char(uint32_t vk, int shift) {
    static const char un[] = ";=,-./`", sh[] = ":+<_>?~"; static const uint8_t oem[] = {0xBA, 0xBB, 0xBC, 0xBD, 0xBE, 0xBF, 0xC0};
    if (vk >= 'A' && vk <= 'Z') return shift ? vk : vk + 32;
    if (vk >= '0' && vk <= '9') return shift ? (uint32_t)")!@#$%^&*("[vk - '0'] : vk;
    if (vk == 0x20) return ' ';
    for (int i = 0; i < 7; i++) if (vk == oem[i]) return (uint32_t)(shift ? sh[i] : un[i]);
    if (vk == 0xDB) return shift ? '{' : '['; if (vk == 0xDC) return shift ? '|' : '\\'; if (vk == 0xDD) return shift ? '}' : ']';
    if (vk == 0xDE) return shift ? '"' : '\'';
    return 0;
}
SHIM(user32_MapVirtualKeyW, 2) {   // MAPVK_VK_TO_VSC 0, VSC_TO_VK 1, VK_TO_CHAR 2, VSC_TO_VK_EX 3
    uint32_t code = ARG(0), type = ARG(1);
    if (type == 0) return vk_scan[code & 0xFF];
    if (type == 3) switch (code & 0xFF) {   // left/right-distinguishing virtual keys
        case 0x2A: return 0xA0; case 0x36: return 0xA1; case 0x1D: return 0xA2; case 0x38: return 0xA4;   // LSHIFT RSHIFT LCONTROL LMENU
    }
    if (type == 1 || type == 3) { for (int i = 1; i < 256; i++) if (vk_scan[i] == (code & 0xFF)) return (uint32_t)i; return 0; }
    if (type == 2) { uint32_t ch = vk_char(code, 0); return ch >= 'a' && ch <= 'z' ? ch - 32 : ch; }
    return 0;
}
SHIM(user32_ToUnicodeEx, 7) {   // (vk, scan, keystate[256], buf, cch, flags, layout)
    int shift = ARG(2) && ((rd8(ARG(2) + 0x10) & 0x80) || (rd8(ARG(2) + 0xA0) & 0x80) || (rd8(ARG(2) + 0xA1) & 0x80));
    uint32_t ch = vk_char(ARG(0), shift);
    if (!ch || !ARG(3) || !ARG(4)) return 0;
    wr16(ARG(3), (uint16_t)ch); return 1;
}
SHIM(user32_GetKeyboardLayout, 1) { return 0x04090409u; }
SHIM(user32_ActivateKeyboardLayout, 2) { return 0x04090409u; }
SHIM(user32_GetKeyboardLayoutList, 2) { if (ARG(0) && ARG(1)) wr32(ARG(1), 0x04090409u); return 1; }
SHIM(user32_GetKeyboardLayoutNameA, 1) { memcpy(G2H(ARG(0)), "00000409", 9); return 1; }
SHIM(user32_SendInput, 3) { return 0; }
// hooks, devices, clipboard, dialogs
SHIM(user32_SetWindowsHookExW, 4) { return 0x60001; }
SHIM(user32_UnhookWindowsHookEx, 1) { return 1; }
SHIM(user32_CallNextHookEx, 4) { return 0; }
SHIM(user32_RegisterDeviceNotificationW, 3) { return 0x70001; }
SHIM(user32_UnregisterDeviceNotification, 1) { return 1; }
SHIM(user32_OpenClipboard, 1) { return 1; }
SHIM(user32_GetClipboardData, 1) { return 0; }
SHIM(user32_MessageBoxW, 4) {   // logged; answers OK / Yes
    char t[256] = "", m[1024] = ""; if (ARG(2)) w_to_utf8(WSTR(2), t, sizeof t); if (ARG(1)) w_to_utf8(WSTR(1), m, sizeof m);
    rt_log("[user32] MessageBox \"%s\": %s", t, m);
    uint32_t type = ARG(3) & 0xF; return (type == 3 || type == 4) ? 6 : 1;
}
SHIM(user32_DialogBoxParamW, 5) { rt_log("[user32] DialogBoxParam (resource 0x%x): not shown", ARG(1)); return 0; }
SHIM(user32_EndDialog, 2) { return 1; }
SHIM(user32_GetDlgItem, 2) { return 0; }
SHIM(user32_SetDlgItemTextW, 3) { return 1; }
SHIM(user32_ShowOwnedPopups, 2) { return 1; }
SHIM(user32_SetRectEmpty, 1) { memset(G2H(ARG(0)), 0, 16); return 1; }
SHIM(user32_DrawStateW, 10) { return 1; }

// ---- more of user32 (Fallout: New Vegas registers its window class and dispatches its messages with the A calls) ----
SHIM(user32_RegisterClassA, 1) {   // WNDCLASSA -> the WNDCLASSEX layout register_class reads
    uint32_t wc = ARG(0), ex = gcalloc(1, 48);
    wr32(ex, 48); wr32(ex + 4, rd32(wc)); wr32(ex + 8, rd32(wc + 4)); wr32(ex + 40, rd32(wc + 36));
    uint32_t r = register_class(c, ex, 0); gfree(ex); return r;
}
SHIM(user32_DispatchMessageA, 1) { uint32_t m = ARG(0); return send(c, rd32(m), rd32(m + 4), rd32(m + 8), rd32(m + 12)); }
SHIM(user32_SetWindowTextA, 2) { Wnd *w = wget(ARG(0)); if (w && ARG(1)) snprintf(w->title, sizeof w->title, "%s", STR(1)); return 1; }
SHIM(user32_GetWindowTextA, 3) {
    Wnd *w = wget(ARG(0)); if (!w || !ARG(1) || !ARG(2)) return 0;
    snprintf((char *)G2H(ARG(1)), ARG(2), "%s", w->title); return (uint32_t)strlen((char *)G2H(ARG(1)));
}
SHIM(user32_GetWindowLongA, 2) {
    Wnd *w = wget(ARG(0)); if (!w) return 0;
    switch ((int32_t)ARG(1)) { case -4: return w->wndproc; case -16: return w->style; case -20: return w->exstyle; case -21: return w->userdata; default: return 0; }
}
SHIM(user32_GetClassLongA, 2) { return 0; }
SHIM(user32_GetClassNameA, 3) { if (ARG(1) && ARG(2)) wr8(ARG(1), 0); return 0; }
SHIM(user32_FindWindowA, 2) { return 0; }   // no other instance running
SHIM(user32_EnumChildWindows, 3) { return 0; }
SHIM(user32_GetDoubleClickTime, 0) { return 500; }
SHIM(user32_SwapMouseButton, 1) { return 0; }   // the buttons were not swapped
SHIM(user32_SetWindowsHookExA, 4) { return 0x60001; }
SHIM(user32_EnumDisplayDevicesA, 4) {   // DISPLAY_DEVICEA: one adapter, attached and primary
    if (ARG(0) || ARG(1) != 0) return 0;
    uint32_t p = ARG(2); memset(G2H(p + 4), 0, 420);
    snprintf((char *)G2H(p + 4), 32, "\\\\.\\DISPLAY1"); snprintf((char *)G2H(p + 36), 128, "Apple GPU");
    wr32(p + 164, 0x5);   // DISPLAY_DEVICE_ATTACHED_TO_DESKTOP | DISPLAY_DEVICE_PRIMARY_DEVICE
    return 1;
}

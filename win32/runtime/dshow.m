// DirectShow, the part Fallout: New Vegas's music thread uses: CoCreateInstance(CLSID_FilterGraph), RenderFile on an
// MP3 or WAV, IMediaControl Run/Pause/Stop, IMediaEventEx EC_COMPLETE, IBasicAudio volume, IMediaSeeking and
// IMediaPosition. Played with AVAudioPlayer (macOS decodes MP3 itself). Each graph is one host object with one COM
// object per interface; QueryInterface hands out the graph's own interface objects.
//
// Adapted from Fallout-NV-MacOS (recomp/host/dshow.m), https://github.com/thetheoryofR/Fallout-NV-MacOS:
//   Copyright (c) 2026 thetheoryofR. Permission is hereby granted, free of charge, to any person obtaining a copy of
//   this software and associated documentation files (the "Software"), to deal in the Software without restriction,
//   including without limitation the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
//   copies of the Software, and to permit persons to whom the Software is furnished to do so, subject to the
//   following conditions: The above copyright notice and this permission notice shall be included in all copies or
//   substantial portions of the Software. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
//   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
//   NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
//   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
//   SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
#import <AVFoundation/AVFoundation.h>
#include <math.h>
#include "com32.h"

enum { I_GRAPH, I_CONTROL, I_EVENT, I_AUDIO, I_SEEKING, I_POSITION, I_COUNT };
typedef struct Graph Graph;
typedef struct { ComObj com; Graph *g; } DsIface;
struct Graph {
    DsIface ifaces[I_COUNT];
    int have[I_COUNT];
    void *player;            // AVAudioPlayer, retained (CFBridgingRetain)
    int running, complete, reported;
    int32_t volume;          // IBasicAudio: 1/100 dB, -10000..0
    int refs;                // the graph's reference count (all its interfaces)
};
static AVAudioPlayer *P(Graph *g) { return (__bridge AVAudioPlayer *)g->player; }
static Graph *G(ComObj *self) { return ((DsIface *)self)->g; }
static float amp(int32_t v) { return v <= -10000 ? 0.f : (float)pow(10.0, v / 2000.0); }
static uint32_t iface(Graph *g, int which);

static int iid_is(uint32_t p, uint32_t d1) { return rd32(p) == d1; }
static uint32_t DS_QI(CPU *c, ComObj *self, const ComMethod *m) {
    (void)m; uint32_t iid = M(1), out = M(2); int which = -1;
    if (!out) return 0x80004003u;   // E_POINTER
    if (iid_is(iid, 0x56a8689f) || iid_is(iid, 0x56a868a9) || iid_is(iid, 0x36b73882) || iid_is(iid, 0)) which = I_GRAPH;   // IFilterGraph, IGraphBuilder, IFilterGraph2, IUnknown
    else if (iid_is(iid, 0x56a868b1)) which = I_CONTROL;                                     // IMediaControl
    else if (iid_is(iid, 0x56a868b6) || iid_is(iid, 0x56a868c0)) which = I_EVENT;           // IMediaEvent(Ex)
    else if (iid_is(iid, 0x56a868b3)) which = I_AUDIO;                                       // IBasicAudio
    else if (iid_is(iid, 0x36b73880)) which = I_SEEKING;                                     // IMediaSeeking
    else if (iid_is(iid, 0x56a868b2)) which = I_POSITION;                                    // IMediaPosition
    if (which < 0) { rt_log("[dshow] QueryInterface {%08x}: E_NOINTERFACE", rd32(iid)); wr32(out, 0); return 0x80004002u; }
    wr32(out, iface(G(self), which));
    return 0;
}
// one reference count for the whole graph (every interface object shares it, as one COM object would): the last
// Release stops the music and frees the player (Fallout: New Vegas ends a track by releasing its graph). The guest
// interface objects stay allocated, a released graph's interfaces are never called again.
static int dtr(void) { static int v = -1; if (v < 0) v = getenv("RT_DSHOW_TRACE") != NULL; return v; }
static uint32_t DS_AddRef(CPU *c, ComObj *self, const ComMethod *m) { (void)c; (void)m; return (uint32_t)++G(self)->refs; }
static uint32_t DS_Release(CPU *c, ComObj *self, const ComMethod *m) {
    (void)c; (void)m; Graph *g = G(self);
    if (g->refs <= 0) return 0;
    if (--g->refs > 0) return (uint32_t)g->refs;
    if (dtr()) rt_log("[dshow] graph %p released: music stops", (void *)g);
    if (g->player) { [P(g) stop]; CFRelease(g->player); g->player = NULL; }
    g->running = 0;
    return 0;
}

// IGraphBuilder::RenderFile(LPCWSTR file, LPCWSTR playlist)
static uint32_t GB_RenderFile(CPU *c, ComObj *self, const ComMethod *m) {
    (void)m; Graph *g = G(self);
    char win[1024], path[1024];
    w_to_utf8((const uint16_t *)G2H(M(1)), win, sizeof win);
    rt_host_path(win, path, sizeof path);
    NSError *e = nil;
    AVAudioPlayer *p = [[AVAudioPlayer alloc] initWithContentsOfURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:path]] error:&e];
    if (g->player) { CFRelease(g->player); g->player = NULL; }
    if (!p) { rt_log("[dshow] RenderFile %s: %s", path, e.localizedDescription.UTF8String); return 0x80040216u; }   // VFW_E_NOT_FOUND
    [p prepareToPlay];
    p.volume = amp(g->volume);
    g->player = (void *)CFBridgingRetain(p);
    g->complete = g->reported = 0;
    rt_log("[dshow] RenderFile %s (%.1f s)", win, p.duration);
    return 0;
}
// IGraphBuilder::Render(IPin *out): the game supplies its own source filter (Fallout: New Vegas: an async reader over
// its MP3, from a loose file or a BSA). The whole stream is pulled through the pin's IAsyncReader (Length, SyncRead)
// and played from memory.
static uint32_t vcall(CPU *c, uint32_t obj, int slot, int n, uint32_t *a) { a[0] = obj; return guest_call(c, rd32(rd32(obj) + 4u * (uint32_t)slot), n, a); }
static uint32_t GB_Render(CPU *c, ComObj *self, const ComMethod *m) {
    (void)m; Graph *g = G(self); uint32_t pin = M(1), a[6];
    if (!pin) return 0x80004003u;   // E_POINTER
    // IID_IAsyncReader {56a868aa-0ad4-11ce-b03a-0020af0ba770}
    static const uint8_t iid[16] = {0xAA, 0x68, 0xA8, 0x56, 0xD4, 0x0A, 0xCE, 0x11, 0xB0, 0x3A, 0x00, 0x20, 0xAF, 0x0B, 0xA7, 0x70};
    uint32_t giid = gmalloc(16), out = gmalloc(16);
    memcpy(G2H(giid), iid, 16); wr32(out, 0);
    a[1] = giid; a[2] = out;
    uint32_t hr = vcall(c, pin, 0, 3, a), rd = rd32(out);
    if (hr || !rd) { gfree(giid); gfree(out); rt_log("[dshow] Render: the pin has no IAsyncReader (0x%x)", hr); return 0x80040217u; }   // VFW_E_CANNOT_RENDER
    a[1] = out; a[2] = out + 8;                     // Length(LONGLONG *total, LONGLONG *available)
    hr = vcall(c, rd, 8, 3, a);
    uint64_t total = (uint64_t)rd32(out) | (uint64_t)rd32(out + 4) << 32;
    NSData *data = nil;
    if (!hr && total && total < (256u << 20)) {
        uint32_t buf = gmalloc((uint32_t)total);
        a[1] = 0; a[2] = 0; a[3] = (uint32_t)total; a[4] = buf;   // SyncRead(LONGLONG pos (2 slots), LONG length, BYTE *buffer)
        hr = vcall(c, rd, 7, 5, a);
        if (hr == 0 || hr == 1) data = [NSData dataWithBytes:G2H(buf) length:(NSUInteger)total];   // S_OK / S_FALSE (short read)
        gfree(buf);
    }
    vcall(c, rd, 2, 1, a);                          // Release the IAsyncReader
    gfree(giid); gfree(out);
    if (!data) { rt_log("[dshow] Render: reading the stream failed (0x%x, %llu bytes)", hr, (unsigned long long)total); return 0x80040217u; }
    NSError *e = nil;
    AVAudioPlayer *p = [[AVAudioPlayer alloc] initWithData:data error:&e];
    if (g->player) { CFRelease(g->player); g->player = NULL; }
    if (!p) { rt_log("[dshow] Render: %s", e.localizedDescription.UTF8String); return 0x80040217u; }
    [p prepareToPlay];
    p.volume = amp(g->volume);
    g->player = (void *)CFBridgingRetain(p);
    g->complete = g->reported = 0;
    rt_log("[dshow] Render: %llu bytes, %.1f s", (unsigned long long)total, p.duration);
    return 0;
}
// IMediaControl
static uint32_t MC_Run(CPU *c, ComObj *self, const ComMethod *m) { (void)c; (void)m; Graph *g = G(self); [P(g) play]; g->running = 1; return 0; }
static uint32_t MC_Pause(CPU *c, ComObj *self, const ComMethod *m) { (void)c; (void)m; Graph *g = G(self); [P(g) pause]; g->running = 0; if (dtr()) rt_log("[dshow] graph %p Pause", (void *)g); return 0; }
static uint32_t MC_Stop(CPU *c, ComObj *self, const ComMethod *m) { (void)c; (void)m; Graph *g = G(self); [P(g) stop]; g->running = 0; if (dtr()) rt_log("[dshow] graph %p Stop", (void *)g); return 0; }
static uint32_t MC_GetState(CPU *c, ComObj *self, const ComMethod *m) {   // (timeout, OAFilterState *): 0 stopped, 1 paused, 2 running
    (void)m; Graph *g = G(self);
    if (M(2)) wr32(M(2), P(g).playing ? 2 : g->running ? 1 : 0);
    return 0;
}
// IMediaEventEx::GetEvent(long *code, LONG_PTR *p1, LONG_PTR *p2, long timeout): EC_COMPLETE once a track played out
static uint32_t ME_GetEvent(CPU *c, ComObj *self, const ComMethod *m) {
    (void)m; Graph *g = G(self);
    if (g->running && g->player && !P(g).playing && !g->reported) {
        g->reported = g->complete = 1; g->running = 0;
        if (M(1)) wr32(M(1), 1); if (M(2)) wr32(M(2), 0); if (M(3)) wr32(M(3), 0);   // EC_COMPLETE, S_OK
        return 0;
    }
    return 0x80004004u;   // E_ABORT: no event waiting
}
static uint32_t ME_GetEventHandle(CPU *c, ComObj *self, const ComMethod *m) { (void)self; (void)m; if (M(1)) wr32(M(1), 0); return 0; }
static uint32_t ME_WaitForCompletion(CPU *c, ComObj *self, const ComMethod *m) {
    (void)m; Graph *g = G(self);
    if (M(2)) wr32(M(2), g->complete ? 1 : 0);
    return g->complete ? 0 : 0x80040213u;   // VFW_E_TIMEOUT
}
// IBasicAudio
static uint32_t BA_put_Volume(CPU *c, ComObj *self, const ComMethod *m) {
    (void)m; Graph *g = G(self); g->volume = (int32_t)M(1); P(g).volume = amp(g->volume);
    if (dtr()) rt_log("[dshow] graph %p volume %d", (void *)g, g->volume);
    return 0;
}
static uint32_t BA_get_Volume(CPU *c, ComObj *self, const ComMethod *m) { (void)m; if (M(1)) wr32(M(1), (uint32_t)G(self)->volume); return 0; }
static uint32_t BA_get_Balance(CPU *c, ComObj *self, const ComMethod *m) { (void)self; (void)m; if (M(1)) wr32(M(1), 0); return 0; }
// IMediaSeeking: REFERENCE_TIME (100 ns)
static void put64(uint32_t p, int64_t v) { if (p) memcpy(G2H(p), &v, 8); }
static uint32_t MS_GetDuration(CPU *c, ComObj *self, const ComMethod *m) { (void)m; put64(M(1), (int64_t)(P(G(self)).duration * 1e7)); return 0; }
static uint32_t MS_GetCurrentPosition(CPU *c, ComObj *self, const ComMethod *m) { (void)m; put64(M(1), (int64_t)(P(G(self)).currentTime * 1e7)); return 0; }
static uint32_t MS_SetPositions(CPU *c, ComObj *self, const ComMethod *m) {   // (current*, flags, stop*, flags)
    (void)m; Graph *g = G(self);
    if (M(1) && (M(2) & 3)) { int64_t t; memcpy(&t, G2H(M(1)), 8); P(g).currentTime = (double)t / 1e7; g->complete = g->reported = 0; }
    return 0;
}
static uint32_t MS_GetPositions(CPU *c, ComObj *self, const ComMethod *m) { (void)m; put64(M(1), (int64_t)(P(G(self)).currentTime * 1e7)); put64(M(2), (int64_t)(P(G(self)).duration * 1e7)); return 0; }
static uint32_t MS_GetCaps(CPU *c, ComObj *self, const ComMethod *m) { (void)self; (void)m; if (M(1)) wr32(M(1), 0x1F); return 0; }
static uint32_t MS_GetTimeFormat(CPU *c, ComObj *self, const ComMethod *m) {   // TIME_FORMAT_MEDIA_TIME
    (void)self; (void)m;
    static const uint8_t f[16] = {0x70, 0xa6, 0x95, 0x7b, 0xc5, 0x84, 0xd0, 0x11, 0xa1, 0x18, 0x00, 0xa0, 0xc9, 0x05, 0x5e, 0x9e};
    if (M(1)) memcpy(G2H(M(1)), f, 16);
    return 0;
}
static uint32_t MS_GetRate(CPU *c, ComObj *self, const ComMethod *m) { (void)self; (void)m; double r = 1.0; if (M(1)) memcpy(G2H(M(1)), &r, 8); return 0; }
// IMediaPosition: seconds as a double
static uint32_t MP_get_Duration(CPU *c, ComObj *self, const ComMethod *m) { (void)m; double d = P(G(self)).duration; if (M(1)) memcpy(G2H(M(1)), &d, 8); return 0; }
static uint32_t MP_get_CurrentPosition(CPU *c, ComObj *self, const ComMethod *m) { (void)m; double d = P(G(self)).currentTime; if (M(1)) memcpy(G2H(M(1)), &d, 8); return 0; }
static uint32_t MP_put_CurrentPosition(CPU *c, ComObj *self, const ComMethod *m) {   // (double: two stack slots)
    (void)m; uint64_t b = (uint64_t)M(2) << 32 | M(1); double d; memcpy(&d, &b, 8);
    P(G(self)).currentTime = d; G(self)->complete = G(self)->reported = 0;
    return 0;
}

// nargs counts `this`; OK: S_OK for the calls a graph that only plays one stream needs nothing for
static uint32_t ok_(CPU *c, ComObj *self, const ComMethod *m) { (void)c; (void)self; (void)m; return 0; }
#define U {"QueryInterface", 3, DS_QI, 0}, {"AddRef", 1, DS_AddRef, 0}, {"Release", 1, DS_Release, 0}
#define DISP OK("GetTypeInfoCount", 1), OK("GetTypeInfo", 3), OK("GetIDsOfNames", 5), OK("Invoke", 8)
#define OK(name, n) {name, (n) + 1, ok_, 0}
static const ComMethod graph_m[] = {U, OK("AddFilter", 2), OK("RemoveFilter", 1), {"EnumFilters", 2, NULL, 0x80004001u},
    OK("FindFilterByName", 2), OK("ConnectDirect", 3), OK("Reconnect", 1), OK("Disconnect", 1), OK("SetDefaultSyncSource", 0),
    OK("Connect", 2), {"Render", 2, GB_Render, 0}, {"RenderFile", 3, GB_RenderFile, 0}, OK("AddSourceFilter", 3), OK("SetLogFile", 1),
    OK("Abort", 0), OK("ShouldOperationContinue", 0)};
static const ComMethod control_m[] = {U, DISP, {"Run", 1, MC_Run, 0}, {"Pause", 1, MC_Pause, 0}, {"Stop", 1, MC_Stop, 0},
    {"GetState", 3, MC_GetState, 0}, OK("RenderFile", 1), OK("AddSourceFilter", 2), OK("get_FilterCollection", 1),
    OK("get_RegFilterCollection", 1), {"StopWhenReady", 1, MC_Stop, 0}};
static const ComMethod event_m[] = {U, DISP, {"GetEventHandle", 2, ME_GetEventHandle, 0}, {"GetEvent", 5, ME_GetEvent, 0},
    {"WaitForCompletion", 3, ME_WaitForCompletion, 0}, OK("CancelDefaultHandling", 1), OK("RestoreDefaultHandling", 1),
    OK("FreeEventParams", 3), OK("SetNotifyWindow", 3), OK("SetNotifyFlags", 1), OK("GetNotifyFlags", 1)};
static const ComMethod audio_m[] = {U, DISP, {"put_Volume", 2, BA_put_Volume, 0}, {"get_Volume", 2, BA_get_Volume, 0},
    OK("put_Balance", 1), {"get_Balance", 2, BA_get_Balance, 0}};
static const ComMethod seeking_m[] = {U, {"GetCapabilities", 2, MS_GetCaps, 0}, OK("CheckCapabilities", 1),
    OK("IsFormatSupported", 1), {"QueryPreferredFormat", 2, MS_GetTimeFormat, 0}, {"GetTimeFormat", 2, MS_GetTimeFormat, 0},
    OK("IsUsingTimeFormat", 1), OK("SetTimeFormat", 1), {"GetDuration", 2, MS_GetDuration, 0},
    {"GetStopPosition", 2, MS_GetDuration, 0}, {"GetCurrentPosition", 2, MS_GetCurrentPosition, 0}, OK("ConvertTimeFormat", 5),
    {"SetPositions", 5, MS_SetPositions, 0}, {"GetPositions", 3, MS_GetPositions, 0}, OK("GetAvailable", 2), OK("SetRate", 2),
    {"GetRate", 2, MS_GetRate, 0}, OK("GetPreroll", 1)};
static const ComMethod position_m[] = {U, DISP, {"get_Duration", 2, MP_get_Duration, 0},
    {"put_CurrentPosition", 3, MP_put_CurrentPosition, 0}, {"get_CurrentPosition", 2, MP_get_CurrentPosition, 0},
    {"get_StopTime", 2, MP_get_Duration, 0}, OK("put_StopTime", 2), OK("get_PrerollTime", 1), OK("put_PrerollTime", 2),
    OK("put_Rate", 2), {"get_Rate", 2, MS_GetRate, 0}, OK("CanSeekForward", 1), OK("CanSeekBackward", 1)};
#define CLS(name, m) {name, (int)(sizeof m / sizeof *m), m, 0, NULL}
static ComClass classes[I_COUNT] = {CLS("IGraphBuilder", graph_m), CLS("IMediaControl", control_m), CLS("IMediaEventEx", event_m),
                                    CLS("IBasicAudio", audio_m), CLS("IMediaSeeking", seeking_m), CLS("IMediaPosition", position_m)};

static uint32_t iface(Graph *g, int which) {
    DsIface *o = &g->ifaces[which];
    if (!g->have[which]) { o->g = g; com_wrap(&o->com, &classes[which]); g->have[which] = 1; }
    g->refs++;
    return o->com.guest;
}
// CoCreateInstance(CLSID_FilterGraph) -> IGraphBuilder (misc.c)
uint32_t rt_dshow_create_graph(void) {
    Graph *g = calloc(1, sizeof *g);
    return iface(g, I_GRAPH);
}

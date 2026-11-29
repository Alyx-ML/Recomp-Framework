// DirectSound 8 (dsound.dll, CLSID_DirectSound8) for 32-bit guests, on CoreAudio.
//
// What middleware such as Wwise uses: one primary buffer (format only) and secondary buffers, usually a single
// looping one it keeps filling ahead of the play cursor (Lock / Unlock, GetCurrentPosition). A buffer's data lives
// in guest memory; the CoreAudio render callback reads it directly, resamples to the device rate (linear), applies
// volume, pan and simple 3D (distance rolloff and left/right from the listener) and mixes every playing buffer to
// stereo (5.1 / 7.1 folded down). No effects, no notifications, no Doppler.
// Formats: PCM 8/16/24/32-bit and IEEE float (WAVEFORMATEX / EXTENSIBLE).
#include "com32.h"
#include <math.h>
#include <AudioToolbox/AudioToolbox.h>

#define DS_OK 0
#define DSERR_INVALIDPARAM 0x80070057u
#define E_NOINTERFACE 0x80004002u
#define DSBCAPS_PRIMARYBUFFER 1
#define DSBPLAY_LOOPING 1
#define DSBSTATUS_PLAYING 1
#define DSBSTATUS_LOOPING 4
#define OUT_RATE 48000

typedef struct Buffer {
    ComObj base;
    int primary, playing, looping, dead;
    uint32_t mem, bytes;                     // guest memory (0 for the primary buffer)
    uint32_t tag, channels, rate, bits, block_align, is_float;
    uint8_t fmt[40]; uint32_t fmt_len;       // the format as given (GetFormat)
    double pos;                              // play cursor, in frames
    int32_t volume, pan; uint32_t freq;      // hundredths of dB; Hz (0: the format's rate)
    float gain;
    struct Buffer *shares;                   // DuplicateSoundBuffer: the buffer whose memory this one plays (not freed here)
    int dup_refs;                            // duplicates still playing this buffer's memory
    // 3D (IDirectSound3DBuffer): position, distances, mode (0 normal, 1 head-relative, 2 disabled)
    int is3d; float pos3[3], min_d, max_d; uint32_t mode3;
    struct { ComObj base; struct Buffer *b; } i3d;   // the IDirectSound3DBuffer object (or the primary's listener)
} Buffer;
// IDirectSound3DListener (one per device, on the primary buffer): position, orientation (front, top), rolloff
static struct { float pos[3], front[3], top[3], rolloff, distance; } L = {{0, 0, 0}, {0, 0, 1}, {0, 1, 0}, 1, 1};
typedef struct { ComObj base; uint32_t speaker_config; } Device;

static pthread_mutex_t dmu = PTHREAD_MUTEX_INITIALIZER;
static Buffer **bufs; static int nbufs, cap_bufs;   // live buffers (grows: FNV keeps thousands)
static AudioComponentInstance unit; static int unit_started;

static inline float sample(const Buffer *b, uint64_t frame, uint32_t ch) {
    const uint8_t *p = (const uint8_t *)G2H(b->mem) + frame * b->block_align + ch * (b->bits / 8);
    if (b->is_float) { float f; memcpy(&f, p, 4); return f; }
    switch (b->bits) {
    case 8:  return ((int)p[0] - 128) / 128.0f;
    case 16: { int16_t v; memcpy(&v, p, 2); return v / 32768.0f; }
    case 24: return (float)((int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24) >> 8) / 8388608.0f;
    case 32: { int32_t v; memcpy(&v, p, 4); return (float)v / 2147483648.0f; }
    }
    return 0;
}
static void frame_lr(const Buffer *b, uint64_t f, float *l, float *r) {   // one frame folded down to stereo
    switch (b->channels) {
    case 1: *l = *r = sample(b, f, 0); break;
    case 2: *l = sample(b, f, 0); *r = sample(b, f, 1); break;
    case 4: *l = sample(b, f, 0) + 0.707f * sample(b, f, 2); *r = sample(b, f, 1) + 0.707f * sample(b, f, 3); break;
    default:   // FL FR FC LFE BL BR (SL SR)
        if (b->channels >= 6) {
            float cc = 0.707f * sample(b, f, 2);
            *l = sample(b, f, 0) + cc + 0.707f * sample(b, f, 4); *r = sample(b, f, 1) + cc + 0.707f * sample(b, f, 5);
            if (b->channels >= 8) { *l += 0.707f * sample(b, f, 6); *r += 0.707f * sample(b, f, 7); }
        } else { *l = sample(b, f, 0); *r = sample(b, f, 1); }
    }
}
static OSStatus render(void *ref, AudioUnitRenderActionFlags *fl, const AudioTimeStamp *ts, UInt32 bus, UInt32 n, AudioBufferList *io) {
    float *o = io->mBuffers[0].mData;
    memset(o, 0, n * 2 * sizeof(float));
    pthread_mutex_lock(&dmu);
    for (int i = 0; i < nbufs; i++) {
        Buffer *b = bufs[i];
        if (!b->playing || b->dead || !b->mem || !b->block_align) continue;
        uint64_t frames = b->bytes / b->block_align;
        if (!frames) continue;
        double step = (double)(b->freq ? b->freq : b->rate) / OUT_RATE;
        float gl = b->gain, gr = b->gain, pan = b->pan / 10000.f;
        if (b->is3d && b->mode3 != 2) {   // inverse-distance rolloff past min distance, panned by the listener's right axis
            float d[3]; for (int k = 0; k < 3; k++) d[k] = b->mode3 == 1 ? b->pos3[k] : b->pos3[k] - L.pos[k];
            float dist = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]), mn = b->min_d > 0 ? b->min_d : 1, mx = b->max_d > mn ? b->max_d : 1e9f;
            if (dist > mx) dist = mx;
            float att = dist <= mn ? 1.f : mn / (mn + L.rolloff * (dist - mn));
            gl *= att; gr *= att;
            if (b->mode3 != 1) {   // right = top x front (left-handed: D3D's x right, y up, z forward)
                float rx = L.top[1] * L.front[2] - L.top[2] * L.front[1], ry = L.top[2] * L.front[0] - L.top[0] * L.front[2],
                      rz = L.top[0] * L.front[1] - L.top[1] * L.front[0], rl = sqrtf(rx * rx + ry * ry + rz * rz);
                if (dist > 0 && rl > 0) pan += (d[0] * rx + d[1] * ry + d[2] * rz) / (dist * rl);
            } else if (dist > 0) pan += d[0] / dist;
        }
        if (pan > 1) pan = 1; if (pan < -1) pan = -1;
        if (pan > 0) gl *= 1 - pan; else gr *= 1 + pan;
        for (UInt32 k = 0; k < n; k++) {
            uint64_t f0 = (uint64_t)b->pos; double t = b->pos - (double)f0;
            if (f0 >= frames) { if (!b->looping) { b->playing = 0; b->pos = 0; break; } f0 %= frames; b->pos = (double)f0 + t; }
            uint64_t f1 = f0 + 1 < frames ? f0 + 1 : (b->looping ? 0 : f0);
            float l0, r0, l1, r1; frame_lr(b, f0, &l0, &r0); frame_lr(b, f1, &l1, &r1);
            o[2 * k] += gl * (l0 + (l1 - l0) * (float)t); o[2 * k + 1] += gr * (r0 + (r1 - r0) * (float)t);
            b->pos += step;
        }
    }
    pthread_mutex_unlock(&dmu);
    for (UInt32 k = 0; k < n * 2; k++) o[k] = o[k] > 1 ? 1 : o[k] < -1 ? -1 : o[k];
    return noErr;
}
static void start_output(void) {
    if (unit_started) return;
    unit_started = 1;
    AudioComponentDescription d = {kAudioUnitType_Output, kAudioUnitSubType_DefaultOutput, kAudioUnitManufacturer_Apple, 0, 0};
    AudioComponent comp = AudioComponentFindNext(NULL, &d);
    if (!comp || AudioComponentInstanceNew(comp, &unit)) { rt_log("[dsound] no audio output device"); return; }
    AudioStreamBasicDescription f = {OUT_RATE, kAudioFormatLinearPCM, kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked, 8, 1, 8, 2, 32, 0};
    AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &f, sizeof f);
    AURenderCallbackStruct cb = {render, NULL};
    AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof cb);
    if (AudioUnitInitialize(unit) != noErr || AudioOutputUnitStart(unit) != noErr) rt_log("[dsound] can't start the audio output");
}

static void add_buffer(Buffer *b) {   // under dmu
    if (nbufs == cap_bufs) {
        int n = cap_bufs ? cap_bufs * 2 : 1024;
        Buffer **p = realloc(bufs, sizeof *p * (size_t)n);
        if (!p) { rt_log("[dsound] out of memory for the buffer list (%d live): a buffer won't play", nbufs); return; }
        bufs = p; cap_bufs = n;
    }
    bufs[nbufs++] = b;
}
// ---------------- IDirectSoundBuffer8 ----------------
#define B ((Buffer *)s)
// RT_DSOUND_TRACE=1: buffer calls of stereo (music / video) buffers, the first few hundred; =all: every buffer's
static int dtrace_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("RT_DSOUND_TRACE"); on = !e ? 0 : !strcmp(e, "all") ? 2 : 1; } return on; }
static int dtrace(const Buffer *b) {   // lock, stop and the like (=all: every buffer's, volume changes left out)
    static int n; int on = dtrace_on();
    return on && (on == 2 || b->channels >= 2) && n++ < (on == 2 ? 20000 : 400);
}
static int ptrace(const Buffer *b) {
    static int n; int on = dtrace_on();
    return on && (on == 2 || b->channels >= 2) && n++ < 20000;
}
static int set_format(Buffer *b, uint32_t fmt) {   // WAVEFORMATEX (18 bytes + cbSize) or the 16-byte PCMWAVEFORMAT part
    uint32_t tag = rd16(fmt), ch = rd16(fmt + 2), rate = rd32(fmt + 4), align = rd16(fmt + 12), bits = rd16(fmt + 14);
    uint32_t len = 18, is_float = tag == 3;
    if (tag == 0xFFFE) { len = 40; uint32_t sub = rd32(fmt + 24); is_float = sub == 3; tag = sub; }
    if (!ch || ch > 8 || !rate || (bits != 8 && bits != 16 && bits != 24 && bits != 32)) return 0;
    b->tag = tag; b->channels = ch; b->rate = rate; b->bits = bits; b->is_float = is_float;
    b->block_align = align ? align : ch * bits / 8;
    memset(b->fmt, 0, sizeof b->fmt); memcpy(b->fmt, G2H(fmt), tag == 1 && len == 18 ? 16 : len); b->fmt_len = len;
    return 1;
}
static const uint8_t IID_Unknown[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46};
static const uint8_t IID_Buffer[16]  = {0x85, 0xFA, 0x9A, 0x27, 0x81, 0x49, 0xCE, 0x11, 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60};
static const uint8_t IID_Buffer8[16] = {0x49, 0xA4, 0x25, 0x68, 0x24, 0x75, 0x82, 0x4D, 0x92, 0x0F, 0x50, 0xE3, 0x6A, 0xB3, 0xAB, 0x1E};
// ---------------- IDirectSound3DBuffer / IDirectSound3DListener ----------------
// One object per buffer (the primary buffer's is the listener); AddRef/Release go to the buffer
static const uint8_t IID_3DBuffer[16]   = {0x86, 0xFA, 0x9A, 0x27, 0x81, 0x49, 0xCE, 0x11, 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60};
static const uint8_t IID_3DListener[16] = {0x84, 0xFA, 0x9A, 0x27, 0x81, 0x49, 0xCE, 0x11, 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60};
#define B3 (((struct { ComObj base; Buffer *b; } *)s)->b)
static uint32_t t_AddRef(CPU *c, ComObj *s, const ComMethod *m) { return com_addref(&B3->base); }
static uint32_t t_Release(CPU *c, ComObj *s, const ComMethod *m) { return com_release(&B3->base); }
static uint32_t t_QueryInterface(CPU *c, ComObj *s, const ComMethod *m) {   // back to the buffer's own interfaces
    uint32_t a[3] = {B3->base.guest, M(1), M(2)};
    return guest_call(c, rd32(rd32(B3->base.guest)), 3, a);
}
static uint32_t t_ok(CPU *c, ComObj *s, const ComMethod *m) { return DS_OK; }
static void wvec(uint32_t p, const float *v) { if (p) memcpy(G2H(p), v, 12); }
static void wf(uint32_t p, float f) { if (p) memcpy(G2H(p), &f, 4); }
static float rf(uint32_t p) { float f; memcpy(&f, G2H(p), 4); return f; }
// buffer: SetPosition(x, y, z, apply), SetMinDistance(f, apply), SetMaxDistance, SetMode(mode, apply), SetAllParameters(DS3DBUFFER *, apply)
static uint32_t tb_GetPosition(CPU *c, ComObj *s, const ComMethod *m) { wvec(M(1), B3->pos3); return DS_OK; }
static uint32_t tb_SetPosition(CPU *c, ComObj *s, const ComMethod *m) { B3->pos3[0] = MF(1); B3->pos3[1] = MF(2); B3->pos3[2] = MF(3); return DS_OK; }
static uint32_t tb_GetMinDistance(CPU *c, ComObj *s, const ComMethod *m) { wf(M(1), B3->min_d); return DS_OK; }
static uint32_t tb_SetMinDistance(CPU *c, ComObj *s, const ComMethod *m) { B3->min_d = MF(1); return DS_OK; }
static uint32_t tb_GetMaxDistance(CPU *c, ComObj *s, const ComMethod *m) { wf(M(1), B3->max_d); return DS_OK; }
static uint32_t tb_SetMaxDistance(CPU *c, ComObj *s, const ComMethod *m) { B3->max_d = MF(1); return DS_OK; }
static uint32_t tb_GetMode(CPU *c, ComObj *s, const ComMethod *m) { if (M(1)) wr32(M(1), B3->mode3); return DS_OK; }
static uint32_t tb_SetMode(CPU *c, ComObj *s, const ComMethod *m) { B3->mode3 = M(1); return DS_OK; }
static uint32_t tb_GetAll(CPU *c, ComObj *s, const ComMethod *m) {   // DS3DBUFFER (64 bytes)
    uint32_t p = M(1); if (!p) return DSERR_INVALIDPARAM;
    memset(G2H(p + 4), 0, 60); wvec(p + 4, B3->pos3); wr32(p + 28, 360); wr32(p + 32, 360); wf(p + 44, 1);
    wf(p + 52, B3->min_d); wf(p + 56, B3->max_d); wr32(p + 60, B3->mode3);
    return DS_OK;
}
static uint32_t tb_SetAll(CPU *c, ComObj *s, const ComMethod *m) {
    uint32_t p = M(1); if (!p) return DSERR_INVALIDPARAM;
    memcpy(B3->pos3, G2H(p + 4), 12); B3->min_d = rf(p + 52); B3->max_d = rf(p + 56); B3->mode3 = rd32(p + 60);
    return DS_OK;
}
static uint32_t tb_GetZero(CPU *c, ComObj *s, const ComMethod *m) { if (M(1)) memset(G2H(M(1)), 0, 12); if (m->nargs > 2 && M(2)) wr32(M(2), 0); return DS_OK; }
#define T3 {"QueryInterface", 3, t_QueryInterface, 0, 0, 0}, {"AddRef", 1, t_AddRef, 0, 0, 0}, {"Release", 1, t_Release, 0, 0, 0}
static const ComMethod buf3d_m[] = {T3,
    {"GetAllParameters", 2, tb_GetAll, 0, 0, 0}, {"GetConeAngles", 3, tb_GetZero, 0, 0, 0}, {"GetConeOrientation", 2, tb_GetZero, 0, 0, 0},
    {"GetConeOutsideVolume", 2, tb_GetZero, 0, 0, 0}, {"GetMaxDistance", 2, tb_GetMaxDistance, 0, 0, 0},
    {"GetMinDistance", 2, tb_GetMinDistance, 0, 0, 0}, {"GetMode", 2, tb_GetMode, 0, 0, 0}, {"GetPosition", 2, tb_GetPosition, 0, 0, 0},
    {"GetVelocity", 2, tb_GetZero, 0, 0, 0}, {"SetAllParameters", 3, tb_SetAll, 0, 0, 0}, {"SetConeAngles", 4, t_ok, 0, 0, 0},
    {"SetConeOrientation", 5, t_ok, 0, 0, 0}, {"SetConeOutsideVolume", 3, t_ok, 0, 0, 0}, {"SetMaxDistance", 3, tb_SetMaxDistance, 0, 0, 0},
    {"SetMinDistance", 3, tb_SetMinDistance, 0, 0, 0}, {"SetMode", 3, tb_SetMode, 0, 0, 0}, {"SetPosition", 5, tb_SetPosition, 0, 0, 0},
    {"SetVelocity", 5, t_ok, 0, 0, 0}};
static ComClass buf3d_cls = {"IDirectSound3DBuffer", sizeof buf3d_m / sizeof *buf3d_m, buf3d_m, 0, NULL};
// listener: SetPosition(x, y, z, apply), SetOrientation(fx, fy, fz, tx, ty, tz, apply), SetRolloffFactor(f, apply)...
static uint32_t tl_GetPosition(CPU *c, ComObj *s, const ComMethod *m) { wvec(M(1), L.pos); return DS_OK; }
static uint32_t tl_SetPosition(CPU *c, ComObj *s, const ComMethod *m) { L.pos[0] = MF(1); L.pos[1] = MF(2); L.pos[2] = MF(3); return DS_OK; }
static uint32_t tl_GetOrientation(CPU *c, ComObj *s, const ComMethod *m) { wvec(M(1), L.front); wvec(M(2), L.top); return DS_OK; }
static uint32_t tl_SetOrientation(CPU *c, ComObj *s, const ComMethod *m) {
    L.front[0] = MF(1); L.front[1] = MF(2); L.front[2] = MF(3); L.top[0] = MF(4); L.top[1] = MF(5); L.top[2] = MF(6); return DS_OK;
}
static uint32_t tl_GetRolloff(CPU *c, ComObj *s, const ComMethod *m) { wf(M(1), L.rolloff); return DS_OK; }
static uint32_t tl_SetRolloff(CPU *c, ComObj *s, const ComMethod *m) { L.rolloff = MF(1); return DS_OK; }
static uint32_t tl_GetDistance(CPU *c, ComObj *s, const ComMethod *m) { wf(M(1), L.distance); return DS_OK; }
static uint32_t tl_SetDistance(CPU *c, ComObj *s, const ComMethod *m) { L.distance = MF(1); return DS_OK; }
static uint32_t tl_GetDoppler(CPU *c, ComObj *s, const ComMethod *m) { wf(M(1), 1); return DS_OK; }
static uint32_t tl_GetAll(CPU *c, ComObj *s, const ComMethod *m) {   // DS3DLISTENER (64 bytes)
    uint32_t p = M(1); if (!p) return DSERR_INVALIDPARAM;
    memset(G2H(p + 4), 0, 60); wvec(p + 4, L.pos); wvec(p + 28, L.front); wvec(p + 40, L.top);
    wf(p + 52, L.distance); wf(p + 56, L.rolloff); wf(p + 60, 1);
    return DS_OK;
}
static uint32_t tl_SetAll(CPU *c, ComObj *s, const ComMethod *m) {
    uint32_t p = M(1); if (!p) return DSERR_INVALIDPARAM;
    memcpy(L.pos, G2H(p + 4), 12); memcpy(L.front, G2H(p + 28), 12); memcpy(L.top, G2H(p + 40), 12);
    L.distance = rf(p + 52); L.rolloff = rf(p + 56);
    return DS_OK;
}
static const ComMethod listener_m[] = {T3,
    {"GetAllParameters", 2, tl_GetAll, 0, 0, 0}, {"GetDistanceFactor", 2, tl_GetDistance, 0, 0, 0},
    {"GetDopplerFactor", 2, tl_GetDoppler, 0, 0, 0}, {"GetOrientation", 3, tl_GetOrientation, 0, 0, 0},
    {"GetPosition", 2, tl_GetPosition, 0, 0, 0}, {"GetRolloffFactor", 2, tl_GetRolloff, 0, 0, 0}, {"GetVelocity", 2, tb_GetZero, 0, 0, 0},
    {"SetAllParameters", 3, tl_SetAll, 0, 0, 0}, {"SetDistanceFactor", 3, tl_SetDistance, 0, 0, 0}, {"SetDopplerFactor", 3, t_ok, 0, 0, 0},
    {"SetOrientation", 8, tl_SetOrientation, 0, 0, 0}, {"SetPosition", 5, tl_SetPosition, 0, 0, 0},
    {"SetRolloffFactor", 3, tl_SetRolloff, 0, 0, 0}, {"SetVelocity", 5, t_ok, 0, 0, 0}, {"CommitDeferredSettings", 1, t_ok, 0, 0, 0}};
static ComClass listener_cls = {"IDirectSound3DListener", sizeof listener_m / sizeof *listener_m, listener_m, 0, NULL};
static uint32_t i3d_get(Buffer *b) {
    if (!b->i3d.base.guest) { b->i3d.b = b; com_wrap(&b->i3d.base, b->primary ? &listener_cls : &buf3d_cls); }
    com_addref(&b->base);
    return b->i3d.base.guest;
}

static uint32_t b_QueryInterface(CPU *c, ComObj *s, const ComMethod *m) {
    const uint8_t *g = gp(M(1));
    if (g && M(2) && (!memcmp(g, IID_Unknown, 16) || !memcmp(g, IID_Buffer, 16) || !memcmp(g, IID_Buffer8, 16))) { com_addref(s); wr32(M(2), s->guest); return DS_OK; }
    if (g && M(2) && ((B->primary && !memcmp(g, IID_3DListener, 16)) || (!B->primary && !memcmp(g, IID_3DBuffer, 16)))) { B->is3d |= !B->primary; wr32(M(2), i3d_get(B)); return DS_OK; }
    if (g) rt_log("[dsound] buffer QueryInterface {%08x-%04x-...}: not supported", *(uint32_t *)g, *(uint16_t *)(g + 4));
    if (M(2)) wr32(M(2), 0);
    return E_NOINTERFACE;
}
static uint32_t b_GetCaps(CPU *c, ComObj *s, const ComMethod *m) {   // DSBCAPS {size, flags, bytes, unlock rate, cpu}
    if (!M(1)) return DSERR_INVALIDPARAM;
    wr32(M(1) + 4, B->primary ? DSBCAPS_PRIMARYBUFFER : 0x000080E8u);   // CTRLFREQUENCY|CTRLPAN|CTRLVOLUME|GLOBALFOCUS|LOCSOFTWARE-ish
    wr32(M(1) + 8, B->bytes); wr32(M(1) + 12, 0); wr32(M(1) + 16, 0);
    return DS_OK;
}
static uint32_t b_GetCurrentPosition(CPU *c, ComObj *s, const ComMethod *m) {   // (play cursor, write cursor), in bytes
    pthread_mutex_lock(&dmu);
    uint32_t align = B->block_align ? B->block_align : 4, frames = B->bytes / align;
    uint32_t play = frames ? (uint32_t)((uint64_t)B->pos % frames) : 0;
    uint32_t ahead = B->playing ? (B->freq ? B->freq : B->rate) / 100 : 0;   // the write cursor leads by 10 ms
    uint32_t write = frames ? (play + ahead) % frames : 0;
    pthread_mutex_unlock(&dmu);
    if (M(1)) wr32(M(1), play * align);
    if (M(2)) wr32(M(2), write * align);
    return DS_OK;
}
static uint32_t b_GetFormat(CPU *c, ComObj *s, const ComMethod *m) {   // (WAVEFORMATEX *, size, size written)
    uint32_t n = B->fmt_len ? B->fmt_len : 18;
    if (M(1)) { if (M(2) < n) n = M(2); memcpy(G2H(M(1)), B->fmt, n); }
    if (M(3)) wr32(M(3), n);
    return DS_OK;
}
static uint32_t b_GetVolume(CPU *c, ComObj *s, const ComMethod *m) { if (M(1)) wr32(M(1), (uint32_t)B->volume); return DS_OK; }
static uint32_t b_GetPan(CPU *c, ComObj *s, const ComMethod *m) { if (M(1)) wr32(M(1), (uint32_t)B->pan); return DS_OK; }
static uint32_t b_GetFrequency(CPU *c, ComObj *s, const ComMethod *m) { if (M(1)) wr32(M(1), B->freq ? B->freq : B->rate); return DS_OK; }
static uint32_t b_GetStatus(CPU *c, ComObj *s, const ComMethod *m) {
    { static int n; if (dtrace_on() == 2 && n++ < 3000) rt_log("[dsound] %p GetStatus -> %s", (void *)B, B->playing ? "playing" : "stopped"); }
    if (M(1)) wr32(M(1), B->playing ? DSBSTATUS_PLAYING | (B->looping ? DSBSTATUS_LOOPING : 0) : 0);
    return DS_OK;
}
static uint32_t b_ok(CPU *c, ComObj *s, const ComMethod *m) { return DS_OK; }
// Unlock(p1, n1, p2, n2): the data is already in place; RT_DSOUND_TRACE logs the peak level written (16-bit)
static uint32_t b_Unlock(CPU *c, ComObj *s, const ComMethod *m) {
    static FILE *dump; static int dump_on = -1;   // RT_DSOUND_DUMP=file: the raw stereo data written (debugging)
    if (dump_on < 0) { const char *f = getenv("RT_DSOUND_DUMP"); dump_on = f != NULL; if (f) dump = fopen(f, "wb"); }
    if (dump && B->channels == 2 && B->bits == 16) {
        if (M(1) && M(2)) fwrite(G2H(M(1)), 1, M(2), dump);
        if (M(3) && M(4)) fwrite(G2H(M(3)), 1, M(4), dump);
        fflush(dump);
    }
    if (dtrace(B) && B->bits == 16 && M(1)) {
        int peak = 0; const int16_t *p = (const int16_t *)G2H(M(1));
        for (uint32_t i = 0; i < M(2) / 2; i++) { int v = p[i] < 0 ? -p[i] : p[i]; if (v > peak) peak = v; }
        rt_log("[dsound] %p Unlock %u bytes, peak %d", (void *)B, M(2), peak);
    }
    return DS_OK;
}
// Lock(offset, bytes, void **p1, DWORD *n1, void **p2, DWORD *n2, flags): 1 = from the write cursor, 2 = whole buffer
static uint32_t b_Lock(CPU *c, ComObj *s, const ComMethod *m) {
    if (!B->mem || !B->bytes || !M(3) || !M(4)) return DSERR_INVALIDPARAM;
    uint32_t off = M(1), n = M(2), flags = M(7);
    if (flags & 1) {
        pthread_mutex_lock(&dmu);
        uint32_t align = B->block_align ? B->block_align : 4, frames = B->bytes / align;
        off = frames ? (uint32_t)(((uint64_t)B->pos + (B->playing ? (B->freq ? B->freq : B->rate) / 100 : 0)) % frames) * align : 0;
        pthread_mutex_unlock(&dmu);
    }
    if (flags & 2) n = B->bytes;
    if (dtrace(B)) rt_log("[dsound] %p Lock off %u n %u flags %u (play pos %u)", (void *)B, off, n, flags, (uint32_t)B->pos * B->block_align);
    if (off >= B->bytes || n > B->bytes || !n) return DSERR_INVALIDPARAM;
    uint32_t n1 = n > B->bytes - off ? B->bytes - off : n;
    wr32(M(3), B->mem + off); wr32(M(4), n1);
    if (M(5)) wr32(M(5), n1 < n ? B->mem : 0);
    if (M(6)) wr32(M(6), n - n1);
    return DS_OK;
}
static uint32_t b_Play(CPU *c, ComObj *s, const ComMethod *m) {   // (reserved, priority, flags)
    if (B->primary) return DS_OK;
    pthread_mutex_lock(&dmu); B->looping = (M(3) & DSBPLAY_LOOPING) != 0; B->playing = 1; pthread_mutex_unlock(&dmu);
    if (ptrace(B)) rt_log("[dsound] %p Play flags 0x%x (volume %d, pan %d, freq %u, %u ch %u Hz%s, %d live)", (void *)B, M(3), B->volume, B->pan, B->freq,
                          B->channels, B->rate, B->is3d ? ", 3D" : "", nbufs);
    start_output();
    return DS_OK;
}
static uint32_t b_SetCurrentPosition(CPU *c, ComObj *s, const ComMethod *m) {
    pthread_mutex_lock(&dmu); B->pos = B->block_align ? M(1) / B->block_align : 0; pthread_mutex_unlock(&dmu); return DS_OK;
}
static uint32_t b_SetFormat(CPU *c, ComObj *s, const ComMethod *m) {   // the primary buffer's (the device mix) format
    if (!M(1)) return DSERR_INVALIDPARAM;
    if (!set_format(B, M(1))) return DSERR_INVALIDPARAM;
    if (rt_verbose) rt_log("[dsound] primary format: %u ch %u Hz %u bits", B->channels, B->rate, B->bits);
    return DS_OK;
}
static uint32_t b_SetVolume(CPU *c, ComObj *s, const ComMethod *m) {
    int32_t v = (int32_t)M(1); if (v > 0) v = 0; if (v < -10000) v = -10000;
    if (dtrace_on() == 1 && dtrace(B)) rt_log("[dsound] %p SetVolume %d", (void *)B, (int32_t)M(1));
    B->volume = v; B->gain = v <= -10000 ? 0 : powf(10.0f, (float)v / 2000.0f);
    return DS_OK;
}
static uint32_t b_SetPan(CPU *c, ComObj *s, const ComMethod *m) { B->pan = (int32_t)M(1); return DS_OK; }
static uint32_t b_SetFrequency(CPU *c, ComObj *s, const ComMethod *m) { pthread_mutex_lock(&dmu); B->freq = M(1); pthread_mutex_unlock(&dmu); return DS_OK; }
static uint32_t b_Stop(CPU *c, ComObj *s, const ComMethod *m) {
    if (dtrace(B)) rt_log("[dsound] %p Stop", (void *)B);
    pthread_mutex_lock(&dmu); B->playing = 0; pthread_mutex_unlock(&dmu); return DS_OK;
}
static void buffer_destroy(ComObj *s) {
    if (dtrace(B)) rt_log("[dsound] %p released%s", (void *)B, B->playing ? " while playing" : "");
    pthread_mutex_lock(&dmu);
    B->dead = 1; B->playing = 0;
    for (int i = 0; i < nbufs; i++) if (bufs[i] == B) { bufs[i] = bufs[--nbufs]; break; }
    pthread_mutex_unlock(&dmu);
    // a duplicate plays its source's memory; a source still shared by duplicates leaves its memory to them
    if (B->shares) { pthread_mutex_lock(&dmu); B->shares->dup_refs--; pthread_mutex_unlock(&dmu); }
    else if (B->mem && !B->dup_refs) gfree(B->mem);
    B->mem = 0;
}
static const ComMethod buffer_m[] = {
    {"QueryInterface", 3, b_QueryInterface, 0, 0, 0}, {"AddRef", 1, com_AddRef, 0, 0, 0}, {"Release", 1, com_Release, 0, 0, 0},
    {"GetCaps", 2, b_GetCaps, 0, 0, 0}, {"GetCurrentPosition", 3, b_GetCurrentPosition, 0, 0, 0}, {"GetFormat", 4, b_GetFormat, 0, 0, 0},
    {"GetVolume", 2, b_GetVolume, 0, 0, 0}, {"GetPan", 2, b_GetPan, 0, 0, 0}, {"GetFrequency", 2, b_GetFrequency, 0, 0, 0},
    {"GetStatus", 2, b_GetStatus, 0, 0, 0}, {"Initialize", 3, b_ok, 0, 0, 0}, {"Lock", 8, b_Lock, 0, 0, 0},
    {"Play", 4, b_Play, 0, 0, 0}, {"SetCurrentPosition", 2, b_SetCurrentPosition, 0, 0, 0}, {"SetFormat", 2, b_SetFormat, 0, 0, 0},
    {"SetVolume", 2, b_SetVolume, 0, 0, 0}, {"SetPan", 2, b_SetPan, 0, 0, 0}, {"SetFrequency", 2, b_SetFrequency, 0, 0, 0},
    {"Stop", 1, b_Stop, 0, 0, 0}, {"Unlock", 5, b_Unlock, 0, 0, 0}, {"Restore", 1, b_ok, 0, 0, 0},
    {"SetFX", 4, b_ok, 0, 0, 0}, {"AcquireResources", 4, b_ok, 0, 0, 0}, {"GetObjectInPath", 5, NULL, E_NOINTERFACE, 0, 0},
};
static ComClass buffer_cls = {"IDirectSoundBuffer8", sizeof buffer_m / sizeof *buffer_m, buffer_m, 0, buffer_destroy};

// ---------------- IDirectSound8 ----------------
#define D ((Device *)s)
// CreateSoundBuffer(const DSBUFFERDESC *{size, flags, bytes, reserved, WAVEFORMATEX *, [3D algorithm GUID]}, buffer **, outer)
static uint32_t d_CreateSoundBuffer(CPU *c, ComObj *s, const ComMethod *m) {
    uint32_t desc = M(1);
    if (!desc || !M(2)) return DSERR_INVALIDPARAM;
    uint32_t flags = rd32(desc + 4), bytes = rd32(desc + 8), fmt = rd32(desc + 16);
    Buffer *b = calloc(1, sizeof *b);
    b->gain = 1; b->min_d = 1; b->max_d = 1e9f; b->is3d = (flags & 0x10) != 0;   // DSBCAPS_CTRL3D
    if (flags & DSBCAPS_PRIMARYBUFFER) {
        b->primary = 1; b->channels = 2; b->rate = OUT_RATE; b->bits = 16; b->block_align = 4; b->tag = 1; b->fmt_len = 18;
        uint8_t f[18] = {1, 0, 2, 0}; uint32_t r = OUT_RATE, avg = OUT_RATE * 4; memcpy(f + 4, &r, 4); memcpy(f + 8, &avg, 4); f[12] = 4; f[14] = 16;
        memcpy(b->fmt, f, 18);
    } else {
        if (!fmt || !bytes || !set_format(b, fmt)) {
            static int n; if (n++ < 20) rt_log("[dsound] CreateSoundBuffer refused: %u bytes, format tag 0x%x, %u ch %u Hz %u bits (flags 0x%x)", bytes,
                                               fmt ? rd16(fmt) : 0, fmt ? rd16(fmt + 2) : 0, fmt ? rd32(fmt + 4) : 0, fmt ? rd16(fmt + 14) : 0, flags);
            free(b); wr32(M(2), 0); return DSERR_INVALIDPARAM;
        }
        // the size asked for, even when it isn't whole sample frames (Fallout: New Vegas sizes buffers from WAV data
        // chunks, some an odd number of bytes, and locks all of it: a smaller buffer refuses that lock and the game
        // drops the sound); the mixer plays whole frames only
        b->bytes = bytes;
        b->mem = gmalloc(bytes + b->block_align);
        if (!b->mem) { free(b); wr32(M(2), 0); return 0x8007000Eu; }
        memset(G2H(b->mem), b->bits == 8 ? 0x80 : 0, b->bytes);
    }
    wr32(M(2), com_wrap(&b->base, &buffer_cls));
    pthread_mutex_lock(&dmu); add_buffer(b); pthread_mutex_unlock(&dmu);
    if (b->primary) rt_log("[dsound] primary buffer");
    else rt_log("[dsound] buffer %p: %u bytes, %u ch %u Hz %u bits%s (flags 0x%x)", (void *)b, b->bytes, b->channels, b->rate, b->bits, b->is_float ? " float" : "", flags);
    return DS_OK;
}
// DuplicateSoundBuffer(source, **out): a new buffer (its own cursor, volume, 3D state) playing the source's memory
static uint32_t d_DuplicateSoundBuffer(CPU *c, ComObj *s, const ComMethod *m) {
    Buffer *src = (Buffer *)com_host(M(1));
    if (!src || src->primary || !M(2)) { if (M(2)) wr32(M(2), 0); return DSERR_INVALIDPARAM; }
    Buffer *b = calloc(1, sizeof *b);
    pthread_mutex_lock(&dmu);
    Buffer *root = src->shares ? src->shares : src;
    b->mem = root->mem; b->bytes = root->bytes; b->shares = root; root->dup_refs++;
    pthread_mutex_unlock(&dmu);
    b->tag = src->tag; b->channels = src->channels; b->rate = src->rate; b->bits = src->bits; b->block_align = src->block_align;
    b->is_float = src->is_float; memcpy(b->fmt, src->fmt, sizeof b->fmt); b->fmt_len = src->fmt_len;
    b->volume = src->volume; b->gain = src->gain; b->pan = src->pan; b->freq = src->freq;
    b->is3d = src->is3d; b->min_d = src->min_d; b->max_d = src->max_d; b->mode3 = src->mode3; memcpy(b->pos3, src->pos3, 12);
    wr32(M(2), com_wrap(&b->base, &buffer_cls));
    pthread_mutex_lock(&dmu); add_buffer(b); pthread_mutex_unlock(&dmu);
    return DS_OK;
}
static uint32_t d_GetCaps(CPU *c, ComObj *s, const ComMethod *m) {   // DSCAPS (96 bytes; dwSize kept)
    if (!M(1)) return DSERR_INVALIDPARAM;
    uint32_t p = M(1);
    memset(G2H(p + 4), 0, 92);
    wr32(p + 4, 0x00000F5Fu);                      // CONTINUOUSRATE, primary + secondary mono/stereo 8/16-bit
    wr32(p + 8, 100); wr32(p + 12, 200000);        // secondary sample rates
    wr32(p + 16, 1);                               // primary buffers
    return DS_OK;
}
static uint32_t d_GetSpeakerConfig(CPU *c, ComObj *s, const ComMethod *m) { if (M(1)) wr32(M(1), D->speaker_config); return DS_OK; }
static uint32_t d_SetSpeakerConfig(CPU *c, ComObj *s, const ComMethod *m) { D->speaker_config = M(1); return DS_OK; }
static uint32_t d_ok(CPU *c, ComObj *s, const ComMethod *m) { return DS_OK; }
static uint32_t d_VerifyCertification(CPU *c, ComObj *s, const ComMethod *m) { if (M(1)) wr32(M(1), 0); return DS_OK; }
static uint32_t d_QueryInterface(CPU *c, ComObj *s, const ComMethod *m) { com_addref(s); if (M(2)) wr32(M(2), s->guest); return DS_OK; }
static const ComMethod device_m[] = {
    {"QueryInterface", 3, d_QueryInterface, 0, 0, 0}, {"AddRef", 1, com_AddRef, 0, 0, 0}, {"Release", 1, com_Release, 0, 0, 0},
    {"CreateSoundBuffer", 4, d_CreateSoundBuffer, 0, 0, 0}, {"GetCaps", 2, d_GetCaps, 0, 0, 0},
    {"DuplicateSoundBuffer", 3, d_DuplicateSoundBuffer, 0, 0, 0}, {"SetCooperativeLevel", 3, d_ok, 0, 0, 0}, {"Compact", 1, d_ok, 0, 0, 0},
    {"GetSpeakerConfig", 2, d_GetSpeakerConfig, 0, 0, 0}, {"SetSpeakerConfig", 2, d_SetSpeakerConfig, 0, 0, 0},
    {"Initialize", 2, d_ok, 0, 0, 0}, {"VerifyCertification", 2, d_VerifyCertification, 0, 0, 0},
};
static ComClass device_cls = {"IDirectSound8", sizeof device_m / sizeof *device_m, device_m, 0, NULL};

// CoCreateInstance(CLSID_DirectSound / CLSID_DirectSound8) and DirectSoundCreate[8] -> the guest object
uint32_t rt_dsound_create(void) {
    Device *d = calloc(1, sizeof *d);
    d->speaker_config = 4;   // DSSPEAKER_STEREO
    uint32_t g = com_wrap(&d->base, &device_cls);
    rt_log("[dsound] DirectSound device -> 0x%x (CoreAudio, stereo %d Hz)", g, OUT_RATE);
    return g;
}
SHIM(dsound_ord1, 3)  { if (!ARG(1)) return DSERR_INVALIDPARAM; wr32(ARG(1), rt_dsound_create()); return DS_OK; }   // DirectSoundCreate(guid, **, outer)
// by name, for a DLL that loads dsound.dll itself (Bink: LoadLibrary + GetProcAddress "DirectSoundCreate")
SHIM(dsound_DirectSoundCreate, 3)  { if (!ARG(1)) return DSERR_INVALIDPARAM; wr32(ARG(1), rt_dsound_create()); return DS_OK; }
SHIM(dsound_DirectSoundCreate8, 3) { if (!ARG(1)) return DSERR_INVALIDPARAM; wr32(ARG(1), rt_dsound_create()); return DS_OK; }
SHIM(dsound_ord11, 3) { if (!ARG(1)) return DSERR_INVALIDPARAM; wr32(ARG(1), rt_dsound_create()); return DS_OK; }   // DirectSoundCreate8

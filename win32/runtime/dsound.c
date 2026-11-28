// DirectSound 8 (dsound.dll, CLSID_DirectSound8) for 32-bit guests, on CoreAudio.
//
// What middleware such as Wwise uses: one primary buffer (format only) and secondary buffers, usually a single
// looping one it keeps filling ahead of the play cursor (Lock / Unlock, GetCurrentPosition). A buffer's data lives
// in guest memory; the CoreAudio render callback reads it directly, resamples to the device rate (linear), applies
// volume and mixes every playing buffer to stereo (5.1 / 7.1 folded down). No 3D, no effects, no notifications.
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
} Buffer;
typedef struct { ComObj base; uint32_t speaker_config; } Device;

static pthread_mutex_t dmu = PTHREAD_MUTEX_INITIALIZER;
static Buffer *bufs[256]; static int nbufs;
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
        for (UInt32 k = 0; k < n; k++) {
            uint64_t f0 = (uint64_t)b->pos; double t = b->pos - (double)f0;
            if (f0 >= frames) { if (!b->looping) { b->playing = 0; b->pos = 0; break; } f0 %= frames; b->pos = (double)f0 + t; }
            uint64_t f1 = f0 + 1 < frames ? f0 + 1 : (b->looping ? 0 : f0);
            float l0, r0, l1, r1; frame_lr(b, f0, &l0, &r0); frame_lr(b, f1, &l1, &r1);
            o[2 * k] += b->gain * (l0 + (l1 - l0) * (float)t); o[2 * k + 1] += b->gain * (r0 + (r1 - r0) * (float)t);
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

// ---------------- IDirectSoundBuffer8 ----------------
#define B ((Buffer *)s)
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
static uint32_t b_QueryInterface(CPU *c, ComObj *s, const ComMethod *m) {
    const uint8_t *g = gp(M(1));
    if (g && M(2) && (!memcmp(g, IID_Unknown, 16) || !memcmp(g, IID_Buffer, 16) || !memcmp(g, IID_Buffer8, 16))) { com_addref(s); wr32(M(2), s->guest); return DS_OK; }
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
    if (M(1)) wr32(M(1), B->playing ? DSBSTATUS_PLAYING | (B->looping ? DSBSTATUS_LOOPING : 0) : 0);
    return DS_OK;
}
static uint32_t b_ok(CPU *c, ComObj *s, const ComMethod *m) { return DS_OK; }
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
    B->volume = v; B->gain = v <= -10000 ? 0 : powf(10.0f, (float)v / 2000.0f);
    return DS_OK;
}
static uint32_t b_SetPan(CPU *c, ComObj *s, const ComMethod *m) { B->pan = (int32_t)M(1); return DS_OK; }
static uint32_t b_SetFrequency(CPU *c, ComObj *s, const ComMethod *m) { pthread_mutex_lock(&dmu); B->freq = M(1); pthread_mutex_unlock(&dmu); return DS_OK; }
static uint32_t b_Stop(CPU *c, ComObj *s, const ComMethod *m) { pthread_mutex_lock(&dmu); B->playing = 0; pthread_mutex_unlock(&dmu); return DS_OK; }
static void buffer_destroy(ComObj *s) {
    pthread_mutex_lock(&dmu);
    B->dead = 1; B->playing = 0;
    for (int i = 0; i < nbufs; i++) if (bufs[i] == B) { bufs[i] = bufs[--nbufs]; break; }
    pthread_mutex_unlock(&dmu);
    if (B->mem) gfree(B->mem);
    B->mem = 0;
}
static const ComMethod buffer_m[] = {
    {"QueryInterface", 3, b_QueryInterface, 0, 0, 0}, {"AddRef", 1, com_AddRef, 0, 0, 0}, {"Release", 1, com_Release, 0, 0, 0},
    {"GetCaps", 2, b_GetCaps, 0, 0, 0}, {"GetCurrentPosition", 3, b_GetCurrentPosition, 0, 0, 0}, {"GetFormat", 4, b_GetFormat, 0, 0, 0},
    {"GetVolume", 2, b_GetVolume, 0, 0, 0}, {"GetPan", 2, b_GetPan, 0, 0, 0}, {"GetFrequency", 2, b_GetFrequency, 0, 0, 0},
    {"GetStatus", 2, b_GetStatus, 0, 0, 0}, {"Initialize", 3, b_ok, 0, 0, 0}, {"Lock", 8, b_Lock, 0, 0, 0},
    {"Play", 4, b_Play, 0, 0, 0}, {"SetCurrentPosition", 2, b_SetCurrentPosition, 0, 0, 0}, {"SetFormat", 2, b_SetFormat, 0, 0, 0},
    {"SetVolume", 2, b_SetVolume, 0, 0, 0}, {"SetPan", 2, b_SetPan, 0, 0, 0}, {"SetFrequency", 2, b_SetFrequency, 0, 0, 0},
    {"Stop", 1, b_Stop, 0, 0, 0}, {"Unlock", 5, b_ok, 0, 0, 0}, {"Restore", 1, b_ok, 0, 0, 0},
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
    b->gain = 1;
    if (flags & DSBCAPS_PRIMARYBUFFER) {
        b->primary = 1; b->channels = 2; b->rate = OUT_RATE; b->bits = 16; b->block_align = 4; b->tag = 1; b->fmt_len = 18;
        uint8_t f[18] = {1, 0, 2, 0}; uint32_t r = OUT_RATE, avg = OUT_RATE * 4; memcpy(f + 4, &r, 4); memcpy(f + 8, &avg, 4); f[12] = 4; f[14] = 16;
        memcpy(b->fmt, f, 18);
    } else {
        if (!fmt || !bytes || !set_format(b, fmt)) { free(b); wr32(M(2), 0); return DSERR_INVALIDPARAM; }
        b->bytes = bytes - bytes % b->block_align;
        b->mem = gmalloc(b->bytes);
        if (!b->mem) { free(b); wr32(M(2), 0); return 0x8007000Eu; }
        memset(G2H(b->mem), b->bits == 8 ? 0x80 : 0, b->bytes);
    }
    wr32(M(2), com_wrap(&b->base, &buffer_cls));
    pthread_mutex_lock(&dmu); if (nbufs < 256) bufs[nbufs++] = b; pthread_mutex_unlock(&dmu);
    if (b->primary) rt_log("[dsound] primary buffer");
    else rt_log("[dsound] buffer: %u bytes, %u ch %u Hz %u bits%s (flags 0x%x)", b->bytes, b->channels, b->rate, b->bits, b->is_float ? " float" : "", flags);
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
    {"DuplicateSoundBuffer", 3, NULL, 0x80004001u, 0, 0}, {"SetCooperativeLevel", 3, d_ok, 0, 0, 0}, {"Compact", 1, d_ok, 0, 0, 0},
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
SHIM(dsound_ord11, 3) { if (!ARG(1)) return DSERR_INVALIDPARAM; wr32(ARG(1), rt_dsound_create()); return DS_OK; }   // DirectSoundCreate8

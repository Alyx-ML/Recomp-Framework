// winmm multimedia file I/O (mmio*): buffered reads and RIFF chunk navigation, through the caller's own I/O
// procedure when it installs one (Fallout: New Vegas reads every WAV from its BSA archives with its own IOProc) or
// on a host file. MMIOINFO (72 bytes): dwFlags, fccIOProc, pIOProc, wErrorRet, htask, cchBuffer, pchBuffer,
// pchNext, pchEndRead, pchEndWrite, lBufOffset, lDiskOffset, adwInfo[3], dwReserved1/2, hmmio.
// Reading only (what games use). The RIFF chunk search follows Fallout-NV-MacOS's recomp/host/mmio.c
// (https://github.com/thetheoryofR/Fallout-NV-MacOS, Copyright (c) 2026 thetheoryofR, MIT license: see d3dx9.c).
#include <fcntl.h>
#include <unistd.h>
#include "rt32.h"

#define MMIOM_READ 0
#define MMIOM_SEEK 2
#define MMIOM_OPEN 3
#define MMIOM_CLOSE 4
#define MMIO_ALLOCBUF 0x10000
#define MMIOERR_CANNOTOPEN 257
#define MMIOERR_CANNOTREAD 259
#define MMIOERR_CHUNKNOTFOUND 265
#define FCC(a, b, c_, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c_) << 16) | ((uint32_t)(d) << 24))

typedef struct { uint32_t info; int fd; int used; } Mmio;   // info: our guest MMIOINFO (also the HMMIO)
static Mmio files[256];
static pthread_mutex_t mmu = PTHREAD_MUTEX_INITIALIZER;
static Mmio *mm(uint32_t h) {
    for (int i = 0; i < 256; i++) if (files[i].used && files[i].info == h) return &files[i];
    return NULL;
}
// the I/O procedure, or the host file
static int32_t io(CPU *c, Mmio *m, uint32_t msg, uint32_t p1, uint32_t p2) {
    uint32_t proc = rd32(m->info + 8);
    if (proc) { uint32_t a[4] = {m->info, msg, p1, p2}; return (int32_t)guest_call(c, proc, 4, a); }
    if (msg == MMIOM_READ) {
        ssize_t r = read(m->fd, G2H(p1), p2);
        if (r > 0) wr32(m->info + 44, rd32(m->info + 44) + (uint32_t)r);
        return r < 0 ? -1 : (int32_t)r;
    }
    if (msg == MMIOM_SEEK) { off_t r = lseek(m->fd, (int32_t)p1, (int)p2); if (r >= 0) wr32(m->info + 44, (uint32_t)r); return r < 0 ? -1 : (int32_t)r; }
    return 0;
}
static uint32_t pos_of(uint32_t i) { return rd32(i + 40) + (rd32(i + 28) - rd32(i + 24)); }   // logical position
static void empty_at(uint32_t i, uint32_t pos) { wr32(i + 40, pos); wr32(i + 28, rd32(i + 24)); wr32(i + 32, rd32(i + 24)); }
static int seek_to(CPU *c, Mmio *m, uint32_t pos) {
    uint32_t i = m->info;
    if (rd32(i + 24) && pos >= rd32(i + 40) && pos <= rd32(i + 40) + (rd32(i + 32) - rd32(i + 24))) {   // inside the buffer
        wr32(i + 28, rd32(i + 24) + (pos - rd32(i + 40))); return 0;
    }
    if (rd32(i + 44) != pos && io(c, m, MMIOM_SEEK, pos, 0) < 0) return -1;
    empty_at(i, pos);
    return 0;
}
// refill the buffer from the logical position
static int32_t fill(CPU *c, Mmio *m) {
    uint32_t i = m->info, pos = pos_of(i), buf = rd32(i + 24), n = rd32(i + 20);
    if (rd32(i + 44) != pos && io(c, m, MMIOM_SEEK, pos, 0) < 0) return -1;
    int32_t r = io(c, m, MMIOM_READ, buf, n);
    if (r < 0) r = 0;
    wr32(i + 40, pos); wr32(i + 28, buf); wr32(i + 32, buf + (uint32_t)r);
    return r;
}
static int32_t mread(CPU *c, Mmio *m, uint32_t dst, uint32_t n) {
    uint32_t i = m->info, done = 0;
    if (!rd32(i + 24)) {   // unbuffered
        uint32_t pos = pos_of(i);
        if (rd32(i + 44) != pos && io(c, m, MMIOM_SEEK, pos, 0) < 0) return -1;
        int32_t r = io(c, m, MMIOM_READ, dst, n);
        if (r > 0) wr32(i + 40, pos + (uint32_t)r);
        return r;
    }
    while (done < n) {
        uint32_t next = rd32(i + 28), end = rd32(i + 32);
        if (next < end) {
            uint32_t k = end - next < n - done ? end - next : n - done;
            memcpy(G2H(dst + done), G2H(next), k); wr32(i + 28, next + k); done += k; continue;
        }
        if (fill(c, m) <= 0) break;
    }
    return (int32_t)done;
}

SHIM(winmm_mmioOpenA, 3) {   // (file name, MMIOINFO * (IOProc, buffer size), flags)
    uint32_t user = ARG(1), flags = ARG(2), info = gcalloc(1, 72);
    if (user) memcpy(G2H(info), G2H(user), 72);
    wr32(info, flags & ~MMIO_ALLOCBUF); wr32(info + 40, 0); wr32(info + 44, 0); wr32(info + 68, info);
    pthread_mutex_lock(&mmu);
    Mmio *m = NULL; for (int k = 0; k < 256 && !m; k++) if (!files[k].used) { m = &files[k]; m->used = 1; }
    pthread_mutex_unlock(&mmu);
    if (!m) { gfree(info); return 0; }
    m->info = info; m->fd = -1;
    int ok;
    if (rd32(info + 8)) ok = io(c, m, MMIOM_OPEN, ARG(0), 0) == 0;
    else { char p[1024]; rt_host_path(STR(0), p, sizeof p); m->fd = open(p, O_RDONLY); ok = m->fd >= 0; }
    { static int tr = -1; if (tr < 0) { const char *e = getenv("RT_DSOUND_TRACE"); tr = e && !strcmp(e, "all"); }
      if (tr || !ok) { static int n; if (n++ < 2000) rt_log("[mmio] open %s%s", ARG(0) ? (const char *)STR(0) : "(null)", ok ? "" : ": failed"); } }
    if (!ok) { if (user) wr16(user + 12, MMIOERR_CANNOTOPEN); m->used = 0; gfree(info); return 0; }
    if ((flags & MMIO_ALLOCBUF) || (user && rd32(user + 24))) {   // a buffer: the caller's, or allocated (default 8 KiB)
        uint32_t n = rd32(info + 20) ? rd32(info + 20) : 8192, buf = rd32(info + 24) ? rd32(info + 24) : gmalloc(n);
        if (!rd32(info + 24)) wr32(info + 60, 1);   // dwReserved1: we own the buffer
        wr32(info + 20, n); wr32(info + 24, buf); empty_at(info, 0);
    }
    return info;
}
SHIM(winmm_mmioClose, 2) {
    Mmio *m = mm(ARG(0)); if (!m) return MMIOERR_CANNOTREAD;
    if (rd32(m->info + 8)) io(c, m, MMIOM_CLOSE, ARG(1), 0); else if (m->fd >= 0) close(m->fd);
    if (rd32(m->info + 60)) gfree(rd32(m->info + 24));
    gfree(m->info); m->used = 0;
    return 0;
}
SHIM(winmm_mmioRead, 3) { Mmio *m = mm(ARG(0)); if (!m) return 0xFFFFFFFFu; return (uint32_t)mread(c, m, ARG(1), ARG(2)); }
// mmioDescend(h, MMCKINFO *ck {ckid, cksize, fccType, dwDataOffset, dwFlags}, const MMCKINFO *parent, flags)
SHIM(winmm_mmioDescend, 4) {
    Mmio *m = mm(ARG(0)); uint32_t ck = ARG(1), parent = ARG(2), flags = ARG(3);
    if (!m || !ck) return MMIOERR_CANNOTREAD;
    uint32_t want_id = rd32(ck), want_type = rd32(ck + 8), tmp = gmalloc(12);
    uint64_t limit = parent ? (uint64_t)rd32(parent + 12) + rd32(parent + 4) : (uint64_t)1 << 40;
    uint32_t r = MMIOERR_CHUNKNOTFOUND;
    for (;;) {
        uint32_t at = pos_of(m->info);
        if ((uint64_t)at + 8 > limit || mread(c, m, tmp, 8) != 8) break;
        uint32_t id = rd32(tmp), size = rd32(tmp + 4), type = 0, data = at + 8;
        int container = id == FCC('R', 'I', 'F', 'F') || id == FCC('L', 'I', 'S', 'T');
        if (container) { if (mread(c, m, tmp + 8, 4) != 4) break; type = rd32(tmp + 8); }
        int match = 1;
        if (flags & 0x10) match = id == want_id;                                     // MMIO_FINDCHUNK
        if (flags & 0x20) match = id == FCC('R', 'I', 'F', 'F') && type == want_type;   // MMIO_FINDRIFF
        if (flags & 0x40) match = id == FCC('L', 'I', 'S', 'T') && type == want_type;   // MMIO_FINDLIST
        if (match) {
            wr32(ck, id); wr32(ck + 4, size); wr32(ck + 8, type); wr32(ck + 12, data); wr32(ck + 16, 0);
            if (container) seek_to(c, m, data + 4);   // positioned after the form type
            r = 0; break;
        }
        if (seek_to(c, m, data + size + (size & 1)) < 0) break;   // skip it (chunks are word aligned)
    }
    gfree(tmp);
    return r;
}
SHIM(winmm_mmioAscend, 3) {   // to the end of the chunk (padded to a word)
    Mmio *m = mm(ARG(0)); uint32_t ck = ARG(1);
    if (!m || !ck) return MMIOERR_CANNOTREAD;
    uint32_t size = rd32(ck + 4);
    return seek_to(c, m, rd32(ck + 12) + size + (size & 1)) < 0 ? MMIOERR_CANNOTREAD : 0;
}
SHIM(winmm_mmioGetInfo, 3) {   // the caller reads straight from the buffer (pchNext .. pchEndRead)
    Mmio *m = mm(ARG(0)); if (!m || !ARG(1)) return MMIOERR_CANNOTREAD;
    memcpy(G2H(ARG(1)), G2H(m->info), 72);
    return 0;
}
SHIM(winmm_mmioAdvance, 3) {   // (h, MMIOINFO * from GetInfo, flags): the caller consumed up to pchNext; refill
    Mmio *m = mm(ARG(0)); uint32_t ui = ARG(1);
    if (!m || !ui) return MMIOERR_CANNOTREAD;
    wr32(m->info + 28, rd32(ui + 28));
    if (!rd32(m->info + 24)) return MMIOERR_CANNOTREAD;
    if (fill(c, m) < 0) return MMIOERR_CANNOTREAD;
    memcpy(G2H(ui), G2H(m->info), 72);
    return 0;
}

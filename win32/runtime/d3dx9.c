// d3dx9 (D3DX 9, e.g. d3dx9_38.dll for Fallout: New Vegas): the math helpers games import, row-major with row
// vectors (v * M) as D3DX defines them, and stand-ins for the rest that at least keep the guest stack right.
//
// The math is adapted from Fallout-NV-MacOS (recomp/host/d3dx9.c), https://github.com/thetheoryofR/Fallout-NV-MacOS:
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
//
// The import symbols carry the DLL name: D3DX(name, n) defines d3dx9_38_<name> (Fallout: New Vegas). The d3dx9_43
// shims other ports use are still in misc.c and stubs32.c; a version they need from here gets its own line in D3DX.
#include <math.h>
#include <string.h>
#include "rt32.h"

static float *M(uint32_t a) { return (float *)G2H(a); }

static void mul4(float *o, const float *a, const float *b) {
    float t[16];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            t[4 * i + j] = a[4 * i] * b[j] + a[4 * i + 1] * b[4 + j] + a[4 * i + 2] * b[8 + j] + a[4 * i + 3] * b[12 + j];
    memcpy(o, t, 64);
}
static void transpose(float *o, const float *a) {
    float t[16];
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) t[4 * i + j] = a[4 * j + i];
    memcpy(o, t, 64);
}
// D3DXMatrixInverse(out, determinant*, m): NULL (and out untouched) when m is singular
static uint32_t inverse(uint32_t out, uint32_t pdet, uint32_t in) {
    const float *m = M(in); double inv[16], det;
    inv[0] = m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
    inv[4] = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
    inv[8] = m[4]*m[9]*m[15] - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
    inv[12] = -m[4]*m[9]*m[14] + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];
    inv[1] = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
    inv[5] = m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
    inv[9] = -m[0]*m[9]*m[15] + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
    inv[13] = m[0]*m[9]*m[14] - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];
    inv[2] = m[1]*m[6]*m[15] - m[1]*m[7]*m[14] - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[7] - m[13]*m[3]*m[6];
    inv[6] = -m[0]*m[6]*m[15] + m[0]*m[7]*m[14] + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[7] + m[12]*m[3]*m[6];
    inv[10] = m[0]*m[5]*m[15] - m[0]*m[7]*m[13] - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[7] - m[12]*m[3]*m[5];
    inv[14] = -m[0]*m[5]*m[14] + m[0]*m[6]*m[13] + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[6] + m[12]*m[2]*m[5];
    inv[3] = -m[1]*m[6]*m[11] + m[1]*m[7]*m[10] + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[9]*m[2]*m[7] + m[9]*m[3]*m[6];
    inv[7] = m[0]*m[6]*m[11] - m[0]*m[7]*m[10] - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[8]*m[2]*m[7] - m[8]*m[3]*m[6];
    inv[11] = -m[0]*m[5]*m[11] + m[0]*m[7]*m[9] + m[4]*m[1]*m[11] - m[4]*m[3]*m[9] - m[8]*m[1]*m[7] + m[8]*m[3]*m[5];
    inv[15] = m[0]*m[5]*m[10] - m[0]*m[6]*m[9] - m[4]*m[1]*m[10] + m[4]*m[2]*m[9] + m[8]*m[1]*m[6] - m[8]*m[2]*m[5];
    det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (pdet) { float d = (float)det; memcpy(G2H(pdet), &d, 4); }
    if (det == 0) return 0;
    float *o = M(out);
    for (int i = 0; i < 16; i++) o[i] = (float)(inv[i] / det);
    return out;
}
static void rot(float *o, int axis, float a) {
    float s = sinf(a), k = cosf(a);
    memset(o, 0, 64); o[0] = o[5] = o[10] = o[15] = 1;
    if (axis == 0) { o[5] = k; o[6] = s; o[9] = -s; o[10] = k; }
    if (axis == 1) { o[0] = k; o[2] = -s; o[8] = s; o[10] = k; }
    if (axis == 2) { o[0] = k; o[1] = s; o[4] = -s; o[5] = k; }
}
// v * M for a vector of n components (n = 3: w is given)
static void vecmat(float *o, const float *v, const float *m, int n, float w) {
    float x = v[0], y = v[1], z = v[2], ww = n == 4 ? v[3] : w, r[4];
    for (int j = 0; j < 4; j++) r[j] = x * m[j] + y * m[4 + j] + z * m[8 + j] + ww * m[12 + j];
    memcpy(o, r, 16);
}

#define D3DX(name, n) SHIM(d3dx9_38_##name, n) { return name##_impl(c); }

static uint32_t D3DXMatrixMultiply_impl(CPU *c) { mul4(M(ARG(0)), M(ARG(1)), M(ARG(2))); return ARG(0); }
static uint32_t D3DXMatrixTranspose_impl(CPU *c) { transpose(M(ARG(0)), M(ARG(1))); return ARG(0); }
static uint32_t D3DXMatrixMultiplyTranspose_impl(CPU *c) { float t[16]; mul4(t, M(ARG(1)), M(ARG(2))); transpose(M(ARG(0)), t); return ARG(0); }
static uint32_t D3DXMatrixInverse_impl(CPU *c) { return inverse(ARG(0), ARG(1), ARG(2)); }
// (out, yaw, pitch, roll): roll about z, then pitch about x, then yaw about y
static uint32_t D3DXMatrixRotationYawPitchRoll_impl(CPU *c) {
    float z[16], x[16], y[16], t[16];
    rot(z, 2, ARGF(3)); rot(x, 0, ARGF(2)); rot(y, 1, ARGF(1));
    mul4(t, z, x); mul4(M(ARG(0)), t, y);
    return ARG(0);
}
static uint32_t D3DXVec3TransformCoord_impl(CPU *c) {
    float r[4]; vecmat(r, M(ARG(1)), M(ARG(2)), 3, 1);
    float *o = M(ARG(0)); o[0] = r[0] / r[3]; o[1] = r[1] / r[3]; o[2] = r[2] / r[3];
    return ARG(0);
}
static uint32_t D3DXVec3TransformNormal_impl(CPU *c) { float r[4]; vecmat(r, M(ARG(1)), M(ARG(2)), 3, 0); memcpy(M(ARG(0)), r, 12); return ARG(0); }
static uint32_t D3DXVec4Transform_impl(CPU *c) { float r[4]; vecmat(r, M(ARG(1)), M(ARG(2)), 4, 0); memcpy(M(ARG(0)), r, 16); return ARG(0); }
static uint32_t D3DXVec3Normalize_impl(CPU *c) {
    const float *v = M(ARG(1)); float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    float *o = M(ARG(0));
    if (l == 0) { o[0] = o[1] = o[2] = 0; } else { float x = v[0] / l, y = v[1] / l, z = v[2] / l; o[0] = x; o[1] = y; o[2] = z; }
    return ARG(0);
}
// planes transform as row vectors by the matrix the caller passes (the inverse transpose of the point transform)
static uint32_t D3DXPlaneTransform_impl(CPU *c) { float r[4]; vecmat(r, M(ARG(1)), M(ARG(2)), 4, 0); memcpy(M(ARG(0)), r, 16); return ARG(0); }
static uint32_t D3DXPlaneNormalize_impl(CPU *c) {
    const float *p = M(ARG(1)); float l = sqrtf(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
    float q[4] = {p[0], p[1], p[2], p[3]}, *o = M(ARG(0));
    for (int i = 0; i < 4; i++) o[i] = l ? q[i] / l : 0;
    return ARG(0);
}
D3DX(D3DXMatrixMultiply, 3) D3DX(D3DXMatrixTranspose, 2) D3DX(D3DXMatrixMultiplyTranspose, 3) D3DX(D3DXMatrixInverse, 3)
D3DX(D3DXMatrixRotationYawPitchRoll, 4) D3DX(D3DXVec3TransformCoord, 3) D3DX(D3DXVec3TransformNormal, 3)
D3DX(D3DXVec4Transform, 3) D3DX(D3DXVec3Normalize, 2) D3DX(D3DXPlaneTransform, 3) D3DX(D3DXPlaneNormalize, 2)

// shader profiles: the highest the Metal renderer translates (sm3msl: SM 1-3)
static uint32_t str_vs, str_ps;
static uint32_t gstr(const char *s) { uint32_t n = (uint32_t)strlen(s) + 1, p = gmalloc(n); memcpy(G2H(p), s, n); return p; }
static uint32_t D3DXGetVertexShaderProfile_impl(CPU *c) { (void)c; if (!str_vs) str_vs = gstr("vs_3_0"); return str_vs; }
static uint32_t D3DXGetPixelShaderProfile_impl(CPU *c) { (void)c; if (!str_ps) str_ps = gstr("ps_3_0"); return str_ps; }
D3DX(D3DXGetVertexShaderProfile, 1) D3DX(D3DXGetPixelShaderProfile, 1)

// Not done yet: fail cleanly, with the right number of argument bytes popped and the out pointers cleared (a call
// left to the missing-import stub pops nothing and corrupts the caller's saved registers). out = argument index of
// the interface out pointer (-1: none), err = of the error buffer out pointer
#define E_FAIL_ 0x80004005u
static uint32_t not_yet(CPU *c, const char *what, int out, int err) {
    static int logged[64]; unsigned h = 0; for (const char *s = what; *s; s++) h = h * 31 + (unsigned char)*s;
    if (!logged[h % 64]++) rt_log("[d3dx] %s: not implemented yet (E_FAIL)", what);
    if (out >= 0 && ARG(out)) wrs32(ARG(out), 0);
    if (err >= 0 && ARG(err)) wrs32(ARG(err), 0);
    return E_FAIL_;
}
static uint32_t D3DXCompileShader_impl(CPU *c) { return not_yet(c, "D3DXCompileShader", 7, 8); }
static uint32_t D3DXCompileShaderFromFileA_impl(CPU *c) { return not_yet(c, "D3DXCompileShaderFromFileA", 6, 7); }
static uint32_t D3DXAssembleShader_impl(CPU *c) { return not_yet(c, "D3DXAssembleShader", 5, 6); }
static uint32_t D3DXAssembleShaderFromFileA_impl(CPU *c) { return not_yet(c, "D3DXAssembleShaderFromFileA", 4, 5); }
static uint32_t D3DXGetShaderConstantTable_impl(CPU *c) { return not_yet(c, "D3DXGetShaderConstantTable", 1, -1); }
static uint32_t D3DXCreateBuffer_impl(CPU *c) { return not_yet(c, "D3DXCreateBuffer", 1, -1); }
// ---- DDS textures from memory (Fallout: New Vegas loads every texture this way) ----
// The texture is created through the game's own device (its guest vtable), so the Metal renderer and the bridge see
// an ordinary CreateTexture + LockRect/UnlockRect per level; the DDS parsing follows Fallout-NV-MacOS (see the top).
typedef struct { uint32_t w, h, depth, mips, fmt, cube, volume, data_off; } DDSInfo;
#define FCC(a, b, c_, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c_) << 16) | ((uint32_t)(d) << 24))
#define D3DXERR_INVALIDDATA 0x88760B59u
static int dds_parse(uint32_t p, uint32_t n, DDSInfo *o) {
    if (n < 128 || rd32(p) != FCC('D', 'D', 'S', ' ')) return 0;
    uint32_t h = p + 4;
    o->h = rd32(h + 8); o->w = rd32(h + 12); o->depth = rd32(h + 20); o->mips = rd32(h + 24) ? rd32(h + 24) : 1;
    uint32_t pf = h + 72, pff = rd32(pf + 4), fourcc = rd32(pf + 8), bits = rd32(pf + 12);
    uint32_t rm = rd32(pf + 16), gm = rd32(pf + 20), am = rd32(pf + 28);
    uint32_t caps2 = rd32(h + 108);
    o->cube = (caps2 & 0x200) != 0; o->volume = (caps2 & 0x200000) != 0 && o->depth > 1;
    o->data_off = 128;
    if (pff & 4) o->fmt = fourcc;                                    // DDPF_FOURCC: DXTn, ATIn or a D3DFORMAT number
    else if (bits == 32) o->fmt = rm == 0xFF0000 ? (am ? 21 : 22) : (am ? 32 : 33);   // A8R8G8B8 X8R8G8B8 A8B8G8R8 X8B8G8R8
    else if (bits == 24) o->fmt = 20;                                // R8G8B8
    else if (bits == 16) o->fmt = (pff & 0x20000) ? 51 : gm == 0x7E0 ? 23 : am == 0x8000 ? 25 : am == 0xF000 ? 26 : 24;
    else if (bits == 8) o->fmt = (pff & 0x20000) ? 50 : 28;           // L8, A8
    else return 0;
    if (o->fmt == FCC('D', 'X', '1', '0')) return 0;                 // DX10 header: not in D3D9 games
    return 1;
}
// one row of blocks (compressed) or pixels: bytes per row and rows per level
static int level_layout(uint32_t fmt, uint32_t w, uint32_t h, uint32_t *rowbytes, uint32_t *rows) {
    if (!w) w = 1; if (!h) h = 1;
    int block = fmt == FCC('D', 'X', 'T', '1') ? 8 : (fmt == FCC('D', 'X', 'T', '2') || fmt == FCC('D', 'X', 'T', '3') ||
                fmt == FCC('D', 'X', 'T', '4') || fmt == FCC('D', 'X', 'T', '5') || fmt == FCC('A', 'T', 'I', '2')) ? 16 :
                fmt == FCC('A', 'T', 'I', '1') ? 8 : 0;
    if (block) { *rowbytes = ((w + 3) / 4) * (uint32_t)block; *rows = (h + 3) / 4; return 1; }
    uint32_t bpp = (fmt == 21 || fmt == 22 || fmt == 32 || fmt == 33) ? 4 : fmt == 20 ? 3 :
                   (fmt == 23 || fmt == 24 || fmt == 25 || fmt == 26 || fmt == 51) ? 2 : (fmt == 50 || fmt == 28) ? 1 : 0;
    if (!bpp) return 0;
    *rowbytes = w * bpp; *rows = h; return 1;
}
static uint32_t vcall(CPU *c, uint32_t obj, int slot, int n, uint32_t *args) {
    args[0] = obj; return guest_call(c, rd32(rd32(obj) + 4u * (uint32_t)slot), n, args);
}
// copy one level (rows of rowbytes, nrows each slice) from the DDS data into locked memory with its pitch
static uint32_t copy_level(uint32_t dst, uint32_t pitch, uint32_t slice_pitch, uint32_t src, uint32_t end,
                           uint32_t rowbytes, uint32_t nrows, uint32_t slices) {
    for (uint32_t z = 0; z < slices; z++)
        for (uint32_t r = 0; r < nrows; r++) {
            uint32_t take = src + rowbytes <= end ? rowbytes : src < end ? end - src : 0;
            if (take) memcpy(G2H(dst + z * slice_pitch + r * pitch), G2H(src), take);
            src += rowbytes;
        }
    return src;
}
// R8G8B8 rows (B, G, R bytes) into X8R8G8B8 (B, G, R, 0xFF)
static uint32_t copy_level_rgb24(uint32_t dst, uint32_t pitch, uint32_t slice_pitch, uint32_t src, uint32_t end,
                                 uint32_t w, uint32_t nrows, uint32_t slices) {
    for (uint32_t z = 0; z < slices; z++)
        for (uint32_t r = 0; r < nrows; r++) {
            uint8_t *o = G2H(dst + z * slice_pitch + r * pitch);
            for (uint32_t x = 0; x < w; x++, src += 3) {
                if (src + 3 > end) { o[4 * x] = o[4 * x + 1] = o[4 * x + 2] = 0; o[4 * x + 3] = 0xFF; continue; }
                const uint8_t *i = G2H(src); o[4 * x] = i[0]; o[4 * x + 1] = i[1]; o[4 * x + 2] = i[2]; o[4 * x + 3] = 0xFF;
            }
        }
    return src;
}
// kind: 0 texture, 1 cube texture, 2 volume texture; returns HRESULT, *out = the texture
static uint32_t dds_load(CPU *c, uint32_t dev, uint32_t src, uint32_t n, int kind, uint32_t out) {
    DDSInfo d;
    if (out) wr32(out, 0);
    if (!dds_parse(src, n, &d)) { rt_log("[d3dx] texture data that isn't a DDS this loader reads (%u bytes)", n); return D3DXERR_INVALIDDATA; }
    if (kind == 1 && !d.cube) kind = 0;
    if (kind == 2 && !d.volume) kind = 0;
    if (kind == 0 && d.cube) kind = 1;   // a cube map asked for as a plain texture: load it as the cube it is
    uint32_t rowbytes, nrows;
    if (!level_layout(d.fmt, d.w, d.h, &rowbytes, &nrows)) { rt_log("[d3dx] DDS format 0x%x: not supported", d.fmt); return D3DXERR_INVALIDDATA; }
    // R8G8B8 (24-bit) is a format GPUs don't offer: D3DX loads it as X8R8G8B8, and so does this
    uint32_t cfmt = d.fmt == 20 ? 22 : d.fmt;
    uint32_t pp = gmalloc(16), lr = gmalloc(16), a[12], hr, tex;
    wr32(pp, 0);
    if (kind == 1) { a[1] = d.w; a[2] = d.mips; a[3] = 0; a[4] = cfmt; a[5] = 1; a[6] = pp; a[7] = 0; hr = vcall(c, dev, 25, 8, a); }
    else if (kind == 2) { a[1] = d.w; a[2] = d.h; a[3] = d.depth; a[4] = d.mips; a[5] = 0; a[6] = cfmt; a[7] = 1; a[8] = pp; a[9] = 0; hr = vcall(c, dev, 24, 10, a); }
    else { a[1] = d.w; a[2] = d.h; a[3] = d.mips; a[4] = 0; a[5] = cfmt; a[6] = 1; a[7] = pp; a[8] = 0; hr = vcall(c, dev, 23, 9, a); }   // D3DPOOL_MANAGED
    tex = rd32(pp);
    if (hr || !tex) { gfree(pp); gfree(lr); rt_log("[d3dx] CreateTexture %ux%u fmt 0x%x: 0x%x", d.w, d.h, d.fmt, hr); return hr ? hr : 0x8876086Cu; }
    uint32_t p = src + d.data_off, end = src + n, faces = kind == 1 ? 6 : 1;
    for (uint32_t f = 0; f < faces; f++)
        for (uint32_t l = 0; l < d.mips; l++) {
            uint32_t w = d.w >> l, h = d.h >> l, dep = kind == 2 ? (d.depth >> l ? d.depth >> l : 1) : 1;
            level_layout(d.fmt, w ? w : 1, h ? h : 1, &rowbytes, &nrows);
            uint32_t r;
            if (kind == 1) { a[1] = f; a[2] = l; a[3] = lr; a[4] = 0; a[5] = 0; r = vcall(c, tex, 19, 6, a); }   // LockRect(face, level, ...)
            else if (kind == 2) { a[1] = l; a[2] = lr; a[3] = 0; a[4] = 0; r = vcall(c, tex, 19, 5, a); }       // LockBox
            else { a[1] = l; a[2] = lr; a[3] = 0; a[4] = 0; r = vcall(c, tex, 19, 5, a); }
            if (r) { p += rowbytes * nrows * dep; continue; }
            uint32_t pitch = rd32(lr), bits = kind == 2 ? rd32(lr + 8) : rd32(lr + 4), slice = kind == 2 ? rd32(lr + 4) : 0;
            if (cfmt != d.fmt) p = copy_level_rgb24(bits, pitch, slice, p, end, w ? w : 1, nrows, dep);
            else p = copy_level(bits, pitch, slice, p, end, rowbytes, nrows, dep);
            if (kind == 1) { a[1] = f; a[2] = l; vcall(c, tex, 20, 3, a); } else { a[1] = l; vcall(c, tex, 20, 2, a); }
        }
    gfree(pp); gfree(lr);
    if (out) wr32(out, tex);
    return 0;
}
static uint32_t D3DXGetImageInfoFromFileInMemory_impl(CPU *c) {   // (data, size, D3DXIMAGE_INFO *)
    DDSInfo d; uint32_t info = ARG(2);
    if (!dds_parse(ARG(0), ARG(1), &d)) return D3DXERR_INVALIDDATA;
    if (info) {
        wr32(info, d.w); wr32(info + 4, d.h); wr32(info + 8, d.depth ? d.depth : 1); wr32(info + 12, d.mips); wr32(info + 16, d.fmt);
        wr32(info + 20, d.cube ? 5 : d.volume ? 4 : 3); wr32(info + 24, 4);   // D3DRTYPE_*, D3DXIFF_DDS
    }
    return 0;
}
static uint32_t D3DXCreateTextureFromFileInMemory_impl(CPU *c) { return dds_load(c, ARG(0), ARG(1), ARG(2), 0, ARG(3)); }
static uint32_t D3DXCreateCubeTextureFromFileInMemory_impl(CPU *c) { return dds_load(c, ARG(0), ARG(1), ARG(2), 1, ARG(3)); }
static uint32_t D3DXCreateVolumeTextureFromFileInMemory_impl(CPU *c) { return dds_load(c, ARG(0), ARG(1), ARG(2), 2, ARG(3)); }
static uint32_t D3DXLoadSurfaceFromSurface_impl(CPU *c) { return not_yet(c, "D3DXLoadSurfaceFromSurface", -1, -1); }
static uint32_t D3DXSaveTextureToFileA_impl(CPU *c) { return not_yet(c, "D3DXSaveTextureToFileA", -1, -1); }
D3DX(D3DXCompileShader, 10) D3DX(D3DXCompileShaderFromFileA, 9) D3DX(D3DXAssembleShader, 7) D3DX(D3DXAssembleShaderFromFileA, 6)
D3DX(D3DXGetShaderConstantTable, 2) D3DX(D3DXCreateBuffer, 2) D3DX(D3DXGetImageInfoFromFileInMemory, 3)
D3DX(D3DXCreateTextureFromFileInMemory, 4) D3DX(D3DXCreateCubeTextureFromFileInMemory, 4)
D3DX(D3DXCreateVolumeTextureFromFileInMemory, 4) D3DX(D3DXLoadSurfaceFromSurface, 8) D3DX(D3DXSaveTextureToFileA, 4)

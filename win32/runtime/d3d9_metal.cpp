// Direct3D 9 on Metal: a host implementation of the d3d9.h interfaces (the ones d3d9_bridge.cpp forwards the guest's
// calls to) drawing through mtl_render, without DXVK, Vulkan or KosmicKrisp. Selected at run time with RT_D3D9=metal
// (the game must call mtlr_init() before rt_init(): see d3d9_metal_preinit).
//
// What it covers is what a D3D9 shader-model-3 engine uses (written against Unreal Engine 3's calls): textures, cube
// maps, render targets and depth textures, vertex/index buffers, declarations, SM1-3 shaders (sm3msl), instancing,
// UP draws, render and sampler state, occlusion queries (GPU sample counts, never stalling) and event queries. No
// fixed-function pipeline, volume textures, state blocks or readbacks yet: those log once when called. Multisampling
// (2x/4x) and StretchRect copies and resolves are supported.
//
// Memory: vertex and index buffers live in guest memory (mtl_render binds the whole guest window as one MTLBuffer),
// so a lock is a pointer into the buffer itself and draws read it with no copy. Locks follow D3D9: DISCARD renames
// the buffer when the GPU may still read it, NOOVERWRITE never waits, anything else waits for the GPU's last use.
//
// Claude Fable - 2026-11-28
#include <windows.h>
#include <d3d9.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <mutex>
#include <unordered_map>
#include <atomic>
#include <algorithm>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <unordered_map>
extern "C" {
#include "rt32.h"
#include "mtl_render.h"
int rt_cocoa_set_fullscreen(uint32_t hwnd, int on);
void rt_window_size(uint32_t hwnd, int *w, int *h);
void rt_cocoa_screen_size(int *w, int *h);
void rt_cocoa_screen_pixels(int *w, int *h);
int rt_cocoa_refresh_hz(void);
}

static HRESULT d3dm_unimpl(const char *what) {
    static std::mutex mu; static std::vector<const char *> seen;
    std::lock_guard<std::mutex> l(mu);
    for (const char *s : seen) if (s == what) return D3DERR_INVALIDCALL;
    seen.push_back(what);
    rt_log("[d3dm] unimplemented: %s", what);
    return D3DERR_INVALIDCALL;
}
#include "d3d9_mtl_stubs.h"

namespace {

static int trace_on() { static int v = -1; if (v < 0) v = getenv("RT_D3DM_TRACE") != nullptr; return v; }

// ---------------- reference counting ----------------
template <class Base> struct Obj : Base {
    std::atomic<ULONG> refs{1};
    virtual ~Obj() {}
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = --refs; if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (riid == __uuidof(IUnknown) || matches(riid)) { *out = this; AddRef(); return S_OK; }
        return E_NOINTERFACE;
    }
    virtual bool matches(REFIID) { return false; }
};

struct Device;

// ---------------- formats ----------------
struct Fmt { uint32_t mtl; uint8_t swizzle; uint8_t depth; uint8_t compare; uint8_t block; uint8_t bytes; };   // bytes: per texel or per 4x4 block
static const uint32_t FCC_INTZ = MAKEFOURCC('I', 'N', 'T', 'Z'), FCC_NULL = MAKEFOURCC('N', 'U', 'L', 'L'),
                      FCC_ATI1 = MAKEFOURCC('A', 'T', 'I', '1'), FCC_ATI2 = MAKEFOURCC('A', 'T', 'I', '2'),
                      FCC_DF24 = MAKEFOURCC('D', 'F', '2', '4'), FCC_DF16 = MAKEFOURCC('D', 'F', '1', '6');
// RT_D3DM_PCF=1: sampling a fixed-point depth texture compares (NVIDIA-style hardware PCF). Off: the adapter reports
// AMD (as DXVK did), whose engines don't expect it.
static int pcf() { static int v = -1; if (v < 0) v = getenv("RT_D3DM_PCF") != nullptr; return v; }
// 0 mtl: not supported
static Fmt fmt_of(D3DFORMAT f) {
    switch ((uint32_t)f) {
    case D3DFMT_A8R8G8B8: return {MTLR_PF_BGRA8, MTLR_SWZ_RGBA, 0, 0, 1, 4};
    case D3DFMT_X8R8G8B8: return {MTLR_PF_BGRA8, MTLR_SWZ_RGB1, 0, 0, 1, 4};
    case D3DFMT_A8B8G8R8: return {MTLR_PF_RGBA8, MTLR_SWZ_RGBA, 0, 0, 1, 4};
    case D3DFMT_X8B8G8R8: return {MTLR_PF_RGBA8, MTLR_SWZ_RGB1, 0, 0, 1, 4};
    case D3DFMT_R5G6B5: return {MTLR_PF_B5G6R5, MTLR_SWZ_RGBA, 0, 0, 1, 2};
    case D3DFMT_A2B10G10R10: return {MTLR_PF_RGB10A2, MTLR_SWZ_RGBA, 0, 0, 1, 4};
    case D3DFMT_A8: return {MTLR_PF_A8, MTLR_SWZ_RGBA, 0, 0, 1, 1};
    case D3DFMT_L8: return {MTLR_PF_R8, MTLR_SWZ_RRR1, 0, 0, 1, 1};
    case D3DFMT_A8L8: return {MTLR_PF_RG8, MTLR_SWZ_RRRG, 0, 0, 1, 2};
    case D3DFMT_L16: return {MTLR_PF_R16, MTLR_SWZ_RRR1, 0, 0, 1, 2};
    case D3DFMT_V8U8: return {32 /* MTLPixelFormatRG8Snorm */, MTLR_SWZ_RGBA, 0, 0, 1, 2};
    case D3DFMT_Q8W8V8U8: return {72 /* MTLPixelFormatRGBA8Snorm */, MTLR_SWZ_RGBA, 0, 0, 1, 4};
    case D3DFMT_V16U16: return {62 /* MTLPixelFormatRG16Snorm */, MTLR_SWZ_RGBA, 0, 0, 1, 4};
    case D3DFMT_G16R16: return {MTLR_PF_RG16, MTLR_SWZ_RGBA, 0, 0, 1, 4};
    case D3DFMT_A16B16G16R16: return {MTLR_PF_RGBA16, MTLR_SWZ_RGBA, 0, 0, 1, 8};
    case D3DFMT_R16F: return {MTLR_PF_R16F, MTLR_SWZ_RGBA, 0, 0, 1, 2};
    case D3DFMT_G16R16F: return {MTLR_PF_RG16F, MTLR_SWZ_RGBA, 0, 0, 1, 4};
    case D3DFMT_A16B16G16R16F: return {MTLR_PF_RGBA16F, MTLR_SWZ_RGBA, 0, 0, 1, 8};
    case D3DFMT_R32F: return {MTLR_PF_R32F, MTLR_SWZ_RGBA, 0, 0, 1, 4};
    case D3DFMT_G32R32F: return {MTLR_PF_RG32F, MTLR_SWZ_RGBA, 0, 0, 1, 8};
    case D3DFMT_A32B32G32R32F: return {MTLR_PF_RGBA32F, MTLR_SWZ_RGBA, 0, 0, 1, 16};
    case D3DFMT_DXT1: return {MTLR_PF_BC1, MTLR_SWZ_RGBA, 0, 0, 4, 8};
    case D3DFMT_DXT2: case D3DFMT_DXT3: return {MTLR_PF_BC2, MTLR_SWZ_RGBA, 0, 0, 4, 16};
    case D3DFMT_DXT4: case D3DFMT_DXT5: return {MTLR_PF_BC3, MTLR_SWZ_RGBA, 0, 0, 4, 16};
    case FCC_ATI1: return {MTLR_PF_BC4, MTLR_SWZ_RRR1, 0, 0, 4, 8};
    case FCC_ATI2: return {MTLR_PF_BC5, MTLR_SWZ_RGBA, 0, 0, 4, 16};
    // depth: 32-bit float + stencil for all; the fixed-point ones compare when sampled (NVIDIA-style hardware PCF),
    // INTZ returns the depth value
    case D3DFMT_D24S8: case D3DFMT_D24X8: case D3DFMT_D16: case D3DFMT_D24FS8: case D3DFMT_D32: case D3DFMT_D16_LOCKABLE:
    case D3DFMT_D32F_LOCKABLE: case D3DFMT_D24X4S4: case D3DFMT_D15S1:
        return {MTLR_PF_D32F_S8, MTLR_SWZ_RGBA, 1, (uint8_t)pcf(), 1, 4};
    case FCC_INTZ: return {MTLR_PF_D32F_S8, MTLR_SWZ_RGBA, 1, 0, 1, 4};
    default: return {0, 0, 0, 0, 1, 4};
    }
}
static const char *fmt_name(D3DFORMAT f, char buf[8]) {
    uint32_t v = (uint32_t)f;
    if (v > 0xFFFF) { buf[0] = (char)v; buf[1] = (char)(v >> 8); buf[2] = (char)(v >> 16); buf[3] = (char)(v >> 24); buf[4] = 0; }
    else snprintf(buf, 8, "%u", v);
    return buf;
}

// ---------------- resources ----------------
struct Texture;
struct Surface : Obj<DefSurface9> {
    Device *dev; IUnknown *container = nullptr;   // a texture's level (not owned: the texture owns its surfaces)
    Texture *owner = nullptr;                     // the 2D or cube texture whose level this is (locks go to it)
    MtlTex tex = 0; D3DFORMAT format; uint32_t w, h, level = 0, face = 0, usage = 0, samples = 1; bool null_rt = false;
    bool owns = false;                            // standalone (depth surface, back buffer wrapper): destroys tex
    bool scaled = false; uint32_t pw = 0, ph = 0;  // render scale: the GPU texture is pw x ph (w x h is what the game sees)
    // render scale: this depth surface at another scale or size (owned; Device::depth_for_targets). Two: a frame can
    // alternate between two targets that each need one (the scaled scene, the full-size back buffer)
    Surface *twins[2] = {nullptr, nullptr};
    bool matches(REFIID r) override { return r == __uuidof(IDirect3DSurface9) || r == __uuidof(IDirect3DResource9); }
    ULONG STDMETHODCALLTYPE AddRef() override { return container ? container->AddRef() : Obj::AddRef(); }
    ULONG STDMETHODCALLTYPE Release() override { return container ? container->Release() : Obj::Release(); }
    ~Surface() override { if (owns && tex) mtlr_tex_destroy(tex); for (Surface *t : twins) if (t) t->Release(); }
    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_SURFACE; }
    HRESULT STDMETHODCALLTYPE GetDesc(D3DSURFACE_DESC *d) override {
        if (!d) return D3DERR_INVALIDCALL;
        memset(d, 0, sizeof *d);
        d->Format = format; d->Type = D3DRTYPE_SURFACE; d->Usage = usage; d->Pool = D3DPOOL_DEFAULT;
        d->Width = w; d->Height = h;
        d->MultiSampleType = samples > 1 ? (D3DMULTISAMPLE_TYPE)samples : D3DMULTISAMPLE_NONE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetContainer(REFIID riid, void **out) override {
        if (!container) return D3DERR_INVALIDCALL;
        return container->QueryInterface(riid, out);
    }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **out) override;
    // a texture level's surface locks that level (Fallout: New Vegas writes its text through GetSurfaceLevel + LockRect)
    HRESULT STDMETHODCALLTYPE LockRect(D3DLOCKED_RECT *lr, const RECT *r, DWORD flags) override;
    HRESULT STDMETHODCALLTYPE UnlockRect() override;
};

// a lock of a 2D level: memory in the guest window (the bridge then hands it to the game without staging)
struct Lock2D { uint32_t guest = 0; uint32_t key = 0; int x, y, w, h; uint32_t pitch; bool readonly; };

struct Texture : Obj<DefTexture9> {
    Device *dev; MtlTex tex = 0; D3DFORMAT format; Fmt f; uint32_t w, h, levels, usage; bool cube = false; bool managed = false;
    bool scaled = false; uint32_t pw = 0, ph = 0;  // render scale (Device::scaled_size): level 0's GPU size
    std::vector<Surface *> surfaces;              // level (+ face * levels), made on first use
    std::vector<Lock2D> locks;
    std::vector<uint8_t> written;                 // per level (+ face * levels): has contents a lock must read back
    std::vector<std::vector<uint8_t>> shadow;     // CPU copies of small levels written through locks (no GPU readback)
    bool matches(REFIID r) override { return r == __uuidof(IDirect3DTexture9) || r == __uuidof(IDirect3DBaseTexture9) || r == __uuidof(IDirect3DResource9); }
    ~Texture() override {
        for (Surface *s : surfaces) if (s) { s->container = nullptr; delete s; }
        for (auto &l : locks) gfree(l.guest);
        if (tex) mtlr_tex_destroy(tex);
    }
    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_TEXTURE; }
    DWORD STDMETHODCALLTYPE GetLevelCount() override { return levels; }
    DWORD STDMETHODCALLTYPE SetLOD(DWORD) override { return 0; }
    DWORD STDMETHODCALLTYPE GetLOD() override { return 0; }
    HRESULT STDMETHODCALLTYPE SetAutoGenFilterType(D3DTEXTUREFILTERTYPE) override { return S_OK; }
    D3DTEXTUREFILTERTYPE STDMETHODCALLTYPE GetAutoGenFilterType() override { return D3DTEXF_LINEAR; }
    void STDMETHODCALLTYPE GenerateMipSubLevels() override {}
    void STDMETHODCALLTYPE PreLoad() override {}
    DWORD STDMETHODCALLTYPE SetPriority(DWORD) override { return 0; }
    DWORD STDMETHODCALLTYPE GetPriority() override { return 0; }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **out) override;
    HRESULT STDMETHODCALLTYPE AddDirtyRect(const RECT *) override { return S_OK; }
    uint32_t lw(uint32_t l) const { return std::max(1u, w >> l); }
    uint32_t lh(uint32_t l) const { return std::max(1u, h >> l); }
    HRESULT STDMETHODCALLTYPE GetLevelDesc(UINT l, D3DSURFACE_DESC *d) override {
        if (l >= levels || !d) return D3DERR_INVALIDCALL;
        memset(d, 0, sizeof *d);
        d->Format = format; d->Type = D3DRTYPE_SURFACE; d->Usage = usage; d->Pool = (usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) ? D3DPOOL_DEFAULT : D3DPOOL_MANAGED;
        d->Width = lw(l); d->Height = lh(l);
        return S_OK;
    }
    Surface *surface(uint32_t face, uint32_t l);
    HRESULT STDMETHODCALLTYPE GetSurfaceLevel(UINT l, IDirect3DSurface9 **out) override {
        if (l >= levels || !out) return D3DERR_INVALIDCALL;
        Surface *s = surface(0, l); s->AddRef(); *out = s; return S_OK;
    }
    HRESULT lock(uint32_t face, uint32_t l, D3DLOCKED_RECT *lr, const RECT *r, DWORD flags);
    HRESULT unlock(uint32_t face, uint32_t l);
    HRESULT STDMETHODCALLTYPE LockRect(UINT l, D3DLOCKED_RECT *lr, const RECT *r, DWORD flags) override { return lock(0, l, lr, r, flags); }
    HRESULT STDMETHODCALLTYPE UnlockRect(UINT l) override { return unlock(0, l); }
};
// cube maps share Texture's implementation through a thin facade (the interfaces differ only in face arguments)
struct CubeTexture : Obj<DefCubeTexture9> {
    Texture *t;
    bool matches(REFIID r) override { return r == __uuidof(IDirect3DCubeTexture9) || r == __uuidof(IDirect3DBaseTexture9) || r == __uuidof(IDirect3DResource9); }
    ~CubeTexture() override { t->Release(); }
    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_CUBETEXTURE; }
    DWORD STDMETHODCALLTYPE GetLevelCount() override { return t->levels; }
    DWORD STDMETHODCALLTYPE SetLOD(DWORD) override { return 0; }
    DWORD STDMETHODCALLTYPE GetLOD() override { return 0; }
    HRESULT STDMETHODCALLTYPE SetAutoGenFilterType(D3DTEXTUREFILTERTYPE) override { return S_OK; }
    D3DTEXTUREFILTERTYPE STDMETHODCALLTYPE GetAutoGenFilterType() override { return D3DTEXF_LINEAR; }
    void STDMETHODCALLTYPE GenerateMipSubLevels() override {}
    void STDMETHODCALLTYPE PreLoad() override {}
    DWORD STDMETHODCALLTYPE SetPriority(DWORD) override { return 0; }
    DWORD STDMETHODCALLTYPE GetPriority() override { return 0; }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **out) override { return t->GetDevice(out); }
    HRESULT STDMETHODCALLTYPE GetLevelDesc(UINT l, D3DSURFACE_DESC *d) override { return t->GetLevelDesc(l, d); }
    HRESULT STDMETHODCALLTYPE GetCubeMapSurface(D3DCUBEMAP_FACES face, UINT l, IDirect3DSurface9 **out) override {
        if (l >= t->levels || (uint32_t)face > 5 || !out) return D3DERR_INVALIDCALL;
        Surface *s = t->surface((uint32_t)face, l); s->container = this; s->AddRef(); *out = s; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE LockRect(D3DCUBEMAP_FACES face, UINT l, D3DLOCKED_RECT *lr, const RECT *r, DWORD flags) override { return t->lock((uint32_t)face, l, lr, r, flags); }
    HRESULT STDMETHODCALLTYPE UnlockRect(D3DCUBEMAP_FACES face, UINT l) override { return t->unlock((uint32_t)face, l); }
    HRESULT STDMETHODCALLTYPE AddDirtyRect(D3DCUBEMAP_FACES, const RECT *) override { return S_OK; }
};

// guest memory blocks whose GPU use must end before reuse (renamed buffers, retired storage)
struct Retired { uint32_t addr, size; uint64_t seq; };
static std::mutex g_pool_mu;
static std::vector<Retired> g_pool;   // free once seq is done
static uint32_t pool_get(uint32_t size) {
    std::lock_guard<std::mutex> l(g_pool_mu);
    for (size_t i = 0; i < g_pool.size(); i++)
        if (g_pool[i].size == size && mtlr_fence_done(g_pool[i].seq)) { uint32_t a = g_pool[i].addr; g_pool.erase(g_pool.begin() + (long)i); return a; }
    return 0;
}
static void pool_put(uint32_t addr, uint32_t size, uint64_t seq) {
    std::lock_guard<std::mutex> l(g_pool_mu);
    g_pool.push_back({addr, size, seq});
    if (g_pool.size() > 4096) {   // keep the pool bounded: free the oldest finished blocks
        for (size_t i = 0; i < g_pool.size() && g_pool.size() > 2048;)
            if (mtlr_fence_done(g_pool[i].seq)) { gfree(g_pool[i].addr); g_pool.erase(g_pool.begin() + (long)i); } else i++;
    }
}

template <class Base, D3DRESOURCETYPE RT> struct Buffer : Obj<Base> {
    Device *dev; uint32_t size, usage; D3DFORMAT ifmt = D3DFMT_UNKNOWN; DWORD fvf = 0; D3DPOOL pool;
    uint32_t addr = 0; uint64_t last_seq = 0;
    ~Buffer() override { if (addr) pool_put(addr, alloc_size(), last_seq); }
    uint32_t alloc_size() const { return (size + 255) & ~255u; }
    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return RT; }
    void STDMETHODCALLTYPE PreLoad() override {}
    DWORD STDMETHODCALLTYPE SetPriority(DWORD) override { return 0; }
    DWORD STDMETHODCALLTYPE GetPriority() override { return 0; }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **out) override;
    HRESULT STDMETHODCALLTYPE Lock(UINT off, UINT n, void **pp, DWORD flags) override {
        if (!pp) return D3DERR_INVALIDCALL;
        if (off > size) off = size;
        // The GPU only reads these buffers, so a read-only lock never waits. A write while the GPU may still read the
        // old contents gets new storage (DISCARD: empty; otherwise a copy of the current contents, for buffers up to
        // 4 MiB) instead of waiting for the GPU, which stalled the render thread online. Claude Opus - 2026-11-28
        if (!(flags & (D3DLOCK_NOOVERWRITE | D3DLOCK_READONLY)) && last_seq && !mtlr_fence_done(last_seq)) {
            bool keep = !(flags & D3DLOCK_DISCARD);
            uint32_t fresh = 0;
            if (!keep || alloc_size() <= (4u << 20)) { fresh = pool_get(alloc_size()); if (!fresh) fresh = gmalloc(alloc_size()); }
            if (fresh) {
                if (keep) memcpy(G2H(fresh), G2H(addr), size);
                pool_put(addr, alloc_size(), last_seq); addr = fresh; last_seq = 0;
            } else mtlr_wait_seq(last_seq);
        }
        *pp = G2H(addr + off);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Unlock() override { return S_OK; }
};
struct VertexBuffer : Buffer<DefVertexBuffer9, D3DRTYPE_VERTEXBUFFER> {
    bool matches(REFIID r) override { return r == __uuidof(IDirect3DVertexBuffer9) || r == __uuidof(IDirect3DResource9); }
    HRESULT STDMETHODCALLTYPE GetDesc(D3DVERTEXBUFFER_DESC *d) override {
        if (!d) return D3DERR_INVALIDCALL;
        d->Format = D3DFMT_VERTEXDATA; d->Type = D3DRTYPE_VERTEXBUFFER; d->Usage = usage; d->Pool = pool; d->Size = size; d->FVF = fvf;
        return S_OK;
    }
};
struct IndexBuffer : Buffer<DefIndexBuffer9, D3DRTYPE_INDEXBUFFER> {
    bool matches(REFIID r) override { return r == __uuidof(IDirect3DIndexBuffer9) || r == __uuidof(IDirect3DResource9); }
    HRESULT STDMETHODCALLTYPE GetDesc(D3DINDEXBUFFER_DESC *d) override {
        if (!d) return D3DERR_INVALIDCALL;
        d->Format = ifmt; d->Type = D3DRTYPE_INDEXBUFFER; d->Usage = usage; d->Pool = pool; d->Size = size;
        return S_OK;
    }
};

struct VertexDecl : Obj<DefVertexDeclaration9> {
    Device *dev; std::vector<D3DVERTEXELEMENT9> els; uint32_t layout = 0;
    int bones = -1;   // bone weights or indices among its elements (an animated, skinned mesh): -1 not looked at yet
    bool has_bones() {
        if (bones < 0) { bones = 0; for (auto &e : els) if (e.Stream != 0xFF && (e.Usage == D3DDECLUSAGE_BLENDWEIGHT || e.Usage == D3DDECLUSAGE_BLENDINDICES)) bones = 1; }
        return bones != 0;
    }
    bool matches(REFIID r) override { return r == __uuidof(IDirect3DVertexDeclaration9); }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **out) override;
    HRESULT STDMETHODCALLTYPE GetDeclaration(D3DVERTEXELEMENT9 *e, UINT *n) override {
        if (!n) return D3DERR_INVALIDCALL;
        if (e) memcpy(e, els.data(), els.size() * sizeof *e);
        *n = (UINT)els.size();
        return S_OK;
    }
};
template <class Base> struct Shader : Obj<Base> {
    Device *dev; std::vector<uint32_t> tokens; uint32_t hash = 0;
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **out) override;
    HRESULT STDMETHODCALLTYPE GetFunction(void *data, UINT *n) override {
        if (!n) return D3DERR_INVALIDCALL;
        if (data) memcpy(data, tokens.data(), tokens.size() * 4);
        *n = (UINT)tokens.size() * 4;
        return S_OK;
    }
};
struct VertexShader : Shader<DefVertexShader9> { bool matches(REFIID r) override { return r == __uuidof(IDirect3DVertexShader9); } };
struct PixelShader : Shader<DefPixelShader9> { bool matches(REFIID r) override { return r == __uuidof(IDirect3DPixelShader9); } };

// ---------------- occlusion queries ----------------
// A query counts the samples its draws pass on the GPU (mtl_render's visibility buffer). Three things about how Unreal
// Engine 3 uses them shape this code (Claude Opus - 2026-11-28):
//  - It asks for last frame's results while the GPU may still be on them, and busy-waits on S_FALSE. GetData waits a
//    little per frame (RT_D3DM_OCC_WAIT_US, default 1000 µs), then answers without the GPU.
//  - It pools its query objects: the same object holds a different primitive's box each frame, so a query object's
//    previous count belongs to some other primitive (answering with it made objects flicker and vanish). A query is
//    therefore keyed by the vertices it draws (the primitive's bounding box), every finished count is remembered by
//    key, and an unready query answers with its box's newest count, else "visible" (never wrong, only less culling).
//  - A batch of queries is submitted to the GPU as soon as the batch ends (at the next draw), not with the rest of the
//    frame at Present, so more results are done by the time they are asked for.
// RT_D3DM_OCCLUSION=0 answers every query "visible" at once. Event queries are always answered as done.
static uint64_t g_frame_no;
static int g_cap;                // debugging: the frame "frame.req" captures

namespace occ {
constexpr uint32_t PENDING = 4096;
struct Pending { uint64_t key, seq; uint32_t slots[16]; int n; };
static Pending pending[PENDING]; static uint32_t head, tail;     // issued, not yet collected (oldest at tail)
static std::unordered_map<uint64_t, uint32_t> known;            // box key -> newest finished count
static uint64_t key;             // the active query's key, built from its draws
static bool on;                  // between a query's begin and end
static bool flush;               // a query ended: submit the batch at the next draw

static bool enabled() { static int v = -1; if (v < 0) { const char *e = getenv("RT_D3DM_OCCLUSION"); v = !(e && *e == '0'); } return v; }
static uint32_t clamp32(uint64_t c) { return c > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)c; }
// finished results, oldest first (sequence numbers only grow)
static void collect() {
    while (tail != head) {
        Pending &p = pending[tail % PENDING];
        if (!mtlr_fence_done(p.seq)) break;
        uint64_t c = mtlr_vis_read(p.slots, p.n);
        if (c != UINT64_MAX) { if (known.size() > 200000) known.clear(); known[p.key] = clamp32(c); }
        tail++;
    }
}
// adds a draw's vertex positions (the first 12 bytes of each, up to 64 vertices) to the active query's key
static void hash(const uint8_t *v, uint32_t stride, const void *idx, int ibytes, uint32_t n, int32_t base) {
    uint64_t h = key ? key : 1469598103934665603ull;
    for (uint32_t i = 0; i < n && i < 64; i++) {
        int64_t k = idx ? (ibytes == 4 ? (int64_t)((const uint32_t *)idx)[i] : (int64_t)((const uint16_t *)idx)[i]) + base : (int64_t)i;
        const uint8_t *e = v + k * (int64_t)stride;
        for (int b = 0; b < 12; b++) { h ^= e[b]; h *= 1099511628211ull; }
    }
    key = h ? h : 1;
}
static struct { uint64_t gpu, earlier, hidden, unknown, n; } st;
static void count(bool gpu, bool earlier, uint32_t v) {
    if (gpu) st.gpu++; else if (earlier) st.earlier++; else st.unknown++;
    if ((gpu || earlier) && !v) st.hidden++;
    if (++st.n % 20000 == 0) {
        rt_log("[d3dm] occlusion queries: %llu from the GPU, %llu from the same box earlier, %llu unknown (visible); %llu hidden",
               (unsigned long long)st.gpu, (unsigned long long)st.earlier, (unsigned long long)st.unknown, (unsigned long long)st.hidden);
        st = {};
    }
}
}

struct Query : Obj<DefQuery9> {
    Device *dev; D3DQUERYTYPE type;
    uint32_t slots[16]; int nslots = 0; uint64_t seq = 0, key = 0; bool active = false, ended = false;
    bool matches(REFIID r) override { return r == __uuidof(IDirect3DQuery9); }
    ~Query() override { if (active) { mtlr_vis_end(); occ::on = false; } }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **out) override;
    D3DQUERYTYPE STDMETHODCALLTYPE GetType() override { return type; }
    DWORD STDMETHODCALLTYPE GetDataSize() override { return type == D3DQUERYTYPE_EVENT ? sizeof(BOOL) : sizeof(DWORD); }
    static Query *&current() { static Query *q; return q; }
    HRESULT STDMETHODCALLTYPE Issue(DWORD flags) override {
        if (type != D3DQUERYTYPE_OCCLUSION || !occ::enabled()) return S_OK;
        if (flags & D3DISSUE_BEGIN) {
            if (Query *o = current(); o && o != this && o->active) { mtlr_vis_end(); o->active = false; }   // never nested in practice
            nslots = 0; ended = false; active = true; current() = this;
            mtlr_vis_begin(slots, 16, &nslots);
            occ::key = 0; occ::on = true;
        }
        if (flags & D3DISSUE_END) {
            if (active) { mtlr_vis_end(); active = false; if (current() == this) current() = nullptr; }
            occ::on = false; occ::flush = true;
            seq = mtlr_seq_now(); ended = true; key = occ::key; occ::key = 0;
            if (nslots > 0 && key) {
                if (occ::head - occ::tail >= occ::PENDING) occ::tail++;   // full: the oldest is dropped
                occ::Pending &p = occ::pending[occ::head++ % occ::PENDING];
                p.key = key; p.seq = seq; p.n = nslots; memcpy(p.slots, slots, sizeof slots);
            }
            if (g_cap) rt_log("[cap] query %p: %d passes, box %016llx (%s)", (void *)this, nslots, (unsigned long long)key, occ::known.count(key) ? "seen" : "new");
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetData(void *data, DWORD n, DWORD) override {
        DWORD v = TRUE;
        if (type == D3DQUERYTYPE_OCCLUSION) {
            v = 100000u;   // visible
            if (occ::enabled() && ended && nslots > 0) {
                bool done = mtlr_fence_done(seq);
                if (!done) {   // wait within this frame's budget
                    static long budget = -1; if (budget < 0) { const char *e = getenv("RT_D3DM_OCC_WAIT_US"); budget = e ? atol(e) : 1000; }
                    static uint64_t frame, used_us;
                    if (frame != g_frame_no) { frame = g_frame_no; used_us = 0; }
                    if (seq == mtlr_seq_now()) mtlr_fence();   // still being recorded: submit it
                    struct timespec a, b; clock_gettime(CLOCK_MONOTONIC, &a);
                    while (!(done = mtlr_fence_done(seq)) && used_us < (uint64_t)budget) {
                        usleep(50); clock_gettime(CLOCK_MONOTONIC, &b);
                        used_us += (uint64_t)((b.tv_sec - a.tv_sec) * 1000000 + (b.tv_nsec - a.tv_nsec) / 1000); a = b;
                    }
                }
                uint64_t c = done ? mtlr_vis_read(slots, nslots) : UINT64_MAX;
                if (c != UINT64_MAX) { v = occ::clamp32(c); occ::count(true, false, v); }
                else {
                    occ::collect();
                    auto it = key ? occ::known.find(key) : occ::known.end();
                    if (it != occ::known.end()) v = it->second;
                    occ::count(false, it != occ::known.end(), v);
                }
            }
        }
        if (g_cap && type == D3DQUERYTYPE_OCCLUSION) rt_log("[cap] query %p read: %u (box %016llx)", (void *)this, (unsigned)v, (unsigned long long)key);
        if (data && n >= 4) memcpy(data, &v, 4);
        return S_OK;
    }
};

// ---------------- the device ----------------
extern "C" int rt_game_view_proj(float m[16]);
extern "C" float mvj_x, mvj_y;
// the camera's frame for motion vectors (weak default below): position, and dir, up, right, frustum l r t b n f
extern "C" int rt_game_camera(double pos[3], float cam[15]);
extern "C" const float *mtlr_motion_cam;
extern "C" float mtlr_mv_sign;   // mtl_render.m: the jitter the motion vectors correct for
struct Direct3D;
struct Device : Obj<DefDevice9> {
    Direct3D *d3d; uint32_t hwnd = 0; D3DPRESENT_PARAMETERS pp{}; D3DDEVICE_CREATION_PARAMETERS cp{};
    Surface *backbuf = nullptr, *autodepth = nullptr;
    Surface *msbuf = nullptr;                    // with a multisampled back buffer: mtl_render's (resolved into at Present)
    // state
    DWORD rs[256] = {};
    DWORD ss[20][14] = {};                       // samplers 0-15: pixel, 16-19: vertex (D3DVERTEXTEXTURESAMPLER0..3)
    IDirect3DBaseTexture9 *textures[20] = {};
    Surface *rt[4] = {}; Surface *ds = nullptr;
    D3DVIEWPORT9 vp{}; RECT scissor{};
    // render scale (RT_RENDER_SCALE, 0.5-1): render targets and depth surfaces the size of the back buffer (the 3D
    // scene's) are made smaller on the GPU, and viewports, scissors and copies on them scaled to match; the game sees
    // their full size. The back buffer stays full size, so whatever is drawn straight into it (the HUD, menus) stays
    // sharp. The scene reaches the back buffer through a full-screen draw sampling a scaled target: the upscale.
    float rscale = 1.f, scale_pending = 1.f;
    MtlTex up_src = 0, up_out = 0; uint64_t up_frame = ~0ull;   // this frame's upscaled scene (mtlr_scene_upscale)
    // temporal upscaling: the game's camera (rt_game_view_proj), the jitter this frame's scene is drawn with (through
    // the viewport, on draws into scaled targets with a depth buffer: the scene, not full-screen post passes) and the
    // depth buffer those draws used
    bool taa = false; float jit_x = 0, jit_y = 0; MtlTex scene_depth = 0;
    // temporal upscaling's reactive mask: skinned meshes (animated characters) drawn into the scene with stencil off
    // set stencil bit 0x80 where they pass the depth test; mtl_render's motion kernel turns that bit into the mask
    // (MetalFX then favours this frame there: motion vectors come from the camera, wrong for what moves by itself).
    // The game leaves stencil off in the scene; a draw that turns it on keeps its own state. RT_TAA_REACTIVE=0: off.
    bool mark_skin = false;
    int taa_sx = 1, taa_sy = 1, taa_mvjit = 1, taa_world_cam = 1;
    int force_af = -1;   // forced anisotropic filtering (RT_FORCE_AF; taa.cfg af=)
    // added to temporal upscaling's mip bias (RT_TAA_MIPBIAS; taa.cfg mipbias=): -0.9 more, about -1.3 at 77%, chosen
    // by eye in FNV
    float taa_mipbias = -0.9f;   // the jitter's sign as MetalFX is told it; motion vectors corrected for it (taa.cfg)
    // a depth-only clear of the scene's depth mid-frame (a first-person pass drawn over the world): the world's depth
    // is copied first (world_depth), for motion vectors that see the world, not the cleared buffer
    MtlTex world_depth = 0; uint64_t world_depth_frame = ~0ull; uint32_t wd_w = 0, wd_h = 0, wd_fmt = 0;
    // the camera as the world was drawn with it: read when the world's depth is saved (by the end of the frame the
    // game's camera may be the first-person one, another depth range)
    float world_vp[16]; bool world_vp_ok = false;
    double world_pos[3]; float world_cam[15]; bool world_cam_ok = false;
    double prev_pos[3]; float prev_cam[15]; bool have_prev_cam = false;
    double prev2_pos[3]; float prev2_cam[15]; bool have_prev2_cam = false; int taa_camlag = 0;   // debugging (taa.cfg camlag=1)
    double prev_vp[16] = {}; bool have_prev = false; uint64_t prev_frame = 0;
    MtlTex upscale_scene(Texture *x);
    // temporal upscaling will run (render scale below 1, RT_TAA not 0): decided before the scene's targets are made
    bool temporal_wanted() const { const char *e = getenv("RT_TAA"); return rscale < 1.f && !(e && *e == '0'); }
    // the size the game renders its scene at when that isn't the back buffer's (rt_game_scene_size: a letterboxed
    // scene, as Fallout: New Vegas draws a 1280x720 scene into a 1280x800 fullscreen back buffer); 0: the back buffer's
    uint32_t scene_w = 0, scene_h = 0;
    bool scaled_size(uint32_t w, uint32_t h, DWORD usage, uint32_t *pw, uint32_t *ph) const {
        *pw = w; *ph = h;
        bool screen = (w == pp.BackBufferWidth && h == pp.BackBufferHeight) || (scene_w && w == scene_w && h == scene_h);
        if (rscale >= 1.f || !(usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) || !screen) return false;
        *pw = std::max(1u, (uint32_t)lroundf((float)w * rscale)); *ph = std::max(1u, (uint32_t)lroundf((float)h * rscale));
        return true;
    }
    // the bound targets' scale (x, y): 1 unless they're scaled
    void target_scale(float *kx, float *ky) const {
        const Surface *s = rt[0] && !rt[0]->null_rt ? rt[0] : ds;
        *kx = *ky = 1.f;
        if (s && s->scaled && s->w && s->h) { *kx = (float)s->pw / (float)s->w; *ky = (float)s->ph / (float)s->h; }
    }
    void apply_viewport() {
        float kx, ky; target_scale(&kx, &ky);
        float jx = 0, jy = 0;
        if (taa && kx < 1.f) {   // a scaled target: the scene (with a depth buffer) is jittered
            const Surface *z = depth_for_targets();
            if (z && z->scaled) { jx = jit_x; jy = jit_y; scene_depth = z->tex; }
        }
        mtlr_set_viewport((float)vp.X * kx + jx, (float)vp.Y * ky + jy, (float)vp.Width * kx, (float)vp.Height * ky, vp.MinZ, vp.MaxZ);
    }
    // render scale: a scaled color target with a full-size depth surface (or the other way round) can't share a
    // pass; such a pair gets the depth surface's twin at the color target's scale and size (Fallout: New Vegas draws
    // the Pip-Boy screen into a screen-sized target with the back buffer's depth). The twin's contents are its own.
    // A depth surface larger than its color target is valid in Direct3D 9: unscaled, the pair shares a pass as it is.
    // But at different scales the pass covered only the smaller of the two (FNV's letterboxed 1280x720 scene with its
    // scaled 1280x800 depth: the scene drawn into a corner); and a scaled scene needs a depth of its own size for
    // temporal upscaling (MetalFX takes the depth at the color's size).
    Surface *depth_for_targets() {
        const Surface *c = rt[0] && !rt[0]->null_rt ? rt[0] : nullptr;
        if (!ds || !c) return ds;
        bool same_size = ds->w == c->w && ds->h == c->h;
        if (ds->scaled == c->scaled && (same_size || !c->scaled)) return ds;
        for (Surface *t : ds->twins) if (t && t->scaled == c->scaled && t->w == c->w && t->h == c->h) return t;
        IDirect3DSurface9 *t = nullptr;
        if (FAILED(standalone_surface(c->w, c->h, ds->format, D3DUSAGE_DEPTHSTENCIL, &t, ds->samples, c->scaled ? 1 : 0))) return ds;
        if (ds->twins[1]) ds->twins[1]->Release();   // the older of the two goes
        ds->twins[1] = ds->twins[0]; ds->twins[0] = static_cast<Surface *>(t);
        static int n; if (n++ < 4) rt_log("[d3dm] render scale: %s depth twin %ux%u for a %s %ux%u target", c->scaled ? "scaled" : "full-size", ds->twins[0]->pw, ds->twins[0]->ph,
                                          c->scaled ? "scaled" : "full-size", c->w, c->h);
        return ds->twins[0];
    }
    static void scale_rect(const Surface *s, int r[4]) {
        if (!s->scaled || !s->w || !s->h) return;
        r[0] = (int)lroundf((float)r[0] * s->pw / s->w); r[2] = (int)lroundf((float)r[2] * s->pw / s->w);
        r[1] = (int)lroundf((float)r[1] * s->ph / s->h); r[3] = (int)lroundf((float)r[3] * s->ph / s->h);
    }
    VertexDecl *decl = nullptr; VertexShader *vs = nullptr; PixelShader *ps = nullptr;
    // fixed function (SetFVF without shaders): a declaration and SM3 shaders made here for the FVF and texture stage 0
    // (ff_shaders below), converted like any other shader. Pre-transformed (XYZRHW) vertices only for now: Fallout:
    // New Vegas draws its Bink videos that way. c254/c255 hold the viewport mapping while such a draw runs.
    DWORD fvf = 0; float vshadow[256][4] = {}; bool ff_consts_dirty = false;
    DWORD tss[8][33] = {}; bool tss_init = false;
    std::unordered_map<DWORD, VertexDecl *> ff_decls;
    std::unordered_map<uint32_t, VertexShader *> ff_vss; std::unordered_map<uint32_t, PixelShader *> ff_pss;
    struct Stream { VertexBuffer *vb = nullptr; uint32_t off = 0, stride = 0, freq = 1; } streams[16];
    IndexBuffer *ib = nullptr;
    uint32_t bools[2][16] = {};
    bool dirty_blend = true, dirty_ds = true, dirty_rs = true, dirty_targets = true, dirty_alpha = true, dirty_scissor = true;
    uint32_t dirty_samplers = ~0u;               // bit per sampler slot (0-19)
    // UP draws and converted fans: a ring in guest memory, four chunks, each reused once the GPU is done with it
    static const uint32_t CHUNK = 4u << 20; uint32_t ring[4] = {}; uint64_t ring_seq[4] = {}; int ring_cur = 0; uint32_t ring_pos = 0;
    uint64_t frames = 0;
    int capture = 0;                             // debugging: "frame.req" in RT_SHOT_DIR logs the next frame's work

    bool matches(REFIID r) override { return r == __uuidof(IDirect3DDevice9); }
    ~Device() override;
    void init_state();
    HRESULT setup_output(D3DPRESENT_PARAMETERS *p);

    uint32_t ring_alloc(uint32_t n) {
        n = (n + 255) & ~255u;
        if (n > CHUNK) { rt_log("[d3dm] %u-byte UP draw: bigger than the ring chunk", n); return 0; }
        if (!ring[0]) for (int i = 0; i < 4; i++) ring[i] = gmalloc(CHUNK);
        if (ring_pos + n > CHUNK) {
            ring_seq[ring_cur] = mtlr_seq_now();
            ring_cur = (ring_cur + 1) & 3; ring_pos = 0;
            mtlr_wait_seq(ring_seq[ring_cur]);
        }
        uint32_t a = ring[ring_cur] + ring_pos; ring_pos += n;
        return a;
    }

    // ---- state translation ----
    static uint8_t blend_factor(DWORD b, bool *both_inv, bool *both) {
        switch (b) {
        case D3DBLEND_ZERO: return 0; case D3DBLEND_ONE: return 1; case D3DBLEND_SRCCOLOR: return 2; case D3DBLEND_INVSRCCOLOR: return 3;
        case D3DBLEND_SRCALPHA: return 4; case D3DBLEND_INVSRCALPHA: return 5; case D3DBLEND_DESTALPHA: return 8; case D3DBLEND_INVDESTALPHA: return 9;
        case D3DBLEND_DESTCOLOR: return 6; case D3DBLEND_INVDESTCOLOR: return 7; case D3DBLEND_SRCALPHASAT: return 10;
        case D3DBLEND_BOTHSRCALPHA: *both = true; return 4; case D3DBLEND_BOTHINVSRCALPHA: *both_inv = true; return 5;
        case D3DBLEND_BLENDFACTOR: return 11; case D3DBLEND_INVBLENDFACTOR: return 12;
        default: return 1;
        }
    }
    static uint8_t blend_op(DWORD o) { return o >= 1 && o <= 5 ? (uint8_t)(o - 1) : 0; }
    static uint8_t cmp(DWORD c) { return c >= 1 && c <= 8 ? (uint8_t)(c - 1) : 7; }
    static uint8_t sop(DWORD o) { return o >= 1 && o <= 8 ? (uint8_t)(o - 1) : 0; }
    static uint8_t wmask(DWORD m) { return (uint8_t)(((m & 1) << 3) | ((m & 2) << 1) | ((m & 4) >> 1) | ((m & 8) >> 3)); }
    static float fbits(DWORD v) { float f; memcpy(&f, &v, 4); return f; }

    void flush_state() {
        if (dirty_blend) {
            dirty_blend = false;
            MtlBlend b[4]; memset(b, 0, sizeof b);
            bool bi = false, bb = false;
            uint8_t src = blend_factor(rs[D3DRS_SRCBLEND], &bi, &bb), dst = blend_factor(rs[D3DRS_DESTBLEND], &bi, &bb);
            if (bb) { src = 4; dst = 5; } else if (bi) { src = 5; dst = 4; }
            uint8_t op = blend_op(rs[D3DRS_BLENDOP]);
            uint8_t sa = src, da = dst, oa = op;
            if (rs[D3DRS_SEPARATEALPHABLENDENABLE]) {
                bool bi2 = false, bb2 = false;
                sa = blend_factor(rs[D3DRS_SRCBLENDALPHA], &bi2, &bb2); da = blend_factor(rs[D3DRS_DESTBLENDALPHA], &bi2, &bb2);
                if (bb2) { sa = 4; da = 5; } else if (bi2) { sa = 5; da = 4; }
                oa = blend_op(rs[D3DRS_BLENDOPALPHA]);
            }
            static const D3DRENDERSTATETYPE masks[4] = {D3DRS_COLORWRITEENABLE, D3DRS_COLORWRITEENABLE1, D3DRS_COLORWRITEENABLE2, D3DRS_COLORWRITEENABLE3};
            for (int i = 0; i < 4; i++) {
                b[i].enable = rs[D3DRS_ALPHABLENDENABLE] ? 1 : 0;
                b[i].src = src; b[i].dst = dst; b[i].op = op; b[i].src_a = sa; b[i].dst_a = da; b[i].op_a = oa;
                b[i].mask = wmask(rs[masks[i]]);
            }
            DWORD c = rs[D3DRS_BLENDFACTOR];
            float f[4] = {((c >> 16) & 255) / 255.f, ((c >> 8) & 255) / 255.f, (c & 255) / 255.f, (c >> 24) / 255.f};
            mtlr_set_blend(b, f);
        }
        if (dirty_ds) {
            dirty_ds = false;
            MtlDepthStencil d; memset(&d, 0, sizeof d);
            d.depth_test = rs[D3DRS_ZENABLE] != D3DZB_FALSE; d.depth_write = rs[D3DRS_ZWRITEENABLE] != 0; d.depth_func = cmp(rs[D3DRS_ZFUNC]);
            d.stencil = rs[D3DRS_STENCILENABLE] != 0;
            d.front = {sop(rs[D3DRS_STENCILFAIL]), sop(rs[D3DRS_STENCILZFAIL]), sop(rs[D3DRS_STENCILPASS]), cmp(rs[D3DRS_STENCILFUNC])};
            d.back = rs[D3DRS_TWOSIDEDSTENCILMODE]
                ? MtlStencilFace{sop(rs[D3DRS_CCW_STENCILFAIL]), sop(rs[D3DRS_CCW_STENCILZFAIL]), sop(rs[D3DRS_CCW_STENCILPASS]), cmp(rs[D3DRS_CCW_STENCILFUNC])}
                : d.front;
            d.read_mask = (uint8_t)rs[D3DRS_STENCILMASK]; d.write_mask = (uint8_t)rs[D3DRS_STENCILWRITEMASK]; d.ref = (uint8_t)rs[D3DRS_STENCILREF];
            if (mark_skin && !d.stencil) {   // the reactive mask's bit (see mark_skin)
                d.stencil = 1;
                d.front = d.back = MtlStencilFace{sop(D3DSTENCILOP_KEEP), sop(D3DSTENCILOP_KEEP), sop(D3DSTENCILOP_REPLACE), cmp(D3DCMP_ALWAYS)};
                d.read_mask = 0; d.write_mask = 0x80; d.ref = 0x80;
            }
            mtlr_set_depth_stencil(&d);
        }
        if (dirty_rs) {
            dirty_rs = false;
            MtlRaster r; memset(&r, 0, sizeof r);
            // D3D9 front faces are clockwise: CULL_CW culls the front faces, CULL_CCW the back faces
            r.cull = rs[D3DRS_CULLMODE] == D3DCULL_CW ? 1 : rs[D3DRS_CULLMODE] == D3DCULL_CCW ? 2 : 0;
            { static int dbg = -1; if (dbg < 0) dbg = getenv("RT_D3DM_CULL") ? atoi(getenv("RT_D3DM_CULL")) : 0;   // debug: 1 flip, 2 none
              if (dbg == 1 && r.cull) r.cull = 3 - r.cull; else if (dbg == 2) r.cull = 0; }
            r.fill = rs[D3DRS_FILLMODE] == D3DFILL_WIREFRAME ? 1 : 0;
            r.ccw_front = 0;
            // D3D9's bias is in depth units; Metal's constant bias for a 32-bit float depth buffer is in units of the
            // smallest step at the primitive's depth (about 2^-23 near 1)
            r.depth_bias = fbits(rs[D3DRS_DEPTHBIAS]) * (float)(1 << 23);
            r.slope_bias = fbits(rs[D3DRS_SLOPESCALEDEPTHBIAS]);
            mtlr_set_raster(&r);
        }
        if (dirty_alpha) {
            dirty_alpha = false;
            mtlr_set_alpha_test(rs[D3DRS_ALPHATESTENABLE] ? cmp(rs[D3DRS_ALPHAFUNC]) : 7, (int)(rs[D3DRS_ALPHAREF] & 255));
        }
        if (dirty_targets) {
            dirty_targets = false;
            MtlTarget c[4]; memset(c, 0, sizeof c);
            for (int i = 0; i < 4; i++) if (rt[i] && !rt[i]->null_rt)
                c[i] = MtlTarget{rt[i]->tex, (uint8_t)rt[i]->face, (uint8_t)rt[i]->level, (uint8_t)(rs[D3DRS_SRGBWRITEENABLE] ? 1 : 0)};
            MtlTarget d; memset(&d, 0, sizeof d);
            if (Surface *z = depth_for_targets()) d = MtlTarget{z->tex, (uint8_t)z->face, (uint8_t)z->level, 0};
            mtlr_set_targets(c, d);
            apply_viewport(); dirty_scissor = true;   // scaled targets or not: the viewport and scissor follow
            if (rscale < 1.f) dirty_samplers |= 0xFFFFu;   // and whether a scaled texture is sampled upscaled
        }
        if (dirty_scissor) {
            dirty_scissor = false;
            float kx, ky; target_scale(&kx, &ky);
            if (rs[D3DRS_SCISSORTESTENABLE]) mtlr_set_scissor((int)lroundf(scissor.left * kx), (int)lroundf(scissor.top * ky),
                                                              (int)lroundf((scissor.right - scissor.left) * kx), (int)lroundf((scissor.bottom - scissor.top) * ky));
            else mtlr_set_scissor(0, 0, 16384, 16384);
        }
        if (dirty_samplers) {
            for (int i = 0; i < 20; i++) {
                if (!(dirty_samplers & (1u << i))) continue;
                int stage = i < 16 ? SM3_STAGE_PIXEL : SM3_STAGE_VERTEX, slot = i < 16 ? i : i - 16;
                MtlTex t = 0; const Fmt *tf = nullptr;
                if (IDirect3DBaseTexture9 *b = textures[i]) {
                    Texture *x = b->GetType() == D3DRTYPE_CUBETEXTURE ? static_cast<CubeTexture *>(b)->t : static_cast<Texture *>(b);
                    t = x->tex; tf = &x->f;
                    // render scale: the scene (a scaled target) sampled by a draw into the back buffer is the game
                    // putting it on screen: the MetalFX-upscaled copy instead (made once a frame). Only the frame's
                    // first such texture is the scene; others the same draw composites (FNV's dialogue: the speaker's
                    // own layer and a blur mask) are sampled as they are
                    if (x->scaled && stage == SM3_STAGE_PIXEL && rt[0] && (rt[0] == backbuf || rt[0] == msbuf)) {
                        if (up_frame != frames) { up_src = x->tex; up_frame = frames; up_out = upscale_scene(x); }
                        if (up_out && up_src == x->tex) t = up_out;
                    }
                }
                const DWORD *s = ss[i];
                MtlSampler m; memset(&m, 0, sizeof m);
                bool aniso = s[D3DSAMP_MINFILTER] == D3DTEXF_ANISOTROPIC || s[D3DSAMP_MAGFILTER] == D3DTEXF_ANISOTROPIC;
                m.min = s[D3DSAMP_MINFILTER] >= D3DTEXF_LINEAR ? 1 : 0;
                m.mag = s[D3DSAMP_MAGFILTER] >= D3DTEXF_LINEAR ? 1 : 0;
                m.mip = s[D3DSAMP_MIPFILTER] == D3DTEXF_NONE ? 0 : s[D3DSAMP_MIPFILTER] == D3DTEXF_POINT ? 1 : 2;
                m.aniso = aniso ? (uint8_t)std::min<DWORD>(16, std::max<DWORD>(1, s[D3DSAMP_MAXANISOTROPY])) : 1;
                // forced filtering (RT_FORCE_AF=n, or taa.cfg af=n), as a GPU driver's setting does: n-times anisotropic
                // and trilinear for textures sampled with linear filtering and mipmaps (not point-sampled ones: lookup
                // tables, shadow maps, render targets read texel for texel)
                if (force_af > 1 && m.min && tf && !tf->depth && t) {
                    if (m.mip == 1) m.mip = 2;
                    if (m.mip == 2 && m.aniso < force_af) m.aniso = (uint8_t)force_af;
                }
                auto addr = [](DWORD a) -> uint8_t {
                    switch (a) { case D3DTADDRESS_WRAP: return 2; case D3DTADDRESS_MIRROR: return 3; case D3DTADDRESS_CLAMP: return 0;
                                 case D3DTADDRESS_BORDER: return 5; case D3DTADDRESS_MIRRORONCE: return 1; default: return 2; } };
                m.u = addr(s[D3DSAMP_ADDRESSU]); m.v = addr(s[D3DSAMP_ADDRESSV]); m.w = addr(s[D3DSAMP_ADDRESSW]);
                DWORD bc = s[D3DSAMP_BORDERCOLOR];
                m.border = (bc >> 24) == 0 ? 0 : (bc & 0xFFFFFF) == 0 ? 1 : 2;
                m.srgb = s[D3DSAMP_SRGBTEXTURE] ? 1 : 0;
                m.lod_bias = fbits(s[D3DSAMP_MIPMAPLODBIAS]);
                // temporal upscaling: the scene's textures sampled at the detail of the output resolution, not the render
                // scale's (log2 of the scale, as DLSS and FSR ask; taa.cfg mipbias= adds to it): the upscaler rebuilds the
                // detail from the jittered frames, and without the bias it has only the blurrier mips to work with
                if (taa && m.mip && stage == SM3_STAGE_PIXEL && rt[0] && rt[0]->scaled) m.lod_bias += log2f(rscale) + taa_mipbias;
                m.max_level = (float)s[D3DSAMP_MAXMIPLEVEL];
                m.compare = tf && tf->depth && tf->compare ? (uint8_t)(3 + 1) : 0;   // MTLCompareFunctionLessEqual
                if (m.compare) { m.min = m.mag = 1; m.mip = 0; m.aniso = 1; }   // hardware PCF: bilinear compare
                mtlr_set_texture(stage, slot, t, &m);
            }
            dirty_samplers = 0;
        }
    }

    // ---- fixed function ----
    void tss_defaults() {
        if (tss_init) return;
        tss_init = true;
        for (int i = 0; i < 8; i++) {
            tss[i][D3DTSS_COLOROP] = i ? D3DTOP_DISABLE : D3DTOP_MODULATE; tss[i][D3DTSS_ALPHAOP] = i ? D3DTOP_DISABLE : D3DTOP_SELECTARG1;
            tss[i][D3DTSS_COLORARG1] = D3DTA_TEXTURE; tss[i][D3DTSS_COLORARG2] = D3DTA_CURRENT;
            tss[i][D3DTSS_ALPHAARG1] = D3DTA_TEXTURE; tss[i][D3DTSS_ALPHAARG2] = D3DTA_CURRENT;
            tss[i][D3DTSS_TEXCOORDINDEX] = (DWORD)i;
        }
    }
    VertexDecl *ff_decl(DWORD f) {
        auto it = ff_decls.find(f);
        if (it != ff_decls.end()) return it->second;
        std::vector<D3DVERTEXELEMENT9> e; WORD off = 0;
        switch (f & D3DFVF_POSITION_MASK) {
        case D3DFVF_XYZRHW: e.push_back({0, off, D3DDECLTYPE_FLOAT4, 0, D3DDECLUSAGE_POSITION, 0}); off += 16; break;
        case D3DFVF_XYZ: e.push_back({0, off, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_POSITION, 0}); off += 12; break;
        default: off += (WORD)(12 + 4 * (((f & D3DFVF_POSITION_MASK) - D3DFVF_XYZB1) / 2 + 1)); break;   // XYZBn: weights (not drawn)
        }
        if (f & D3DFVF_NORMAL) { e.push_back({0, off, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_NORMAL, 0}); off += 12; }
        if (f & D3DFVF_PSIZE) off += 4;
        if (f & D3DFVF_DIFFUSE) { e.push_back({0, off, D3DDECLTYPE_D3DCOLOR, 0, D3DDECLUSAGE_COLOR, 0}); off += 4; }
        if (f & D3DFVF_SPECULAR) { e.push_back({0, off, D3DDECLTYPE_D3DCOLOR, 0, D3DDECLUSAGE_COLOR, 1}); off += 4; }
        int ntex = (int)((f & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT);
        for (int i = 0; i < ntex; i++) {
            int fmt = (int)((f >> (16 + 2 * i)) & 3);   // D3DFVF_TEXTUREFORMAT2/3/4/1
            static const BYTE type[4] = {D3DDECLTYPE_FLOAT2, D3DDECLTYPE_FLOAT3, D3DDECLTYPE_FLOAT4, D3DDECLTYPE_FLOAT1};
            static const WORD size[4] = {8, 12, 16, 4};
            e.push_back({0, off, type[fmt], 0, D3DDECLUSAGE_TEXCOORD, (BYTE)i}); off += size[fmt];
        }
        e.push_back({0xFF, 0, D3DDECLTYPE_UNUSED, 0, 0, 0});
        IDirect3DVertexDeclaration9 *d = nullptr;
        CreateVertexDeclaration(e.data(), &d);
        return ff_decls[f] = static_cast<VertexDecl *>(d);
    }
    // SM3 token helpers (register types: 0 temp, 1 input, 2 const, 6 output, 8 color out, 10 sampler)
    static uint32_t reg(uint32_t type, uint32_t n, uint32_t maskswz) { return 0x80000000u | ((type & 7) << 28) | (((type >> 3) & 3) << 11) | (maskswz << 16) | n; }
    static void dcl(std::vector<uint32_t> &t, uint32_t usage, uint32_t r) { t.push_back(0x0200001Fu); t.push_back(usage); t.push_back(r); }
    // vertex shader: inputs position (XYZRHW), [diffuse], [texcoord0] -> o0 clip position, [COLOR0], [TEXCOORD0]. Input
    // and output registers are numbered without gaps (the pipeline maps vertex attributes by input register, which the
    // converted shader numbers contiguously)
    VertexShader *ff_vs(bool diff, bool tex) {
        uint32_t key = (diff ? 1 : 0) | (tex ? 2 : 0);
        auto it = ff_vss.find(key); if (it != ff_vss.end()) return it->second;
        uint32_t rd = 1, rt = diff ? 2 : 1;
        std::vector<uint32_t> t = {0xFFFE0300u};
        dcl(t, 0x80000000u, reg(1, 0, 0xF));
        if (diff) dcl(t, 0x8000000Au, reg(1, rd, 0xF));
        if (tex) dcl(t, 0x80000005u, reg(1, rt, 0xF));
        dcl(t, 0x80000000u, reg(6, 0, 0xF));
        if (diff) dcl(t, 0x8000000Au, reg(6, rd, 0xF));
        if (tex) dcl(t, 0x80000005u, reg(6, rt, 0xF));
        // o0.xy = v0.xy * c254.xy + c254.zw; o0.z = v0.z; o0.w = 1 (c255.w)
        t.insert(t.end(), {0x04000004u, reg(6, 0, 0x3), reg(1, 0, 0xE4), reg(2, 254, 0xE4), reg(2, 254, 0xEE)});
        t.insert(t.end(), {0x02000001u, reg(6, 0, 0x4), reg(1, 0, 0xE4)});
        t.insert(t.end(), {0x02000001u, reg(6, 0, 0x8), reg(2, 255, 0xE4)});
        if (diff) t.insert(t.end(), {0x02000001u, reg(6, rd, 0xF), reg(1, rd, 0xE4)});
        if (tex) t.insert(t.end(), {0x02000001u, reg(6, rt, 0xF), reg(1, rt, 0xE4)});
        t.push_back(0x0000FFFFu);
        IDirect3DVertexShader9 *v = nullptr; CreateVertexShader((const DWORD *)t.data(), &v);
        return ff_vss[key] = static_cast<VertexShader *>(v);
    }
    // pixel shader for stage 0: each of color and alpha is one of 0 white, 1 diffuse, 2 texture, 3 texture x diffuse
    PixelShader *ff_ps(int col, int alp, bool diff, bool tex) {
        uint32_t key = (uint32_t)col | (uint32_t)alp << 2 | (diff ? 16 : 0) | (tex ? 32 : 0);
        auto it = ff_pss.find(key); if (it != ff_pss.end()) return it->second;
        uint32_t rd = 0, rt = diff ? 1 : 0;
        std::vector<uint32_t> t = {0xFFFF0300u};
        // def c0 = 1, 1, 1, 1
        t.insert(t.end(), {0x05000051u, reg(2, 0, 0xF), 0x3F800000u, 0x3F800000u, 0x3F800000u, 0x3F800000u});
        if (diff) dcl(t, 0x8000000Au, reg(1, rd, 0xF));
        if (tex) { dcl(t, 0x80000005u, reg(1, rt, 0xF)); t.insert(t.end(), {0x0200001Fu, 0x90000000u, reg(10, 0, 0xF)}); }
        if (tex) t.insert(t.end(), {0x03000042u, reg(0, 0, 0xF), reg(1, rt, 0xE4), reg(10, 0, 0xE4)});   // texld r0, texcoord, s0
        uint32_t dsrc = diff ? reg(1, rd, 0xE4) : reg(2, 0, 0xE4);   // diffuse, or white without one
        auto term = [&](int k, uint32_t mask) {
            if (k == 3 && tex) t.insert(t.end(), {0x03000005u, reg(0, 1, mask), reg(0, 0, 0xE4), dsrc});   // mul r1, r0, diffuse
            else if (k >= 2 && tex) t.insert(t.end(), {0x02000001u, reg(0, 1, mask), reg(0, 0, 0xE4)});
            else if (k == 0) t.insert(t.end(), {0x02000001u, reg(0, 1, mask), reg(2, 0, 0xE4)});
            else t.insert(t.end(), {0x02000001u, reg(0, 1, mask), dsrc});
        };
        term(col, 0x7); term(alp, 0x8);
        t.insert(t.end(), {0x02000001u, reg(8, 0, 0xF), reg(0, 1, 0xE4)});   // mov oC0, r1
        t.push_back(0x0000FFFFu);
        IDirect3DPixelShader9 *p = nullptr; CreatePixelShader((const DWORD *)t.data(), &p);
        return ff_pss[key] = static_cast<PixelShader *>(p);
    }
    // one stage-0 operation (D3DTOP) on its two arguments -> 0 white, 1 diffuse, 2 texture, 3 texture x diffuse
    static int ff_term(DWORD op, DWORD a1, DWORD a2, bool tex) {
        auto arg = [&](DWORD a) -> int { switch (a & D3DTA_SELECTMASK) { case D3DTA_TEXTURE: return tex ? 2 : 0; case D3DTA_DIFFUSE: case D3DTA_CURRENT: return 1; default: return 0; } };
        auto mul = [](int x, int y) -> int { if (!x) return y; if (!y) return x; return x == y ? x : 3; };
        switch (op) {
        case D3DTOP_DISABLE: return 1;
        case D3DTOP_SELECTARG1: return arg(a1);
        case D3DTOP_SELECTARG2: return arg(a2);
        default: return mul(arg(a1), arg(a2));   // MODULATE and anything else: the product
        }
    }
    bool ff_shaders(VertexShader **pvs, PixelShader **pps) {
        if ((fvf & D3DFVF_POSITION_MASK) != D3DFVF_XYZRHW) {
            static int n; if (n++ < 5) rt_log("[d3dm] fixed-function FVF 0x%lx: only pre-transformed (XYZRHW) vertices are drawn", (unsigned long)fvf);
            return false;
        }
        tss_defaults();
        bool diff = (fvf & D3DFVF_DIFFUSE) != 0, tex = ((fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT) > 0 && textures[0] != nullptr;
        if (!*pvs) {
            *pvs = ff_vs(diff, ((fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT) > 0);
            float w = vp.Width ? (float)vp.Width : 1.f, h = vp.Height ? (float)vp.Height : 1.f;
            // D3D9 pixel centers sit on integer coordinates: x maps to window x + 0.5
            float c[8] = {2.f / w, -2.f / h, (0.5f - (float)vp.X) * 2.f / w - 1.f, 1.f - (0.5f - (float)vp.Y) * 2.f / h, 0, 0, 0, 1};
            mtlr_set_consts(SM3_STAGE_VERTEX, 254, c, 2);
            ff_consts_dirty = true;
        }
        if (!*pps) {
            int col = ff_term(tss[0][D3DTSS_COLOROP], tss[0][D3DTSS_COLORARG1], tss[0][D3DTSS_COLORARG2], tex);
            int alp = ff_term(tss[0][D3DTSS_ALPHAOP], tss[0][D3DTSS_ALPHAARG1], tss[0][D3DTSS_ALPHAARG2], tex);
            *pps = ff_ps(col, alp, diff, tex);
        }
        static int n; if (n++ < 8) rt_log("[d3dm] fixed function: FVF 0x%lx, texture %s, stage 0 color op %lu alpha op %lu -> vs %08x ps %08x, viewport %lux%lu",
                                         (unsigned long)fvf, tex ? "yes" : "no", (unsigned long)tss[0][D3DTSS_COLOROP], (unsigned long)tss[0][D3DTSS_ALPHAOP],
                                         *pvs ? (*pvs)->hash : 0, *pps ? (*pps)->hash : 0, (unsigned long)vp.Width, (unsigned long)vp.Height);
        return *pvs && *pps;
    }

    // ---- draws ----
    static int mtl_prim(D3DPRIMITIVETYPE t) {
        switch (t) { case D3DPT_POINTLIST: return 0; case D3DPT_LINELIST: return 1; case D3DPT_LINESTRIP: return 2;
                     case D3DPT_TRIANGLELIST: return 3; case D3DPT_TRIANGLESTRIP: return 4; default: return -1; }
    }
    static uint32_t vcount(D3DPRIMITIVETYPE t, uint32_t n) {
        switch (t) { case D3DPT_POINTLIST: return n; case D3DPT_LINELIST: return n * 2; case D3DPT_LINESTRIP: return n + 1;
                     case D3DPT_TRIANGLELIST: return n * 3; case D3DPT_TRIANGLESTRIP: case D3DPT_TRIANGLEFAN: return n + 2; default: return 0; }
    }
    bool prepare(uint32_t *instances) {
        if (occ::flush && !occ::on) { occ::flush = false; mtlr_fence(); }   // a batch of occlusion queries ended: submit it
        VertexShader *vs = this->vs; PixelShader *ps = this->ps;
        if (fvf && decl && (!vs || !ps)) { if (!ff_shaders(&vs, &ps)) return false; }
        else if (ff_consts_dirty) { mtlr_set_consts(SM3_STAGE_VERTEX, 254, vshadow[254], 2); ff_consts_dirty = false; }
        if (!vs || !ps || !decl) {
            static int n; if (n++ < 10) rt_log("[d3dm] draw without %s (fixed function is not supported)", !vs ? "a vertex shader" : !ps ? "a pixel shader" : "a declaration");
            return false;
        }
        {   // debug: RT_D3DM_SKIP=<pixel shader hash>[,...] skips those draws; so does a file skip.txt in RT_SHOT_DIR,
            // re-read twice a second (finding which shader draws something while the game runs)
            static const char *skip = (const char *)-1; if (skip == (const char *)-1) skip = getenv("RT_D3DM_SKIP");
            static char live[512]; static uint64_t live_frame;
            if (const char *dir = getenv("RT_SHOT_DIR"); dir && g_frame_no - live_frame >= 30) {
                live_frame = g_frame_no; char fn[1100]; snprintf(fn, sizeof fn, "%s/skip.txt", dir);
                char prev[512]; memcpy(prev, live, sizeof prev); live[0] = 0;
                if (FILE *f = fopen(fn, "r")) { size_t k = fread(live, 1, sizeof live - 1, f); live[k] = 0; fclose(f); }
                if (strcmp(prev, live)) rt_log("[d3dm] skipping pixel shaders: %s", live[0] ? live : "(none)");
            }
            if (skip || live[0]) { char h[12]; snprintf(h, sizeof h, "%08x", ps->hash); if ((skip && strstr(skip, h)) || strstr(live, h)) return false; }
        }
        {   // the reactive mask's stencil bit for skinned draws into the scene (mark_skin)
            static int on = -1; if (on < 0) { const char *e = getenv("RT_TAA_REACTIVE"); on = !(e && *e == '0'); }
            bool want = on && taa && ds && ds->scaled && !rs[D3DRS_STENCILENABLE] && decl->has_bones();
            if (want != mark_skin) { mark_skin = want; dirty_ds = true; }
        }
        flush_state();
        {   // debug: RT_TRACE_SKIN=1, every 300 frames: draws into the scaled scene (its depth), those with bone weights in
            // their vertex declaration (animated characters), and those with stencil on (is stencil free for a mask?)
            static int on = -1; if (on < 0) on = getenv("RT_TRACE_SKIN") != nullptr;
            if (on) {
                static uint64_t f0, scene, skin, sten, skin_sten, other_sten;
                bool sc = ds && ds->scaled, sk = false;
                for (auto &e : decl->els) if (e.Stream != 0xFF && (e.Usage == D3DDECLUSAGE_BLENDWEIGHT || e.Usage == D3DDECLUSAGE_BLENDINDICES)) sk = true;
                bool st = rs[D3DRS_STENCILENABLE] != 0;
                if (sc) { scene++; skin += sk; sten += st; skin_sten += sk && st; } else other_sten += st;
                if (g_frame_no - f0 >= 300) {
                    rt_log("[d3dm] skin trace, %llu frames: scene draws %llu, with bone weights %llu, with stencil %llu (bone weights and stencil %llu); stencil outside the scene %llu",
                           (unsigned long long)(g_frame_no - f0), (unsigned long long)scene, (unsigned long long)skin, (unsigned long long)sten,
                           (unsigned long long)skin_sten, (unsigned long long)other_sten);
                    f0 = g_frame_no; scene = skin = sten = skin_sten = other_sten = 0;
                }
            }
        }
        uint64_t seq = mtlr_seq_now();
        *instances = 1;
        bool inst = (streams[0].freq & D3DSTREAMSOURCE_INDEXEDDATA) != 0;
        if (inst) *instances = std::max(1u, streams[0].freq & 0x3FFFFFFFu);
        for (int i = 0; i < 16; i++) {
            Stream &s = streams[i];
            uint32_t rate = inst && (s.freq & D3DSTREAMSOURCE_INSTANCEDATA) ? std::max(1u, s.freq & 0x3FFFFFFFu) : 0;
            if (s.vb && s.vb->addr) { mtlr_set_stream(i, s.vb->addr + s.off, s.stride, rate); s.vb->last_seq = seq; }
            else mtlr_set_stream(i, 0, 0, 0);
        }
        if (ib && ib->addr) { mtlr_set_indices(ib->addr, ib->ifmt == D3DFMT_INDEX32 ? 4 : 2); ib->last_seq = seq; }
        else mtlr_set_indices(0, 2);
        mtlr_set_shaders(vs->hash, ps->hash, decl->layout);
        if (capture == 1) {
            char tx[160] = ""; size_t o = 0;
            for (int i = 0; i < 20 && o < 140; i++) if (textures[i]) {
                Texture *x = textures[i]->GetType() == D3DRTYPE_CUBETEXTURE ? static_cast<CubeTexture *>(textures[i])->t : static_cast<Texture *>(textures[i]);
                char b[8]; o += (size_t)snprintf(tx + o, sizeof tx - o, " %d:%u/%s%s", i, x->tex, fmt_name(x->format, b), ss[i][D3DSAMP_SRGBTEXTURE] ? "s" : "");
            }
            rt_log("[cap] ss0 min %lu mag %lu mip %lu aniso %lu, ss1 min %lu mip %lu aniso %lu", (unsigned long)ss[0][D3DSAMP_MINFILTER], (unsigned long)ss[0][D3DSAMP_MAGFILTER],
                   (unsigned long)ss[0][D3DSAMP_MIPFILTER], (unsigned long)ss[0][D3DSAMP_MAXANISOTROPY], (unsigned long)ss[1][D3DSAMP_MINFILTER], (unsigned long)ss[1][D3DSAMP_MIPFILTER], (unsigned long)ss[1][D3DSAMP_MAXANISOTROPY]);
            rt_log("[cap] draw vs %08x ps %08x rt %u,%u ds %u z%lu/%lu/%lu st%lu blend %lu %lu/%lu cw %lx at %lu srgbw %lu inst %u%s",
                   vs->hash, ps->hash, rt[0] ? rt[0]->tex : 0, rt[1] ? rt[1]->tex : 0, ds ? ds->tex : 0,
                   (unsigned long)rs[D3DRS_ZENABLE], (unsigned long)rs[D3DRS_ZWRITEENABLE], (unsigned long)rs[D3DRS_ZFUNC], (unsigned long)rs[D3DRS_STENCILENABLE],
                   (unsigned long)rs[D3DRS_ALPHABLENDENABLE], (unsigned long)rs[D3DRS_SRCBLEND], (unsigned long)rs[D3DRS_DESTBLEND],
                   (unsigned long)rs[D3DRS_COLORWRITEENABLE], (unsigned long)rs[D3DRS_ALPHATESTENABLE], (unsigned long)rs[D3DRS_SRGBWRITEENABLE], *instances, tx);
        }
        return true;
    }
    // fans -> lists (32-bit indices in the ring); src: index source (nullptr: sequential from first)
    uint32_t fan_indices(uint32_t prims, const void *src, int src_bytes, uint32_t first) {
        uint32_t a = ring_alloc(prims * 3 * 4);
        if (!a) return 0;
        uint32_t *o = (uint32_t *)G2H(a);
        auto idx = [&](uint32_t k) -> uint32_t {
            if (!src) return first + k;
            return src_bytes == 4 ? ((const uint32_t *)src)[k] : ((const uint16_t *)src)[k];
        };
        uint32_t c = idx(0);
        for (uint32_t k = 0; k < prims; k++) { o[3 * k] = c; o[3 * k + 1] = idx(k + 1); o[3 * k + 2] = idx(k + 2); }
        return a;
    }

    HRESULT STDMETHODCALLTYPE DrawPrimitive(D3DPRIMITIVETYPE t, UINT start, UINT prims) override {
        uint32_t inst;
        if (!prims || !prepare(&inst)) return S_OK;
        if (occ::on && streams[0].vb && streams[0].vb->addr && streams[0].stride)
            occ::hash((const uint8_t *)G2H(streams[0].vb->addr + streams[0].off) + start * streams[0].stride, streams[0].stride, nullptr, 0, vcount(t, prims), 0);
        if (t == D3DPT_TRIANGLEFAN) {
            uint32_t a = fan_indices(prims, nullptr, 4, start);
            if (!a) return S_OK;
            mtlr_set_indices(a, 4);
            mtlr_draw_indexed(3, 0, prims * 3, 0, inst);
            return S_OK;
        }
        int p = mtl_prim(t); if (p < 0) return D3DERR_INVALIDCALL;
        mtlr_draw(p, start, vcount(t, prims), inst);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitive(D3DPRIMITIVETYPE t, INT base, UINT, UINT, UINT start, UINT prims) override {
        uint32_t inst;
        if (!prims || !ib || !prepare(&inst)) return S_OK;
        if (occ::on && streams[0].vb && streams[0].vb->addr && streams[0].stride && ib->addr) {
            int ib_bytes = ib->ifmt == D3DFMT_INDEX32 ? 4 : 2;
            occ::hash((const uint8_t *)G2H(streams[0].vb->addr + streams[0].off), streams[0].stride, G2H(ib->addr + start * (uint32_t)ib_bytes), ib_bytes, vcount(t, prims), base);
        }
        if (t == D3DPT_TRIANGLEFAN) {
            int ibytes = ib->ifmt == D3DFMT_INDEX32 ? 4 : 2;
            uint32_t a = fan_indices(prims, G2H(ib->addr + start * (uint32_t)ibytes), ibytes, 0);
            if (!a) return S_OK;
            mtlr_set_indices(a, 4);
            mtlr_draw_indexed(3, 0, prims * 3, base, inst);
            return S_OK;
        }
        int p = mtl_prim(t); if (p < 0) return D3DERR_INVALIDCALL;
        mtlr_draw_indexed(p, start, vcount(t, prims), base, inst);
        return S_OK;
    }
    // UP draws: D3D9 unbinds stream 0 and the indices afterwards
    void after_up() {
        if (streams[0].vb) { streams[0].vb->Release(); streams[0].vb = nullptr; }
        streams[0].off = streams[0].stride = 0;
        if (ib) { ib->Release(); ib = nullptr; }
    }
    HRESULT STDMETHODCALLTYPE DrawPrimitiveUP(D3DPRIMITIVETYPE t, UINT prims, const void *data, UINT stride) override {
        after_up();
        uint32_t n = vcount(t, prims);
        if (!prims || !data || !n) return S_OK;
        uint32_t a = ring_alloc(n * stride);
        if (!a) return S_OK;
        memcpy(G2H(a), data, n * stride);
        uint32_t inst;
        if (!prepare(&inst)) return S_OK;
        mtlr_set_stream(0, a, stride, 0);
        if (occ::on) occ::hash((const uint8_t *)data, stride, nullptr, 0, n, 0);
        if (t == D3DPT_TRIANGLEFAN) {
            uint32_t ia = fan_indices(prims, nullptr, 4, 0);
            if (ia) { mtlr_set_indices(ia, 4); mtlr_draw_indexed(3, 0, prims * 3, 0, 1); }
        } else { int p = mtl_prim(t); if (p >= 0) mtlr_draw(p, 0, n, 1); }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE t, UINT minv, UINT nverts, UINT prims, const void *idata,
                                                     D3DFORMAT ifmt, const void *vdata, UINT stride) override {
        after_up();
        uint32_t n = vcount(t, prims);
        if (!prims || !idata || !vdata || !n) return S_OK;
        int ibytes = ifmt == D3DFMT_INDEX32 ? 4 : 2;
        uint32_t va = ring_alloc((minv + nverts) * stride);
        if (!va) return S_OK;
        memcpy(G2H(va + minv * stride), (const uint8_t *)vdata + minv * stride, nverts * stride);
        uint32_t inst;
        if (!prepare(&inst)) return S_OK;
        mtlr_set_stream(0, va, stride, 0);
        if (occ::on) occ::hash((const uint8_t *)vdata, stride, idata, ibytes, n, 0);
        if (t == D3DPT_TRIANGLEFAN) {
            uint32_t ia = fan_indices(prims, idata, ibytes, 0);
            if (ia) { mtlr_set_indices(ia, 4); mtlr_draw_indexed(3, 0, prims * 3, 0, 1); }
            return S_OK;
        }
        uint32_t ia = ring_alloc(n * (uint32_t)ibytes);
        if (!ia) return S_OK;
        memcpy(G2H(ia), idata, n * (uint32_t)ibytes);
        mtlr_set_indices(ia, ibytes);
        int p = mtl_prim(t); if (p >= 0) mtlr_draw_indexed(p, 0, n, 0, 1);
        return S_OK;
    }

    // ---- resources ----
    HRESULT make_texture(UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT format, bool cube, Texture **out, D3DPOOL pool = D3DPOOL_DEFAULT) {
        Fmt f = fmt_of(format);
        bool null_rt = (uint32_t)format == FCC_NULL;
        if (!f.mtl && !null_rt) { char b[8]; rt_log("[d3dm] texture format %s not supported", fmt_name(format, b)); return D3DERR_INVALIDCALL; }
        uint32_t maxl = 1; while ((std::max(w, h) >> maxl) > 0) maxl++;
        if (!levels || levels > maxl) levels = maxl;
        if (usage & D3DUSAGE_AUTOGENMIPMAP) levels = 1;
        Texture *t = new Texture();
        t->dev = this; t->format = format; t->f = f; t->w = w; t->h = h; t->levels = levels; t->usage = usage; t->cube = cube;
        t->managed = pool == D3DPOOL_MANAGED || pool == D3DPOOL_SYSTEMMEM;
        if (!null_rt) {
            MtlTexDesc d; memset(&d, 0, sizeof d);
            d.type = cube ? MTLR_TEX_CUBE : MTLR_TEX_2D; d.levels = (uint8_t)levels; d.samples = 1;
            d.usage = MTLR_USE_SAMPLE | ((usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) ? MTLR_USE_TARGET : 0);
            d.swizzle = f.swizzle; d.format = f.mtl; d.width = w; d.height = h; d.depth = 1;
            if (!cube && levels == 1 && scaled_size(w, h, usage, &t->pw, &t->ph)) { t->scaled = true; d.width = t->pw; d.height = t->ph; }
            t->tex = mtlr_tex_create(&d);
            if (!t->tex) { delete t; return D3DERR_OUTOFVIDEOMEMORY; }
        }
        t->surfaces.assign(levels * (cube ? 6 : 1), nullptr);
        t->written.assign(levels * (cube ? 6 : 1), (usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) ? 1 : 0);
        if (trace_on()) { char b[8]; rt_log("[d3dm] texture %ux%u x%u fmt %s usage 0x%x%s -> %u", w, h, levels, fmt_name(format, b), usage, cube ? " cube" : "", t->tex); }
        *out = t;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateTexture(UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT format, D3DPOOL pool, IDirect3DTexture9 **out, HANDLE *) override {
        if (!out) return D3DERR_INVALIDCALL;
        Texture *t; HRESULT hr = make_texture(w, h, levels, usage, format, false, &t, pool);
        if (FAILED(hr)) return hr;
        *out = t; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateCubeTexture(UINT edge, UINT levels, DWORD usage, D3DFORMAT format, D3DPOOL pool, IDirect3DCubeTexture9 **out, HANDLE *) override {
        if (!out) return D3DERR_INVALIDCALL;
        Texture *t; HRESULT hr = make_texture(edge, edge, levels, usage, format, true, &t, pool);
        if (FAILED(hr)) return hr;
        CubeTexture *c = new CubeTexture(); c->t = t;
        *out = c; return S_OK;
    }
    // D3D9 multisample type -> sample count the GPU has (NONMASKABLE: quality level q = the q-th supported count)
    static uint32_t samples_of(D3DMULTISAMPLE_TYPE t, DWORD q) {
        if (t == D3DMULTISAMPLE_NONMASKABLE) { int n = 2 << q; return (uint32_t)mtlr_max_samples(n); }
        return t >= 2 ? (uint32_t)mtlr_max_samples((int)t) : 1;
    }
    HRESULT standalone_surface(UINT w, UINT h, D3DFORMAT format, DWORD usage, IDirect3DSurface9 **out, uint32_t samples = 1, int force_scale = -1) {
        if (!out) return D3DERR_INVALIDCALL;
        Fmt f = fmt_of(format);
        Surface *s = new Surface();
        s->dev = this; s->format = format; s->w = w; s->h = h; s->usage = usage; s->owns = true; s->samples = samples ? samples : 1;
        if ((uint32_t)format == FCC_NULL) s->null_rt = true;
        else {
            if (!f.mtl) { char b[8]; rt_log("[d3dm] surface format %s not supported", fmt_name(format, b)); delete s; return D3DERR_INVALIDCALL; }
            MtlTexDesc d; memset(&d, 0, sizeof d);
            d.type = MTLR_TEX_2D; d.levels = 1; d.samples = (uint8_t)s->samples; d.usage = MTLR_USE_SAMPLE | MTLR_USE_TARGET;
            d.swizzle = f.swizzle; d.format = f.mtl; d.width = w; d.height = h; d.depth = 1;
            s->pw = w; s->ph = h;
            if (force_scale != 0 && (force_scale == 1 ? (s->pw = std::max(1u, (uint32_t)lroundf(w * rscale)), s->ph = std::max(1u, (uint32_t)lroundf(h * rscale)), true)
                                                      : scaled_size(w, h, usage, &s->pw, &s->ph))) {
                s->scaled = true; d.width = s->pw; d.height = s->ph;
                // temporal upscaling is the scene's anti-aliasing: its targets aren't multisampled (MetalFX and the motion
                // vectors read their depth texel for texel; and 4x MSAA under it is GPU time for nothing)
                if (temporal_wanted() && s->samples > 1) {
                    static int n; if (n++ < 2) rt_log("[d3dm] temporal upscaling: the scene's %ux%u %ux multisampled %s isn't multisampled", w, h, s->samples, (usage & D3DUSAGE_DEPTHSTENCIL) ? "depth" : "target");
                    s->samples = 1; d.samples = 1;
                }
            }
            s->tex = mtlr_tex_create(&d);
            if (s->samples > 1) rt_log("[d3dm] %ux%u %s surface, %ux multisampled", w, h, (usage & D3DUSAGE_DEPTHSTENCIL) ? "depth" : "color", s->samples);
        }
        *out = s; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateDepthStencilSurface(UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE ms, DWORD q, WINBOOL, IDirect3DSurface9 **out, HANDLE *) override {
        return standalone_surface(w, h, f, D3DUSAGE_DEPTHSTENCIL, out, samples_of(ms, q));
    }
    HRESULT STDMETHODCALLTYPE CreateRenderTarget(UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE ms, DWORD q, WINBOOL, IDirect3DSurface9 **out, HANDLE *) override {
        // UE3 makes every render target multisampled when MSAA is on, the small post-process ones (bloom, blur) too,
        // and resolves each after use: multisampling them costs GPU time and bandwidth for no visible gain, so only
        // targets the size of the screen are (RT_D3DM_MSAA_ALL=1: all, as asked)
        uint32_t n = samples_of(ms, q);
        static int all = -1; if (all < 0) all = getenv("RT_D3DM_MSAA_ALL") != nullptr;
        if (n > 1 && !all && (w < pp.BackBufferWidth || h < pp.BackBufferHeight)) n = 1;
        return standalone_surface(w, h, f, D3DUSAGE_RENDERTARGET, out, n);
    }
    // StretchRect: copies between surfaces (scaled with the filter asked for), and resolves multisampled ones
    HRESULT STDMETHODCALLTYPE StretchRect(IDirect3DSurface9 *src, const RECT *sr, IDirect3DSurface9 *dst, const RECT *dr, D3DTEXTUREFILTERTYPE filter) override {
        Surface *a = static_cast<Surface *>(src), *b = static_cast<Surface *>(dst);
        if (!a || !b || !a->tex || !b->tex) return D3DERR_INVALIDCALL;
        if (a->level || a->face || b->level || b->face) {   // texture levels other than 0 and cube faces: not needed so far
            static int n; if (n++ < 3) rt_log("[d3dm] StretchRect of a mip level or cube face: not supported");
            return S_OK;
        }
        int s4[4] = {0, 0, (int)a->w, (int)a->h}, d4[4] = {0, 0, (int)b->w, (int)b->h};
        if (sr) { s4[0] = (int)sr->left; s4[1] = (int)sr->top; s4[2] = (int)sr->right; s4[3] = (int)sr->bottom; }
        if (dr) { d4[0] = (int)dr->left; d4[1] = (int)dr->top; d4[2] = (int)dr->right; d4[3] = (int)dr->bottom; }
        scale_rect(a, s4); scale_rect(b, d4);
        static int n; if (n++ < 4 || n % 20000 == 0)
            rt_log("[d3dm] StretchRect %ux%u (%ux) -> %ux%u: %s (%d so far)", a->w, a->h, a->samples, b->w, b->h, a->samples > 1 ? "resolve" : "copy", n);
        if (a->samples > 1) mtlr_resolve(a->tex, s4, b->tex, d4);
        else mtlr_copy(a->tex, s4, b->tex, d4, filter != D3DTEXF_POINT);
        return S_OK;
    }
    // an offscreen plain surface: a one-level texture's surface, so it locks like one (the surface holds the texture's
    // reference: its Release releases the texture). Fallout: New Vegas reads render targets back through these
    // (GetRenderTargetData) when the player takes control in Doc Mitchell's house.
    HRESULT STDMETHODCALLTYPE CreateOffscreenPlainSurface(UINT w, UINT h, D3DFORMAT f, D3DPOOL pool, IDirect3DSurface9 **out, HANDLE *) override {
        if (!out || !w || !h) return D3DERR_INVALIDCALL;
        Texture *t; HRESULT hr = make_texture(w, h, 1, 0, f, false, &t, pool);
        if (FAILED(hr)) { char b[8]; rt_log("[d3dm] CreateOffscreenPlainSurface %ux%u %s failed", w, h, fmt_name(f, b)); return hr; }
        *out = t->surface(0, 0);
        static int n; if (n++ < 3) { char b[8]; rt_log("[d3dm] offscreen plain surface %ux%u %s", w, h, fmt_name(f, b)); }
        return S_OK;
    }
    // GetRenderTargetData: a render target's contents into a surface the CPU locks (copied on the GPU; the lock then
    // reads the level back)
    HRESULT STDMETHODCALLTYPE GetRenderTargetData(IDirect3DSurface9 *src, IDirect3DSurface9 *dst) override {
        Surface *a = static_cast<Surface *>(src), *b = static_cast<Surface *>(dst);
        if (!a || !b || !a->tex || !b->tex) return D3DERR_INVALIDCALL;
        int s4[4] = {0, 0, (int)a->w, (int)a->h}, d4[4] = {0, 0, (int)b->w, (int)b->h};
        scale_rect(a, s4); scale_rect(b, d4);
        if (a->samples > 1) mtlr_resolve(a->tex, s4, b->tex, d4);
        else mtlr_copy(a->tex, s4, b->tex, d4, a->scaled != b->scaled);
        if (b->owner) {
            uint32_t sk = b->level + b->face * b->owner->levels;
            if (sk < b->owner->written.size()) b->owner->written[sk] = 1;
            if (sk < b->owner->shadow.size()) b->owner->shadow[sk].clear();   // the CPU copy is stale now
        }
        static int n; if (n++ < 3) rt_log("[d3dm] GetRenderTargetData %ux%u -> %ux%u", a->w, a->h, b->w, b->h);
        return S_OK;
    }
    template <class B> HRESULT make_buffer(B *b, UINT len, DWORD usage, D3DPOOL pool) {
        b->dev = this; b->size = len ? len : 1; b->usage = usage; b->pool = pool;
        b->addr = gmalloc(b->alloc_size());
        if (!b->addr) { rt_log("[d3dm] out of guest memory for a %u-byte buffer", len); delete b; return D3DERR_OUTOFVIDEOMEMORY; }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateVertexBuffer(UINT len, DWORD usage, DWORD fvf, D3DPOOL pool, IDirect3DVertexBuffer9 **out, HANDLE *) override {
        if (!out) return D3DERR_INVALIDCALL;
        VertexBuffer *b = new VertexBuffer(); b->fvf = fvf;
        HRESULT hr = make_buffer(b, len, usage, pool); if (FAILED(hr)) return hr;
        *out = b; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateIndexBuffer(UINT len, DWORD usage, D3DFORMAT f, D3DPOOL pool, IDirect3DIndexBuffer9 **out, HANDLE *) override {
        if (!out) return D3DERR_INVALIDCALL;
        IndexBuffer *b = new IndexBuffer(); b->ifmt = f;
        HRESULT hr = make_buffer(b, len, usage, pool); if (FAILED(hr)) return hr;
        *out = b; return S_OK;
    }
    static uint8_t decl_format(BYTE t, bool *ok) {
        *ok = true;
        switch (t) {
        case D3DDECLTYPE_FLOAT1: return MTLR_VF_FLOAT; case D3DDECLTYPE_FLOAT2: return MTLR_VF_FLOAT2;
        case D3DDECLTYPE_FLOAT3: return MTLR_VF_FLOAT3; case D3DDECLTYPE_FLOAT4: return MTLR_VF_FLOAT4;
        case D3DDECLTYPE_D3DCOLOR: return MTLR_VF_UCHAR4N_BGRA; case D3DDECLTYPE_UBYTE4: return MTLR_VF_UCHAR4;
        case D3DDECLTYPE_SHORT2: return MTLR_VF_SHORT2; case D3DDECLTYPE_SHORT4: return MTLR_VF_SHORT4;
        case D3DDECLTYPE_UBYTE4N: return MTLR_VF_UCHAR4N; case D3DDECLTYPE_SHORT2N: return MTLR_VF_SHORT2N;
        case D3DDECLTYPE_SHORT4N: return MTLR_VF_SHORT4N; case D3DDECLTYPE_USHORT2N: return MTLR_VF_USHORT2N;
        case D3DDECLTYPE_USHORT4N: return MTLR_VF_USHORT4N; case D3DDECLTYPE_DEC3N: return MTLR_VF_INT1010102N;
        case D3DDECLTYPE_UDEC3: return MTLR_VF_UINT1010102N;   // unnormalized in D3D: rare, approximated
        case D3DDECLTYPE_FLOAT16_2: return MTLR_VF_HALF2; case D3DDECLTYPE_FLOAT16_4: return MTLR_VF_HALF4;
        default: *ok = false; return MTLR_VF_FLOAT4;
        }
    }
    HRESULT STDMETHODCALLTYPE CreateVertexDeclaration(const D3DVERTEXELEMENT9 *e, IDirect3DVertexDeclaration9 **out) override {
        if (!e || !out) return D3DERR_INVALIDCALL;
        VertexDecl *d = new VertexDecl(); d->dev = this;
        MtlVertexElement m[32]; int n = 0;
        for (; e->Stream != 0xFF && n < 64; e++) {
            d->els.push_back(*e);
            bool ok; uint8_t f = decl_format(e->Type, &ok);
            if (!ok || n >= 32) continue;
            m[n++] = MtlVertexElement{(uint8_t)e->Stream, (uint8_t)e->Offset, f, e->Usage, e->UsageIndex};
        }
        d->els.push_back(D3DVERTEXELEMENT9{0xFF, 0, D3DDECLTYPE_UNUSED, 0, 0, 0});
        d->layout = mtlr_vertex_layout(m, n);
        *out = d; return S_OK;
    }
    template <class S> HRESULT make_shader(const DWORD *f, S **out) {
        if (!f || !out) return D3DERR_INVALIDCALL;
        S *s = new S(); s->dev = this;
        uint32_t n = sm3_length((const uint32_t *)f);
        s->tokens.assign((const uint32_t *)f, (const uint32_t *)f + n);
        s->hash = mtlr_shader_add(s->tokens.data(), n);
        *out = s; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateVertexShader(const DWORD *f, IDirect3DVertexShader9 **out) override { VertexShader *s; HRESULT hr = make_shader(f, &s); if (SUCCEEDED(hr)) *out = s; return hr; }
    HRESULT STDMETHODCALLTYPE CreatePixelShader(const DWORD *f, IDirect3DPixelShader9 **out) override { PixelShader *s; HRESULT hr = make_shader(f, &s); if (SUCCEEDED(hr)) *out = s; return hr; }
    HRESULT STDMETHODCALLTYPE CreateQuery(D3DQUERYTYPE t, IDirect3DQuery9 **out) override {
        if (t != D3DQUERYTYPE_OCCLUSION && t != D3DQUERYTYPE_EVENT) return D3DERR_NOTAVAILABLE;
        if (!out) return S_OK;   // a support probe
        Query *q = new Query(); q->dev = this; q->type = t;
        *out = q; return S_OK;
    }

    // ---- binding ----
    template <class T> static void swap_ref(T *&slot, T *v) { if (v) v->AddRef(); if (slot) slot->Release(); slot = v; }
    HRESULT STDMETHODCALLTYPE SetRenderTarget(DWORD i, IDirect3DSurface9 *s) override {
        if (i >= 4 || (i == 0 && !s)) return D3DERR_INVALIDCALL;
        swap_ref(rt[i], static_cast<Surface *>(s));
        dirty_targets = true;
        if (i == 0) {   // D3D9: setting render target 0 resets the viewport and scissor to the whole target
            D3DVIEWPORT9 v = {0, 0, rt[0]->w, rt[0]->h, 0.f, 1.f};
            SetViewport(&v);
            scissor = RECT{0, 0, (LONG)rt[0]->w, (LONG)rt[0]->h}; dirty_scissor = true;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetRenderTarget(DWORD i, IDirect3DSurface9 **out) override {
        if (i >= 4 || !out) return D3DERR_INVALIDCALL;
        *out = rt[i]; if (!rt[i]) return D3DERR_NOTFOUND;
        rt[i]->AddRef(); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetDepthStencilSurface(IDirect3DSurface9 *s) override { swap_ref(ds, static_cast<Surface *>(s)); dirty_targets = true; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetDepthStencilSurface(IDirect3DSurface9 **out) override {
        if (!out) return D3DERR_INVALIDCALL;
        *out = ds; if (!ds) return D3DERR_NOTFOUND;
        ds->AddRef(); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetViewport(const D3DVIEWPORT9 *v) override {
        if (!v) return D3DERR_INVALIDCALL;
        vp = *v;
        apply_viewport();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetViewport(D3DVIEWPORT9 *v) override { if (!v) return D3DERR_INVALIDCALL; *v = vp; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetScissorRect(const RECT *r) override { if (!r) return D3DERR_INVALIDCALL; scissor = *r; dirty_scissor = true; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetScissorRect(RECT *r) override { if (!r) return D3DERR_INVALIDCALL; *r = scissor; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetRenderState(D3DRENDERSTATETYPE s, DWORD v) override {
        if ((uint32_t)s >= 256) return S_OK;   // vendor hacks outside the range: ignored
        if (rs[s] == v) return S_OK;
        rs[s] = v;
        switch (s) {
        case D3DRS_ALPHABLENDENABLE: case D3DRS_SRCBLEND: case D3DRS_DESTBLEND: case D3DRS_BLENDOP: case D3DRS_SEPARATEALPHABLENDENABLE:
        case D3DRS_SRCBLENDALPHA: case D3DRS_DESTBLENDALPHA: case D3DRS_BLENDOPALPHA: case D3DRS_BLENDFACTOR:
        case D3DRS_COLORWRITEENABLE: case D3DRS_COLORWRITEENABLE1: case D3DRS_COLORWRITEENABLE2: case D3DRS_COLORWRITEENABLE3:
            dirty_blend = true; break;
        case D3DRS_ZENABLE: case D3DRS_ZWRITEENABLE: case D3DRS_ZFUNC: case D3DRS_STENCILENABLE: case D3DRS_STENCILFAIL: case D3DRS_STENCILZFAIL:
        case D3DRS_STENCILPASS: case D3DRS_STENCILFUNC: case D3DRS_STENCILREF: case D3DRS_STENCILMASK: case D3DRS_STENCILWRITEMASK:
        case D3DRS_TWOSIDEDSTENCILMODE: case D3DRS_CCW_STENCILFAIL: case D3DRS_CCW_STENCILZFAIL: case D3DRS_CCW_STENCILPASS: case D3DRS_CCW_STENCILFUNC:
            dirty_ds = true; break;
        case D3DRS_CULLMODE: case D3DRS_FILLMODE: case D3DRS_DEPTHBIAS: case D3DRS_SLOPESCALEDEPTHBIAS: dirty_rs = true; break;
        case D3DRS_ALPHATESTENABLE: case D3DRS_ALPHAFUNC: case D3DRS_ALPHAREF: dirty_alpha = true; break;
        case D3DRS_SRGBWRITEENABLE: dirty_targets = true; break;
        case D3DRS_SCISSORTESTENABLE: dirty_scissor = true; break;
        default: break;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetRenderState(D3DRENDERSTATETYPE s, DWORD *v) override {
        if ((uint32_t)s >= 256 || !v) return D3DERR_INVALIDCALL;
        *v = rs[s]; return S_OK;
    }
    static int sampler_slot(DWORD s) { return s < 16 ? (int)s : s >= D3DVERTEXTEXTURESAMPLER0 && s <= D3DVERTEXTEXTURESAMPLER3 ? (int)(s - D3DVERTEXTEXTURESAMPLER0 + 16) : -1; }
    HRESULT STDMETHODCALLTYPE SetSamplerState(DWORD s, D3DSAMPLERSTATETYPE t, DWORD v) override {
        int i = sampler_slot(s);
        if (i < 0 || (uint32_t)t >= 14) return D3DERR_INVALIDCALL;
        if (ss[i][t] != v) { ss[i][t] = v; dirty_samplers |= 1u << i; }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetSamplerState(DWORD s, D3DSAMPLERSTATETYPE t, DWORD *v) override {
        int i = sampler_slot(s);
        if (i < 0 || (uint32_t)t >= 14 || !v) return D3DERR_INVALIDCALL;
        *v = ss[i][t]; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetTexture(DWORD s, IDirect3DBaseTexture9 *t) override {
        int i = sampler_slot(s);
        if (i < 0) return D3DERR_INVALIDCALL;
        if (textures[i] == t) return S_OK;
        swap_ref(textures[i], t);
        dirty_samplers |= 1u << i;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetTexture(DWORD s, IDirect3DBaseTexture9 **out) override {
        int i = sampler_slot(s);
        if (i < 0 || !out) return D3DERR_INVALIDCALL;
        *out = textures[i]; if (*out) (*out)->AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetVertexDeclaration(IDirect3DVertexDeclaration9 *d) override { fvf = 0; swap_ref(decl, static_cast<VertexDecl *>(d)); return S_OK; }
    HRESULT STDMETHODCALLTYPE GetVertexDeclaration(IDirect3DVertexDeclaration9 **out) override { if (!out) return D3DERR_INVALIDCALL; *out = decl; if (decl) decl->AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE SetFVF(DWORD f) override { fvf = f; if (f) swap_ref(decl, ff_decl(f)); return S_OK; }   // replaces the declaration, as in D3D9
    HRESULT STDMETHODCALLTYPE GetFVF(DWORD *f) override { if (f) *f = fvf; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetVertexShader(IDirect3DVertexShader9 *s) override { swap_ref(vs, static_cast<VertexShader *>(s)); return S_OK; }
    HRESULT STDMETHODCALLTYPE GetVertexShader(IDirect3DVertexShader9 **out) override { if (!out) return D3DERR_INVALIDCALL; *out = vs; if (vs) vs->AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE SetPixelShader(IDirect3DPixelShader9 *s) override { swap_ref(ps, static_cast<PixelShader *>(s)); return S_OK; }
    HRESULT STDMETHODCALLTYPE GetPixelShader(IDirect3DPixelShader9 **out) override { if (!out) return D3DERR_INVALIDCALL; *out = ps; if (ps) ps->AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantF(UINT r, const float *v, UINT n) override {
        if (!v || r + n > 256) return D3DERR_INVALIDCALL;
        memcpy(vshadow[r], v, n * 16);   // (a fixed-function draw borrows c254/c255 and puts them back from here)
        mtlr_set_consts(SM3_STAGE_VERTEX, (int)r, v, (int)n); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantF(UINT r, const float *v, UINT n) override { if (!v || r + n > 224) return D3DERR_INVALIDCALL; mtlr_set_consts(SM3_STAGE_PIXEL, (int)r, v, (int)n); return S_OK; }
    HRESULT set_bools(int stage, UINT r, const WINBOOL *v, UINT n) {
        if (!v || r + n > 16) return D3DERR_INVALIDCALL;
        for (UINT i = 0; i < n; i++) bools[stage][r + i] = v[i] ? 1 : 0;
        mtlr_set_bools(stage, bools[stage]);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantB(UINT r, const WINBOOL *v, UINT n) override { return set_bools(SM3_STAGE_VERTEX, r, v, n); }
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantB(UINT r, const WINBOOL *v, UINT n) override { return set_bools(SM3_STAGE_PIXEL, r, v, n); }
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantI(UINT, const int *, UINT) override { return S_OK; }   // no BL:R shader reads them
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantI(UINT, const int *, UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetStreamSource(UINT i, IDirect3DVertexBuffer9 *b, UINT off, UINT stride) override {
        if (i >= 16) return D3DERR_INVALIDCALL;
        if (streams[i].vb != b) swap_ref(streams[i].vb, static_cast<VertexBuffer *>(b));
        streams[i].off = off; streams[i].stride = stride;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStreamSource(UINT i, IDirect3DVertexBuffer9 **out, UINT *off, UINT *stride) override {
        if (i >= 16 || !out) return D3DERR_INVALIDCALL;
        *out = streams[i].vb; if (*out) (*out)->AddRef();
        if (off) *off = streams[i].off;
        if (stride) *stride = streams[i].stride;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetStreamSourceFreq(UINT i, UINT f) override { if (i >= 16) return D3DERR_INVALIDCALL; streams[i].freq = f; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetStreamSourceFreq(UINT i, UINT *f) override { if (i >= 16 || !f) return D3DERR_INVALIDCALL; *f = streams[i].freq; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetIndices(IDirect3DIndexBuffer9 *b) override { if (ib != b) swap_ref(ib, static_cast<IndexBuffer *>(b)); return S_OK; }
    HRESULT STDMETHODCALLTYPE GetIndices(IDirect3DIndexBuffer9 **out) override { if (!out) return D3DERR_INVALIDCALL; *out = ib; if (ib) ib->AddRef(); return S_OK; }

    // ---- frame ----
    HRESULT STDMETHODCALLTYPE TestCooperativeLevel() override { return S_OK; }
    UINT STDMETHODCALLTYPE GetAvailableTextureMem() override { return 0x7FC00000u; }
    HRESULT STDMETHODCALLTYPE EvictManagedResources() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE BeginScene() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE EndScene() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Clear(DWORD, const D3DRECT *, DWORD flags, D3DCOLOR c, float z, DWORD stencil) override {
        flush_state();
        float col[4] = {((c >> 16) & 255) / 255.f, ((c >> 8) & 255) / 255.f, (c & 255) / 255.f, (c >> 24) / 255.f};
        int f = ((flags & D3DCLEAR_TARGET) ? MTLR_CLEAR_COLOR : 0) | ((flags & D3DCLEAR_ZBUFFER) ? MTLR_CLEAR_DEPTH : 0) | ((flags & D3DCLEAR_STENCIL) ? MTLR_CLEAR_STENCIL : 0);
        if (capture == 1) rt_log("[cap] clear 0x%lx color %08x z %.3f rt %u ds %u vp %lu,%lu %lux%lu", (unsigned long)flags, (unsigned)c, z, rt[0] ? rt[0]->tex : 0, ds ? ds->tex : 0,
                                 (unsigned long)vp.X, (unsigned long)vp.Y, (unsigned long)vp.Width, (unsigned long)vp.Height);
        if (taa && (flags & D3DCLEAR_ZBUFFER) && !(flags & D3DCLEAR_TARGET)) {
            Surface *zs = depth_for_targets();
            if (zs && zs->scaled && zs->tex && zs->tex == scene_depth) {
                const MtlTexDesc *d = mtlr_tex_desc(zs->tex);
                if (d && (!world_depth || wd_w != d->width || wd_h != d->height || wd_fmt != d->format)) {
                    if (world_depth) mtlr_tex_destroy(world_depth);
                    MtlTexDesc c = *d; c.levels = 1; c.usage = MTLR_USE_SAMPLE | MTLR_USE_TARGET;
                    world_depth = mtlr_tex_create(&c); wd_w = d->width; wd_h = d->height; wd_fmt = d->format;
                }
                if (world_depth && d) {
                    int r4[4] = {0, 0, (int)d->width, (int)d->height};
                    mtlr_copy(zs->tex, r4, world_depth, r4, 0);
                    world_depth_frame = frames;
                    world_vp_ok = rt_game_view_proj(world_vp);
                    world_cam_ok = rt_game_camera(world_pos, world_cam);
                }
            }
        }
        if (f) mtlr_clear(f, col, z, (uint8_t)stencil);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Present(const RECT *, const RECT *, HWND, const RGNDATA *) override {
        // debugging: a file "bb.req" in RT_SHOT_DIR dumps the back buffer there (rt_<n>_<w>x<h>_f80.ppm) at the next present
        if (const char *dir = getenv("RT_SHOT_DIR"); dir && frames % 30 == 0) {
            char req[1100]; snprintf(req, sizeof req, "%s/bb.req", dir);
            if (access(req, F_OK) == 0) { unlink(req); setenv("RT_METAL_DUMP_BB", "1", 1); mtlr_debug_dump(dir); }
            snprintf(req, sizeof req, "%s/frame.req", dir);
            if (access(req, F_OK) == 0) { unlink(req); capture = 2; g_cap = 1; }
            snprintf(req, sizeof req, "%s/rts.req", dir);   // "rts.req": every render target
            if (access(req, F_OK) == 0) { unlink(req); unsetenv("RT_METAL_DUMP_BB"); mtlr_debug_dump(dir); }
        }
        if (capture) { rt_log("[cap] ---- present"); capture--; g_cap = capture > 0; }
        static int novsync = -1; if (novsync < 0) novsync = getenv("RT_D3DM_NOVSYNC") != nullptr;   // measuring: uncapped
        if (msbuf && backbuf) {
            int r[4] = {0, 0, (int)backbuf->w, (int)backbuf->h};
            mtlr_resolve(backbuf->tex, r, msbuf->tex, r);
        }
        mtlr_present(novsync || pp.PresentationInterval == D3DPRESENT_INTERVAL_IMMEDIATE ? 0 : 1);
        frames++; g_frame_no = frames;
        // temporal upscaling: on while the scene is scaled and the game gives its camera (RT_TAA=0: off); the next
        // frame's jitter, a Halton (2, 3) sequence of 8 sub-pixel offsets
        { static int off = -1, nojit = 0; if (off < 0) { const char *e = getenv("RT_TAA"); off = e && *e == '0'; }
          // debugging: "taa.cfg" in RT_SHOT_DIR ("taa=0|1 jitter=0|1"), read every 60 frames
          if (const char *dir = getenv("RT_SHOT_DIR"); dir && frames % 60 == 0) {
              char p[1100]; snprintf(p, sizeof p, "%s/taa.cfg", dir);
              if (FILE *f = fopen(p, "r")) { int a = -1, b = -1; char l[128] = "";
                  if (fgets(l, sizeof l, f)) { const char *t = strstr(l, "taa="), *j = strstr(l, "jitter="); if (t) a = atoi(t + 4); if (j) b = atoi(j + 7);
                      const char *sx = strstr(l, "jx="), *sy = strstr(l, "jy="), *mj = strstr(l, "mvjit="), *wc = strstr(l, "worldcam=");
                      if (wc) taa_world_cam = atoi(wc + 9);
                      if (const char *cl = strstr(l, "camlag=")) taa_camlag = atoi(cl + 7);
                      if (const char *mb = strstr(l, "mipbias=")) { float v = (float)atof(mb + 8); if (v != taa_mipbias) { taa_mipbias = v; dirty_samplers = ~0u; rt_log("[d3dm] taa.cfg: extra mip bias %g", v); } }
                      if (const char *af = strstr(l, "af=")) { int v = atoi(af + 3); if (v != force_af) { force_af = v; dirty_samplers = ~0u; rt_log("[d3dm] taa.cfg: forced anisotropic filtering %dx", v); } }
                      if (const char *ms = strstr(l, "mvsign=")) { float v = (float)atoi(ms + 7); if (v != mtlr_mv_sign) { mtlr_mv_sign = v; rt_log("[d3dm] taa.cfg: motion vector sign %g", v); } }
                      if (sx) taa_sx = atoi(sx + 3); if (sy) taa_sy = atoi(sy + 3); if (mj) taa_mvjit = atoi(mj + 6); }
                  fclose(f);
                  if (a >= 0 && off != !a) { off = !a; rt_log("[d3dm] taa.cfg: temporal %s", a ? "on" : "off"); }
                  if (b >= 0 && nojit != !b) { nojit = !b; rt_log("[d3dm] taa.cfg: jitter %s", b ? "on" : "off"); } }
          }
          float m[16];
          taa = !off && rscale < 1.f && rt_game_view_proj(m);
          auto halton = [](uint32_t i, uint32_t b) { float f = 1, r = 0; while (i) { f /= (float)b; r += f * (float)(i % b); i /= b; } return r; };
          uint32_t k = (uint32_t)(frames % 8) + 1;
          jit_x = taa && !nojit ? halton(k, 2) - 0.5f : 0; jit_y = taa && !nojit ? halton(k, 3) - 0.5f : 0; }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetBackBuffer(UINT, UINT i, D3DBACKBUFFER_TYPE, IDirect3DSurface9 **out) override {
        if (i != 0 || !out || !backbuf) return D3DERR_INVALIDCALL;
        backbuf->AddRef(); *out = backbuf; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Reset(D3DPRESENT_PARAMETERS *p) override;
    HRESULT STDMETHODCALLTYPE GetCreationParameters(D3DDEVICE_CREATION_PARAMETERS *p) override { if (!p) return D3DERR_INVALIDCALL; *p = cp; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetDirect3D(IDirect3D9 **out) override;
    HRESULT STDMETHODCALLTYPE GetDeviceCaps(D3DCAPS9 *c) override;
    HRESULT STDMETHODCALLTYPE GetDisplayMode(UINT, D3DDISPLAYMODE *m) override {
        if (!m) return D3DERR_INVALIDCALL;
        int w, h; rt_cocoa_screen_size(&w, &h);
        *m = D3DDISPLAYMODE{(UINT)w, (UINT)h, (UINT)rt_cocoa_refresh_hz(), D3DFMT_X8R8G8B8};
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetRasterStatus(UINT, D3DRASTER_STATUS *r) override { if (r) memset(r, 0, sizeof *r); return S_OK; }
    void STDMETHODCALLTYPE SetGammaRamp(UINT, DWORD, const D3DGAMMARAMP *g) override { if (g) mtlr_set_gamma((const uint16_t *)g); }
    HRESULT STDMETHODCALLTYPE ValidateDevice(DWORD *n) override { if (n) *n = 1; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetSoftwareVertexProcessing(WINBOOL) override { return S_OK; }
    WINBOOL STDMETHODCALLTYPE GetSoftwareVertexProcessing() override { return FALSE; }
    WINBOOL STDMETHODCALLTYPE ShowCursor(WINBOOL) override { return FALSE; }
    HRESULT STDMETHODCALLTYPE SetDialogBoxMode(WINBOOL) override { return S_OK; }
    // fixed-function state is recorded nowhere (shaders only): accepted so engines that set it at startup carry on
    HRESULT STDMETHODCALLTYPE SetTextureStageState(DWORD st, D3DTEXTURESTAGESTATETYPE t, DWORD v) override {
        tss_defaults(); if (st < 8 && (DWORD)t < 33) tss[st][t] = v; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetTextureStageState(DWORD st, D3DTEXTURESTAGESTATETYPE t, DWORD *v) override {
        tss_defaults(); if (!v || st >= 8 || (DWORD)t >= 33) return D3DERR_INVALIDCALL; *v = tss[st][t]; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetTransform(D3DTRANSFORMSTATETYPE, const D3DMATRIX *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetMaterial(const D3DMATERIAL9 *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetLight(DWORD, const D3DLIGHT9 *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE LightEnable(DWORD, WINBOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetClipPlane(DWORD, const float *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetNPatchMode(float) override { return S_OK; }
};

// ---- the out-of-line pieces ----
Surface *Texture::surface(uint32_t face, uint32_t l) {
    uint32_t k = l + face * levels;
    if (!surfaces[k]) {
        Surface *s = new Surface();
        s->dev = dev; s->container = this; s->owner = this; s->tex = tex; s->format = format; s->w = lw(l); s->h = lh(l); s->level = l; s->face = face;
        s->usage = usage; s->null_rt = (uint32_t)format == FCC_NULL;
        s->scaled = scaled && l == 0; s->pw = s->scaled ? pw : s->w; s->ph = s->scaled ? ph : s->h;
        surfaces[k] = s;
    }
    return surfaces[k];
}
HRESULT STDMETHODCALLTYPE Surface::LockRect(D3DLOCKED_RECT *lr, const RECT *r, DWORD flags) {
    if (!owner) return d3dm_unimpl("Surface9::LockRect (a surface that isn't a texture level)");
    return owner->lock(face, level, lr, r, flags);
}
HRESULT STDMETHODCALLTYPE Surface::UnlockRect() {
    if (!owner) return D3DERR_INVALIDCALL;
    return owner->unlock(face, level);
}
// Locks that keep a level's earlier contents (glyph caches updated in place, data textures, mips copied between
// textures by streaming) need what was written before. Small levels (up to 1 MiB) keep a CPU copy of everything
// written through locks, so those locks cost a memcpy; larger ones are read back from the GPU (a full GPU sync).
static const uint32_t SHADOW_MAX = 1u << 20;
HRESULT Texture::lock(uint32_t face, uint32_t l, D3DLOCKED_RECT *lr, const RECT *r, DWORD flags) {
    if (l >= levels || !lr) return D3DERR_INVALIDCALL;
    int x = 0, y = 0, rw = (int)lw(l), rh = (int)lh(l);
    if (r) { x = (int)r->left; y = (int)r->top; rw = (int)(r->right - r->left); rh = (int)(r->bottom - r->top); }
    uint32_t bw = f.block;
    uint32_t bx = ((uint32_t)rw + bw - 1) / bw, by = ((uint32_t)rh + bw - 1) / bw;
    uint32_t pitch = bx * f.bytes, bytes = pitch * by;
    uint32_t g = gmalloc(bytes ? bytes : 16);
    if (!g) return D3DERR_OUTOFVIDEOMEMORY;
    uint32_t sk = l + face * levels;
    if (shadow.size() < written.size()) shadow.resize(written.size());
    if (!(flags & D3DLOCK_DISCARD) && tex && sk < written.size() && written[sk]) {
        uint32_t fp = ((lw(l) + bw - 1) / bw) * f.bytes, frows = (lh(l) + bw - 1) / bw;
        std::vector<uint8_t> tmp;
        const uint8_t *src;
        if (shadow[sk].size() == (size_t)fp * frows) src = shadow[sk].data();
        else {
            tmp.resize((size_t)fp * frows);
            mtlr_tex_download(tex, (int)face, (int)l, tmp.data(), fp);
            if (tmp.size() <= SHADOW_MAX) { shadow[sk] = tmp; src = shadow[sk].data(); } else src = tmp.data();
            static int n; if (n++ < 5 || n % 100 == 0) rt_log("[d3dm] texture lock reads back level %u (%ux%u): %d so far", l, lw(l), lh(l), n);
        }
        uint32_t ox = ((uint32_t)x / bw) * f.bytes, oy = (uint32_t)y / bw;
        for (uint32_t row = 0; row < by && oy + row < frows; row++)
            memcpy((uint8_t *)G2H(g) + row * pitch, src + (size_t)(oy + row) * fp + ox, std::min(pitch, fp - ox));
    }
    locks.push_back(Lock2D{g, l | (face << 16), x, y, rw, rh, pitch, (flags & D3DLOCK_READONLY) != 0});
    lr->Pitch = (INT)pitch; lr->pBits = G2H(g);
    return S_OK;
}
HRESULT Texture::unlock(uint32_t face, uint32_t l) {
    uint32_t key = l | (face << 16);
    for (size_t i = 0; i < locks.size(); i++) {
        if (locks[i].key != key) continue;
        Lock2D k = locks[i];
        locks.erase(locks.begin() + (long)i);
        uint32_t sk = l + face * levels;
        if (!k.readonly && tex) {
            mtlr_tex_upload_rect(tex, (int)face, (int)l, k.x, k.y, k.w, k.h, G2H(k.guest), k.pitch);
            uint32_t bw = f.block, fp = ((lw(l) + bw - 1) / bw) * f.bytes, frows = (lh(l) + bw - 1) / bw;
            if (sk < written.size()) {
                if (shadow.size() < written.size()) shadow.resize(written.size());
                bool full = k.x == 0 && k.y == 0 && (uint32_t)k.w >= lw(l) && (uint32_t)k.h >= lh(l);
                size_t sz = (size_t)fp * frows;
                // keep the CPU copy current; a level written whole a second time (a texture the game keeps updating)
                // starts one, so textures uploaded once cost no memory for it
                // managed textures keep a system-memory copy, as D3D9's managed pool does (DXVK too)
                if (shadow[sk].size() == sz || managed || (full && sz <= SHADOW_MAX && written[sk])) {
                    if (shadow[sk].size() != sz) shadow[sk].assign(sz, 0);
                    uint32_t ox = ((uint32_t)k.x / bw) * f.bytes, oy = (uint32_t)k.y / bw, rows = ((uint32_t)k.h + bw - 1) / bw;
                    for (uint32_t row = 0; row < rows && oy + row < frows; row++)
                        memcpy(shadow[sk].data() + (size_t)(oy + row) * fp + ox, (uint8_t *)G2H(k.guest) + row * k.pitch, std::min(k.pitch, fp - ox));
                }
                written[sk] = 1;
            }
        }
        gfree(k.guest);
        return S_OK;
    }
    return D3DERR_INVALIDCALL;
}

// The game's camera for temporal upscaling: its world-to-clip matrix (row-major, clip = M (x, y, z, 1), D3D clip
// space: depth z/w in 0..1), this frame's, unjittered. A game that can't tell returns 0 (spatial upscaling then).
extern "C" __attribute__((weak)) int rt_game_view_proj(float m[16]) { (void)m; return 0; }
// The size the game renders its 3D scene at, when it can tell: render scale then scales targets of that size too, not
// only the back buffer's (a game that letterboxes its scene into a back buffer of another shape). 0: not available.
extern "C" __attribute__((weak)) int rt_game_scene_size(uint32_t *w, uint32_t *h) { (void)w; (void)h; return 0; }
// The game's camera as a frame: position (world), dir, up and right (unit vectors), and its frustum (left, right,
// top, bottom at distance 1, near, far) such that clip x = (2 x - (r + l) d) / (r - l) of view coordinates (x right,
// y up, d along dir), D3D depth f (d - n) / ((f - n) d). Motion vectors come from it when the game gives it (more
// precise than inverting rt_game_view_proj's matrix); 0: not available.
extern "C" __attribute__((weak)) int rt_game_camera(double pos[3], float cam[15]) { (void)pos; (void)cam; return 0; }
static bool inverse4(const double a[16], double o[16]) {   // Gauss-Jordan, row-major
    double m[4][8];
    for (int r = 0; r < 4; r++) for (int c = 0; c < 8; c++) m[r][c] = c < 4 ? a[r * 4 + c] : (c - 4 == r ? 1.0 : 0.0);
    for (int c = 0; c < 4; c++) {
        int p = c; for (int r = c + 1; r < 4; r++) if (fabs(m[r][c]) > fabs(m[p][c])) p = r;
        if (fabs(m[p][c]) < 1e-30) return false;
        if (p != c) for (int k = 0; k < 8; k++) std::swap(m[p][k], m[c][k]);
        double iv = 1.0 / m[c][c]; for (int k = 0; k < 8; k++) m[c][k] *= iv;
        for (int r = 0; r < 4; r++) if (r != c) { double f = m[r][c]; if (f != 0) for (int k = 0; k < 8; k++) m[r][k] -= f * m[c][k]; }
    }
    for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) o[r * 4 + c] = m[r][c + 4];
    return true;
}
// the scene upscaled for the back buffer: temporal with the camera's motion (last frame's clip from this frame's,
// computed in double: world coordinates are large), else spatial
MtlTex Device::upscale_scene(Texture *x) {
    float mf[16]; double cur[16], inv[16];
    bool fp_frame = world_depth && world_depth_frame == frames;
    if (taa && scene_depth && fp_frame && world_vp_ok && taa_world_cam) {
        float late[16];
        static int n; if (n < 3 && rt_game_view_proj(late)) {
            bool same = !memcmp(late, world_vp, sizeof late); n++;
            rt_log("[d3dm] temporal: camera at the world's depth clear vs at the upscale: %s (row 2 %g %g %g %g / %g %g %g %g; row 3 w %g / %g)",
                   same ? "same" : "DIFFERENT", world_vp[8], world_vp[9], world_vp[10], world_vp[11], late[8], late[9], late[10], late[11], world_vp[15], late[15]);
        }
        memcpy(mf, world_vp, sizeof mf);
    } else if (!taa || !scene_depth || !rt_game_view_proj(mf)) { have_prev = false; return mtlr_scene_upscale(x->tex, x->w, x->h, 0, 0, nullptr, 0, 0, 1); }
    for (int i = 0; i < 16; i++) cur[i] = mf[i];
    bool reset = !have_prev || frames != prev_frame + 1 || !inverse4(cur, inv);
    double r[16] = {}; float rf[16];
    if (!reset) for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) for (int k = 0; k < 4; k++) r[i * 4 + j] += prev_vp[i * 4 + k] * inv[k * 4 + j];
    else for (int i = 0; i < 16; i++) r[i] = i % 5 == 0 ? 1.0 : 0.0;
    // a cut (a load, a teleport, a camera switch) is detected below from the camera's own motion when the game gives
    // its frame; without it, from the matrix: the screen's centre at a far depth (0.9999: hundreds of units away; depth
    // 0.5 is a couple of near planes out, which ordinary walking moved across the screen: half the frames reset)
    if (!reset && !world_cam_ok) {
        double c[4] = {r[3] + r[2] * 0.9999, r[7] + r[6] * 0.9999, 0, r[15] + r[14] * 0.9999};
        if (fabs(c[3]) < 1e-9 || fabs(c[0] / c[3]) > 0.5 || fabs(c[1] / c[3]) > 0.5) reset = true;
    }
    for (int i = 0; i < 16; i++) { rf[i] = (float)r[i]; prev_vp[i] = cur[i]; }
    have_prev = true; prev_frame = frames;
    static int n; if (n++ < 2) rt_log("[d3dm] temporal upscaling: jitter %.3f, %.3f%s", jit_x, jit_y, reset ? " (reset)" : "");
    static int env = 0;
    if (!env) { env = 1; if (const char *e = getenv("RT_TAA_JX")) taa_sx = atoi(e); if (const char *e = getenv("RT_TAA_JY")) taa_sy = atoi(e); }
    int sx = taa_sx, sy = taa_sy;
    mvj_x = taa_mvjit ? jit_x : 0; mvj_y = taa_mvjit ? jit_y : 0;
    bool fp = fp_frame;   // this frame cleared the world's depth for a first-person pass
    {   // debugging: what each frame's upscale had, every 300 frames
        static int nf, nreset, nfp, ncam, nnew; static uint64_t last_f;
        nf++; nreset += reset; nfp += fp; ncam += world_cam_ok; nnew += frames != last_f + 1; last_f = frames;
        if (nf == 3000) { rt_log("[d3dm] temporal, last 3000 upscales: %d resets, %d with the world depth saved, %d with its camera, %d not the next frame", nreset, nfp, ncam, nnew); nf = nreset = nfp = ncam = nnew = 0; }
    }
    // motion vectors from the camera's frame (this frame's as the world was drawn, and last frame's)
    double cpos[3]; float ccam[15]; static float mc[33];
    bool cam_ok = fp && world_cam_ok ? (memcpy(cpos, world_pos, sizeof cpos), memcpy(ccam, world_cam, sizeof ccam), true) : rt_game_camera(cpos, ccam);
    mtlr_motion_cam = nullptr;
    if (cam_ok && have_prev_cam) {   // a cut: the camera jumped (150+ units) or turned (45+ degrees) in one frame
        double dx = cpos[0] - prev_pos[0], dy = cpos[1] - prev_pos[1], dz = cpos[2] - prev_pos[2];
        float dd = ccam[0] * prev_cam[0] + ccam[1] * prev_cam[1] + ccam[2] * prev_cam[2];
        if (dx * dx + dy * dy + dz * dz > 150.0 * 150.0 || dd < 0.7f) reset = true;
    }
    if (cam_ok && taa_world_cam) {
        if (taa_camlag && have_prev_cam && have_prev2_cam && !reset) {   // the camera as read a frame late: last frame's for this one
            memcpy(mc, prev_cam, sizeof prev_cam); memcpy(mc + 15, prev2_cam, sizeof prev2_cam);
            for (int i = 0; i < 3; i++) mc[30 + i] = (float)(prev_pos[i] - prev2_pos[i]);
            mtlr_motion_cam = mc;
        } else if (have_prev_cam && !reset) {
            memcpy(mc, ccam, sizeof ccam); memcpy(mc + 15, prev_cam, sizeof prev_cam);
            for (int i = 0; i < 3; i++) mc[30 + i] = (float)(cpos[i] - prev_pos[i]);   // this camera's offset from the last
            mtlr_motion_cam = mc;
        }
        if (have_prev_cam) { memcpy(prev2_pos, prev_pos, sizeof prev_pos); memcpy(prev2_cam, prev_cam, sizeof prev_cam); have_prev2_cam = true; }
        memcpy(prev_pos, cpos, sizeof cpos); memcpy(prev_cam, ccam, sizeof ccam); have_prev_cam = true;
        { static int last = -1; if (last != taa_camlag) { last = taa_camlag; rt_log("[d3dm] temporal: camera lag %d", taa_camlag); } }
        static int n; if (n++ < 2) rt_log("[d3dm] temporal: motion vectors from the camera's frame (near %g, far %g)", ccam[13], ccam[14]);
    } else have_prev_cam = false;
    return mtlr_scene_upscale(x->tex, x->w, x->h, fp ? world_depth : scene_depth, fp ? scene_depth : 0, rf, (float)sx * jit_x, (float)sy * jit_y, reset);
}

// ---------------- IDirect3D9 ----------------
struct Direct3D : Obj<Def9> {
    bool matches(REFIID r) override { return r == __uuidof(IDirect3D9); }
    UINT STDMETHODCALLTYPE GetAdapterCount() override { return 1; }
    HRESULT STDMETHODCALLTYPE GetAdapterIdentifier(UINT a, DWORD, D3DADAPTER_IDENTIFIER9 *id) override {
        if (a || !id) return D3DERR_INVALIDCALL;
        memset(id, 0, sizeof *id);
        // the driver file an AMD card reports (AMD's 32-bit D3D9 user-mode driver): engines match it too (Fallout: New
        // Vegas picks its shader package by its prefix: "ati", "nv", "ig"; anything else gets the generic SM2 package)
        snprintf(id->Driver, sizeof id->Driver, "%s", "aticfx32.dll");
        snprintf(id->Description, sizeof id->Description, "%s", "AMD Radeon RX 6700 XT");
        snprintf(id->DeviceName, sizeof id->DeviceName, "%s", "\\\\.\\DISPLAY1");
        id->DriverVersion.QuadPart = 0x0006000E000A0000ull;   // 6.14.10.0
        id->VendorId = 0x1002; id->DeviceId = 0x73DF;          // what DXVK reports here (an AMD RX 6700 XT): engines pick D3D9 paths by vendor
        id->WHQLLevel = 1;
        return S_OK;
    }
    UINT STDMETHODCALLTYPE GetAdapterModeCount(UINT a, D3DFORMAT f) override { return a == 0 && (f == D3DFMT_X8R8G8B8 || f == D3DFMT_A8R8G8B8) ? (UINT)modes().size() : 0; }
    HRESULT STDMETHODCALLTYPE EnumAdapterModes(UINT a, D3DFORMAT f, UINT i, D3DDISPLAYMODE *m) override {
        if (a || !m || i >= GetAdapterModeCount(a, f)) return D3DERR_INVALIDCALL;
        *m = modes()[i]; m->Format = f; return S_OK;
    }
    static const std::vector<D3DDISPLAYMODE> &modes() {
        static std::vector<D3DDISPLAYMODE> v;
        if (v.empty()) {
            // up to the screen's real pixels (a Retina display's full resolution), not its size in points
            int sw, sh; rt_cocoa_screen_pixels(&sw, &sh); UINT hz = (UINT)rt_cocoa_refresh_hz();
            static const UINT list[][2] = {{640, 480}, {800, 600}, {1024, 768}, {1280, 720}, {1280, 800}, {1366, 768}, {1440, 900}, {1600, 900}, {1680, 1050},
                                           {1920, 1080}, {1920, 1200}, {2560, 1440}, {2560, 1600}, {3840, 2160}};
            for (auto &m : list) if ((int)m[0] <= sw && (int)m[1] <= sh) v.push_back(D3DDISPLAYMODE{m[0], m[1], hz, D3DFMT_X8R8G8B8});
            bool have = false; for (auto &m : v) if ((int)m.Width == sw && (int)m.Height == sh) have = true;
            if (!have) v.push_back(D3DDISPLAYMODE{(UINT)sw, (UINT)sh, hz, D3DFMT_X8R8G8B8});
        }
        return v;
    }
    HRESULT STDMETHODCALLTYPE GetAdapterDisplayMode(UINT a, D3DDISPLAYMODE *m) override {
        if (a || !m) return D3DERR_INVALIDCALL;
        int w, h; rt_cocoa_screen_size(&w, &h);
        *m = D3DDISPLAYMODE{(UINT)w, (UINT)h, (UINT)rt_cocoa_refresh_hz(), D3DFMT_X8R8G8B8};
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CheckDeviceType(UINT, D3DDEVTYPE, D3DFORMAT, D3DFORMAT, WINBOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE CheckDeviceFormat(UINT, D3DDEVTYPE, D3DFORMAT, DWORD usage, D3DRESOURCETYPE rt, D3DFORMAT f) override {
        Fmt x = fmt_of(f);
        HRESULT hr = S_OK;
        if ((uint32_t)f == FCC_NULL) hr = (usage & D3DUSAGE_RENDERTARGET) ? S_OK : D3DERR_NOTAVAILABLE;
        else if (!x.mtl) hr = D3DERR_NOTAVAILABLE;
        else if ((usage & D3DUSAGE_DEPTHSTENCIL) && !x.depth) hr = D3DERR_NOTAVAILABLE;
        else if ((usage & D3DUSAGE_RENDERTARGET) && (x.depth || x.block > 1 || f == D3DFMT_L8 || f == D3DFMT_A8L8 || f == D3DFMT_L16)) hr = D3DERR_NOTAVAILABLE;
        else if (x.depth && rt == D3DRTYPE_CUBETEXTURE) hr = D3DERR_NOTAVAILABLE;
        else if ((usage & D3DUSAGE_QUERY_VERTEXTEXTURE) && x.block > 1) hr = D3DERR_NOTAVAILABLE;
        char b[8];
        rt_log("[d3dm] CheckDeviceFormat %s usage 0x%x type %u -> %s", fmt_name(f, b), usage, (unsigned)rt, hr == S_OK ? "yes" : "no");
        return hr;
    }
    // multisampling: the sample counts the GPU supports (Apple GPUs: 2 and 4); NONMASKABLE offers them as quality levels
    HRESULT STDMETHODCALLTYPE CheckDeviceMultiSampleType(UINT, D3DDEVTYPE, D3DFORMAT f, WINBOOL, D3DMULTISAMPLE_TYPE t, DWORD *q) override {
        Fmt x = fmt_of(f);
        bool ok;
        DWORD levels = 1;
        if (t == D3DMULTISAMPLE_NONE) ok = true;
        else if (!x.mtl || x.block > 1) ok = false;
        else if (t == D3DMULTISAMPLE_NONMASKABLE) { levels = 0; for (int n = 2; n <= 8; n *= 2) if (mtlr_max_samples(n) == n) levels++; ok = levels > 0; }
        else ok = mtlr_max_samples((int)t) == (int)t;
        if (q) *q = ok ? levels : 0;
        static int n; if (n++ < 20) rt_log("[d3dm] CheckDeviceMultiSampleType %u -> %s", (unsigned)t, ok ? "yes" : "no");
        return ok ? S_OK : D3DERR_NOTAVAILABLE;
    }
    HRESULT STDMETHODCALLTYPE CheckDepthStencilMatch(UINT, D3DDEVTYPE, D3DFORMAT, D3DFORMAT, D3DFORMAT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE CheckDeviceFormatConversion(UINT, D3DDEVTYPE, D3DFORMAT, D3DFORMAT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetDeviceCaps(UINT, D3DDEVTYPE, D3DCAPS9 *c) override;
    HMONITOR STDMETHODCALLTYPE GetAdapterMonitor(UINT) override { return (HMONITOR)1; }
    HRESULT STDMETHODCALLTYPE CreateDevice(UINT, D3DDEVTYPE t, HWND focus, DWORD flags, D3DPRESENT_PARAMETERS *p, IDirect3DDevice9 **out) override {
        if (!p || !out) return D3DERR_INVALIDCALL;
        Device *d = new Device();
        d->d3d = this; AddRef();
        d->cp = D3DDEVICE_CREATION_PARAMETERS{0, t, focus, flags};
        d->hwnd = (uint32_t)(uintptr_t)(p->hDeviceWindow ? p->hDeviceWindow : focus);
        d->init_state();
        HRESULT hr = d->setup_output(p);
        if (FAILED(hr)) { d->Release(); return hr; }
        *out = d;
        return S_OK;
    }
};

HRESULT Direct3D::GetDeviceCaps(UINT, D3DDEVTYPE dt, D3DCAPS9 *c) {
    if (!c) return D3DERR_INVALIDCALL;
    memset(c, 0, sizeof *c);
    c->DeviceType = dt; c->AdapterOrdinal = 0;
    c->Caps = D3DCAPS_READ_SCANLINE;
    c->Caps2 = D3DCAPS2_FULLSCREENGAMMA | D3DCAPS2_DYNAMICTEXTURES;
    c->Caps3 = D3DCAPS3_ALPHA_FULLSCREEN_FLIP_OR_DISCARD | D3DCAPS3_LINEAR_TO_SRGB_PRESENTATION | D3DCAPS3_COPY_TO_VIDMEM | D3DCAPS3_COPY_TO_SYSTEMMEM;
    c->PresentationIntervals = D3DPRESENT_INTERVAL_DEFAULT | D3DPRESENT_INTERVAL_ONE | D3DPRESENT_INTERVAL_IMMEDIATE;
    c->CursorCaps = D3DCURSORCAPS_COLOR;
    c->DevCaps = D3DDEVCAPS_EXECUTESYSTEMMEMORY | D3DDEVCAPS_EXECUTEVIDEOMEMORY | D3DDEVCAPS_TLVERTEXSYSTEMMEMORY | D3DDEVCAPS_TLVERTEXVIDEOMEMORY |
                 D3DDEVCAPS_TEXTUREVIDEOMEMORY | D3DDEVCAPS_DRAWPRIMTLVERTEX | D3DDEVCAPS_CANRENDERAFTERFLIP | D3DDEVCAPS_TEXTURENONLOCALVIDMEM |
                 D3DDEVCAPS_DRAWPRIMITIVES2 | D3DDEVCAPS_DRAWPRIMITIVES2EX | D3DDEVCAPS_HWTRANSFORMANDLIGHT | D3DDEVCAPS_CANBLTSYSTONONLOCAL |
                 D3DDEVCAPS_HWRASTERIZATION | D3DDEVCAPS_PUREDEVICE;
    c->PrimitiveMiscCaps = D3DPMISCCAPS_MASKZ | D3DPMISCCAPS_CULLNONE | D3DPMISCCAPS_CULLCW | D3DPMISCCAPS_CULLCCW | D3DPMISCCAPS_COLORWRITEENABLE |
                           D3DPMISCCAPS_CLIPPLANESCALEDPOINTS | D3DPMISCCAPS_CLIPTLVERTS | D3DPMISCCAPS_TSSARGTEMP | D3DPMISCCAPS_BLENDOP |
                           D3DPMISCCAPS_INDEPENDENTWRITEMASKS | D3DPMISCCAPS_PERSTAGECONSTANT | D3DPMISCCAPS_FOGANDSPECULARALPHA |
                           D3DPMISCCAPS_SEPARATEALPHABLEND | D3DPMISCCAPS_MRTINDEPENDENTBITDEPTHS | D3DPMISCCAPS_MRTPOSTPIXELSHADERBLENDING |
                           D3DPMISCCAPS_FOGVERTEXCLAMPED | D3DPMISCCAPS_POSTBLENDSRGBCONVERT;
    c->RasterCaps = D3DPRASTERCAPS_DITHER | D3DPRASTERCAPS_ZTEST | D3DPRASTERCAPS_FOGVERTEX | D3DPRASTERCAPS_FOGTABLE | D3DPRASTERCAPS_MIPMAPLODBIAS |
                    D3DPRASTERCAPS_FOGRANGE | D3DPRASTERCAPS_ANISOTROPY | D3DPRASTERCAPS_WFOG | D3DPRASTERCAPS_ZFOG | D3DPRASTERCAPS_COLORPERSPECTIVE |
                    D3DPRASTERCAPS_SCISSORTEST | D3DPRASTERCAPS_SLOPESCALEDEPTHBIAS | D3DPRASTERCAPS_DEPTHBIAS | D3DPRASTERCAPS_MULTISAMPLE_TOGGLE;
    c->ZCmpCaps = 0xFF; c->AlphaCmpCaps = 0xFF;
    c->SrcBlendCaps = D3DPBLENDCAPS_ZERO | D3DPBLENDCAPS_ONE | D3DPBLENDCAPS_SRCCOLOR | D3DPBLENDCAPS_INVSRCCOLOR | D3DPBLENDCAPS_SRCALPHA |
                      D3DPBLENDCAPS_INVSRCALPHA | D3DPBLENDCAPS_DESTALPHA | D3DPBLENDCAPS_INVDESTALPHA | D3DPBLENDCAPS_DESTCOLOR |
                      D3DPBLENDCAPS_INVDESTCOLOR | D3DPBLENDCAPS_SRCALPHASAT | D3DPBLENDCAPS_BOTHSRCALPHA | D3DPBLENDCAPS_BOTHINVSRCALPHA |
                      D3DPBLENDCAPS_BLENDFACTOR;
    c->DestBlendCaps = c->SrcBlendCaps;
    c->ShadeCaps = D3DPSHADECAPS_COLORGOURAUDRGB | D3DPSHADECAPS_SPECULARGOURAUDRGB | D3DPSHADECAPS_ALPHAGOURAUDBLEND | D3DPSHADECAPS_FOGGOURAUD;
    c->TextureCaps = D3DPTEXTURECAPS_PERSPECTIVE | D3DPTEXTURECAPS_ALPHA | D3DPTEXTURECAPS_TEXREPEATNOTSCALEDBYSIZE | D3DPTEXTURECAPS_PROJECTED |
                     D3DPTEXTURECAPS_CUBEMAP | D3DPTEXTURECAPS_MIPMAP | D3DPTEXTURECAPS_MIPCUBEMAP;
    c->TextureFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MINFANISOTROPIC | D3DPTFILTERCAPS_MIPFPOINT |
                           D3DPTFILTERCAPS_MIPFLINEAR | D3DPTFILTERCAPS_MAGFPOINT | D3DPTFILTERCAPS_MAGFLINEAR | D3DPTFILTERCAPS_MAGFANISOTROPIC;
    c->CubeTextureFilterCaps = c->TextureFilterCaps;
    c->TextureAddressCaps = D3DPTADDRESSCAPS_WRAP | D3DPTADDRESSCAPS_MIRROR | D3DPTADDRESSCAPS_CLAMP | D3DPTADDRESSCAPS_BORDER |
                            D3DPTADDRESSCAPS_INDEPENDENTUV | D3DPTADDRESSCAPS_MIRRORONCE;
    c->LineCaps = D3DLINECAPS_TEXTURE | D3DLINECAPS_ZTEST | D3DLINECAPS_BLEND | D3DLINECAPS_ALPHACMP;
    c->MaxTextureWidth = c->MaxTextureHeight = 16384; c->MaxVolumeExtent = 2048;
    c->MaxTextureRepeat = 8192; c->MaxTextureAspectRatio = 8192; c->MaxAnisotropy = 16; c->MaxVertexW = 1e10f;
    c->GuardBandLeft = c->GuardBandTop = -32768.f; c->GuardBandRight = c->GuardBandBottom = 32768.f;
    c->StencilCaps = D3DSTENCILCAPS_KEEP | D3DSTENCILCAPS_ZERO | D3DSTENCILCAPS_REPLACE | D3DSTENCILCAPS_INCRSAT | D3DSTENCILCAPS_DECRSAT |
                     D3DSTENCILCAPS_INVERT | D3DSTENCILCAPS_INCR | D3DSTENCILCAPS_DECR | D3DSTENCILCAPS_TWOSIDED;
    c->FVFCaps = 8 | D3DFVFCAPS_PSIZE;
    c->MaxTextureBlendStages = 8; c->MaxSimultaneousTextures = 8;
    c->MaxUserClipPlanes = 6; c->MaxVertexBlendMatrices = 4; c->MaxPointSize = 256.f;
    c->MaxPrimitiveCount = 0x00555555; c->MaxVertexIndex = 0x00FFFFFF; c->MaxStreams = 16; c->MaxStreamStride = 508;
    c->VertexShaderVersion = D3DVS_VERSION(3, 0); c->PixelShaderVersion = D3DPS_VERSION(3, 0);
    c->MaxVertexShaderConst = 256; c->PixelShader1xMaxValue = 3.4e38f;
    c->DevCaps2 = D3DDEVCAPS2_STREAMOFFSET | D3DDEVCAPS2_VERTEXELEMENTSCANSHARESTREAMOFFSET;
    c->NumberOfAdaptersInGroup = 1;
    c->DeclTypes = D3DDTCAPS_UBYTE4 | D3DDTCAPS_UBYTE4N | D3DDTCAPS_SHORT2N | D3DDTCAPS_SHORT4N | D3DDTCAPS_USHORT2N | D3DDTCAPS_USHORT4N |
                   D3DDTCAPS_DEC3N | D3DDTCAPS_FLOAT16_2 | D3DDTCAPS_FLOAT16_4;
    c->NumSimultaneousRTs = 4;
    c->StretchRectFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MAGFPOINT | D3DPTFILTERCAPS_MAGFLINEAR;
    c->VS20Caps = D3DVSHADERCAPS2_0{D3DVS20CAPS_PREDICATION, D3DVS20_MAX_DYNAMICFLOWCONTROLDEPTH, D3DVS20_MAX_NUMTEMPS, D3DVS20_MAX_STATICFLOWCONTROLDEPTH};
    c->PS20Caps = D3DPSHADERCAPS2_0{D3DPS20CAPS_ARBITRARYSWIZZLE | D3DPS20CAPS_GRADIENTINSTRUCTIONS | D3DPS20CAPS_PREDICATION |
                                    D3DPS20CAPS_NODEPENDENTREADLIMIT | D3DPS20CAPS_NOTEXINSTRUCTIONLIMIT,
                                    D3DPS20_MAX_DYNAMICFLOWCONTROLDEPTH, D3DPS20_MAX_NUMTEMPS, D3DPS20_MAX_STATICFLOWCONTROLDEPTH,
                                    D3DPS20_MAX_NUMINSTRUCTIONSLOTS};
    c->VertexTextureFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MAGFPOINT | D3DPTFILTERCAPS_MAGFLINEAR;
    c->MaxVShaderInstructionsExecuted = 0xFFFFFFFF; c->MaxPShaderInstructionsExecuted = 0xFFFFFFFF;
    c->MaxVertexShader30InstructionSlots = 32768; c->MaxPixelShader30InstructionSlots = 32768;
    return S_OK;
}
HRESULT Device::GetDeviceCaps(D3DCAPS9 *c) { return d3d->GetDeviceCaps(0, D3DDEVTYPE_HAL, c); }
HRESULT Device::GetDirect3D(IDirect3D9 **out) { if (!out) return D3DERR_INVALIDCALL; d3d->AddRef(); *out = d3d; return S_OK; }
Device::~Device() {
    for (auto &t : textures) if (t) t->Release();
    for (auto &r : rt) if (r) r->Release();
    if (ds) ds->Release();
    if (decl) decl->Release(); if (vs) vs->Release(); if (ps) ps->Release();
    for (auto &s : streams) if (s.vb) s.vb->Release();
    if (ib) ib->Release();
    if (backbuf) backbuf->Release();
    if (msbuf) msbuf->Release();
    if (autodepth) autodepth->Release();
    d3d->Release();
}
void Device::init_state() {
    rs[D3DRS_ZENABLE] = D3DZB_TRUE; rs[D3DRS_FILLMODE] = D3DFILL_SOLID; rs[D3DRS_ZWRITEENABLE] = TRUE; rs[D3DRS_SRCBLEND] = D3DBLEND_ONE;
    rs[D3DRS_DESTBLEND] = D3DBLEND_ZERO; rs[D3DRS_CULLMODE] = D3DCULL_CCW; rs[D3DRS_ZFUNC] = D3DCMP_LESSEQUAL; rs[D3DRS_ALPHAFUNC] = D3DCMP_ALWAYS;
    rs[D3DRS_STENCILFAIL] = rs[D3DRS_STENCILZFAIL] = rs[D3DRS_STENCILPASS] = D3DSTENCILOP_KEEP; rs[D3DRS_STENCILFUNC] = D3DCMP_ALWAYS;
    rs[D3DRS_STENCILMASK] = rs[D3DRS_STENCILWRITEMASK] = 0xFFFFFFFF;
    rs[D3DRS_CCW_STENCILFAIL] = rs[D3DRS_CCW_STENCILZFAIL] = rs[D3DRS_CCW_STENCILPASS] = D3DSTENCILOP_KEEP; rs[D3DRS_CCW_STENCILFUNC] = D3DCMP_ALWAYS;
    rs[D3DRS_COLORWRITEENABLE] = rs[D3DRS_COLORWRITEENABLE1] = rs[D3DRS_COLORWRITEENABLE2] = rs[D3DRS_COLORWRITEENABLE3] = 0xF;
    rs[D3DRS_BLENDOP] = rs[D3DRS_BLENDOPALPHA] = D3DBLENDOP_ADD; rs[D3DRS_SRCBLENDALPHA] = D3DBLEND_ONE; rs[D3DRS_DESTBLENDALPHA] = D3DBLEND_ZERO;
    rs[D3DRS_BLENDFACTOR] = 0xFFFFFFFF;
    for (auto &s : ss) {
        s[D3DSAMP_ADDRESSU] = s[D3DSAMP_ADDRESSV] = s[D3DSAMP_ADDRESSW] = D3DTADDRESS_WRAP;
        s[D3DSAMP_MAGFILTER] = s[D3DSAMP_MINFILTER] = D3DTEXF_POINT; s[D3DSAMP_MIPFILTER] = D3DTEXF_NONE; s[D3DSAMP_MAXANISOTROPY] = 1;
    }
    dirty_blend = dirty_ds = dirty_rs = dirty_targets = dirty_alpha = dirty_scissor = true; dirty_samplers = ~0u;
}
extern "C" void rt_wnd_set_client_size(uint32_t h, int cw, int ch);
HRESULT Device::setup_output(D3DPRESENT_PARAMETERS *p) {
    if (!p->BackBufferWidth || !p->BackBufferHeight) { int w, h; rt_window_size(hwnd, &w, &h); p->BackBufferWidth = (UINT)w; p->BackBufferHeight = (UINT)h; }
    if (p->BackBufferFormat == D3DFMT_UNKNOWN) p->BackBufferFormat = D3DFMT_X8R8G8B8;
    if (!p->BackBufferCount) p->BackBufferCount = 1;
    pp = *p;
    {   // a scene smaller than the back buffer (letterboxed): its targets are scaled too
        uint32_t w = 0, h = 0;
        scene_w = scene_h = 0;
        if (rt_game_scene_size(&w, &h) && w && h && w <= p->BackBufferWidth && h <= p->BackBufferHeight && (w != p->BackBufferWidth || h != p->BackBufferHeight)) {
            scene_w = w; scene_h = h;
            rt_log("[d3dm] the scene renders at %ux%u inside the %ux%u back buffer", w, h, p->BackBufferWidth, p->BackBufferHeight);
        }
    }
    rt_cocoa_set_fullscreen(hwnd, !p->Windowed);
    // exclusive fullscreen: Windows sizes the device window to the display mode. Without that BLR's window stayed
    // 960x540 (its client rect, cursor clip and mouse coordinates) while it ran at 1920x1080. Claude Opus - 2026-11-28
    // (windowed too: the Mac window shows the whole back buffer, and a game that asked for a larger back buffer than
    // its window expects the window to have grown with it: BLR v1.40's menus)
    rt_wnd_set_client_size(hwnd, (int)p->BackBufferWidth, (int)p->BackBufferHeight);
    mtlr_set_window(hwnd, (int)p->BackBufferWidth, (int)p->BackBufferHeight);
    if (backbuf) { backbuf->Release(); backbuf = nullptr; }
    backbuf = new Surface();
    backbuf->dev = this; backbuf->tex = mtlr_backbuffer(); backbuf->format = p->BackBufferFormat; backbuf->w = p->BackBufferWidth; backbuf->h = p->BackBufferHeight;
    backbuf->usage = D3DUSAGE_RENDERTARGET;   // not owned: mtl_render's back buffer
    if (msbuf) { msbuf->Release(); msbuf = nullptr; }
    // the render scale; the back buffer's own surfaces (multisampled buffer, auto depth) stay full size
    if (force_af < 0) { const char *e = getenv("RT_FORCE_AF"); force_af = e ? atoi(e) : 0; if ((e = getenv("RT_TAA_MIPBIAS"))) taa_mipbias = (float)atof(e); }
    { const char *e = getenv("RT_RENDER_SCALE"); float k = e ? (float)atof(e) : 1.f; rscale = 1.f;
      float want = k >= 0.5f && k < 1.f ? k : 1.f;
      if (want < 1.f) rt_log("[d3dm] render scale %.2f: the scene renders at %ux%u", want, (unsigned)lroundf(p->BackBufferWidth * want), (unsigned)lroundf(p->BackBufferHeight * want));
      scale_pending = want; }
    uint32_t samples = samples_of(p->MultiSampleType, p->MultiSampleQuality);
    if (samples > 1) {   // a multisampled back buffer: the game draws into it, Present resolves it into mtl_render's
        IDirect3DSurface9 *s = nullptr;
        if (SUCCEEDED(standalone_surface(p->BackBufferWidth, p->BackBufferHeight, p->BackBufferFormat, D3DUSAGE_RENDERTARGET, &s, samples))) {
            msbuf = backbuf; backbuf = static_cast<Surface *>(s);
        }
    }
    if (autodepth) { autodepth->Release(); autodepth = nullptr; }
    if (p->EnableAutoDepthStencil) {
        IDirect3DSurface9 *s = nullptr;
        if (SUCCEEDED(standalone_surface(p->BackBufferWidth, p->BackBufferHeight, p->AutoDepthStencilFormat, D3DUSAGE_DEPTHSTENCIL, &s, samples))) autodepth = static_cast<Surface *>(s);
    }
    rscale = scale_pending;
    SetRenderTarget(0, backbuf);
    for (int i = 1; i < 4; i++) SetRenderTarget((DWORD)i, nullptr);
    SetDepthStencilSurface(autodepth);
    rt_log("[d3dm] output %ux%u %s, interval 0x%x, depth %s", p->BackBufferWidth, p->BackBufferHeight, p->Windowed ? "windowed" : "fullscreen",
           p->PresentationInterval, autodepth ? "yes" : "no");
    return S_OK;
}
HRESULT Device::Reset(D3DPRESENT_PARAMETERS *p) {
    if (!p) return D3DERR_INVALIDCALL;
    mtlr_wait_idle();
    return setup_output(p);
}

template <class B, D3DRESOURCETYPE R> HRESULT Buffer<B, R>::GetDevice(IDirect3DDevice9 **out) { if (!out) return D3DERR_INVALIDCALL; dev->AddRef(); *out = dev; return S_OK; }
template <class B> HRESULT Shader<B>::GetDevice(IDirect3DDevice9 **out) { if (!out) return D3DERR_INVALIDCALL; dev->AddRef(); *out = dev; return S_OK; }
HRESULT Surface::GetDevice(IDirect3DDevice9 **out) { if (!out) return D3DERR_INVALIDCALL; dev->AddRef(); *out = dev; return S_OK; }
HRESULT Texture::GetDevice(IDirect3DDevice9 **out) { if (!out) return D3DERR_INVALIDCALL; dev->AddRef(); *out = dev; return S_OK; }
HRESULT VertexDecl::GetDevice(IDirect3DDevice9 **out) { if (!out) return D3DERR_INVALIDCALL; dev->AddRef(); *out = dev; return S_OK; }
HRESULT Query::GetDevice(IDirect3DDevice9 **out) { if (!out) return D3DERR_INVALIDCALL; dev->AddRef(); *out = dev; return S_OK; }

}   // namespace

// shaders: none prebuilt (every shader is converted when the game creates it and cached in <data dir>/shader_cache_v4);
// the shader bytecode seen in earlier runs (<data dir>/shaders) is converted and compiled in the background at startup,
// then the pipelines recorded by earlier runs are built (mtlr_prewarm), so a known scene draws without compiling
extern "C" IDirect3D9 *d3d9_metal_create(UINT) {
    static bool loaded;
    if (!mtlr_active()) { rt_log("[d3dm] Metal is not active (mtlr_init must run before rt_init)"); return nullptr; }
    if (!loaded) {
        loaded = true;
        char dir[1200]; snprintf(dir, sizeof dir, "%s/msl_none", rt_data_dir); mkdir(dir, 0755);
        mtlr_load_shaders(dir, nullptr, 0);
        if (!getenv("RT_D3DM_NO_PRELOAD")) mtlr_preload_dumped_shaders();   // and then mtlr_prewarm
        else mtlr_prewarm();
    }
    rt_log("[d3dm] Direct3D 9 on Metal");
    return new Direct3D();
}
extern "C" int d3d9_metal_wanted(void) {
    const char *e = getenv("RT_D3D9");
    return e && !strcmp(e, "metal");
}

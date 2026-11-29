// The DXVK backend of the Direct3D 9 bridge (d3d9_bridge.cpp): loads DXVK native (libdxvk_d3d9.dylib, built by
// win32/dxvk.mk with the framework's patches) on KosmicKrisp, and gives it the host window through DXVK's host WSI.
// Built only with D3D9_BACKEND=dxvk; a Metal-only build leaves it out and needs no DXVK at all.
#include <windows.h>
#include <d3d9.h>
#include <dlfcn.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/stat.h>
#include <string>
#include <vector>
#include "native/wsi/native_host.h"
extern "C" {
#include "com32.h"
}

namespace {

// ---------------- backend loading and the host WSI ----------------
extern "C" {
int rt_cocoa_refresh_hz(void);
int rt_cocoa_set_fullscreen(uint32_t hwnd, int on);
void *rt_window_layer(uint32_t hwnd);
void rt_window_size(uint32_t hwnd, int *w, int *h);
void rt_cocoa_screen_size(int *w, int *h);
}
extern "C" int rt_cocoa_drawable_size(void *layer, int *w, int *h);
// the window size DXVK presents into: the layer's drawable (pixels), not the client size the game set (Windows
// pixels, shown as macOS points): otherwise the frame covers a quarter of a Retina or fullscreen window
void wsi_size(void *hwnd, uint32_t *w, uint32_t *h) {
    int a = 0, b = 0;
    if (!rt_cocoa_drawable_size(rt_window_layer((uint32_t)(uintptr_t)hwnd), &a, &b)) rt_window_size((uint32_t)(uintptr_t)hwnd, &a, &b);
    *w = (uint32_t)a; *h = (uint32_t)b;
}
void *wsi_layer(void *hwnd) { return rt_window_layer((uint32_t)(uintptr_t)hwnd); }
int wsi_is_window(void *hwnd) { return rt_window_layer((uint32_t)(uintptr_t)hwnd) != nullptr; }
int wsi_fullscreen(void *hwnd, int on) { return rt_cocoa_set_fullscreen((uint32_t)(uintptr_t)hwnd, on); }
void wsi_display(uint32_t *w, uint32_t *h, uint32_t *mhz) { int a, b; rt_cocoa_screen_size(&a, &b); *w = (uint32_t)a; *h = (uint32_t)b; *mhz = (uint32_t)rt_cocoa_refresh_hz() * 1000; }

typedef IDirect3D9 *(WINAPI *PFN_Create9)(UINT);

bool readable(const std::string &p) { return access(p.c_str(), R_OK) == 0; }

// The Vulkan driver: KosmicKrisp built by `make kosmickrisp` (<exe dir>/kosmickrisp in a dev build; in an app
// bundle the ICD json is in Contents/Resources/kosmickrisp and the driver + loader in Contents/Frameworks/kosmickrisp).
// VK_DRIVER_FILES / VK_ICD_FILENAMES set by the user win.
void setup_vulkan() {
    std::string exe = rt_exe_dir;
    const char *vars[] = {"VK_DRIVER_FILES", "VK_ICD_FILENAMES"};
    bool user_icd = getenv(vars[0]) || getenv(vars[1]);
    struct { std::string icd, loader; } layouts[] = {
        { exe + "/kosmickrisp/kosmickrisp_icd.json", exe + "/kosmickrisp/libvulkan.1.dylib" },
        { exe + "/../Resources/kosmickrisp/kosmickrisp_icd.json", exe + "/../Frameworks/kosmickrisp/libvulkan.1.dylib" },
    };
    for (auto &l : layouts) {
        if (!readable(l.icd)) continue;
        if (!user_icd) setenv("VK_DRIVER_FILES", l.icd.c_str(), 1);
        if (readable(l.loader)) setenv("DXVK_VULKAN_LOADER", l.loader.c_str(), 0);
        rt_log("[d3d9] Vulkan driver: %s", user_icd ? getenv(getenv(vars[0]) ? vars[0] : vars[1]) : l.icd.c_str());
        return;
    }
    if (!user_icd) rt_log("[d3d9] no bundled KosmicKrisp (make kosmickrisp); using the system's Vulkan drivers");
}

PFN_Create9 load_backend() {
    static PFN_Create9 create;
    if (create) return create;
    setup_vulkan();
    // DXVK's logs and caches go to the app's data folder, never the game's (the working directory)
    std::string logs = std::string(rt_data_dir) + "/dxvk";
    mkdir(logs.c_str(), 0755);
    setenv("DXVK_LOG_PATH", logs.c_str(), 0);
    setenv("DXVK_SHADER_CACHE_PATH", logs.c_str(), 0);
    setenv("DXVK_STATE_CACHE_PATH", logs.c_str(), 0);
    setenv("DXVK_FRAME_RATE", "0", 0);   // no built-in limiter: CAMetalLayer's vsync paces the frames
    const char *path = getenv("RT_D3D9_LIBRARY");
    std::vector<std::string> tries;
    if (path) tries.push_back(path);
    tries.push_back(std::string(rt_exe_dir) + "/../Frameworks/libdxvk_d3d9.dylib");
    tries.push_back(std::string(rt_exe_dir) + "/dxvk/libdxvk_d3d9.dylib");
    tries.push_back("libdxvk_d3d9.dylib");
    void *lib = nullptr;
    for (auto &t : tries) if ((lib = dlopen(t.c_str(), RTLD_NOW | RTLD_LOCAL))) { rt_log("[d3d9] backend: %s", t.c_str()); break; }
    if (!lib) { rt_log("[d3d9] no d3d9 backend found (set RT_D3D9_LIBRARY): %s", dlerror()); return nullptr; }
    auto setcb = reinterpret_cast<void (*)(const DxvkHostWsiCallbacks *)>(dlsym(lib, "dxvk_host_wsi_set_callbacks"));
    if (setcb) {
        static DxvkHostWsiCallbacks cb = {};
        cb.version = 1; cb.get_window_size = wsi_size; cb.get_metal_layer = wsi_layer; cb.is_window = wsi_is_window; cb.get_display = wsi_display; cb.set_fullscreen = wsi_fullscreen;
        setcb(&cb);
        setenv("DXVK_WSI_DRIVER", "Host", 0);
    }
    create = reinterpret_cast<PFN_Create9>(dlsym(lib, "Direct3DCreate9"));
    return create;
}

}   // namespace

extern "C" int d3d9_dxvk_linked(void) { return 1; }
extern "C" IDirect3D9 *d3d9_dxvk_create(UINT sdk) {
    PFN_Create9 create = load_backend();
    return create ? create(sdk) : nullptr;
}

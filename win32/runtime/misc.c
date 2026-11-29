#include <string.h>
// The small DLLs: winmm, advapi32, shell32, ole32/oleaut32, gdi32, imm32, iphlpapi, ws2_32, XInput, DirectInput,
// Steam (offline), and the not-yet-implemented media and graphics entry points (they fail cleanly and log).
#include "rt32.h"
#include <time.h>
#include <math.h>
#include <sys/stat.h>
#include <mach/mach_time.h>
#include <ifaddrs.h>
#include <net/if_dl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

// ---- winmm ----
SHIM(winmm_timeGetTime, 0) {
    static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb);
    return (uint32_t)(mach_absolute_time() * tb.numer / tb.denom / 1000000ull);
}
SHIM(winmm_timeBeginPeriod, 1) { return 0; }
SHIM(winmm_timeEndPeriod, 1) { return 0; }

// ---- advapi32: no registry ----
SHIM(advapi32_RegOpenKeyExA, 5) { return 2; }   // ERROR_FILE_NOT_FOUND
SHIM(advapi32_RegQueryValueExA, 6) { return 2; }
SHIM(advapi32_RegCloseKey, 1) { return 0; }

// ---- shell32 ----
SHIM(shell32_SHGetFolderPathA, 5) {
    // CSIDL_PERSONAL (5), CSIDL_APPDATA (0x1A), CSIDL_LOCAL_APPDATA (0x1C)...: all under the app's data folder,
    // which rt_host_path maps back (rt_game.docs_dir -> rt_data_dir)
    const char *p = rt_game.docs_dir;
    snprintf(G2H(ARG(4)), 260, "%s", p);
    mkdir(rt_data_dir, 0755);
    return 0;
}
SHIM(shell32_DragAcceptFiles, 2) { return 0; }

// ---- ole32 / oleaut32 ----
SHIM(ole32_CoInitialize, 1) { return 0; }
SHIM(ole32_CoUninitialize, 0) { return 0; }
uint32_t rt_dsound_create(void);   // dsound.c
SHIM(ole32_CoCreateInstance, 5) {   // no COM servers: REGDB_E_CLASSNOTREG
    const uint8_t *g = gp(ARG(0));
    // CLSID_DirectSound {47d4d946-62e8-11cf-93bc-444553540000} / CLSID_DirectSound8 {3901cc3f-84b5-4fa4-ba35-aa8172b8a09b}
    static const uint8_t ds[16]  = {0x46, 0xD9, 0xD4, 0x47, 0xE8, 0x62, 0xCF, 0x11, 0x93, 0xBC, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00};
    static const uint8_t ds8[16] = {0x3F, 0xCC, 0x01, 0x39, 0xB5, 0x84, 0xA4, 0x4F, 0xBA, 0x35, 0xAA, 0x81, 0x72, 0xB8, 0xA0, 0x9B};
    if (g && ARG(4) && (!memcmp(g, ds, 16) || !memcmp(g, ds8, 16))) { wr32(ARG(4), rt_dsound_create()); return 0; }
    // CLSID_FilterGraph {e436ebb3-524f-11ce-9f53-0020af0ba770}: DirectShow (dshow.m), e.g. Fallout: New Vegas's music
    static const uint8_t fg[16] = {0xB3, 0xEB, 0x36, 0xE4, 0x4F, 0x52, 0xCE, 0x11, 0x9F, 0x53, 0x00, 0x20, 0xAF, 0x0B, 0xA7, 0x70};
    if (g && ARG(4) && !memcmp(g, fg, 16)) {
        uint32_t rt_dshow_create_graph(void);
        uint32_t gb = rt_dshow_create_graph();
        // hand back the interface asked for (riid = ARG(3)) through the graph's own QueryInterface
        uint32_t vt = rd32(gb), qi = rd32(vt), a[3] = {gb, ARG(3), ARG(4)};
        uint32_t hr = guest_call(c, qi, 3, a);
        uint32_t r[1] = {gb}; guest_call(c, rd32(vt + 8), 1, r);   // drop the creation reference: the caller holds what QI gave
        return hr;
    }
    if (g) rt_log("[ole32] CoCreateInstance {%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x} from 0x%x -> not registered",
                  *(uint32_t *)g, *(uint16_t *)(g + 4), *(uint16_t *)(g + 6), g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15], rd32(c->esp));
    if (ARG(4)) wr32(ARG(4), 0);
    return 0x80040154u;
}
SHIM(ole32_CoSetProxyBlanket, 8) { return 0; }
SHIM(ole32_CoTaskMemAlloc, 1) { return gmalloc(ARG(0)); }
SHIM(ole32_CoTaskMemFree, 1) { gfree(ARG(0)); return 0; }
SHIM(oleaut32_ord2, 1) {   // SysAllocString: length-prefixed UTF-16
    size_t n = w_len(WSTR(0));
    uint32_t p = gmalloc((uint32_t)(n * 2 + 6));
    wr32(p, (uint32_t)(n * 2)); memcpy(G2H(p + 4), WSTR(0), n * 2); wr16(p + 4 + (uint32_t)n * 2, 0);
    return p + 4;
}
SHIM(oleaut32_ord6, 1) { if (ARG(0)) gfree(ARG(0) - 4); return 0; }   // SysFreeString

// ---- gdi32 / imm32 ----
SHIM(gdi32_GetStockObject, 1) { return 0x50000u + ARG(0); }
SHIM(imm32_ImmGetContext, 1) { return 0; }
SHIM(imm32_ImmReleaseContext, 2) { return 1; }
SHIM(imm32_ImmGetCompositionStringA, 4) { return 0; }
SHIM(imm32_ImmGetDefaultIMEWnd, 1) { return 0; }

// ---- networking: the game only checks for an adapter ----
SHIM(ws2_32_ord115, 2) { if (ARG(1)) { memset(G2H(ARG(1)), 0, 400); wr16(ARG(1), 0x0202); wr16(ARG(1) + 2, 0x0202); } return 0; }   // WSAStartup
SHIM(ws2_32_ord116, 0) { return 0; }                                                                                              // WSACleanup
SHIM(iphlpapi_GetAdaptersAddresses, 5) { if (ARG(4)) wr32(ARG(4), 0); return 232; }   // ERROR_NO_DATA
SHIM(iphlpapi_GetIfEntry, 1) { return 50; }   // ERROR_NOT_SUPPORTED

// ---- XInput 1.4 (ordinals): no controller yet (GameController bridge comes with the input layer) ----
// XInput on the GameController framework (framework/runtime/gamepad.m, shared with the 64-bit runtime)
int gamepad_state(int user, uint8_t out[16], int guide);
int gamepad_connected(int user);
int gamepad_rumble(int user, uint16_t left, uint16_t right);
// scripted runs (RT_AUTOKEYS pad keys, cocoa32.m): a controller in slot 0 whose buttons are rt_auto_pad, merged with a
// real one if connected
volatile uint16_t rt_auto_pad; int rt_auto_pad_on;
SHIM(xinput1_4_ord2, 2) {   // XInputGetState(user, XINPUT_STATE *)
    uint8_t st[16];
    int real = gamepad_state((int)ARG(0), st, 0);
    if (ARG(0) == 0 && rt_auto_pad_on) {
        static uint32_t pkt; static uint16_t last;
        if (!real) memset(st, 0, 16);
        uint16_t b; memcpy(&b, st + 4, 2); b |= rt_auto_pad; memcpy(st + 4, &b, 2);
        if (b != last) { last = b; pkt++; }
        uint32_t pk; memcpy(&pk, st, 4); pk += pkt; memcpy(st, &pk, 4);
        real = 1;
    }
    if (!real) return 1167;    // ERROR_DEVICE_NOT_CONNECTED
    if (ARG(1)) memcpy(G2H(ARG(1)), st, 16);
    return 0;
}
SHIM(xinput1_4_ord3, 2) {   // XInputSetState(user, XINPUT_VIBRATION * {left, right})
    uint32_t v = ARG(1);
    return gamepad_rumble((int)ARG(0), v ? rd16(v) : 0, v ? rd16(v + 2) : 0) ? 0 : 1167;
}
SHIM(xinput1_4_ord4, 3) {   // XInputGetCapabilities(user, flags, XINPUT_CAPABILITIES *): a full standard gamepad
    if (!gamepad_connected((int)ARG(0)) && !(ARG(0) == 0 && rt_auto_pad_on)) return 1167;
    uint32_t p = ARG(2);
    if (p) {
        memset(G2H(p), 0, 20);
        wr8(p, 1); wr8(p + 1, 1); wr16(p + 2, 0x0001);
        wr16(p + 4, 0xF3FF); wr8(p + 6, 0xFF); wr8(p + 7, 0xFF);
        for (int i = 0; i < 4; i++) wr16(p + 8 + 2 * i, 0xFFC0);
        wr16(p + 16, 0xFFFF); wr16(p + 18, 0xFFFF);
    }
    return 0;
}
SHIM(xinput1_4_ord5, 1) { return 0; }      // XInputEnable
// gamepad.m's hooks: the game window gets WM_DEVICECHANGE on connects/disconnects
uint64_t rt_last_surface_hwnd;
void win_from_cocoa(uint64_t h, uint32_t msg, uint64_t wp, uint64_t lp) {
    void rt_post_message(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);
    rt_post_message((uint32_t)h, msg, (uint32_t)wp, (uint32_t)lp);
}

// ---- not yet implemented: fail the way a missing component does on Windows, and say so once ----
#define NOTYET(sym, n, ret, what) SHIM(sym, n) { static int once; if (!once++) rt_log("[todo] %s: %s", #sym, what); return ret; }
NOTYET(wmvcore_WMCreateWriter, 2, 0x80004005u, "WMCreateWriter")
NOTYET(wmvcore_WMCreateProfileManager, 1, 0x80004005u, "WMCreateProfileManager")
NOTYET(avifil32_AVIFileInit, 0, 0, "AVIFileInit")
NOTYET(avifil32_AVIFileExit, 0, 0, "AVIFileExit")
NOTYET(gdiplus_GdiplusStartup, 3, 1, "GDI+ (screenshot encoding) -> GenericError")
NOTYET(gdiplus_GdiplusShutdown, 1, 0, "GdiplusShutdown")
// d3d9: d3d9_bridge.cpp (host d3d9 backends such as DXVK)

// ---- Steam: steam32.c

// ---------------- batch 3 (Blacklight: Retribution): shell32, registry W, ole32, oleaut32, psapi, X3DAudio ----------------
SHIM(shell32_CommandLineToArgvW, 2) {   // one LocalAlloc-style block: the pointer array, then the strings
    const uint16_t *s = WSTR(0); if (!s) { LAST_ERROR = 87; return 0; }
    size_t n = w_len(s); int argc = 0;
    uint16_t *buf = malloc((n + 1) * 2); uint32_t starts[128];
    size_t o = 0, i = 0;
    while (i < n && argc < 127) {
        while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
        if (i >= n) break;
        starts[argc++] = (uint32_t)o; int q = 0;
        while (i < n && (q || (s[i] != ' ' && s[i] != '\t'))) {
            if (s[i] == '"') { q = !q; i++; continue; }
            buf[o++] = s[i++];
        }
        buf[o++] = 0;
    }
    uint32_t blk = gmalloc(4u * (uint32_t)(argc + 1) + 2u * (uint32_t)o + 2), str = blk + 4u * (uint32_t)(argc + 1);
    if (o) memcpy(G2H(str), buf, o * 2);
    for (int k = 0; k < argc; k++) wr32(blk + 4u * (uint32_t)k, str + 2 * starts[k]);
    wr32(blk + 4u * (uint32_t)argc, 0);
    free(buf);
    if (ARG(1)) wr32(ARG(1), (uint32_t)argc);
    return blk;
}
SHIM(shell32_SHGetFolderPathW, 5) {   // same folder as the A version, in UTF-16
    uint16_t w[260]; utf8_to_w(rt_game.docs_dir, w, 260);
    memcpy(G2H(ARG(4)), w, (w_len(w) + 1) * 2);
    mkdir(rt_data_dir, 0755);
    return 0;
}
SHIM(shell32_ShellExecuteW, 6) {   // (hwnd, verb, file, params, dir, show): log it, report failure (<= 32)
    char f[512] = ""; if (ARG(2)) w_to_utf8(WSTR(2), f, sizeof f);
    rt_log("[shell32] ShellExecute %s (not opened)", f);
    return 2;
}
// registry: nothing is stored; every key reads as absent
SHIM(advapi32_RegOpenKeyExW, 5) { if (ARG(4)) wr32(ARG(4), 0); return 2; }      // ERROR_FILE_NOT_FOUND
SHIM(advapi32_RegQueryValueExW, 6) { return 2; }
SHIM(advapi32_RegQueryInfoKeyW, 12) { return 2; }
SHIM(advapi32_RegEnumKeyExA, 8) { return 259; }                                 // ERROR_NO_MORE_ITEMS
SHIM(advapi32_GetUserNameW, 2) {
    uint16_t w[16]; utf8_to_w("Player", w, 16); uint32_t need = 7;
    if (rd32(ARG(1)) < need) { wr32(ARG(1), need); LAST_ERROR = 122; return 0; }
    memcpy(G2H(ARG(0)), w, need * 2); wr32(ARG(1), need); return 1;
}
// ole32
SHIM(ole32_CoInitializeEx, 2) { return 0; }
SHIM(ole32_CoInitializeSecurity, 9) { return 0; }
SHIM(ole32_CoFreeUnusedLibraries, 0) { return 0; }
SHIM(ole32_CoCreateGuid, 1) { for (int i = 0; i < 4; i++) wr32(ARG(0) + 4u * (uint32_t)i, arc4random()); return 0; }
SHIM(ole32_StringFromGUID2, 3) {   // (guid, buf, cch) -> characters written including the terminator
    const uint8_t *g = G2H(ARG(0)); char b[40];
    snprintf(b, sizeof b, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", *(const uint32_t *)g, *(const uint16_t *)(g + 4),
             *(const uint16_t *)(g + 6), g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
    if (ARG(2) < 39) return 0;
    uint16_t w[40]; utf8_to_w(b, w, 40); memcpy(G2H(ARG(1)), w, 39 * 2); return 39;
}
// oleaut32 by ordinal: 7 SysStringLen, 9 VariantClear, 150 SysAllocStringByteLen
SHIM(oleaut32_ord7, 1) { return ARG(0) ? rd32(ARG(0) - 4) / 2 : 0; }
SHIM(oleaut32_ord9, 1) { if (ARG(0)) wr16(ARG(0), 0); return 0; }   // VT_EMPTY
SHIM(oleaut32_ord150, 2) {   // BSTR: length prefix, bytes, two zero bytes
    uint32_t n = ARG(1), b = gmalloc(n + 6); if (!b) return 0;
    wr32(b, n); if (ARG(0)) memcpy(G2H(b + 4), G2H(ARG(0)), n); else memset(G2H(b + 4), 0, n);
    wr16(b + 4 + n, 0); return b + 4;
}
// psapi
SHIM(psapi_GetPerformanceInfo, 2) {   // PERFORMANCE_INFORMATION (14 DWORDs on 32-bit), in 4 KiB pages
    uint32_t p = ARG(0); memset(G2H(p), 0, 56); wr32(p, 56);
    wr32(p + 8, 8u << 18); wr32(p + 16, 4u << 18); wr32(p + 20, 3u << 18); wr32(p + 40, 4096);
    wr32(p + 48, 100); wr32(p + 52, 1000);
    return 1;
}
SHIM(psapi_GetProcessMemoryInfo, 3) {   // PROCESS_MEMORY_COUNTERS (10 DWORDs)
    uint32_t p = ARG(1); memset(G2H(p), 0, 40); wr32(p, 40);
    wr32(p + 8, 1u << 30); wr32(p + 12, 512u << 20); wr32(p + 32, 512u << 20); wr32(p + 36, 1u << 30);
    return 1;
}
// X3DAudio 1.7 (cdecl): positional audio math. ⚠ simplified: inverse-distance gain on every channel, no panning,
// no doppler; enough for the engine to run, to be replaced if audio works
CSHIM(x3daudio1_7_X3DAudioInitialize) {   // (speaker mask, speed of sound, X3DAUDIO_HANDLE out[20 bytes])
    if (ARG(2)) { memset(G2H(ARG(2)), 0, 20); wr32(ARG(2), ARG(0)); }
    return 0;
}
CSHIM(x3daudio1_7_X3DAudioCalculate) {   // (handle, listener, emitter, flags, dsp settings)
    uint32_t L = ARG(1), E = ARG(2), D = ARG(4); if (!D) return 0;
    float lx = rdsf(L + 24), ly = rdsf(L + 28), lz = rdsf(L + 32);
    float ex = rdsf(E + 28), ey = rdsf(E + 32), ez = rdsf(E + 36), scaler = rdsf(E + 92);
    float dx = ex - lx, dy = ey - ly, dz = ez - lz, dist = sqrtf(dx * dx + dy * dy + dz * dz);
    if (!(scaler > 0)) scaler = 1;
    float gain = dist > scaler ? scaler / dist : 1.0f;
    uint32_t m = rd32(D), src = rd32(D + 8), dst = rd32(D + 12);
    if (m) for (uint32_t i = 0; i < src * dst && i < 64; i++) { float g = gain; uint32_t u; memcpy(&u, &g, 4); wr32(m + 4 * i, u); }
    float one = 1.0f, zero = 0.0f; uint32_t u1, u0; memcpy(&u1, &one, 4); memcpy(&u0, &zero, 4);
    wr32(D + 16, u1); wr32(D + 20, u1); wr32(D + 24, u0); wr32(D + 28, u1);   // LPF direct/reverb, reverb level, doppler
    uint32_t ud; memcpy(&ud, &dist, 4); wr32(D + 36, ud);
    return 0;
}
CSHIM(xapofx1_5_CreateFX) { if (ARG(1)) wr32(ARG(1), 0); return 0x80004005u; }   // E_FAIL: no XAPO effects

// ---------------- batch 4 (Blacklight: Retribution): gdi32 and imm32 placeholders ----------------
// The game draws with Direct3D; these cover window-creation and font probing. Handles are dummies.
SHIM(gdi32_DeleteObject, 1) { return 1; }
SHIM(gdi32_GetObjectW, 3) { if (ARG(2) && ARG(1)) memset(G2H(ARG(2)), 0, ARG(1)); return 0; }
SHIM(gdi32_TextOutW, 5) { return 1; }
SHIM(gdi32_SetTextColor, 2) { return 0; }
SHIM(gdi32_SetBkMode, 2) { return 1; }
SHIM(gdi32_SetBkColor, 2) { return 0; }
SHIM(gdi32_SelectObject, 2) { return 0x80001; }
SHIM(gdi32_DeleteDC, 1) { return 1; }
SHIM(gdi32_GetTextExtentPoint32W, 4) { wr32(ARG(3), 8 * ARG(2)); wr32(ARG(3) + 4, 16); return 1; }
SHIM(gdi32_CreateCompatibleDC, 1) { return 0x80002; }
SHIM(gdi32_CreateCompatibleBitmap, 3) { return 0x80003; }
SHIM(gdi32_GetDIBits, 7) { return 0; }
SHIM(gdi32_CreateFontIndirectW, 1) { return 0x80004; }
SHIM(gdi32_CreateDCA, 4) { return 0x80005; }
SHIM(gdi32_ChoosePixelFormat, 2) { return 1; }
SHIM(gdi32_SetPixelFormat, 3) { return 1; }
SHIM(gdi32_SwapBuffers, 1) { return 1; }
// imm32: no input method editor (typed text arrives as WM_CHAR)
SHIM(imm32_ImmGetConversionStatus, 3) { if (ARG(1)) wr32(ARG(1), 0); if (ARG(2)) wr32(ARG(2), 0); return 1; }
SHIM(imm32_ImmIsUIMessageW, 4) { return 0; }
SHIM(imm32_ImmCreateContext, 0) { return 0x90001; }
SHIM(imm32_ImmDestroyContext, 1) { return 1; }
SHIM(imm32_ImmGetCompositionStringW, 4) { return 0; }
SHIM(imm32_ImmAssociateContext, 2) { return 0; }
SHIM(imm32_ImmAssociateContextEx, 3) { return 1; }
SHIM(imm32_ImmGetOpenStatus, 1) { return 0; }
SHIM(imm32_ImmSetOpenStatus, 2) { return 1; }
SHIM(imm32_ImmGetIMEFileNameA, 3) { return 0; }
SHIM(imm32_ImmGetProperty, 2) { return 0; }
SHIM(imm32_ImmSetCompositionStringW, 6) { return 0; }
SHIM(imm32_ImmGetCandidateListW, 4) { return 0; }
SHIM(imm32_ImmSetConversionStatus, 3) { return 1; }
SHIM(imm32_ImmNotifyIME, 4) { return 1; }
SHIM(imm32_ImmSetCompositionWindow, 2) { return 1; }
SHIM(imm32_ImmSetCandidateWindow, 2) { return 1; }
SHIM(imm32_ImmGetVirtualKey, 1) { return 0; }

// ---------------- batch 5 (Blacklight: Retribution): GetAdaptersInfo, XInput 1.3 ----------------
// One Ethernet adapter: the Mac's primary IPv4 address, and a MAC address that is stable for this Mac but is not its
// real one (a hash of it, marked locally administered), so a game that uses the MAC as a machine ID sees the same ID
// every run without the hardware address leaving the machine.
static void primary_if(char ip[16], uint8_t mac[6]) {
    struct ifaddrs *ifs = NULL, *a; uint8_t real[6] = {0}; snprintf(ip, 16, "127.0.0.1");
    if (!getifaddrs(&ifs)) {
        for (a = ifs; a; a = a->ifa_next) {
            if (!a->ifa_addr || strcmp(a->ifa_name, "en0")) continue;
            if (a->ifa_addr->sa_family == AF_INET) inet_ntop(AF_INET, &((struct sockaddr_in *)a->ifa_addr)->sin_addr, ip, 16);
            if (a->ifa_addr->sa_family == AF_LINK) { struct sockaddr_dl *d = (struct sockaddr_dl *)a->ifa_addr; if (d->sdl_alen == 6) memcpy(real, LLADDR(d), 6); }
        }
        freeifaddrs(ifs);
    }
    uint64_t h = 1469598103934665603ull;   // FNV-1a over the real address and a fixed salt
    const char *salt = "recomp-framework-mac";
    for (int i = 0; i < 6; i++) { h ^= real[i]; h *= 1099511628211ull; }
    for (const char *s = salt; *s; s++) { h ^= (uint8_t)*s; h *= 1099511628211ull; }
    for (int i = 0; i < 6; i++) mac[i] = (uint8_t)(h >> (8 * i));
    mac[0] = (uint8_t)((mac[0] & 0xFC) | 0x02);   // unicast, locally administered
}
SHIM(iphlpapi_GetAdaptersInfo, 2) {   // (IP_ADAPTER_INFO *buf, ULONG *size): 648 bytes per adapter (64-bit time_t)
    uint32_t p = ARG(0), sz = ARG(1);
    if (!sz) return 87;
    if (!p || rd32(sz) < 648) { wr32(sz, 648); return 111; }   // ERROR_BUFFER_OVERFLOW
    char ip[16]; uint8_t mac[6]; primary_if(ip, mac);
    memset(G2H(p), 0, 648);
    wr32(p + 4, 1);                                                 // ComboIndex
    snprintf(G2H(p + 8), 260, "{4D36E972-E325-11CE-BFC1-08002BE10318}");
    snprintf(G2H(p + 268), 132, "Ethernet Adapter");
    wr32(p + 400, 6); memcpy(G2H(p + 404), mac, 6);                 // AddressLength, Address
    wr32(p + 412, 1); wr32(p + 416, 6);                             // Index, MIB_IF_TYPE_ETHERNET
    snprintf(G2H(p + 432), 16, "%s", ip); snprintf(G2H(p + 448), 16, "255.255.255.0");   // IpAddressList
    snprintf(G2H(p + 472), 16, "0.0.0.0"); snprintf(G2H(p + 488), 16, "0.0.0.0");        // GatewayList
    return 0;
}
// XInput 1.3 has the same ordinals as 1.4: 2 XInputGetState, 3 XInputSetState
void I_xinput1_4_ord2(CPU *); void I_xinput1_4_ord3(CPU *);
void I_xinput1_3_ord2(CPU *c) { I_xinput1_4_ord2(c); }
void I_xinput1_3_ord3(CPU *c) { I_xinput1_4_ord3(c); }

// ---------------- batch 6 (Blacklight: Retribution): delay-loaded DLLs that "load" but offer nothing ----------------
void rt_register_export(const char *dll, const char *name, gfn fn);   // imports.c
// A delay-loaded DLL that LoadLibrary refuses ends the game (the delay-load helper raises 0xC06D007E), so these load
// and their functions fail the way a missing feature does: no DXGI/D3D11 (the game falls back to D3D9), no OpenGL,
// no PhysX SDK. Reached through GetProcAddress (registered exports), not through the import table.
SHIM(dxgi_CreateDXGIFactory, 2) { if (ARG(1)) wr32(ARG(1), 0); return 0x887A0004u; }   // DXGI_ERROR_UNSUPPORTED
SHIM(d3d11_D3D11CreateDevice, 10) {
    if (ARG(7)) wr32(ARG(7), 0); if (ARG(8)) wr32(ARG(8), 0); if (ARG(9)) wr32(ARG(9), 0);
    return 0x887A0004u;
}
SHIM(opengl32_wglCreateContext, 1) { return 0; }
SHIM(opengl32_wglDeleteContext, 1) { return 0; }
SHIM(opengl32_wglMakeCurrent, 2) { return 0; }
SHIM(opengl32_wglShareLists, 2) { return 0; }
SHIM(opengl32_wglGetProcAddress, 1) { return 0; }
// PhysX 2.8 loader (cdecl): no SDK. ⚠ the engine may require one; if so, PhysXLoader/PhysXCore get recompiled too
CSHIM(physxloader_NxCreatePhysicsSDK) {   // (version, allocator, output stream, desc, NxSDKCreateError *)
    rt_log("[physx] NxCreatePhysicsSDK(version 0x%x): no PhysX SDK", ARG(0));
    if (ARG(4)) wr32(ARG(4), 1);   // NXCE_PHYSX_NOT_FOUND
    return 0;
}
CSHIM(physxloader_NxGetPhysicsSDK) { return 0; }
CSHIM(physxloader_NxReleasePhysicsSDK) { return 0; }
CSHIM(physxloader_NxGetCookingLib) { return 0; }
CSHIM(physxloader_NxGetUtilLib) { return 0; }
CSHIM(physxloader_NxGetPhysicsSDKAllocator) { return 0; }
__attribute__((constructor)) static void register_delay_dlls(void) {
#define REG(dll, name) do { void I_##dll##_##name(CPU *); rt_register_export(#dll, #name, I_##dll##_##name); } while (0)
    REG(dxgi, CreateDXGIFactory); REG(d3d11, D3D11CreateDevice);
    REG(opengl32, wglCreateContext); REG(opengl32, wglDeleteContext); REG(opengl32, wglMakeCurrent);
    REG(opengl32, wglShareLists); REG(opengl32, wglGetProcAddress);
    REG(physxloader, NxCreatePhysicsSDK); REG(physxloader, NxGetPhysicsSDK); REG(physxloader, NxReleasePhysicsSDK);
    REG(physxloader, NxGetCookingLib); REG(physxloader, NxGetUtilLib); REG(physxloader, NxGetPhysicsSDKAllocator);
#undef REG
}

// ---------------- batch 7 (Blacklight: Retribution's DLLs): advapi32, gdi32, user32 odds; CUDA runtime ----------------
SHIM(advapi32_RegisterEventSourceA, 2) { return 0x91001; }
SHIM(advapi32_ReportEventA, 9) { return 1; }
SHIM(advapi32_DeregisterEventSource, 1) { return 1; }
SHIM(gdi32_BitBlt, 9) { return 1; }
SHIM(gdi32_GetBitmapBits, 3) { return 0; }
SHIM(gdi32_GetObjectA, 3) { if (ARG(2) && ARG(1)) memset(G2H(ARG(2)), 0, ARG(1)); return 0; }
SHIM(gdi32_GetDeviceCaps, 2) {
    extern int rt_screen_w, rt_screen_h;
    switch (ARG(1)) { case 8: return (uint32_t)rt_screen_w; case 10: return (uint32_t)rt_screen_h; case 12: return 32; case 14: return 1;
                      case 88: case 90: return 96; case 116: return 60; default: return 0; }
}
SHIM(user32_GetDesktopWindow, 0) { return 0x10000; }
SHIM(user32_GetProcessWindowStation, 0) { return 0x92001; }
SHIM(user32_GetUserObjectInformationW, 5) {   // UOI_FLAGS: an interactive window station (WSF_VISIBLE)
    if (ARG(1) == 1 && ARG(3) >= 12) { wr32(ARG(2), 0); wr32(ARG(2) + 4, 0); wr32(ARG(2) + 8, 1); if (ARG(4)) wr32(ARG(4), 12); return 1; }
    if (ARG(4)) wr32(ARG(4), 0); return 0;
}
// CUDA runtime 4.1 (stdcall): no CUDA device, so PhysX keeps its CPU path. Kernel registration (done by
// PhysXCore's static initializers) succeeds; everything else reports cudaErrorNoDevice (38).
#define CUDA_NODEV(name, n) SHIM(cudart32_41_22_##name, n) { return 38; }
SHIM(cudart32_41_22___cudaRegisterFatBinary, 1) { static uint32_t h; if (!h) h = gcalloc(1, 16); return h; }
SHIM(cudart32_41_22___cudaUnregisterFatBinary, 1) { return 0; }
SHIM(cudart32_41_22___cudaRegisterFunction, 10) { return 0; }
SHIM(cudart32_41_22___cudaRegisterVar, 8) { return 0; }
SHIM(cudart32_41_22___cudaRegisterTexture, 7) { return 0; }
SHIM(cudart32_41_22_cudaGetLastError, 0) { return 38; }
SHIM(cudart32_41_22_cudaGetErrorString, 1) { static uint32_t s; if (!s) s = gstrdup("no CUDA-capable device is detected"); return s; }
SHIM(cudart32_41_22_cudaCreateChannelDesc, 6) { uint32_t r = ARG(0); if (r) memset(G2H(r), 0, 20); return r; }   // hidden result pointer first
CUDA_NODEV(cudaBindTexture, 5) CUDA_NODEV(cudaConfigureCall, 8) CUDA_NODEV(cudaEventCreate, 1) CUDA_NODEV(cudaEventElapsedTime, 3)
CUDA_NODEV(cudaEventQuery, 1) CUDA_NODEV(cudaEventRecord, 2) CUDA_NODEV(cudaEventSynchronize, 1) CUDA_NODEV(cudaFree, 1)
CUDA_NODEV(cudaFreeHost, 1) CUDA_NODEV(cudaGetDeviceProperties, 2) CUDA_NODEV(cudaLaunch, 1) CUDA_NODEV(cudaMalloc, 2)
CUDA_NODEV(cudaMallocHost, 2) CUDA_NODEV(cudaMemcpy, 4) CUDA_NODEV(cudaMemcpyAsync, 5) CUDA_NODEV(cudaMemcpyToSymbolAsync, 6)
CUDA_NODEV(cudaMemset, 3) CUDA_NODEV(cudaSetupArgument, 3) CUDA_NODEV(cudaThreadSynchronize, 0) CUDA_NODEV(cudaUnbindTexture, 1)

// ---------------- d3dx9_43 ----------------
// D3DXMatrixInverse(D3DXMATRIX *out, float *determinant, const D3DXMATRIX *m) -> out, or NULL for a singular
// matrix (out untouched). 4x4 floats; cofactor expansion in doubles (out may alias m).
SHIM(d3dx9_43_D3DXMatrixInverse, 3) {
    float in[16]; memcpy(in, G2H(ARG(2)), sizeof in);
    double m[16], inv[16];
    for (int i = 0; i < 16; i++) m[i] = in[i];
    inv[0]  =  m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
    inv[4]  = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
    inv[8]  =  m[4]*m[9]*m[15]  - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
    inv[12] = -m[4]*m[9]*m[14]  + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];
    inv[1]  = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
    inv[5]  =  m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
    inv[9]  = -m[0]*m[9]*m[15]  + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
    inv[13] =  m[0]*m[9]*m[14]  - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];
    inv[2]  =  m[1]*m[6]*m[15]  - m[1]*m[7]*m[14]  - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[7]  - m[13]*m[3]*m[6];
    inv[6]  = -m[0]*m[6]*m[15]  + m[0]*m[7]*m[14]  + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[7]  + m[12]*m[3]*m[6];
    inv[10] =  m[0]*m[5]*m[15]  - m[0]*m[7]*m[13]  - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[7]  - m[12]*m[3]*m[5];
    inv[14] = -m[0]*m[5]*m[14]  + m[0]*m[6]*m[13]  + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[6]  + m[12]*m[2]*m[5];
    inv[3]  = -m[1]*m[6]*m[11]  + m[1]*m[7]*m[10]  + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[9]*m[2]*m[7]   + m[9]*m[3]*m[6];
    inv[7]  =  m[0]*m[6]*m[11]  - m[0]*m[7]*m[10]  - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[8]*m[2]*m[7]   - m[8]*m[3]*m[6];
    inv[11] = -m[0]*m[5]*m[11]  + m[0]*m[7]*m[9]   + m[4]*m[1]*m[11] - m[4]*m[3]*m[9]  - m[8]*m[1]*m[7]   + m[8]*m[3]*m[5];
    inv[15] =  m[0]*m[5]*m[10]  - m[0]*m[6]*m[9]   - m[4]*m[1]*m[10] + m[4]*m[2]*m[9]  + m[8]*m[1]*m[6]   - m[8]*m[2]*m[5];
    double det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
    if (ARG(1)) { float d = (float)det; memcpy(G2H(ARG(1)), &d, 4); }
    if (det == 0.0) return 0;
    float out[16];
    for (int i = 0; i < 16; i++) out[i] = (float)(inv[i] / det);
    memcpy(G2H(ARG(0)), out, sizeof out);
    return ARG(0);
}

// ---- advapi32 / shell32 / comctl32 (Fallout: New Vegas) ----
SHIM(advapi32_GetUserNameA, 2) {   // (buffer, DWORD *size in/out, counting the terminator)
    const char *n = "Player"; uint32_t need = (uint32_t)strlen(n) + 1;
    if (!ARG(1)) return 0;
    if (!ARG(0) || rd32(ARG(1)) < need) { wr32(ARG(1), need); return 0; }
    memcpy(G2H(ARG(0)), n, need); wr32(ARG(1), need); return 1;
}
SHIM(shell32_ShellExecuteA, 6) {   // opening a web page or file from the game: not done; > 32 would mean success
    rt_log("[shell32] ShellExecuteA %s %s: ignored", ARG(1) ? STR(1) : "(open)", ARG(2) ? STR(2) : "");
    return 2;   // SE_ERR_FNF
}
SHIM(comctl32_InitCommonControlsEx, 1) { return 1; }
SHIM(comctl32_ImageList_LoadImageA, 7) { return 0; }
SHIM(comctl32_ImageList_Destroy, 1) { return 1; }

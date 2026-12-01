// The macOS host for win32 guests: AppKit owns the main thread, the guest's WinMain runs on a game thread.
// Windows the guest creates become NSWindows whose content view is backed by a CAMetalLayer (presented by the
// D3D9 layer). Keyboard and mouse events become WM_* messages and the key state GetAsyncKeyState reads.
#import <Cocoa/Cocoa.h>
#import <QuartzCore/CAMetalLayer.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <ctype.h>
#include <strings.h>
#include "rt32.h"

void rt_post_message(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);
static int rt_background(void) { static int b = -1; if (b < 0) b = getenv("RT_BACKGROUND") != NULL; return b; }
uint8_t rt_keys[256];                 // VK -> down
int rt_mouse_x, rt_mouse_y;
static id<MTLDevice> device;

id<MTLDevice> rt_metal_device(void) {
    if (!device) device = MTLCreateSystemDefaultDevice();
    return device;
}

// macOS virtual key code -> Windows VK
static uint8_t vk_of(unsigned short k) {
    static const uint8_t map[128] = {
        [0x00] = 'A', [0x0B] = 'B', [0x08] = 'C', [0x02] = 'D', [0x0E] = 'E', [0x03] = 'F', [0x05] = 'G', [0x04] = 'H',
        [0x22] = 'I', [0x26] = 'J', [0x28] = 'K', [0x25] = 'L', [0x2E] = 'M', [0x2D] = 'N', [0x1F] = 'O', [0x23] = 'P',
        [0x0C] = 'Q', [0x0F] = 'R', [0x01] = 'S', [0x11] = 'T', [0x20] = 'U', [0x09] = 'V', [0x0D] = 'W', [0x07] = 'X',
        [0x10] = 'Y', [0x06] = 'Z',
        [0x1D] = '0', [0x12] = '1', [0x13] = '2', [0x14] = '3', [0x15] = '4', [0x17] = '5', [0x16] = '6', [0x1A] = '7',
        [0x1C] = '8', [0x19] = '9',
        [0x24] = 0x0D, [0x35] = 0x1B, [0x31] = 0x20, [0x30] = 0x09, [0x33] = 0x08, [0x75] = 0x2E,
        [0x7B] = 0x25, [0x7E] = 0x26, [0x7C] = 0x27, [0x7D] = 0x28,
        [0x38] = 0x10, [0x3C] = 0x10, [0x3B] = 0x11, [0x3E] = 0x11, [0x3A] = 0x12, [0x3D] = 0x12,
        [0x7A] = 0x70, [0x78] = 0x71, [0x63] = 0x72, [0x76] = 0x73, [0x60] = 0x74, [0x61] = 0x75, [0x62] = 0x76,
        [0x64] = 0x77, [0x65] = 0x78, [0x6D] = 0x79, [0x67] = 0x7A, [0x6F] = 0x7B,
        [0x74] = 0x21, [0x79] = 0x22, [0x73] = 0x24, [0x77] = 0x23,
    };
    return k < 128 ? map[k] : 0;
}

// macOS virtual key code -> DirectInput scan code (DIK_*)
static uint8_t dik_of(unsigned short k) {
    static const uint8_t map[128] = {
        [0x35] = 0x01, [0x12] = 0x02, [0x13] = 0x03, [0x14] = 0x04, [0x15] = 0x05, [0x17] = 0x06, [0x16] = 0x07, [0x1A] = 0x08,
        [0x1C] = 0x09, [0x19] = 0x0A, [0x1D] = 0x0B, [0x1B] = 0x0C, [0x18] = 0x0D, [0x33] = 0x0E, [0x30] = 0x0F,
        [0x0C] = 0x10, [0x0D] = 0x11, [0x0E] = 0x12, [0x0F] = 0x13, [0x11] = 0x14, [0x10] = 0x15, [0x20] = 0x16, [0x22] = 0x17,
        [0x1F] = 0x18, [0x23] = 0x19, [0x21] = 0x1A, [0x1E] = 0x1B, [0x24] = 0x1C, [0x3B] = 0x1D,
        [0x00] = 0x1E, [0x01] = 0x1F, [0x02] = 0x20, [0x03] = 0x21, [0x05] = 0x22, [0x04] = 0x23, [0x26] = 0x24, [0x28] = 0x25,
        [0x25] = 0x26, [0x29] = 0x27, [0x27] = 0x28, [0x32] = 0x29, [0x38] = 0x2A, [0x2A] = 0x2B,
        [0x06] = 0x2C, [0x07] = 0x2D, [0x08] = 0x2E, [0x09] = 0x2F, [0x0B] = 0x30, [0x2D] = 0x31, [0x2E] = 0x32,
        [0x2B] = 0x33, [0x2F] = 0x34, [0x2C] = 0x35, [0x3C] = 0x36, [0x43] = 0x37, [0x3A] = 0x38, [0x31] = 0x39, [0x39] = 0x3A,
        [0x7A] = 0x3B, [0x78] = 0x3C, [0x63] = 0x3D, [0x76] = 0x3E, [0x60] = 0x3F, [0x61] = 0x40, [0x62] = 0x41, [0x64] = 0x42,
        [0x65] = 0x43, [0x6D] = 0x44, [0x67] = 0x57, [0x6F] = 0x58,
        [0x3E] = 0x9D, [0x3D] = 0xB8, [0x73] = 0xC7, [0x7E] = 0xC8, [0x74] = 0xC9, [0x7B] = 0xCB, [0x7C] = 0xCD, [0x77] = 0xCF,
        [0x7D] = 0xD0, [0x79] = 0xD1, [0x72] = 0xD2, [0x75] = 0xD3,
        [0x52] = 0x52, [0x53] = 0x4F, [0x54] = 0x50, [0x55] = 0x51, [0x56] = 0x4B, [0x57] = 0x4C, [0x58] = 0x4D, [0x59] = 0x47,
        [0x5B] = 0x48, [0x5C] = 0x49, [0x4C] = 0x9C, [0x45] = 0x4E, [0x4E] = 0x4A,
    };
    return k < 128 ? map[k] : 0;
}
void rt_dinput_key(uint8_t dik, int down);   // dinput8.c
void rt_dinput_mouse_move(int dx, int dy); void rt_dinput_mouse_wheel(int dz); void rt_dinput_mouse_button(int b, int down);
int rt_wnd_client_size(uint32_t h, int *cw, int *ch);
int rt_mouse_dx, rt_mouse_dy, rt_mouse_dz;

static void hud_apply(CAMetalLayer *l);
// Metal's performance HUD exists only in a process started with MTL_HUD_ENABLED=1 (Metal reads it when it loads, before
// any code of ours runs): without it, the program starts itself again with it set, once, before anything else happens.
// The HUD then stays hidden until Cmd+Shift+H (hud_apply). RT_NO_METAL_HUD=1 skips this. Claude Opus - 2026-11-28
#include <mach-o/dyld.h>
__attribute__((constructor)) static void hud_env(int argc, char **argv) {
    (void)argc;
    if (getenv("MTL_HUD_ENABLED") || getenv("RT_NO_METAL_HUD")) return;
    char path[4096]; uint32_t n = sizeof path;
    if (_NSGetExecutablePath(path, &n) != 0) return;
    setenv("MTL_HUD_ENABLED", "1", 1);
    execv(path, argv);   // returns only on failure: carry on without the HUD
    unsetenv("MTL_HUD_ENABLED");
}
@interface RtView : NSView
@property uint32_t hwnd;
@end
static int cursor_grabbed;   // (cursor_grab, below)
static void cursor_apply(void);
void rt_user32_capture_lost(void);
// the game has hidden its cursor (play): user32 keeps its mouse capture then (see ReleaseCapture)
static int cursor_count, cursor_null, cursor_fs, cursor_excl;
int rt_cocoa_mouse_grabbed(void) { return cursor_count < 0 || cursor_null || cursor_fs || cursor_excl; }
@implementation RtView
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)wantsUpdateLayer { return YES; }
- (CALayer *)makeBackingLayer {
    CAMetalLayer *l = [CAMetalLayer layer];
    hud_apply(l);
    l.device = rt_metal_device();
    l.pixelFormat = MTLPixelFormatBGRA8Unorm;
    // the game's colors are sRGB (D3D9-era content): tagged so, macOS converts them for the display. Untagged, they
    // were taken as the display's own color space: on a wide-gamut (P3, HDR) display, oversaturated
    { CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB); l.colorspace = cs; CGColorSpaceRelease(cs); }
    l.framebufferOnly = NO;
    l.maximumDrawableCount = 3;
    l.contentsGravity = kCAGravityResizeAspect;   // fullscreen / resized: scale the game's frame, keep its aspect
    l.backgroundColor = CGColorGetConstantColor(kCGColorBlack);   // the bars around it are black, like the screen's
    l.needsDisplayOnBoundsChange = NO;
    return l;
}
// RT_TRACE_KEYS=1: every key event as it arrives (Mac key code, modifiers, what the game gets) and what made the
// window leave or enter fullscreen. Claude Opus - 2026-11-28
static int trace_keys(void) { static int v = -1; if (v < 0) v = getenv("RT_TRACE_KEYS") != NULL; return v; }
static char last_key[96];
static void note_key(NSEvent *e, const char *what) {
    NSEventModifierFlags m = e.modifierFlags;
    snprintf(last_key, sizeof last_key, "%s code %u%s%s%s%s%s", what, e.keyCode, m & NSEventModifierFlagCommand ? " cmd" : "",
             m & NSEventModifierFlagControl ? " ctrl" : "", m & NSEventModifierFlagOption ? " opt" : "", m & NSEventModifierFlagShift ? " shift" : "",
             m & NSEventModifierFlagFunction ? " fn" : "");
    if (trace_keys()) rt_log("[keys] %s", last_key);
}
- (void)key:(NSEvent *)e down:(int)down {
    uint8_t dik = dik_of(e.keyCode);
    if (dik) rt_dinput_key(dik, down);
    uint8_t vk = vk_of(e.keyCode);
    if (!vk) return;
    int repeat = down && rt_keys[vk];
    rt_keys[vk] = (uint8_t)down;
    // the left/right virtual keys too (GetKeyState(VK_LSHIFT) and friends)
    if (vk == 0x10) rt_keys[dik == 0x36 ? 0xA1 : 0xA0] = (uint8_t)down;
    else if (vk == 0x11) rt_keys[dik == 0x9D ? 0xA3 : 0xA2] = (uint8_t)down;
    else if (vk == 0x12) rt_keys[dik == 0xB8 ? 0xA5 : 0xA4] = (uint8_t)down;
    // lParam bits 16-23: the Windows scan code (the DIK code is the set-1 scan code; codes >= 0x80 are "extended", bit 24).
    // Games tell left from right Shift/Ctrl/Alt by it (Unreal: MapVirtualKey(scan, MAPVK_VSC_TO_VK_EX)); the Mac key
    // code must not go there (left Shift is 0x38, which is Alt's scan code)
    uint32_t lp = 1u | ((uint32_t)(dik & 0x7F) << 16) | (dik & 0x80 ? 1u << 24 : 0) | (repeat ? 1u << 30 : 0) | (down ? 0 : 3u << 30);
    rt_post_message(self.hwnd, down ? 0x0100 : 0x0101, vk, lp);   // WM_KEYDOWN / WM_KEYUP
}
// typed text: Windows turns key presses into WM_CHAR (TranslateMessage); games read chat and text boxes from those
// Apple's Metal performance HUD (frame rate, frame time, GPU time, memory) on the game window, switched with
// Cmd+Shift+H (the game never sees that key); RT_METAL_HUD=1 starts with it on. Claude Opus - 2026-11-28
static int hud_on = -1;
static void hud_apply(CAMetalLayer *l) {
    if (hud_on < 0) hud_on = getenv("RT_METAL_HUD") != NULL;
    // the HUD exists only when the app enables it (MetalHudEnabled in the Info.plist, win32.mk); this shows or hides it
    if (@available(macOS 13.0, *)) l.developerHUDProperties = hud_on ? @{@"mode": @"default"} : @{};
}
- (BOOL)hud_key:(NSEvent *)e {
    NSEventModifierFlags m = e.modifierFlags & NSEventModifierFlagDeviceIndependentFlagsMask;
    if (e.keyCode == 32 && m == (NSEventModifierFlagCommand | NSEventModifierFlagShift)) {   // 32: kVK_ANSI_U: MetalFX upscaling
        extern int mtlr_fx_on;
        if (!e.isARepeat) { mtlr_fx_on = mtlr_fx_on == 0; rt_log("[cocoa] MetalFX upscaling %s", mtlr_fx_on ? "on" : "off"); }
        return YES;
    }
    if (e.keyCode != 4 || m != (NSEventModifierFlagCommand | NSEventModifierFlagShift)) return NO;   // 4: kVK_ANSI_H
    if (!e.isARepeat) {
        if (hud_on < 0) hud_on = getenv("RT_METAL_HUD") != NULL;
        hud_on = !hud_on;
        hud_apply((CAMetalLayer *)self.layer);
        rt_log("[cocoa] Metal HUD %s", hud_on ? "on" : "off");
    }
    return YES;
}
- (void)keyDown:(NSEvent *)e {
    note_key(e, e.isARepeat ? "down (repeat)" : "down");
    if ([self hud_key:e]) return;
    [self key:e down:1];
    if (e.modifierFlags & NSEventModifierFlagCommand) return;
    NSString *t = e.characters;
    for (NSUInteger i = 0; i < t.length; i++) {
        unichar ch = [t characterAtIndex:i];
        if (ch == 0x7F) ch = 8;                       // delete key -> backspace
        else if (ch == 3 || ch == '\n') ch = '\r';     // enter
        if (ch >= 0xF700 && ch <= 0xF8FF) continue;   // arrows, function keys: no character
        uint32_t lp = 1u | ((uint32_t)(dik_of(e.keyCode) & 0x7F) << 16) | (e.isARepeat ? 1u << 30 : 0);
        rt_post_message(self.hwnd, 0x0102, ch, lp);   // WM_CHAR
    }
}
- (void)keyUp:(NSEvent *)e { note_key(e, "up"); [self key:e down:0]; }
- (void)flagsChanged:(NSEvent *)e {
    note_key(e, "modifiers");
    uint8_t vk = vk_of(e.keyCode); if (!vk) return;
    NSEventModifierFlags f = e.modifierFlags;
    int down = vk == 0x10 ? !!(f & NSEventModifierFlagShift) : vk == 0x11 ? !!(f & NSEventModifierFlagControl) : !!(f & NSEventModifierFlagOption);
    [self key:e down:down];
}
- (void)mouse:(NSEvent *)e msg:(uint32_t)msg {
    NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
    NSSize s = self.bounds.size;
    // mouse positions are client coordinates of the window as the game knows it (GetClientRect), not the back buffer's
    // pixels: BLR's window stays 960x540 while it renders 1920x1080, and it clips the cursor to 0,0-960,540 every frame.
    // Positions outside that (the parked pointer in the middle of 1920x1080 sat on its corner) made it drop mouse
    // capture, throwing away clicks (silent shots) and freezing the menu pointer. Claude Opus - 2026-11-28
    CGSize cs = ((CAMetalLayer *)self.layer).drawableSize;
    { int cw, ch; if (rt_wnd_client_size(self.hwnd, &cw, &ch)) cs = CGSizeMake(cw, ch); }
    if (cursor_grabbed) {
        // the Mac pointer is parked in the middle of the window: the game's pointer (menus) follows the mouse's
        // movement instead, kept inside the window. Before, it stayed in the middle: a dead menu. Claude Opus - 2026-11-28
        if (e.type != NSEventTypeLeftMouseDown && e.type != NSEventTypeLeftMouseUp && e.type != NSEventTypeRightMouseDown && e.type != NSEventTypeRightMouseUp) {
            double kx = cs.width / (s.width > 0 ? s.width : 1), ky = cs.height / (s.height > 0 ? s.height : 1);
            rt_mouse_x = (int)fmin(fmax(rt_mouse_x + e.deltaX * kx, 0), cs.width - 1);
            rt_mouse_y = (int)fmin(fmax(rt_mouse_y + e.deltaY * ky, 0), cs.height - 1);
        }
    } else {   // client coordinates
        rt_mouse_x = (int)(p.x / s.width * cs.width);
        rt_mouse_y = (int)((s.height - p.y) / s.height * cs.height);
    }
    // Windows sends WM_SETCURSOR (HTCLIENT, the mouse message) first: games hide the cursor there with SetCursor(NULL)
    rt_post_message(self.hwnd, 0x0020, self.hwnd, 1u | (msg << 16));
    rt_post_message(self.hwnd, msg, 0, (uint32_t)(rt_mouse_x & 0xFFFF) | ((uint32_t)rt_mouse_y << 16));
}
- (void)mouseMoved:(NSEvent *)e {
    // deltas in the game's pixels (AppKit's are in points: x2 on a Retina screen)
    CGFloat k = self.window.backingScaleFactor > 0 ? self.window.backingScaleFactor : 1;
    int dx = (int)lround(e.deltaX * k), dy = (int)lround(e.deltaY * k);
    __atomic_add_fetch(&rt_mouse_dx, dx, __ATOMIC_RELAXED); __atomic_add_fetch(&rt_mouse_dy, dy, __ATOMIC_RELAXED);
    rt_dinput_mouse_move(dx, dy);
    [self mouse:e msg:0x0200];
}
- (void)mouseDragged:(NSEvent *)e { [self mouseMoved:e]; }
- (void)rightMouseDragged:(NSEvent *)e { [self mouseMoved:e]; }
- (void)otherMouseDragged:(NSEvent *)e { [self mouseMoved:e]; }
// the wheel as Windows reports it: 120 per notch (WHEEL_DELTA). A wheel mouse: one notch per click (macOS accelerates
// its deltas: scaled, a quick spin was hundreds of notches). A trackpad or Magic Mouse: a notch per 10 points of
// finger travel, and no inertia (its momentum events kept zooming Fallout: New Vegas's map after the fingers lifted,
// and bounced back at the end). The direction is the system's (natural scrolling included).
- (void)scrollWheel:(NSEvent *)e {
    static double acc;
    if (e.momentumPhase != NSEventPhaseNone) return;
    if (e.phase == NSEventPhaseBegan) acc = 0;
    double d = e.scrollingDeltaY;
    int notches;
    if (e.hasPreciseScrollingDeltas) {
        if ((d > 0 && acc < 0) || (d < 0 && acc > 0)) acc = 0;   // reversed: start over
        acc += d; notches = (int)(acc / 10.0); acc -= notches * 10.0;
    } else notches = d > 0 ? 1 : d < 0 ? -1 : 0;
    if (!notches) return;
    int dz = notches * 120;
    __atomic_add_fetch(&rt_mouse_dz, dz, __ATOMIC_RELAXED); rt_dinput_mouse_wheel(dz);
}
- (void)mouseDown:(NSEvent *)e { if (!cursor_grabbed) cursor_apply(); rt_keys[1] = 1; rt_dinput_mouse_button(0, 1); [self mouse:e msg:0x0201]; }
- (void)mouseUp:(NSEvent *)e { rt_keys[1] = 0; rt_dinput_mouse_button(0, 0); [self mouse:e msg:0x0202]; }
- (void)rightMouseDown:(NSEvent *)e { rt_keys[2] = 1; rt_dinput_mouse_button(1, 1); [self mouse:e msg:0x0204]; }
- (void)rightMouseUp:(NSEvent *)e { rt_keys[2] = 0; rt_dinput_mouse_button(1, 0); [self mouse:e msg:0x0205]; }
@end

static int cursor_hidden;   // (and cursor_count, cursor_null, cursor_fs above:) ShowCursor counter, NSCursor hidden, SetCursor(NULL), D3D fullscreen
// While the game hides the cursor it steers by mouse movement alone (its own pointer in menus, the camera in play):
// the Mac pointer is parked in the middle of the game window and detached from the mouse, so it cannot wander out
// of the window and click another app. Movement deltas still arrive. RT_NO_MOUSE_GRAB=1 turns this off.
static NSMutableDictionary<NSNumber *, NSWindow *> *windows;   // (defined below)
static void cursor_grab(int on) {
    static int off = -1; if (off < 0) off = getenv("RT_NO_MOUSE_GRAB") != NULL;
    if (off) return;
    NSWindow *w = NSApp.keyWindow;
    if (on && (!w || !windows || ![windows.allValues containsObject:w])) {   // not key (yet): a visible game window of the active app
        w = nil;
        if (NSApp.isActive) for (NSWindow *x in windows.allValues) if (x.isVisible && x.occlusionState & NSWindowOcclusionStateVisible) { w = x; break; }
        if (!w) on = 0;
    }
    if (on == cursor_grabbed) return;
    cursor_grabbed = on;
    if (getenv("RT_TRACE_KEYS")) rt_log("[cocoa] mouse %s (cursor shown by the game: %d, key window ours: %d, app active: %d)", on ? "grabbed" : "released",
                                        cursor_count >= 0 && !cursor_null, w && windows && [windows.allValues containsObject:w], NSApp.isActive);
    if (on) {
        NSRect f = [w convertRectToScreen:w.contentView.frame];
        CGFloat H = NSScreen.screens.firstObject.frame.size.height;   // CG coordinates: origin at the top left of the main screen
        CGWarpMouseCursorPosition(CGPointMake(NSMidX(f), H - NSMidY(f)));
        CGAssociateMouseAndMouseCursorPosition(false);
    } else { CGAssociateMouseAndMouseCursorPosition(true); rt_user32_capture_lost(); }
}
static void cursor_apply(void) {   // main thread: hidden while the game hides it (ShowCursor < 0 or SetCursor(NULL))
    int hide = (cursor_count < 0 || cursor_null || cursor_fs || cursor_excl) && NSApp.isActive;
    if (hide && !cursor_hidden) { [NSCursor hide]; cursor_hidden = 1; }
    else if (!hide && cursor_hidden) { [NSCursor unhide]; cursor_hidden = 0; }
    cursor_grab(cursor_hidden);
}
@interface RtWindowDelegate : NSObject <NSWindowDelegate>
@property uint32_t hwnd;
@end
@implementation RtWindowDelegate
- (BOOL)windowShouldClose:(NSWindow *)w { rt_post_message(self.hwnd, 0x0010, 0, 0); return NO; }   // WM_CLOSE
static void layer_report(NSWindow *w, const char *when) {
    CAMetalLayer *l = (CAMetalLayer *)w.contentView.layer;
    rt_log("[cocoa] %s: window %.0fx%.0f pt, layer bounds %.0fx%.0f scale %.1f, drawable %.0fx%.0f, gravity %s, fullscreen %d", when,
           w.frame.size.width, w.frame.size.height, l.bounds.size.width, l.bounds.size.height, l.contentsScale,
           l.drawableSize.width, l.drawableSize.height, l.contentsGravity.UTF8String, (w.styleMask & NSWindowStyleMaskFullScreen) != 0);
}
- (void)windowDidEnterFullScreen:(NSNotification *)n { layer_report(n.object, "entered fullscreen"); }
- (void)windowDidExitFullScreen:(NSNotification *)n { layer_report(n.object, "left fullscreen"); rt_log("[cocoa] left fullscreen; last key event: %s", last_key); }
- (void)windowWillExitFullScreen:(NSNotification *)n { rt_log("[cocoa] leaving fullscreen; last key event: %s", last_key); }
- (void)windowDidBecomeKey:(NSNotification *)n {
    cursor_apply();
    rt_post_message(self.hwnd, 0x0006, 1, 0);   // WM_ACTIVATE
}
- (void)windowDidResignKey:(NSNotification *)n {
    if (getenv("RT_TRACE_KEYS")) rt_log("[cocoa] game window lost focus (now in front: %s)", NSWorkspace.sharedWorkspace.frontmostApplication.localizedName.UTF8String ?: "?");
    if (cursor_hidden) { [NSCursor unhide]; cursor_hidden = 0; }   // the cursor comes back over other apps
    cursor_grab(0);
    rt_user32_capture_lost();
    // keys are released, but the game is not told it was deactivated unless RT_SEND_DEACTIVATE is set: a fullscreen
    // Direct3D 9 game (Unreal Engine 3) answers WM_ACTIVATE(inactive) by minimizing and suspending its render thread
    // until the device comes back, which never happens here (the Mac window keeps rendering in the background)
    memset(rt_keys, 0, sizeof rt_keys);
    static int send = -1; if (send < 0) send = getenv("RT_SEND_DEACTIVATE") != NULL;
    if (send) rt_post_message(self.hwnd, 0x0006, 0, 0);
}
@end

// The game's window. Fullscreen is macOS's own (a fullscreen Space) unless RT_BORDERLESS_FULLSCREEN is set: then the
// window loses its frame and covers the screen instead, with the Dock and the menu bar hidden. macOS turns Game Mode on
// for a game app in a fullscreen Space, and then holds it to the display's refresh rate even with display sync off; a
// window covering the screen is not a fullscreen Space. (A window without a title bar can't take the keyboard unless
// it says it can.)
@interface RtWindow : NSWindow
@property BOOL rtCovers;                      // borderless fullscreen is on
@property NSRect rtSavedFrame;
@property NSWindowStyleMask rtSavedMask;
@end
@implementation RtWindow
- (BOOL)canBecomeKeyWindow { return YES; }
- (BOOL)canBecomeMainWindow { return YES; }
@end
// The game's window comes to the front of every app's windows, and the app becomes the active one. A request to
// activate can be turned down when another app is in front (an app started from the Finder whose first window, the
// settings window, has closed since): the window is ordered front regardless, and the request is made again for a
// few seconds while the app is still not active.
static void bring_forward(NSWindow *win) {
    void (^go)(void) = ^{
        [win orderFrontRegardless]; [win makeKeyWindow];
        [NSApp activateIgnoringOtherApps:YES];
        [NSRunningApplication.currentApplication activateWithOptions:NSApplicationActivateAllWindows];
    };
    go();
    for (int k = 1; k <= 4; k++)
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(k * 0.6 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            if (!NSApp.isActive || !win.isKeyWindow) { rt_log("[cocoa] the game's window is not in front yet (app active %d, key %d): asking again", NSApp.isActive, win.isKeyWindow); go(); }
        });
}
static int borderless_fullscreen(void) { static int v = -1; if (v < 0) v = getenv("RT_BORDERLESS_FULLSCREEN") != NULL; return v; }
static int window_is_fullscreen(NSWindow *w) {
    return w && ((w.styleMask & NSWindowStyleMaskFullScreen) || ([w isKindOfClass:RtWindow.class] && ((RtWindow *)w).rtCovers));
}

static NSMutableDictionary<NSNumber *, NSWindow *> *windows;

// called from the game thread; returns the window's CAMetalLayer (retained)
void *rt_cocoa_create_window(uint32_t hwnd, const char *title, int w, int h) {
    __block CAMetalLayer *layer = nil;
    NSString *t = [NSString stringWithUTF8String:title ? title : ""] ?: @"";
    dispatch_sync(dispatch_get_main_queue(), ^{
        if (!windows) windows = [NSMutableDictionary new];
        NSRect r = NSMakeRect(0, 0, w, h);
        NSWindow *win = [[RtWindow alloc] initWithContentRect:r styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                              NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                                      backing:NSBackingStoreBuffered defer:NO];
        win.title = t;
        win.releasedWhenClosed = NO;
        win.collectionBehavior |= NSWindowCollectionBehaviorFullScreenPrimary;
        RtView *v = [[RtView alloc] initWithFrame:r];
        v.hwnd = hwnd; v.wantsLayer = YES;
        // AppKit sets a layer-backed view's contentsGravity from layerContentsPlacement (default: stretch both axes);
        // keep the game's aspect when the window or the fullscreen screen has another shape (black bars, as Windows
        // scaling does)
        v.layerContentsPlacement = NSViewLayerContentsPlacementScaleProportionallyToFit;
        win.contentView = v;
        win.backgroundColor = NSColor.blackColor;   // what shows around the game's aspect in fullscreen
        RtWindowDelegate *d = [RtWindowDelegate new]; d.hwnd = hwnd;
        win.delegate = d;
        objc_setAssociatedObject(win, "rtdelegate", d, OBJC_ASSOCIATION_RETAIN);
        win.acceptsMouseMovedEvents = YES;
        [win center];
        if (rt_background()) {   // RT_BACKGROUND=1: shown, but neither focused nor brought forward (scripted runs)
            [win orderFrontRegardless];
            [win makeFirstResponder:v];
            rt_post_message(hwnd, 0x0006, 1, 0);   // WM_ACTIVATE: the game runs as if it had the focus
        } else {
            [win makeKeyAndOrderFront:nil];
            [win makeFirstResponder:v];
            bring_forward(win);
        }
        windows[@(hwnd)] = win;
        layer = (CAMetalLayer *)v.layer;
        layer.drawableSize = CGSizeMake(w, h);
    });
    return (__bridge_retained void *)layer;
}

// the game's main window (the first one made): key again when another window goes away
static void focus_main(void) {
    NSNumber *first = nil;
    for (NSNumber *k in windows) if (!first || k.unsignedIntValue < first.unsignedIntValue) first = k;
    NSWindow *w = first ? windows[first] : nil;
    if (w && w.isVisible && !rt_background()) { [w makeKeyAndOrderFront:nil]; [w makeFirstResponder:w.contentView]; }
}
void rt_cocoa_set_visible(uint32_t hwnd, int visible) {
    dispatch_async(dispatch_get_main_queue(), ^{
        NSWindow *w = windows[@(hwnd)]; if (!w) return;
        if (visible) [w orderFront:nil]; else { [w orderOut:nil]; focus_main(); }
    });
}
void rt_cocoa_close_window(uint32_t hwnd) {
    dispatch_async(dispatch_get_main_queue(), ^{
        NSWindow *w = windows[@(hwnd)]; if (!w) return;
        [windows removeObjectForKey:@(hwnd)];
        w.delegate = nil; [w orderOut:nil]; [w close];
        focus_main();
    });
}

// the pixel size of what a window's layer shows (its drawable): the size the presenter must fill. On a Retina screen
// this is twice the window's point size, and in macOS fullscreen it is not the size the game gave its window.
int rt_cocoa_drawable_size(void *layer, int *w, int *h) {
    if (!layer) return 0;
    CGSize d = ((__bridge CAMetalLayer *)layer).drawableSize;
    if (d.width < 1 || d.height < 1) return 0;
    *w = (int)d.width; *h = (int)d.height;
    return 1;
}

void rt_cocoa_set_size(uint32_t hwnd, int w, int h) {
    dispatch_async(dispatch_get_main_queue(), ^{
        NSWindow *win = windows[@(hwnd)];
        if (!win) return;
        [win setContentSize:NSMakeSize(w, h)];
        ((CAMetalLayer *)win.contentView.layer).drawableSize = CGSizeMake(w, h);
    });
}

// fullscreen on/off (macOS fullscreen space; the layer scales the game's back buffer to the screen)
int rt_cocoa_set_fullscreen(uint32_t hwnd, int on) {
    dispatch_async(dispatch_get_main_queue(), ^{
        NSWindow *win = windows[@(hwnd)];
        if (!win) return;
        if (borderless_fullscreen() && [win isKindOfClass:RtWindow.class] && !(win.styleMask & NSWindowStyleMaskFullScreen)) {
            RtWindow *rw = (RtWindow *)win;
            if (on && !rw.rtCovers) {
                rt_log("[cocoa] the game asks for fullscreen on: the window covers the screen (borderless)");
                rw.rtSavedFrame = win.frame; rw.rtSavedMask = win.styleMask; rw.rtCovers = YES;
                win.styleMask = NSWindowStyleMaskBorderless;
                NSApp.presentationOptions = NSApplicationPresentationHideDock | NSApplicationPresentationHideMenuBar;
                [win setFrame:(win.screen ?: NSScreen.mainScreen).frame display:YES];
                [win makeKeyAndOrderFront:nil]; [win makeFirstResponder:win.contentView];
                if (!rt_background()) bring_forward(win);
            } else if (!on && rw.rtCovers) {
                rt_log("[cocoa] the game asks for fullscreen off: the window gets its frame back");
                rw.rtCovers = NO;
                NSApp.presentationOptions = NSApplicationPresentationDefault;
                win.styleMask = rw.rtSavedMask;
                [win setFrame:rw.rtSavedFrame display:YES];
                [win makeKeyAndOrderFront:nil]; [win makeFirstResponder:win.contentView];
            }
            return;
        }
        int is = (win.styleMask & NSWindowStyleMaskFullScreen) != 0;
        if (is != (on != 0)) { rt_log("[cocoa] the game asks for fullscreen %s (last key event: %s)", on ? "on" : "off", last_key); [win toggleFullScreen:nil]; if (on && !rt_background()) bring_forward(win); }
    });
    return 1;
}
int rt_cocoa_is_fullscreen(uint32_t hwnd) {
    __block int r = 0;
    dispatch_sync(dispatch_get_main_queue(), ^{ NSWindow *w = windows[@(hwnd)]; r = window_is_fullscreen(w); });
    return r;
}

void rt_cocoa_set_title(uint32_t hwnd, const char *title) {
    NSString *t = [NSString stringWithUTF8String:title] ?: @"";
    dispatch_async(dispatch_get_main_queue(), ^{ windows[@(hwnd)].title = t; });
}

// the display's refresh rate (Hz): ProMotion Macs run at 120
int rt_cocoa_refresh_hz(void) {
    __block NSInteger hz = 60;
    void (^q)(void) = ^{ hz = NSScreen.mainScreen.maximumFramesPerSecond; };
    if ([NSThread isMainThread]) q(); else dispatch_sync(dispatch_get_main_queue(), q);
    return hz > 0 ? (int)hz : 60;
}
// ShowCursor's display counter: the cursor is hidden while it is below zero (Windows semantics)
int rt_cocoa_cursor_count(void) { return __atomic_load_n(&cursor_count, __ATOMIC_SEQ_CST); }
int rt_cocoa_show_cursor(int show) {
    int n = __atomic_add_fetch(&cursor_count, show ? 1 : -1, __ATOMIC_SEQ_CST);
    if (getenv("RT_TRACE_KEYS")) rt_log("[user32] ShowCursor(%d): count %d", show, n);
    dispatch_async(dispatch_get_main_queue(), ^{
        cursor_apply();
    });
    return n;
}
// exclusive fullscreen (D3D9 Windowed = FALSE): Windows draws no system cursor over the game there
void rt_cocoa_set_cursor_fullscreen(int on) {
    __atomic_store_n(&cursor_fs, on, __ATOMIC_SEQ_CST);
    dispatch_async(dispatch_get_main_queue(), ^{ cursor_apply(); });
}
// a DirectInput mouse acquired in exclusive mode: Windows hides the system cursor (the game draws its own, e.g.
// Fallout: New Vegas's menus)
void rt_cocoa_set_cursor_exclusive(int on) {
    if (__atomic_exchange_n(&cursor_excl, on, __ATOMIC_SEQ_CST) == on) return;
    dispatch_async(dispatch_get_main_queue(), ^{ cursor_apply(); });
}
// SetCursor: NULL hides the cursor over the game (the usual way games hide it); any cursor shows it
void rt_cocoa_set_cursor_null(int null) {
    if (__atomic_exchange_n(&cursor_null, null, __ATOMIC_SEQ_CST) == null) return;
    dispatch_async(dispatch_get_main_queue(), ^{ cursor_apply(); });
}

void rt_cocoa_screen_size(int *w, int *h) {
    __block NSSize s;
    if ([NSThread isMainThread]) s = NSScreen.mainScreen.frame.size;
    else dispatch_sync(dispatch_get_main_queue(), ^{ s = NSScreen.mainScreen.frame.size; });
    *w = (int)s.width; *h = (int)s.height;
}
// the largest screen in pixels (Retina backing size): the desktop mode D3D-era games cap their mode lists at
void rt_cocoa_screen_pixels(int *w, int *h) {
    __block int bw = 0, bh = 0;
    void (^get)(void) = ^{
        for (NSScreen *sc in NSScreen.screens) {
            int x = (int)(sc.frame.size.width * sc.backingScaleFactor), y = (int)(sc.frame.size.height * sc.backingScaleFactor);
            if ((long)x * y > (long)bw * bh) { bw = x; bh = y; }
        }
    };
    if ([NSThread isMainThread]) get(); else dispatch_sync(dispatch_get_main_queue(), get);
    if (!bw) rt_cocoa_screen_size(&bw, &bh);
    *w = bw; *h = bh;
}

// ---- automation, for scripted runs (benchmarks): RT_AUTOKEYS="<seconds>:<key>[,...]" presses keys at those times
// after launch, with the game window brought to the front. Keys: ret esc space up down left right, or a macOS key
// code number; key/ms holds it that long (default 150). Controller buttons (slot 0): a b x y start back pup pdown
// pleft pright. Some game dialogs only take keys that come from outside the process (System Events); a script can
// wait for the "[auto] saved data read" log line and send those itself.
static void autokey_internal(unsigned short code, int down);
// real key events, posted to this process (they take the normal keyboard path: AppKit -> the view -> DirectInput state
// and window messages); RT_AUTOKEYS_INTERNAL=1 injects into that path directly instead
static void autokey(unsigned short code, int down) {
    static int internal = -1; if (internal < 0) internal = getenv("RT_AUTOKEYS_INTERNAL") != NULL;
    if (down && windows.count) {
        extern uint64_t rt_last_surface_hwnd;
        NSWindow *w = rt_last_surface_hwnd && windows[@((uint32_t)rt_last_surface_hwnd)] ? windows[@((uint32_t)rt_last_surface_hwnd)] : windows[[windows.allKeys firstObject]];
        if (!rt_background() && !NSApp.isActive) [NSApp activateIgnoringOtherApps:YES];
        if (!rt_background() && !w.isKeyWindow) [w makeKeyAndOrderFront:nil];
    }
    if (internal) { autokey_internal(code, down); return; }
    CGEventRef ev = CGEventCreateKeyboardEvent(NULL, (CGKeyCode)code, down ? true : false);
    if (!ev) { autokey_internal(code, down); return; }
    CGEventPostToPid(getpid(), ev);
    CFRelease(ev);
}
static void autokey_internal(unsigned short code, int down) {
    uint8_t dik = dik_of(code), vk = vk_of(code);
    if (down && windows.count) {   // games ignore keys while inactive: scripted runs take the focus
        extern uint64_t rt_last_surface_hwnd;
        NSWindow *w = rt_last_surface_hwnd && windows[@((uint32_t)rt_last_surface_hwnd)] ? windows[@((uint32_t)rt_last_surface_hwnd)] : windows[[windows.allKeys firstObject]];
        if (!rt_background() && !NSApp.isActive) [NSApp activateIgnoringOtherApps:YES];
        if (!rt_background() && !w.isKeyWindow) [w makeKeyAndOrderFront:nil];
    }
    if (dik) rt_dinput_key(dik, down);
    if (!vk || !windows.count) return;
    extern uint64_t rt_last_surface_hwnd;   // the window the game renders to (the one it reads messages for)
    uint32_t hwnd = rt_last_surface_hwnd && windows[@((uint32_t)rt_last_surface_hwnd)] ? (uint32_t)rt_last_surface_hwnd : (uint32_t)[[windows.allKeys firstObject] unsignedIntValue];
    rt_keys[vk] = (uint8_t)down;
    rt_post_message(hwnd, down ? 0x0100 : 0x0101, vk, 1u | ((uint32_t)code << 16) | (down ? 0 : 3u << 30));
}
static void autokeys_schedule(const char *e);
static void layer_report(NSWindow *w, const char *when);
static void automouse_schedule(const char *e);
static void *cmd_thread(void *arg);
// RT_AUTO_UNTIL_LOAD=<key>[/<seconds>]: press it every few seconds (default 2) until the game first reads its saved
// data (rt_auto_event("load"), steam32.c), then RT_AUTOKEYS_AFTER_LOAD runs with times relative to that moment:
// menus timed from an event in the game, not from launch.
static volatile int auto_loaded;
void rt_auto_event(const char *what) {
    if (strcmp(what, "load") || auto_loaded) return;
    auto_loaded = 1;
    const char *e = getenv("RT_AUTOKEYS_AFTER_LOAD");
    if (e || getenv("RT_AUTO_UNTIL_LOAD")) rt_log("[auto] saved data read");   // scripts can wait for this line
    if (e) dispatch_async(dispatch_get_main_queue(), ^{ autokeys_schedule(e); });
}
static void auto_until_load(unsigned short code, double every) {
    if (auto_loaded) return;
    autokey(code, 1);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.15 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ autokey(code, 0); });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(every * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ auto_until_load(code, every); });
}
static void autokeys_start(void) {
    const char *u = getenv("RT_AUTO_UNTIL_LOAD");
    if (u) {
        double every = 2; const char *sl = strchr(u, '/'); if (sl) every = atof(sl + 1);
        unsigned short code = !strncmp(u, "ret", 3) ? 36 : !strncmp(u, "space", 5) ? 49 : (unsigned short)atoi(u);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(5 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ auto_until_load(code, every); });
    }
    const char *e = getenv("RT_AUTOKEYS");
    if (e) autokeys_schedule(e);
    const char *mo = getenv("RT_AUTOMOUSE");
    if (mo) automouse_schedule(mo);
    if (getenv("RT_CMD_FILE")) { pthread_t th; pthread_create(&th, NULL, cmd_thread, NULL); }
    const char *fs = getenv("RT_TEST_FULLSCREEN_AT");   // debugging: toggle the game window's fullscreen then, report its layer
    if (fs) dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(atof(fs) * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        NSNumber *first = nil; for (NSNumber *k in windows) if (!first || k.unsignedIntValue < first.unsignedIntValue) first = k;
        NSWindow *w = first ? windows[first] : nil; if (!w) return;
        layer_report(w, "before fullscreen"); [w toggleFullScreen:nil];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(4 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ layer_report(w, "4 s later"); });
    });
}
// RT_AUTOMOUSE="<seconds>:<x>/<y>[/click|/rclick],...": moves the mouse to x,y (the game's back-buffer pixels) in the game
// window at those times after launch, optionally clicking there: the window messages the view would send
static void automouse_schedule(const char *e) {
    char *list = strdup(e), *save = NULL;
    for (char *t = strtok_r(list, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        double at = atof(t); char *k = strchr(t, ':'); if (!k) continue; k++;
        int x = atoi(k); char *sl = strchr(k, '/'); if (!sl) continue; int y = atoi(sl + 1);
        char *act = strchr(sl + 1, '/'); int click = act ? (!strcmp(act + 1, "rclick") ? 2 : 1) : 0;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(at * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            if (!windows.count) return;
            NSNumber *first = nil; for (NSNumber *n in windows) if (!first || n.unsignedIntValue < first.unsignedIntValue) first = n;
            uint32_t h = first.unsignedIntValue; uint32_t lp = (uint32_t)(x & 0xFFFF) | ((uint32_t)y << 16);
            __atomic_add_fetch(&rt_mouse_dx, x - rt_mouse_x, __ATOMIC_RELAXED); __atomic_add_fetch(&rt_mouse_dy, y - rt_mouse_y, __ATOMIC_RELAXED);
            rt_dinput_mouse_move(x - rt_mouse_x, y - rt_mouse_y);
            rt_mouse_x = x; rt_mouse_y = y;
            rt_post_message(h, 0x0020, h, 1u | (0x0200u << 16)); rt_post_message(h, 0x0200, 0, lp);
            rt_log("[auto] mouse to %d,%d%s", x, y, click ? " and click" : "");
            if (!click) return;
            uint32_t dn = click == 2 ? 0x0204 : 0x0201, kb = click == 2 ? 2 : 1;
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.2 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ rt_keys[kb] = 1; rt_dinput_mouse_button((int)kb - 1, 1); rt_post_message(h, dn, kb, lp); });
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.35 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ rt_keys[kb] = 0; rt_dinput_mouse_button((int)kb - 1, 0); rt_post_message(h, dn + 1, 0, lp); });
        });
    }
    free(list);
}
// ---- RT_CMD_FILE=<path>: remote control for scripted runs. Whenever the file exists the game reads it, deletes it and
// runs its lines in order: "click X Y", "rclick X Y", "move X Y" (the game's back-buffer pixels), "key NAME" (ret esc
// space tab up down left right bksp, a letter or digit, f1..f12, or a macOS key code), "type TEXT", "sleep MS",
// "shot NAME" (logs/NAME.png: RT_SHOT_DIR/NAME.png). Input is injected into the game (messages, DirectInput), so it
// works while the window is in the background. Each command is logged ("[cmd] ...").
static uint32_t cmd_hwnd(void) {
    NSNumber *first = nil; for (NSNumber *n in windows) if (!first || n.unsignedIntValue < first.unsignedIntValue) first = n;
    return first.unsignedIntValue;
}
static void cmd_mouse(int x, int y, int click) {   // main thread
    uint32_t h = cmd_hwnd(); if (!h) return;
    uint32_t lp = (uint32_t)(x & 0xFFFF) | ((uint32_t)y << 16);
    __atomic_add_fetch(&rt_mouse_dx, x - rt_mouse_x, __ATOMIC_RELAXED); __atomic_add_fetch(&rt_mouse_dy, y - rt_mouse_y, __ATOMIC_RELAXED);
    rt_dinput_mouse_move(x - rt_mouse_x, y - rt_mouse_y);
    rt_mouse_x = x; rt_mouse_y = y;
    rt_post_message(h, 0x0020, h, 1u | (0x0200u << 16)); rt_post_message(h, 0x0200, 0, lp);
    if (!click) return;
    uint32_t dn = click == 2 ? 0x0204 : 0x0201, kb = click == 2 ? 2 : 1;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.12 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ rt_keys[kb] = 1; rt_dinput_mouse_button((int)kb - 1, 1); rt_post_message(h, dn, kb, lp); });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.24 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ rt_keys[kb] = 0; rt_dinput_mouse_button((int)kb - 1, 0); rt_post_message(h, dn + 1, 0, lp); });
}
static int cmd_keycode(const char *k) {
    static const struct { const char *n; int c; } named[] = {{"ret", 36}, {"esc", 53}, {"space", 49}, {"tab", 48}, {"up", 126}, {"down", 125},
        {"left", 123}, {"right", 124}, {"bksp", 51}, {"shift", 56}, {"ctrl", 59}, {"alt", 58}, {"f1", 122}, {"f2", 120}, {"f3", 99}, {"f4", 118},
        {"f5", 96}, {"f6", 97}, {"f7", 98}, {"f8", 100}, {"f9", 101}, {"f10", 109}, {"f11", 103}, {"f12", 111}};
    for (unsigned i = 0; i < sizeof named / sizeof *named; i++) if (!strcasecmp(k, named[i].n)) return named[i].c;
    if (k[0] && !k[1]) { int ch = toupper((unsigned char)k[0]); for (int c = 0; c < 128; c++) if (vk_of((unsigned short)c) == ch) return c; }
    return atoi(k);
}
static void *cmd_thread(void *arg) {
    const char *path = getenv("RT_CMD_FILE"), *dir = getenv("RT_SHOT_DIR");
    for (;;) {
        usleep(200000);
        FILE *f = fopen(path, "r"); if (!f) continue;
        char lines[64][512]; int n = 0;
        while (n < 64 && fgets(lines[n], sizeof lines[n], f)) { lines[n][strcspn(lines[n], "\r\n")] = 0; if (lines[n][0]) n++; }
        fclose(f); unlink(path);
        for (int i = 0; i < n; i++) {
            char *l = lines[i], op[16] = ""; int x = 0, y = 0;
            sscanf(l, "%15s", op);
            const char *arg = l + strlen(op); while (*arg == ' ') arg++;
            rt_log("[cmd] %s", l);
            if (!strcmp(op, "click") || !strcmp(op, "rclick") || !strcmp(op, "move")) {
                if (sscanf(arg, "%d %d", &x, &y) != 2) continue;
                int c = op[0] == 'c' ? 1 : op[0] == 'r' ? 2 : 0;
                dispatch_sync(dispatch_get_main_queue(), ^{ cmd_mouse(x, y, c); });
                usleep(400000);
            } else if (!strcmp(op, "key")) {
                int code = cmd_keycode(arg);
                dispatch_sync(dispatch_get_main_queue(), ^{ autokey_internal((unsigned short)code, 1); });
                usleep(120000);
                dispatch_sync(dispatch_get_main_queue(), ^{ autokey_internal((unsigned short)code, 0); });
                usleep(150000);
            } else if (!strcmp(op, "type")) {
                uint32_t h = cmd_hwnd();
                for (const char *t = arg; *t; t++) { rt_post_message(h, 0x0102, (uint8_t)*t, 1); usleep(30000); }
            } else if (!strcmp(op, "sleep")) {
                usleep((useconds_t)atoi(arg) * 1000u);
            } else if (!strcmp(op, "shot")) {
                __block int num = 0;
                dispatch_sync(dispatch_get_main_queue(), ^{ NSWindow *w = windows[@(cmd_hwnd())]; num = w ? (int)w.windowNumber : 0; });
                char cmd[1200]; snprintf(cmd, sizeof cmd, "screencapture -x -o -l %d '%s/%s.png' 2>&1", num, dir && *dir ? dir : ".", arg);
                int rc = num ? system(cmd) : -1;
                rt_log("[cmd] shot %s -> %d", arg, rc);
            }
        }
    }
    return NULL;
}

static void autokeys_schedule(const char *e) {
    char *list = strdup(e), *save = NULL;
    for (char *t = strtok_r(list, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        double at = atof(t); char *k = strchr(t, ':'); if (!k) continue; k++;
        double hold = 0.15; char *hs = strchr(k, '/'); if (hs) { *hs = 0; hold = atof(hs + 1) / 1000.0; }   // key/ms: hold time
        static const struct { const char *n; uint16_t b; } pad[] = {{"a", 0x1000}, {"b", 0x2000}, {"x", 0x4000}, {"y", 0x8000},
            {"start", 0x10}, {"back", 0x20}, {"pup", 0x1}, {"pdown", 0x2}, {"pleft", 0x4}, {"pright", 0x8}};
        uint16_t pb = 0; for (unsigned i = 0; i < sizeof pad / sizeof *pad; i++) if (!strcmp(k, pad[i].n)) pb = pad[i].b;
        if (pb) {   // controller buttons (misc.c: a virtual controller in slot 0)
            extern volatile uint16_t rt_auto_pad; extern int rt_auto_pad_on;
            rt_auto_pad_on = 1;
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(at * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ rt_auto_pad |= pb; });
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)((at + hold) * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ rt_auto_pad &= (uint16_t)~pb; });
            continue;
        }
        unsigned short code = !strcmp(k, "ret") ? 36 : !strcmp(k, "esc") ? 53 : !strcmp(k, "space") ? 49 : !strcmp(k, "up") ? 126 :
                              !strcmp(k, "down") ? 125 : !strcmp(k, "left") ? 123 : !strcmp(k, "right") ? 124 : (unsigned short)atoi(k);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(at * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ autokey(code, 1); });
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)((at + hold) * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ autokey(code, 0); });
    }
    free(list);
}

// ---- app ----
// Quit (Cmd-Q) asks the game to close, as its window's close button does (WM_CLOSE), so it shuts down and saves the
// way it does on Windows; a second Quit while it hasn't exited ends the process.
@interface RtAppDelegate : NSObject <NSApplicationDelegate>
@end
@implementation RtAppDelegate
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)app {
    static int asked;
    if (asked++ || !windows.count) return NSTerminateNow;
    for (NSNumber *h in windows) rt_post_message(h.unsignedIntValue, 0x0010, 0, 0);   // WM_CLOSE
    return NSTerminateCancel;
}
@end
static RtAppDelegate *app_delegate;
static void (*game_main)(void);
static void *game_thread(void *p) { (void)p; game_main(); return NULL; }

// RT_SHOT_AT=5,20,60 (seconds after start), RT_SHOT_DIR=<folder>: saves a PNG of each of the game's own windows (and
// only those: screencapture -l <window number>) at those times, for debugging what the game shows.
#include <unistd.h>
static void *shot_thread(void *p) {
    (void)p;
    const char *at = getenv("RT_SHOT_AT"), *dir = getenv("RT_SHOT_DIR");
    if (!at || !*at) return NULL;
    char list[256]; snprintf(list, sizeof list, "%s", at);
    unsigned elapsed = 0;
    for (char *tok = strtok(list, ","); tok; tok = strtok(NULL, ",")) {
        unsigned t = (unsigned)atoi(tok);
        if (t > elapsed) { sleep(t - elapsed); elapsed = t; }
        __block NSMutableArray<NSNumber *> *nums = [NSMutableArray array];
        dispatch_sync(dispatch_get_main_queue(), ^{
            for (NSWindow *w in NSApp.windows) if (w.isVisible && w.windowNumber > 0) [nums addObject:@(w.windowNumber)];
        });
        int k = 0;
        for (NSNumber *n in nums) {
            char cmd[1024];
            snprintf(cmd, sizeof cmd, "screencapture -x -o -l %d '%s/shot_%02us_w%d.png' 2>&1", n.intValue, dir && *dir ? dir : ".", t, k++);
            int rc = system(cmd);
            rt_log("[shot] %us: window %d -> shot_%02us_w%d.png (%d)", t, n.intValue, t, k - 1, rc);
        }
        if (!nums.count) rt_log("[shot] %us: no visible window", t);
    }
    return NULL;
}

void rt_cocoa_run(void (*fn)(void)) {
    if (getenv("RT_SHOT_AT")) { pthread_t th; pthread_create(&th, NULL, shot_thread, NULL); }
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        {   // a game: no App Nap (macOS stretches the timers and sleeps of an app in the background or covered by other
            // windows, and a frame limiter built on Sleep() then drops to a fraction of its rate). Claude Fable - 2026-11-28
            static id activity;
            activity = [[NSProcessInfo processInfo] beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep | NSActivityLatencyCritical
                                                                      reason:@"game"];
        }
        // coming back to the game: the window can become key before the app is active, when cursor_apply still declines
        // to hide and grab, and nothing applied it again (after Discord took focus the mouse stayed free, the game let go of
        // it on every button-up and lost the next press). Apply it when the app becomes active too. Claude Opus - 2026-11-28
        [[NSNotificationCenter defaultCenter] addObserverForName:NSApplicationDidBecomeActiveNotification object:nil queue:NSOperationQueue.mainQueue
                                                      usingBlock:^(NSNotification *n) { cursor_apply(); }];
        NSMenu *bar = [NSMenu new], *app = [NSMenu new];
        NSMenuItem *item = [NSMenuItem new]; item.submenu = app; [bar addItem:item];
        NSMenuItem *fs = [app addItemWithTitle:@"Toggle Full Screen" action:@selector(toggleFullScreen:) keyEquivalent:@"f"];
        fs.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagControl;
        [app addItemWithTitle:@"Quit" action:@selector(terminate:) keyEquivalent:@"q"];
        NSApp.mainMenu = bar;
        app_delegate = [RtAppDelegate new]; NSApp.delegate = app_delegate;
        [NSApp finishLaunching];
        { extern void gamepad_start(void); gamepad_start(); }   // controllers are known before the game first asks
        autokeys_start();
        game_main = fn;
        pthread_t t; pthread_attr_t a; pthread_attr_init(&a);
        pthread_attr_setstacksize(&a, 256u << 20);   // translated frames are large; the guest recurses deeply at load
        pthread_create(&t, &a, game_thread, NULL);
        [NSApp run];
    }
}

// display modes for a game's resolution list: every connected display's modes, in points and in pixels (Retina),
// as unique width x height pairs, smallest first; returns the count (at most max)
int rt_cocoa_display_modes(int *w, int *h, int max) {
    __block int n = 0;
    void (^add)(int, int) = ^(int x, int y) {
        if (x < 640 || y < 480 || n >= max) return;
        for (int i = 0; i < n; i++) if (w[i] == x && h[i] == y) return;
        w[n] = x; h[n] = y; n++;
    };
    uint32_t ids[16], nd = 0;
    CGGetActiveDisplayList(16, ids, &nd);
    NSDictionary *opt = @{(__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES};
    int maxw = 0, maxh = 0;
    for (uint32_t d = 0; d < nd; d++) {
        CFArrayRef modes = CGDisplayCopyAllDisplayModes(ids[d], (__bridge CFDictionaryRef)opt);
        for (CFIndex i = 0; modes && i < CFArrayGetCount(modes); i++) {
            CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
            int pw = (int)CGDisplayModeGetPixelWidth(m), ph = (int)CGDisplayModeGetPixelHeight(m);
            add((int)CGDisplayModeGetWidth(m), (int)CGDisplayModeGetHeight(m));
            add(pw, ph);
            if (pw * ph > maxw * maxh) { maxw = pw; maxh = ph; }
        }
        if (modes) CFRelease(modes);
    }
    static const int std16x9[][2] = {{1280, 720}, {1366, 768}, {1600, 900}, {1920, 1080}, {2560, 1440}, {3200, 1800}, {3840, 2160},
        {1280, 800}, {1440, 900}, {1680, 1050}, {1920, 1200}, {2560, 1600}};   // and the common 16:10 sizes
    for (unsigned i = 0; i < sizeof std16x9 / sizeof *std16x9; i++)
        if (std16x9[i][0] <= maxw && std16x9[i][1] <= maxh) add(std16x9[i][0], std16x9[i][1]);
    for (int i = 1; i < n; i++)   // by area, then width
        for (int j = i; j > 0 && ((long)w[j] * h[j] < (long)w[j - 1] * h[j - 1] || ((long)w[j] * h[j] == (long)w[j - 1] * h[j - 1] && w[j] < w[j - 1])); j--) {
            int t = w[j]; w[j] = w[j - 1]; w[j - 1] = t; t = h[j]; h[j] = h[j - 1]; h[j - 1] = t;
        }
    return n;
}

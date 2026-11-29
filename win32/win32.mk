# Recomp-Framework win32: build rules for 32-bit Windows games (PE32 i386 -> C -> arm64).
# A game project's Makefile sets these and includes this file:
#
#   FW        = path/to/Recomp-Framework
#   GAME_EXE  = orig.exe                  # the game's executable, DRM removed (32-bit PE)
#   APP_NAME  = MyGame
#   GAME_SRC  = src/game.c                # main(): settings, rt_init, rt_run; plus game-specific natives
#   NATIVE    = native.txt                # optional: guest functions replaced by native ones (addr name)
#   PATCHES   = patches.txt               # optional: guest instructions replaced by C (addr code)
#   include $(FW)/win32/win32.mk
#
# Targets: gen (translate), boot (link), runtime (compile check without the game), clean.

CC        ?= clang
PYTHON    ?= python3
ARCH      ?= -arch arm64
MACOS_MIN ?= 14.0
GEN_DIR   ?= gen
BUILD     ?= build
APP_NAME  ?= Game
GAME_SRC  ?= game.c
NATIVE    ?=
PATCHES   ?=
W32       = $(FW)/win32

WARN       = -Wno-unused-variable -Wno-unused-but-set-variable -Wno-unused-label -Wno-parentheses-equality
W32_INC    = -I$(W32)/runtime
CFLAGS    ?= -O1 -g $(ARCH) -mmacosx-version-min=$(MACOS_MIN) $(WARN) $(W32_INC)
GEN_CFLAGS ?= -O2 -g $(ARCH) -mmacosx-version-min=$(MACOS_MIN) $(WARN) -Wno-tautological-constant-out-of-range-compare $(W32_INC)

TRANSLATE = $(PYTHON) $(W32)/tools/recomp_w32.py
# CODE_PATCH: "address hex-bytes" lines written over the image before translating (code a DLL rewrites at run time;
# RT_CODE_PATCHES=<file> records them)
CODE_PATCH ?=
# FUNCS: "address size" lines, function starts known exactly (a decompilation's function list), see recomp_w32.py --funcs
FUNCS ?=
# HOOKS: "address C code" lines run before the instruction at that address (game fixes hooked into translated code;
# same format as recomp_w32.py --probes)
HOOKS ?=
TRANSLATE_OPTS = $(if $(HOOKS),--probes $(HOOKS)) $(if $(NATIVE),--native $(NATIVE)) $(if $(PATCHES),--patches $(PATCHES)) $(if $(CODE_PATCH),--code-patch $(CODE_PATCH)) $(if $(FUNCS),--funcs $(FUNCS))

# DLLs that ship with the game and are recompiled with it (their imports and exports bound at startup):
#   MODULES    = Name.dll@0xBASE ...   in load order, dependencies first; each BASE far enough from the others for
#                                      the DLL's image (the translator applies its relocations for that base)
#   MODULE_DIR = folder holding the DLLs at build time (at run time they are read from rt_game_dir)
MODULES    ?=
MODULE_DIR ?= .
MOD_GEN    = modgen
comma := ,
empty :=
space := $(empty) $(empty)
MOD_NAMES  = $(foreach m,$(MODULES),$(firstword $(subst @, ,$(m))))
VIA_IAT    = $(if $(MODULES),--via-iat $(subst $(space),$(comma),$(strip $(MOD_NAMES))))
mod_cname  = $(shell echo '$(1)' | tr A-Z a-z | sed -e 's/\.dll$$//' -e 's/[^a-z0-9_]/_/g')

gen:
	$(TRANSLATE) $(GAME_EXE) $(GEN_DIR) $(TRANSLATE_OPTS) $(VIA_IAT)
ifneq ($(MODULES),)
	@mkdir -p $(MOD_GEN)
	@set -e; for m in $(MODULES); do n=$${m%@*}; b=$${m#*@}; c=$$(echo "$$n" | tr A-Z a-z | sed -e 's/\.dll$$//' -e 's/[^a-z0-9_]/_/g'); \
	    $(TRANSLATE) "$(MODULE_DIR)/$$n" $(MOD_GEN)/$$c --module "$$n" --base $$b $(VIA_IAT); done
	@{ echo '#include "tables32.h"'; for n in $(MOD_NAMES); do echo "extern const RtModule rt_mod_$$(echo "$$n" | tr A-Z a-z | sed -e 's/\.dll$$//' -e 's/[^a-z0-9_]/_/g');"; done; \
	   printf 'const RtModule *const rt_modules[] = {'; for n in $(MOD_NAMES); do printf '&rt_mod_%s, ' "$$(echo "$$n" | tr A-Z a-z | sed -e 's/\.dll$$//' -e 's/[^a-z0-9_]/_/g')"; done; echo '0};'; } > $(MOD_GEN)/modules.c.new
	@cmp -s $(MOD_GEN)/modules.c.new $(MOD_GEN)/modules.c && rm -f $(MOD_GEN)/modules.c.new || mv $(MOD_GEN)/modules.c.new $(MOD_GEN)/modules.c
endif

GEN_SRC = $(sort $(wildcard $(GEN_DIR)/code_*.c)) $(GEN_DIR)/tables.c
GEN_OBJ = $(patsubst %.c,$(BUILD)/%.o,$(GEN_SRC))
W32_HDR = $(wildcard $(W32)/runtime/*.h)
$(BUILD)/$(GEN_DIR)/%.o: $(GEN_DIR)/%.c $(W32)/runtime/cpu32.h $(W32)/runtime/tables32.h
	@mkdir -p $(dir $@)
	$(CC) $(GEN_CFLAGS) -c $< -o $@
$(BUILD)/libgame.a: $(GEN_OBJ)
	rm -f $@; ar rcs $@ $^

# the recompiled DLLs: modgen/<dll>/code_*.c + tables.c, and modgen/modules.c (the list)
MOD_SRC = $(if $(MODULES),$(sort $(wildcard $(MOD_GEN)/*/code_*.c)) $(wildcard $(MOD_GEN)/*/tables.c) $(wildcard $(MOD_GEN)/modules.c))
MOD_OBJ = $(patsubst %.c,$(BUILD)/%.o,$(MOD_SRC))
MOD_LIB = $(if $(MODULES),$(BUILD)/libmodules.a)
$(BUILD)/$(MOD_GEN)/%.o: $(MOD_GEN)/%.c $(W32)/runtime/cpu32.h $(W32)/runtime/tables32.h
	@mkdir -p $(dir $@)
	$(CC) $(GEN_CFLAGS) -I$(dir $<) -c $< -o $@
$(BUILD)/libmodules.a: $(MOD_OBJ)
	rm -f $@; ar rcs $@ $^

# WMV = 0: no Windows Media Format SDK (wmvcore.c) and so no FFmpeg, for a game that plays no WMV/ASF video
WMV ?= 1
W32_RT_C ?= rt32.c gheap.c native32.c imports.c kernel32.c crt.c user32.c misc.c com32.c dinput8.c steam32.c d3dx9.c mmio.c $(if $(filter 1,$(WMV)),wmvcore.c) xaudio2_9.c dsound.c winsock.c stubs32.c
W32_RT_M ?= cocoa32.m mtl_render.m wininet.m dshow.m
# the Direct3D 9 backend: dxvk (default) runs the game's D3D9 calls on DXVK + KosmicKrisp through the d3d9 bridge, for
# prototyping (RT_D3D9=metal switches to d3d9_metal.cpp at run time); metal builds only Direct3D 9 on Metal (no DXVK or
# Vulkan in the build or the app: d3d9_dxvk.cpp is left out and Metal is always used); none for a game with its own
# native renderer
D3D9_BACKEND ?= dxvk
ifeq ($(D3D9_BACKEND),dxvk)
W32_RT_CPP ?= d3d9_bridge.cpp d3d9_metal.cpp d3d9_dxvk.cpp
D3D9_LIB    = $(DXVK_LIB)
else ifeq ($(D3D9_BACKEND),metal)
W32_RT_CPP ?= d3d9_bridge.cpp d3d9_metal.cpp
D3D9_LIB    =
else
W32_RT_CPP ?=
D3D9_LIB    =
CFLAGS     += -DRT_NO_D3D9_BRIDGE
endif
include $(W32)/dxvk.mk
include $(W32)/ffmpeg.mk
include $(W32)/sm3msl.mk
include $(FW)/kosmickrisp.mk
RT_OBJ   = $(patsubst %.c,$(BUILD)/w32/%.o,$(W32_RT_C)) $(patsubst %.m,$(BUILD)/w32/%.o,$(W32_RT_M)) \
           $(patsubst %.cpp,$(BUILD)/w32/%.o,$(W32_RT_CPP))
# controllers: the shared GameController/XInput module of the 64-bit runtime (framework/runtime/gamepad.m)
RT_OBJ  += $(BUILD)/w32/gamepad.o
$(BUILD)/w32/gamepad.o: $(FW)/runtime/gamepad.m
	@mkdir -p $(dir $@)
	$(CC) -O1 -g $(ARCH) -mmacosx-version-min=$(MACOS_MIN) -fobjc-arc -I$(FW)/runtime -c $< -o $@
# the guest heap's allocator: mimalloc (third_party/mimalloc, MIT), one translation unit, not overriding the host's malloc
MIMALLOC = $(FW)/third_party/mimalloc
RT_OBJ  += $(BUILD)/w32/mimalloc.o
$(BUILD)/w32/mimalloc.o: $(MIMALLOC)/src/static.c
	@mkdir -p $(dir $@)
	$(CC) -O2 -g $(ARCH) -mmacosx-version-min=$(MACOS_MIN) -DNDEBUG -DMI_DEBUG=0 -w -I$(MIMALLOC)/include -c $< -o $@
$(BUILD)/w32/gheap.o: $(W32)/runtime/gheap.c $(W32_HDR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -I$(MIMALLOC)/include -c $< -o $@
GAME_OBJ = $(patsubst %.c,$(BUILD)/game/%.o,$(patsubst %.m,$(BUILD)/game/%.o,$(GAME_SRC)))
$(BUILD)/w32/%.o: $(W32)/runtime/%.c $(W32_HDR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
# the WMV reader compiles against the FFmpeg it links (ffmpeg.mk)
$(BUILD)/w32/wmvcore.o: $(W32)/runtime/wmvcore.c $(W32_HDR) $(FFMPEG_OUT)/lib/libavcodec.a
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(FFMPEG_INC) -c $< -o $@
$(BUILD)/w32/%.o: $(W32)/runtime/%.m $(W32_HDR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -fobjc-arc -c $< -o $@
# the d3d9 bridge uses DXVK's native Windows headers (C++; their BOOL clashes with Objective-C's, so AppKit code
# stays in .m files)
$(BUILD)/w32/%.o: $(W32)/runtime/%.cpp $(W32_HDR)
	@mkdir -p $(dir $@)
	clang++ -std=c++17 -O1 -g $(ARCH) -mmacosx-version-min=$(MACOS_MIN) $(WARN) $(W32_INC) $(DXVK_INC) -c $< -o $@
$(BUILD)/game/%.o: %.c $(W32_HDR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/game/%.o: %.m $(W32_HDR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -fobjc-arc -c $< -o $@

FRAMEWORKS ?= -framework CoreFoundation -framework AppKit -framework QuartzCore -framework Metal -framework MetalKit -framework MetalFX \
              -framework AudioToolbox -framework AVFoundation -framework CoreAudio -framework GameController -framework CoreHaptics
# The development binary (run straight from build/) carries an embedded Info.plist with the bundle identifier: macOS
# keys per-app state by it, notably Metal's on-disk shader cache (<user cache dir>/<bundle id>/com.apple.metal). Without
# one, a bare binary gets no persistent Metal cache and every run recompiles every shader (hitches all over again).
# MetalHudEnabled makes Apple's Metal performance HUD available (hidden until shown: Cmd+Shift+H, cocoa32.m).
$(BUILD)/dev-Info.plist: $(MAKEFILE_LIST)
	@mkdir -p $(BUILD)
	@printf '<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0"><dict><key>CFBundleIdentifier</key><string>%s</string><key>CFBundleName</key><string>%s</string><key>MetalHudEnabled</key><true/></dict></plist>\n' "$(BUNDLE_ID)" "$(APP_NAME)" > $@
$(BUILD)/$(APP_NAME): $(BUILD)/libgame.a $(MOD_LIB) $(RT_OBJ) $(GAME_OBJ) $(SM3MSL_RT) $(BUILD)/dev-Info.plist
	$(CC) $(ARCH) $(RT_OBJ) $(GAME_OBJ) $(BUILD)/libgame.a $(if $(MOD_LIB),-Wl$(comma)-force_load$(comma)$(MOD_LIB)) $(SM3MSL_RT) $(if $(filter 1,$(WMV)),$(FFMPEG_LIBS)) $(FRAMEWORKS) -lc++ -Wl$(comma)-sectcreate$(comma)__TEXT$(comma)__info_plist$(comma)$(BUILD)/dev-Info.plist -o $@
boot: $(BUILD)/$(APP_NAME) $(D3D9_LIB)
runtime: $(RT_OBJ) $(GAME_OBJ)

# ---- macOS app (framework/tools/make_app.py): binary, the game image, the d3d9 backend, KosmicKrisp, icon ----
#   APP_FILE / APP_DISPLAY   the .app's file name / the name in the menu bar and Dock (default APP_NAME)
#   APP_IMAGE                the executable image to bundle as Resources/$(APP_IMAGE_NAME) (rt_game.image)
#   APP_ICON                 an image for the icon when the exe's own is too small (optional)
APP_FILE       ?= $(APP_NAME)
APP_DISPLAY    ?= $(APP_FILE)
BUNDLE_ID      ?= com.example.game-recomp
APP_CATEGORY   ?= public.app-category.games
APP_IMAGE      ?= $(GAME_EXE)
APP_IMAGE_NAME ?= orig.exe
APP_ICON       ?=
APP_FLAGS      ?=
#   APP_RESOURCES            more files for Contents/Resources (FILE[=NAME] ...), e.g. a native renderer's metallib
APP_RESOURCES  ?=
app: $(BUILD)/$(APP_NAME) $(D3D9_LIB) $(firstword $(subst =, ,$(APP_RESOURCES)))
	@test "$(D3D9_BACKEND)" != dxvk || test -d $(KK_STAGE) || { echo "error: no $(KK_STAGE): run 'make kosmickrisp' first (the Vulkan driver DXVK runs on)" >&2; exit 1; }
	$(PYTHON) $(FW)/tools/make_app.py $(BUILD)/$(APP_NAME) $(GAME_EXE) "$(BUILD)/$(APP_FILE).app" --name "$(APP_NAME)" \
	    --display-name "$(APP_DISPLAY)" --bundle-id $(BUNDLE_ID) --category $(APP_CATEGORY) \
	    --resource "$(APP_IMAGE)=$(APP_IMAGE_NAME)" $(foreach r,$(APP_RESOURCES),--resource "$(r)") \
	    $(if $(D3D9_LIB),--lib $(D3D9_LIB),--no-vulkan) $(if $(APP_ICON),--icon "$(APP_ICON)") $(APP_FLAGS)

clean:
	rm -rf $(BUILD)

.PHONY: gen boot runtime app clean

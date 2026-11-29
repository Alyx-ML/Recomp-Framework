// Libraries a game of the period links but can run without, answered the way a machine without them (or with
// the feature off) would: an in-game browser that fails to start, voice chat that doesn't connect, movies that
// don't open, no crash reporting. Every function here has its real argument count, so stdcall callers' stacks
// stay balanced. Added for BLR Classic (Blacklight: Retribution v1.40). Claude Opus - 2026-11-28
#include "rt32.h"

// ---- Berkelium (Chromium in a DLL: the store and news pages) ----
CSHIM(berkelium__init_Berkelium__YA_NU__WeakString__W_1__Z) { rt_log("[stubs] Berkelium::init: no browser"); return 0; }
CSHIM(berkelium__update_Berkelium__YAXXZ) { return 0; }
CSHIM(berkelium__destroy_Berkelium__YAXXZ) { return 0; }
CSHIM(berkelium__create_Context_Berkelium__SAPAV12_XZ) { return 0; }
CSHIM(berkelium__create_Window_Berkelium__SAPAV12_PBVContext_2__Z) { return 0; }
SHIM(berkelium__destroy_Window_Berkelium__QAEXXZ, 0) { return 0; }

// ---- TeamSpeak 3 client SDK (cdecl; unsigned int error codes, ERROR_ok = 0) ----
#define TS3(name) CSHIM(ts3client_win32_ts3client_##name) { return 1; }   // ERROR_undefined
TS3(allowWhispersFrom) TS3(createIdentity) TS3(destroyServerConnectionHandler) TS3(flushClientSelfUpdates)
TS3(getChannelVariableAsString) TS3(getClientID) TS3(getClientLibVersion) TS3(getClientVariableAsString)
TS3(getDefaultCaptureMode) TS3(getDefaultPlayBackMode) TS3(openCaptureDevice) TS3(openPlaybackDevice)
TS3(requestMuteClients) TS3(requestUnmuteClients) TS3(setClientSelfVariableAsInt) TS3(setPlaybackConfigValue)
TS3(setPreProcessorConfigValue) TS3(spawnNewServerConnectionHandler) TS3(startConnection) TS3(stopConnection)
CSHIM(ts3client_win32_ts3client_initClientLib) { rt_log("[stubs] TeamSpeak: no voice chat"); return 1; }
CSHIM(ts3client_win32_ts3client_destroyClientLib) { return 0; }
CSHIM(ts3client_win32_ts3client_freeMemory) { return 0; }
CSHIM(ts3client_win32_ts3client_getErrorMessage) {   // (code, char **message)
    static uint32_t m; if (!m) m = gstrdup("voice chat is not available");
    if (ARG(1)) wr32(ARG(1), m); return 0;
}

// ---- NVIDIA Texture Tools (thiscall classes with a private pointer): compression reports failure ----
#define NVTT_CTOR(sym) SHIM(nvtt_##sym, 0) { wr32(c->ecx, 0); return c->ecx; }
#define NVTT_VOID(sym, n) SHIM(nvtt_##sym, n) { return 0; }
NVTT_CTOR(__0CompressionOptions_nvtt__QAE_XZ) NVTT_CTOR(__0Compressor_nvtt__QAE_XZ)
NVTT_CTOR(__0InputOptions_nvtt__QAE_XZ) NVTT_CTOR(__0OutputOptions_nvtt__QAE_XZ)
NVTT_VOID(__1CompressionOptions_nvtt__QAE_XZ, 0) NVTT_VOID(__1Compressor_nvtt__QAE_XZ, 0)
NVTT_VOID(__1InputOptions_nvtt__QAE_XZ, 0) NVTT_VOID(__1OutputOptions_nvtt__QAE_XZ, 0)
NVTT_VOID(_enableCudaAcceleration_Compressor_nvtt__QAEX_N_Z, 1)
NVTT_VOID(_estimateSize_Compressor_nvtt__QBEHABUInputOptions_2_ABUCompressionOptions_2__Z, 2)
NVTT_VOID(_process_Compressor_nvtt__QBE_NABUInputOptions_2_ABUCompressionOptions_2_ABUOutputOptions_2__Z, 3)
NVTT_VOID(_setColorWeights_CompressionOptions_nvtt__QAEXMMMM_Z, 4)
NVTT_VOID(_setErrorHandler_OutputOptions_nvtt__QAEXPAUErrorHandler_2__Z, 1)
NVTT_VOID(_setFormat_CompressionOptions_nvtt__QAEXW4Format_2__Z, 1)
NVTT_VOID(_setFormat_InputOptions_nvtt__QAEXW4InputFormat_2__Z, 1)
NVTT_VOID(_setGamma_InputOptions_nvtt__QAEXMM_Z, 2)
NVTT_VOID(_setMipmapData_InputOptions_nvtt__QAE_NPBXHHHHH_Z, 6)
NVTT_VOID(_setMipmapGeneration_InputOptions_nvtt__QAEX_NH_Z, 2)
NVTT_VOID(_setNormalMap_InputOptions_nvtt__QAEX_N_Z, 1)
NVTT_VOID(_setOutputHandler_OutputOptions_nvtt__QAEXPAUOutputHandler_2__Z, 1)
NVTT_VOID(_setOutputHeader_OutputOptions_nvtt__QAEX_N_Z, 1)
NVTT_VOID(_setQuality_CompressionOptions_nvtt__QAEXW4Quality_2__Z, 1)
NVTT_VOID(_setTextureLayout_InputOptions_nvtt__QAEXW4TextureType_2_HHH_Z, 4)
NVTT_VOID(_setWrapMode_InputOptions_nvtt__QAEXW4WrapMode_2__Z, 1)

// ---- Bink video (stdcall): no movie opens, so the game skips them ----
SHIM(binkw32__BinkOpen_8, 2) { return 0; }
SHIM(binkw32__BinkClose_4, 1) { return 0; }
SHIM(binkw32__BinkDoFrameAsyncWait_8, 2) { return 1; }
SHIM(binkw32__BinkDoFrameAsync_12, 3) { return 0; }
SHIM(binkw32__BinkGetFrameBuffersInfo_8, 2) { return 0; }
SHIM(binkw32__BinkGetRects_8, 2) { return 0; }
SHIM(binkw32__BinkGoto_12, 3) { return 0; }
SHIM(binkw32__BinkNextFrame_4, 1) { return 0; }
SHIM(binkw32__BinkPause_8, 2) { return 0; }
SHIM(binkw32__BinkRegisterFrameBuffers_8, 2) { return 0; }
SHIM(binkw32__BinkSetSoundTrack_8, 2) { return 0; }
SHIM(binkw32__BinkShouldSkip_4, 1) { return 0; }
SHIM(binkw32__BinkStartAsyncThread_8, 2) { return 1; }   // the game treats a failure here as fatal
SHIM(binkw32__BinkWait_4, 1) { return 0; }

// ---- GDI+ (stdcall, Status codes; GdiplusStartup is in misc.c): no image file opens ----
SHIM(gdiplus_GdipCreateBitmapFromFile, 2) { if (ARG(1)) wr32(ARG(1), 0); return 10; }   // FileNotFound
SHIM(gdiplus_GdipCloneImage, 2) { if (ARG(1)) wr32(ARG(1), 0); return 2; }
SHIM(gdiplus_GdipCreateHBITMAPFromBitmap, 3) { if (ARG(1)) wr32(ARG(1), 0); return 2; }
SHIM(gdiplus_GdipDisposeImage, 1) { return 0; }
SHIM(gdiplus_GdipGetImageWidth, 2) { if (ARG(1)) wr32(ARG(1), 0); return 2; }
SHIM(gdiplus_GdipGetImageHeight, 2) { if (ARG(1)) wr32(ARG(1), 0); return 2; }
SHIM(gdiplus_GdipAlloc, 1) { return gmalloc(ARG(0) ? ARG(0) : 1); }
SHIM(gdiplus_GdipFree, 1) { gfree(ARG(0)); return 0; }

// ---- dbghelp (stdcall): no symbols, no minidumps ----
SHIM(dbghelp_SymGetOptions, 0) { return 0; }
SHIM(dbghelp_SymSetOptions, 1) { return ARG(0); }
SHIM(dbghelp_SymInitialize, 3) { return 0; }
SHIM(dbghelp_SymSetSearchPath, 2) { return 0; }
SHIM(dbghelp_SymLoadModule64, 7) { return 0; }
SHIM(dbghelp_SymGetModuleInfo64, 4) { return 0; }
SHIM(dbghelp_SymGetModuleBase64, 3) { return 0; }
SHIM(dbghelp_SymFunctionTableAccess64, 3) { return 0; }
SHIM(dbghelp_SymGetSymFromAddr64, 5) { return 0; }
SHIM(dbghelp_SymGetLineFromAddr64, 5) { return 0; }
SHIM(dbghelp_StackWalk64, 9) { return 0; }
SHIM(dbghelp_MiniDumpWriteDump, 7) { return 0; }
SHIM(faultrep_ReportFault, 2) { return 0; }

// ---- D3DX / D3DCompiler: shaders come precompiled; compiling at run time fails ----
SHIM(d3dx9_43_D3DXCheckVersion, 2) { return 1; }
SHIM(d3dx9_43_D3DXDebugMute, 1) { return 0; }
SHIM(d3dx9_43_D3DXCompileShader, 10) { if (ARG(8)) wr32(ARG(8), 0); if (ARG(7)) wr32(ARG(7), 0); return 0x80004005u; }
SHIM(d3dx9_43_D3DXDisassembleShader, 4) { if (ARG(3)) wr32(ARG(3), 0); return 0x80004005u; }
SHIM(d3dx9_43_D3DXPreprocessShader, 6) { if (ARG(4)) wr32(ARG(4), 0); if (ARG(5)) wr32(ARG(5), 0); return 0x80004005u; }
SHIM(d3dx11_43_D3DX11CheckVersion, 2) { return 1; }
SHIM(d3dcompiler_43_D3DCompile, 11) { if (ARG(9)) wr32(ARG(9), 0); if (ARG(10)) wr32(ARG(10), 0); return 0x80004005u; }
SHIM(d3dcompiler_43_D3DPreprocess, 7) { if (ARG(5)) wr32(ARG(5), 0); if (ARG(6)) wr32(ARG(6), 0); return 0x80004005u; }
SHIM(d3dcompiler_43_D3DReflect, 4) { if (ARG(3)) wr32(ARG(3), 0); return 0x80004005u; }
SHIM(d3d9_D3DPERF_BeginEvent, 2) { return 0; }
SHIM(d3d9_D3DPERF_EndEvent, 0) { return 0; }

// ---- GDI drawing the game does for its own windows (splash, browser surfaces): accepted, nothing drawn ----
SHIM(gdi32_CreateDIBSection, 6) { if (ARG(3)) wr32(ARG(3), 0); return 0; }
SHIM(gdi32_CreatePen, 3) { return 0x30001; }
SHIM(gdi32_CreateSolidBrush, 1) { return 0x30002; }
SHIM(gdi32_CreateRectRgn, 4) { return 0x30003; }
SHIM(gdi32_GdiFlush, 0) { return 1; }
SHIM(gdi32_LineTo, 3) { return 1; }
SHIM(gdi32_MoveToEx, 4) { if (ARG(3)) { wr32(ARG(3), 0); wr32(ARG(3) + 4, 0); } return 1; }
SHIM(gdi32_OffsetViewportOrgEx, 4) { return 1; }
SHIM(gdi32_SetViewportOrgEx, 4) { return 1; }
SHIM(gdi32_Rectangle, 5) { return 1; }
SHIM(gdi32_SelectClipRgn, 2) { return 2; }   // SIMPLEREGION
SHIM(gdi32_SetMapMode, 2) { return 1; }
SHIM(user32_DrawTextExW, 6) { return 0; }
SHIM(user32_FillRect, 3) { return 1; }
SHIM(user32_FrameRect, 3) { return 1; }
SHIM(user32_InvertRect, 2) { return 1; }
SHIM(msimg32_AlphaBlend, 11) { return 1; }

// ---- the rest ----
SHIM(advapi32_RegCreateKeyExA, 9) { return 5; }   // ERROR_ACCESS_DENIED: nothing is written to a registry
SHIM(advapi32_RegSetValueExA, 6) { return 6; }    // ERROR_INVALID_HANDLE
SHIM(powrprof_CallNtPowerInformation, 5) { return 0xC0000001u; }

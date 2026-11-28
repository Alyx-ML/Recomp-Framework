// Tables the win32 translator writes (gen/tables.c).
#pragma once
#include "cpu32.h"
typedef struct { uint32_t addr; gfn fn; } GFunc;
typedef struct { uint32_t slot; const char *name; gfn fn; } GImport;   // IAT slot, "dll!name", shim
typedef struct { const char *name; uint32_t va, vsize, foff, fsize, flags; } GSection;
extern const GFunc gfuncs[]; extern const int ngfuncs;
extern const GImport gimports[]; extern const int ngimports;
extern const GSection gsections[]; extern const int ngsections;
extern const uint32_t gimage_base, gimage_size, gentry;
// DLLs recompiled with the game (translator --module): one table each, listed in rt_modules (modgen/modules.c)
typedef struct { uint32_t ord; const char *name; uint32_t va; } GExport;
typedef struct {
    const char *name;                    // the DLL's file name ("PhysXCore.dll")
    uint32_t base, pref_base, size, entry;   // where it was translated (relocations applied), where its file wants it
    const GFunc *funcs; int nfuncs;
    const GImport *imports; int nimports;
    const GSection *sections; int nsections;
    const GExport *exports; int nexports;
} RtModule;
extern const RtModule *const rt_modules[];   // NULL-terminated, in load order (dependencies first)

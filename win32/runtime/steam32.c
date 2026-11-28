// steam_api.dll for 32-bit guests. Each interface the game asks for (SteamInternal_FindOrCreateUserInterface /
// SteamInternal_CreateInterface by version string) is a guest object whose vtable slots are native functions; the
// slot table (steam32_slots.h, generated from the SDK's steam_api.json) says how many stack bytes each 32-bit
// thiscall method pops and how it returns. Methods are implemented by name, so one implementation serves every
// interface version.
//
// Online (the Steam for Mac client is running and logged in): identity calls go to Valve's libsteam_api.dylib
// through its flat API -- the Steam ID, logged-on state, persona name, language, DLC and subscription checks.
// Offline (no client, or <RT_STEAM_OFFLINE>): as the x86-64 framework does, SteamAPI_Init succeeds, the user is
// "Player" and logged on, and everything else answers 0.
#include <stdbool.h>
#include "rt32.h"
#include "steam32_slots.h"
#include <dlfcn.h>
#include <strings.h>
#include <sys/stat.h>

typedef struct { const SteamIface *ifc; int slot; } SlotCtx;
typedef struct { const SteamIface *ifc; uint32_t guest; } Obj;
static Obj objs[64]; static int nobjs;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;

// ---------------- the real client ----------------
static struct {
    int online, tried;
    void *user, *friends, *utils, *apps, *stats;
    int (*InitSafe)(void);
    void (*RunCallbacks)(void);
    int (*BLoggedOn)(void *);
    uint64_t (*GetSteamID)(void *);
    const char *(*GetPersonaName)(void *);
    uint32_t (*GetAppID)(void *);
    const char *(*GetCurrentGameLanguage)(void *);
    int (*BIsDlcInstalled)(void *, uint32_t);
    int (*BIsSubscribedApp)(void *, uint32_t);
    int (*BIsSubscribed)(void *);
    const char *(*GetIPCountry)(void *);
    uint32_t (*GetAuthSessionTicket)(void *, void *, int, uint32_t *, const void *);   // newer SDKs: + identity (may be NULL)
    void (*CancelAuthTicket)(void *, uint32_t);
    // ISteamRemoteStorage of the real client: the game's cloud files go to Steam Cloud (shared with Windows)
    void *rs;
    bool (*FileWrite)(void *, const char *, const void *, int32_t);
    int32_t (*FileRead)(void *, const char *, void *, int32_t);
    bool (*FileExists)(void *, const char *);
    bool (*FilePersisted)(void *, const char *);
    int32_t (*GetFileSize)(void *, const char *);
    int64_t (*GetFileTimestamp)(void *, const char *);
    bool (*FileDelete)(void *, const char *);
    int32_t (*GetFileCount)(void *);
    const char *(*GetFileNameAndSize)(void *, int, int32_t *);
    bool (*GetQuota)(void *, uint64_t *, uint64_t *);
} S;

static void *steam_lib(void) {
    const char *env = getenv("RT_STEAM_API");
    if (env) { void *h = dlopen(env, RTLD_NOW | RTLD_LOCAL); if (h) return h; }
    char p[2048];
    snprintf(p, sizeof p, "%s/../Frameworks/libsteam_api.dylib", rt_exe_dir);
    void *h = dlopen(p, RTLD_NOW | RTLD_LOCAL);
    if (h) return h;
    const char *home = getenv("HOME") ? getenv("HOME") : "";
    const char *known[] = {
        "%s/Library/Application Support/Steam/Steam.AppBundle/Steam/Contents/MacOS/Frameworks/Steam Helper.app/Contents/MacOS/libsteam_api.dylib",
        "%s/Library/Application Support/Steam/steamapps/common/Half-Life/libsteam_api.dylib",
    };
    for (size_t i = 0; i < sizeof known / sizeof *known; i++) {
        snprintf(p, sizeof p, known[i], home);
        if ((h = dlopen(p, RTLD_NOW | RTLD_LOCAL))) { rt_log("[steam] using %s", p); return h; }
    }
    return NULL;
}
static void *accessor(void *h, const char *iface, int newest, int oldest) {
    char n[96];
    for (int v = newest; v >= oldest; v--) {
        snprintf(n, sizeof n, "SteamAPI_%s_v%03d", iface, v);
        void *f = dlsym(h, n);
        if (f) return f;
    }
    return NULL;
}
static void connect_client(void) {
    if (S.tried) return;
    S.tried = 1;
    if (getenv("RT_STEAM_OFFLINE")) { rt_log("[steam] offline (RT_STEAM_OFFLINE)"); return; }
    void *h = steam_lib();
    if (!h) { rt_log("[steam] libsteam_api.dylib not found: offline"); return; }
#define SYM(field, name) *(void **)&S.field = dlsym(h, name); if (!S.field) { rt_log("[steam] %s missing: offline", name); return; }
    SYM(InitSafe, "SteamAPI_InitSafe") SYM(RunCallbacks, "SteamAPI_RunCallbacks")
    SYM(BLoggedOn, "SteamAPI_ISteamUser_BLoggedOn") SYM(GetSteamID, "SteamAPI_ISteamUser_GetSteamID")
    SYM(GetPersonaName, "SteamAPI_ISteamFriends_GetPersonaName") SYM(GetAppID, "SteamAPI_ISteamUtils_GetAppID")
    SYM(GetCurrentGameLanguage, "SteamAPI_ISteamApps_GetCurrentGameLanguage")
    SYM(BIsDlcInstalled, "SteamAPI_ISteamApps_BIsDlcInstalled") SYM(BIsSubscribedApp, "SteamAPI_ISteamApps_BIsSubscribedApp")
    SYM(BIsSubscribed, "SteamAPI_ISteamApps_BIsSubscribed") SYM(GetIPCountry, "SteamAPI_ISteamUtils_GetIPCountry")
#undef SYM
    *(void **)&S.GetAuthSessionTicket = dlsym(h, "SteamAPI_ISteamUser_GetAuthSessionTicket");
    *(void **)&S.CancelAuthTicket = dlsym(h, "SteamAPI_ISteamUser_CancelAuthTicket");
    void *(*user_v)(void) = accessor(h, "SteamUser", 24, 21), *(*friends_v)(void) = accessor(h, "SteamFriends", 18, 15);
    void *(*utils_v)(void) = accessor(h, "SteamUtils", 11, 9), *(*apps_v)(void) = accessor(h, "SteamApps", 9, 8);
    if (!user_v || !friends_v || !utils_v || !apps_v) { rt_log("[steam] libsteam_api.dylib is from an unsupported SDK: offline"); return; }
    char id[16]; snprintf(id, sizeof id, "%u", rt_game.steam_app_id);
    setenv("SteamAppId", id, 1); setenv("SteamGameId", id, 1);
    if (!rt_game.steam_app_id || !S.InitSafe()) { rt_log("[steam] Steam client not running (or not logged in): offline"); return; }
    S.user = user_v(); S.friends = friends_v(); S.utils = utils_v(); S.apps = apps_v();
    S.online = S.user && S.friends && S.utils && S.apps;
    rt_log("[steam] online through the Steam client (app %u)", rt_game.steam_app_id);
    // Steam Cloud: the client keeps these files in Steam/userdata/<account>/<app>/remote and syncs them; without it
    // (or with RT_STEAM_LOCAL_SAVES) they stay in <data>/userdata/<app>/remote
    void *(*rs_v)(void) = accessor(h, "SteamRemoteStorage", 16, 14);
    if (rs_v && !getenv("RT_STEAM_LOCAL_SAVES")) {
#define RS(field, name) *(void **)&S.field = dlsym(h, "SteamAPI_ISteamRemoteStorage_" name);
        RS(FileWrite, "FileWrite") RS(FileRead, "FileRead") RS(FileExists, "FileExists") RS(FilePersisted, "FilePersisted")
        RS(GetFileSize, "GetFileSize") RS(GetFileTimestamp, "GetFileTimestamp") RS(FileDelete, "FileDelete")
        RS(GetFileCount, "GetFileCount") RS(GetFileNameAndSize, "GetFileNameAndSize") RS(GetQuota, "GetQuota")
#undef RS
        if (S.FileWrite && S.FileRead && S.FileExists && S.GetFileSize && S.GetFileTimestamp && S.FileDelete && S.GetFileCount &&
            S.GetFileNameAndSize && S.GetQuota && S.FilePersisted) S.rs = rs_v();
        rt_log(S.rs ? "[steam] cloud files through Steam Cloud" : "[steam] Steam Cloud unavailable: cloud files kept locally");
    }
}

// ---------------- method implementations (by interface and method name) ----------------
typedef struct { CPU *c; uint32_t self; uint32_t sret; } Call;
#define A(i) rds32(c->esp + 4 + 4 * (i) + (call->sret ? 4 : 0))   // i-th declared argument (after a hidden return pointer)
#define STR_A(i) ((const char *)gp(A(i)))
typedef uint64_t (*Impl)(CPU *c, Call *call);

static uint64_t ret1(CPU *c, Call *call) { return 1; }
static uint64_t u_BLoggedOn(CPU *c, Call *call) { return S.online ? (uint64_t)(S.BLoggedOn(S.user) != 0) : 1; }
static uint64_t u_GetSteamID(CPU *c, Call *call) {
    uint64_t id = S.online ? S.GetSteamID(S.user) : 0x0110000100000001ull;   // offline: individual account 1
    wr64(call->sret, id);
    return call->sret;
}
static uint64_t u_GetHSteamUser(CPU *c, Call *call) { return 1; }
// GetUserDataFolder(char *buf, int cbBuffer): where Steam games keep their saves (Steam\userdata\<id>\<app>\local on
// Windows). A folder under the game's documents path, which rt_host_path maps into the app's data folder.
static uint64_t u_GetUserDataFolder(CPU *c, Call *call) {
    uint32_t buf = A(0), n = A(1);
    char win[512], host[1200];
    snprintf(win, sizeof win, "%s\\userdata\\%u", rt_game.docs_dir, rt_game.steam_app_id);
    rt_host_path(win, host, sizeof host);
    char *p = host + strlen(rt_data_dir);   // create every level below the data folder
    for (; *p; p++) if (*p == '/') { *p = 0; mkdir(host, 0755); *p = '/'; }
    mkdir(host, 0755);
    if (!buf || n <= strlen(win)) return 0;
    memcpy(G2H(buf), win, strlen(win) + 1);
    if (rt_verbose) rt_log("[steam] GetUserDataFolder -> %s (%s)", win, host);
    return 1;
}
static uint32_t persona;
static uint64_t f_GetPersonaName(CPU *c, Call *call) {
    if (!persona) persona = gstrdup(S.online ? S.GetPersonaName(S.friends) : "Player");
    return persona;
}
static uint64_t ut_GetAppID(CPU *c, Call *call) { return S.online ? S.GetAppID(S.utils) : rt_game.steam_app_id; }
static uint32_t country;
static uint64_t ut_GetIPCountry(CPU *c, Call *call) { if (!country) country = gstrdup(S.online ? S.GetIPCountry(S.utils) : "US"); return country; }
static uint32_t language;
static uint64_t a_GetCurrentGameLanguage(CPU *c, Call *call) {
    if (!language) language = gstrdup(S.online ? S.GetCurrentGameLanguage(S.apps) : "english");
    return language;
}
static uint64_t a_BIsDlcInstalled(CPU *c, Call *call) { return S.online ? (uint64_t)(S.BIsDlcInstalled(S.apps, A(0)) != 0) : 0; }
static uint64_t a_BIsSubscribedApp(CPU *c, Call *call) {
    if (S.online) return (uint64_t)(S.BIsSubscribedApp(S.apps, A(0)) != 0);
    return A(0) == rt_game.steam_app_id;
}
static uint64_t a_BIsSubscribed(CPU *c, Call *call) { return S.online ? (uint64_t)(S.BIsSubscribed(S.apps) != 0) : 1; }

// ---- ISteamRemoteStorage: the "cloud" files: Steam Cloud through the client when it runs (S.rs), else kept locally in
// <data>/userdata/<app>/remote (Steam's own layout) ----
#include <dirent.h>
#include <unistd.h>
static void rs_path(const char *name, char *out, size_t n) {
    snprintf(out, n, "%s/userdata/%u/remote/%s", rt_data_dir, rt_game.steam_app_id, name ? name : "");
    for (char *q = out + strlen(rt_data_dir); *q; q++) if (*q == '\\') *q = '/';
}
static void rs_mkdirs(char *path) {   // every directory above the file
    for (char *q = path + strlen(rt_data_dir) + 1; *q; q++) if (*q == '/') { *q = 0; mkdir(path, 0755); *q = '/'; }
}
static uint64_t rs_FileWrite(CPU *c, Call *call) {   // (const char *file, const void *data, int32 size) -> bool
    if (S.rs) { int ok = S.FileWrite(S.rs, STR_A(0), A(2) ? G2H(A(1)) : NULL, (int32_t)A(2)); if (rt_verbose) rt_log("[steam] cloud write %s (%u bytes) -> %d", STR_A(0), A(2), ok); return (uint64_t)ok; }
    char p[1400]; rs_path(STR_A(0), p, sizeof p); rs_mkdirs(p);
    FILE *f = fopen(p, "wb"); if (!f) return 0;
    size_t n = A(2) ? fwrite(G2H(A(1)), 1, A(2), f) : 0;
    fclose(f);
    if (rt_verbose) rt_log("[steam] RemoteStorage write %s (%u bytes)", STR_A(0), A(2));
    return n == A(2);
}
void rt_auto_event(const char *what);   // cocoa32.m: scripted runs time their menus from the first saved-data read
static uint64_t rs_FileRead(CPU *c, Call *call) {    // (const char *file, void *data, int32 size) -> int32 bytes read
    rt_auto_event("load");
    if (S.rs) return (uint32_t)S.FileRead(S.rs, STR_A(0), G2H(A(1)), (int32_t)A(2));
    char p[1400]; rs_path(STR_A(0), p, sizeof p);
    FILE *f = fopen(p, "rb"); if (!f) return 0;
    size_t n = fread(G2H(A(1)), 1, A(2), f);
    fclose(f);
    return n;
}
static uint64_t rs_FileExists(CPU *c, Call *call) {
    if (S.rs) return (uint64_t)S.FileExists(S.rs, STR_A(0));
    char p[1400]; struct stat st; rs_path(STR_A(0), p, sizeof p); return stat(p, &st) == 0;
}
static uint64_t rs_FilePersisted(CPU *c, Call *call) { if (S.rs) return (uint64_t)S.FilePersisted(S.rs, STR_A(0)); return rs_FileExists(c, call); }
static uint64_t rs_GetFileSize(CPU *c, Call *call) {
    if (S.rs) return (uint32_t)S.GetFileSize(S.rs, STR_A(0));
    char p[1400]; struct stat st; rs_path(STR_A(0), p, sizeof p); return stat(p, &st) ? 0 : (uint32_t)st.st_size;
}
static uint64_t rs_GetFileTimestamp(CPU *c, Call *call) {
    if (S.rs) return (uint64_t)S.GetFileTimestamp(S.rs, STR_A(0));
    char p[1400]; struct stat st; rs_path(STR_A(0), p, sizeof p); return stat(p, &st) ? 0 : (uint64_t)st.st_mtime;
}
static uint64_t rs_FileDelete(CPU *c, Call *call) {
    if (S.rs) return (uint64_t)S.FileDelete(S.rs, STR_A(0));
    char p[1400]; rs_path(STR_A(0), p, sizeof p); return unlink(p) == 0;
}
static char rs_names[256][260]; static int rs_n;
static void rs_scan(const char *dir, const char *prefix) {
    DIR *d = opendir(dir); struct dirent *e;
    if (!d) return;
    while ((e = readdir(d)) && rs_n < 256) {
        if (e->d_name[0] == '.') continue;
        char full[1400], rel[300]; snprintf(full, sizeof full, "%s/%s", dir, e->d_name);
        snprintf(rel, sizeof rel, "%s%s", prefix, e->d_name);
        if (e->d_type == DT_DIR) { char pre[300]; snprintf(pre, sizeof pre, "%s/", rel); rs_scan(full, pre); }
        else snprintf(rs_names[rs_n++], 260, "%s", rel);
    }
    closedir(d);
}
static uint64_t rs_GetFileCount(CPU *c, Call *call) {
    if (S.rs) return (uint32_t)S.GetFileCount(S.rs);
    char p[1400]; rs_path("", p, sizeof p); rs_n = 0; rs_scan(p, ""); return (uint32_t)rs_n;
}
static uint32_t rs_name_buf;
static uint64_t rs_GetFileNameAndSize(CPU *c, Call *call) {   // (int index, int32 *size) -> const char *
    int i = (int)A(0);
    if (S.rs) {
        int32_t sz = 0; const char *nm = S.GetFileNameAndSize(S.rs, i, &sz);
        if (A(1)) wr32(A(1), (uint32_t)sz);
        if (!nm) return 0;
        if (!rs_name_buf) rs_name_buf = gmalloc(264);
        snprintf(G2H(rs_name_buf), 260, "%s", nm);
        return rs_name_buf;
    }
    if (i < 0 || i >= rs_n) { if (A(1)) wr32(A(1), 0); return 0; }
    char p[1400]; struct stat st; rs_path(rs_names[i], p, sizeof p);
    if (A(1)) wr32(A(1), stat(p, &st) ? 0 : (uint32_t)st.st_size);
    if (!rs_name_buf) rs_name_buf = gmalloc(264);
    snprintf(G2H(rs_name_buf), 260, "%s", rs_names[i]);
    return rs_name_buf;
}
static uint64_t rs_GetQuota(CPU *c, Call *call) {    // (uint64 *total, uint64 *available) -> bool
    if (S.rs) { uint64_t t = 0, a = 0; int ok = S.GetQuota(S.rs, &t, &a); if (A(0)) wr64(A(0), t); if (A(1)) wr64(A(1), a); return (uint64_t)ok; }
    if (A(0)) wr64(A(0), 100ull << 20);
    if (A(1)) wr64(A(1), 100ull << 20);
    return 1;
}

// ---- ISteamClient (older games, e.g. SteamClient017: SteamAPI_Init then SteamClient()->GetISteamUser(hUser, hPipe,
// "SteamUser019") and so on): every GetISteam* takes the interface version string as its last argument ----
static uint32_t make_iface(const char *ver);
static uint64_t cl_GetIface(CPU *c, Call *call, int nargs) {
    const char *ver = STR_A(nargs - 1);
    uint32_t r = ver ? make_iface(ver) : 0;
    if (rt_verbose || !r) rt_log("[steam] ISteamClient interface %s -> 0x%x", ver ? ver : "(null)", r);
    return r;
}
static uint64_t cl_Get3(CPU *c, Call *call) { return cl_GetIface(c, call, 3); }   // (hUser, hPipe, version)
static uint64_t cl_Get2(CPU *c, Call *call) { return cl_GetIface(c, call, 2); }   // (hPipe, version)
static uint64_t cl_Pipe(CPU *c, Call *call) { return 1; }
static uint64_t u_BIsBehindNAT(CPU *c, Call *call) { return 0; }

// ---- callbacks (old SDK: SteamAPI_RegisterCallback(CCallbackBase *, int id)) ----
// CCallbackBase (32-bit MSVC): {vtable, uint8 flags, int id}; the vtable holds Run(void *, bool, SteamAPICall_t),
// Run(void *) and GetCallbackSizeBytes() -- MSVC places the overloads of Run in reverse declaration order, so
// Run(void *pvParam) is slot 1. Callbacks the runtime raises itself (GetAuthSessionTicketResponse) are queued and
// delivered from the game's own SteamAPI_RunCallbacks, as Steam does.
static struct { uint32_t obj; int id; } cbs[256]; static int ncbs;
static struct { int id; uint8_t data[64]; uint32_t size; } pending[64]; static int npending;
static pthread_mutex_t cb_mu = PTHREAD_MUTEX_INITIALIZER;
static void queue_callback(int id, const void *data, uint32_t size) {
    pthread_mutex_lock(&cb_mu);
    if (npending < 64 && size <= 64) { pending[npending].id = id; memcpy(pending[npending].data, data, size); pending[npending].size = size; npending++; }
    pthread_mutex_unlock(&cb_mu);
}
static void run_callbacks(CPU *c) {
    pthread_mutex_lock(&cb_mu);
    int n = npending; typeof(pending[0]) q[64]; memcpy(q, pending, sizeof q[0] * (size_t)n); npending = 0;
    uint32_t objs_for[64][16]; int nfor[64];
    for (int i = 0; i < n; i++) { nfor[i] = 0; for (int k = 0; k < ncbs && nfor[i] < 16; k++) if (cbs[k].id == q[i].id) objs_for[i][nfor[i]++] = cbs[k].obj; }
    pthread_mutex_unlock(&cb_mu);
    for (int i = 0; i < n; i++) {
        if (!nfor[i]) { rt_log("[steam] callback %d: nobody registered for it", q[i].id); continue; }
        uint32_t buf = gmalloc(q[i].size ? q[i].size : 4); memcpy(G2H(buf), q[i].data, q[i].size);
        for (int k = 0; k < nfor[i]; k++) {
            uint32_t obj = objs_for[i][k], run = rd32(rd32(obj) + 4);
            if (rt_verbose) rt_log("[steam] callback %d -> object 0x%x (Run 0x%x)", q[i].id, obj, run);
            uint32_t save_ecx = c->ecx; c->ecx = obj;
            guest_call(c, run, 1, &buf);   // thiscall Run(void *): the callee pops its argument, guest_call restores esp
            c->ecx = save_ecx;
        }
        gfree(buf);
    }
}

// GetAuthSessionTicket(void *ticket, int max, uint32 *len) -> HAuthTicket; the ticket comes from the Steam client;
// GetAuthSessionTicketResponse_t (163: {HAuthTicket, EResult}) follows on the next RunCallbacks
static uint64_t u_GetAuthSessionTicket(CPU *c, Call *call) {
    uint32_t buf = A(0), max = A(1), lenp = A(2), len = 0, h = 0;
    if (S.online && S.GetAuthSessionTicket && buf && max) h = S.GetAuthSessionTicket(S.user, G2H(buf), (int)max, &len, NULL);
    if (!h) {   // offline: a fake ticket, accepted by servers that do not check it with Steam
        h = 0x1234; len = max < 16 ? max : 16;
        if (buf) for (uint32_t i = 0; i < len; i++) wr8(buf + i, (uint8_t)(0x40 + i));
    }
    if (lenp) wr32(lenp, len);
    struct { uint32_t ticket, result; } r = {h, 1};   // k_EResultOK
    queue_callback(163, &r, sizeof r);
    rt_log("[steam] GetAuthSessionTicket -> handle 0x%x, %u bytes%s", h, len, S.online ? "" : " (offline)");
    return h;
}
static uint64_t u_CancelAuthTicket(CPU *c, Call *call) { if (S.online && S.CancelAuthTicket && A(0) != 0x1234) S.CancelAuthTicket(S.user, A(0)); return 0; }

typedef struct { const char *iface, *method; Impl fn; } ImplRow;
static const ImplRow impls[] = {
    {"ISteamClient", "CreateSteamPipe", cl_Pipe}, {"ISteamClient", "ConnectToGlobalUser", cl_Pipe}, {"ISteamClient", "BReleaseSteamPipe", ret1},
    {"ISteamClient", "GetISteamUser", cl_Get3}, {"ISteamClient", "GetISteamGameServer", cl_Get3},
    {"ISteamClient", "GetISteamFriends", cl_Get3}, {"ISteamClient", "GetISteamUtils", cl_Get2},
    {"ISteamClient", "GetISteamMatchmaking", cl_Get3}, {"ISteamClient", "GetISteamMatchmakingServers", cl_Get3},
    {"ISteamClient", "GetISteamGenericInterface", cl_Get3}, {"ISteamClient", "GetISteamUserStats", cl_Get3},
    {"ISteamClient", "GetISteamGameServerStats", cl_Get3}, {"ISteamClient", "GetISteamApps", cl_Get3},
    {"ISteamClient", "GetISteamNetworking", cl_Get3}, {"ISteamClient", "GetISteamRemoteStorage", cl_Get3},
    {"ISteamClient", "GetISteamScreenshots", cl_Get3}, {"ISteamClient", "GetISteamHTTP", cl_Get3},
    {"ISteamClient", "GetISteamUnifiedMessages", cl_Get3}, {"ISteamClient", "GetISteamController", cl_Get3},
    {"ISteamClient", "GetISteamUGC", cl_Get3}, {"ISteamClient", "GetISteamAppList", cl_Get3},
    {"ISteamClient", "GetISteamMusic", cl_Get3}, {"ISteamClient", "GetISteamMusicRemote", cl_Get3},
    {"ISteamClient", "GetISteamHTMLSurface", cl_Get3}, {"ISteamClient", "GetISteamInventory", cl_Get3},
    {"ISteamClient", "GetISteamVideo", cl_Get3}, {"ISteamClient", "GetISteamParentalSettings", cl_Get3},
    {"ISteamClient", "SetWarningMessageHook", NULL},
    {"ISteamUser", "BIsBehindNAT", u_BIsBehindNAT},
    {"ISteamUser", "GetAuthSessionTicket", u_GetAuthSessionTicket}, {"ISteamUser", "CancelAuthTicket", u_CancelAuthTicket},
    {"ISteamUser", "GetHSteamUser", u_GetHSteamUser}, {"ISteamUser", "BLoggedOn", u_BLoggedOn},
    {"ISteamUser", "GetSteamID", u_GetSteamID}, {"ISteamUser", "GetUserDataFolder", u_GetUserDataFolder},
    {"ISteamFriends", "GetPersonaName", f_GetPersonaName},
    {"ISteamUtils", "GetAppID", ut_GetAppID}, {"ISteamUtils", "GetIPCountry", ut_GetIPCountry},
    {"ISteamUtils", "IsOverlayEnabled", NULL}, {"ISteamUtils", "BOverlayNeedsPresent", NULL},
    {"ISteamApps", "GetCurrentGameLanguage", a_GetCurrentGameLanguage}, {"ISteamApps", "GetAvailableGameLanguages", a_GetCurrentGameLanguage},
    {"ISteamApps", "BIsDlcInstalled", a_BIsDlcInstalled}, {"ISteamApps", "BIsSubscribedApp", a_BIsSubscribedApp},
    {"ISteamApps", "BIsSubscribed", a_BIsSubscribed}, {"ISteamApps", "BIsAppInstalled", a_BIsSubscribedApp},
    {"ISteamRemoteStorage", "FileWrite", rs_FileWrite}, {"ISteamRemoteStorage", "FileRead", rs_FileRead},
    {"ISteamRemoteStorage", "FileExists", rs_FileExists}, {"ISteamRemoteStorage", "FilePersisted", rs_FilePersisted},
    {"ISteamRemoteStorage", "GetFileSize", rs_GetFileSize}, {"ISteamRemoteStorage", "GetFileTimestamp", rs_GetFileTimestamp},
    {"ISteamRemoteStorage", "FileDelete", rs_FileDelete}, {"ISteamRemoteStorage", "FileForget", ret1},
    {"ISteamRemoteStorage", "GetFileCount", rs_GetFileCount}, {"ISteamRemoteStorage", "GetFileNameAndSize", rs_GetFileNameAndSize},
    {"ISteamRemoteStorage", "GetQuota", rs_GetQuota}, {"ISteamRemoteStorage", "IsCloudEnabledForAccount", ret1},
    {"ISteamRemoteStorage", "IsCloudEnabledForApp", ret1}, {"ISteamRemoteStorage", "SetCloudEnabledForApp", NULL},
    // stats: accept, report success (no achievements offline yet; online bridging comes with callbacks)
    {"ISteamUserStats", "RequestCurrentStats", ret1}, {"ISteamUserStats", "StoreStats", ret1},
    {"ISteamUserStats", "SetAchievement", ret1}, {"ISteamUserStats", "ClearAchievement", ret1},
    {"ISteamUserStats", "SetStat", ret1}, {"ISteamUserStats", "UpdateAvgRateStat", ret1},
};

static void slot_call(CPU *c, uintptr_t ctx) {
    const SlotCtx *sc = (const SlotCtx *)ctx;
    const SteamSlot *s = &sc->ifc->slots[sc->slot];
    Call call = {c, c->ecx, s->ret == 'S' ? ARG(0) : 0};
    Impl fn = NULL; int found = 0;
    for (size_t i = 0; i < sizeof impls / sizeof *impls; i++)
        if (!strcmp(impls[i].iface, sc->ifc->iface) && !strcmp(impls[i].method, s->name)) { fn = impls[i].fn; found = 1; break; }
    uint64_t r = 0;
    if (fn) r = fn(c, &call);
    else if (!found) {
        static const void *seen[512]; static int nseen;
        int known = 0;
        for (int i = 0; i < nseen; i++) if (seen[i] == s) known = 1;
        if (!known && nseen < 512) { seen[nseen++] = s; rt_log("[steam] %s::%s (%s slot %d) -> 0", sc->ifc->iface, s->name, sc->ifc->version, sc->slot); }
        if (s->ret == 'S') { memset(G2H(call.sret), 0, 8); r = call.sret; }
    }
    switch (s->ret) {
    case 'q': c->eax = (uint32_t)r; c->edx = (uint32_t)(r >> 32); break;
    case 'f': FPUSH(c, 0.0); break;
    case 'v': break;
    default: c->eax = (uint32_t)r; break;
    }
    c->esp += s->argbytes;   // thiscall: the callee pops its arguments (call_ind_slow pops the return address)
}

// find the table for a version string; a newer version of a known interface falls back to the newest we have
static const SteamIface *find_iface(const char *ver) {
    for (int i = 0; i < NSTEAM_IFACES; i++) if (!strcasecmp(steam_ifaces[i].version, ver)) return &steam_ifaces[i];
    // family match: same name without the trailing number ("SteamFriends018" -> "SteamFriends017")
    size_t n = strlen(ver); while (n && ver[n - 1] >= '0' && ver[n - 1] <= '9') n--;
    const SteamIface *best = NULL;
    for (int i = 0; i < NSTEAM_IFACES; i++)
        if (!strncasecmp(steam_ifaces[i].version, ver, n) && strlen(steam_ifaces[i].version) > n) best = &steam_ifaces[i];
    if (best) rt_log("[steam] no table for %s: using %s's (check the slots the game calls)", ver, best->version);
    // ISteamClient's json entry has no version string
    if (!best && !strncasecmp(ver, "SteamClient", 11))
        for (int i = 0; i < NSTEAM_IFACES; i++) if (!strcmp(steam_ifaces[i].iface, "ISteamClient")) best = &steam_ifaces[i];
    return best;
}

static uint32_t make_iface(const char *ver) {
    pthread_mutex_lock(&mu);
    const SteamIface *ifc = find_iface(ver);
    if (!ifc) { pthread_mutex_unlock(&mu); rt_log("[steam] unknown interface %s -> NULL", ver); return 0; }
    for (int i = 0; i < nobjs; i++) if (objs[i].ifc == ifc) { pthread_mutex_unlock(&mu); return objs[i].guest; }
    uint32_t vt = gcalloc((uint32_t)ifc->n, 4);
    for (int s = 0; s < ifc->n; s++) {
        SlotCtx *sc = malloc(sizeof *sc); sc->ifc = ifc; sc->slot = s;
        char *nm = malloc(96); snprintf(nm, 96, "%s::%s", ifc->iface, ifc->slots[s].name);
        wr32(vt + 4u * (uint32_t)s, rt_host_fn_ctx(slot_call, (uintptr_t)sc, nm));
    }
    uint32_t obj = gcalloc(1, 16);
    wr32(obj, vt);
    if (nobjs < 64) objs[nobjs++] = (Obj){ifc, obj};
    pthread_mutex_unlock(&mu);
    if (rt_verbose) rt_log("[steam] interface %s (%s, %d slots) -> 0x%x", ver, ifc->iface, ifc->n, obj);
    return obj;
}

// ---------------- flat exports (cdecl) ----------------
// SteamInternal_SteamAPI_Init(const char *versions, SteamErrMsg *err) -> ESteamAPIInitResult (0 = OK)
CSHIM(steam_api_SteamInternal_SteamAPI_Init) { connect_client(); if (ARG(1)) wr8(ARG(1), 0); return 0; }
CSHIM(steam_api_SteamAPI_IsSteamRunning) { connect_client(); return 1; }
CSHIM(steam_api_SteamAPI_Shutdown) { return 0; }
CSHIM(steam_api_SteamAPI_RunCallbacks) { if (S.online) S.RunCallbacks(); run_callbacks(c); return 0; }
CSHIM(steam_api_SteamAPI_GetHSteamUser) { return 1; }
// ContextInit(ContextInitData *d): d = {void (*init)(void *ctx), counter, CSteamAPIContext ctx}; the SDK's inline
// accessors call it on every use: the first time (counter differs) it runs `init`, which fills ctx through
// SteamInternal_FindOrCreateUserInterface. Returns &d->ctx.
static uint32_t ctx_counter = 1;
CSHIM(steam_api_SteamInternal_ContextInit) {
    uint32_t d = ARG(0);
    if (!d) return 0;
    if (rd32(d + 4) != ctx_counter) {
        wr32(d + 4, ctx_counter);
        uint32_t arg = d + 8;
        guest_call(c, rd32(d), 1, &arg);
    }
    return d + 8;
}
CSHIM(steam_api_SteamInternal_FindOrCreateUserInterface) { return STR(1) ? make_iface(STR(1)) : 0; }
CSHIM(steam_api_SteamInternal_CreateInterface) { return STR(0) ? make_iface(STR(0)) : 0; }
// callbacks the game registers (CCallbackBase objects): kept for when the client posts them; offline none fire
CSHIM(steam_api_SteamAPI_RegisterCallback) {
    rt_log("[steam] RegisterCallback(0x%x, %u)", ARG(0), ARG(1));
    pthread_mutex_lock(&cb_mu);
    if (ncbs < 256) { cbs[ncbs].obj = ARG(0); cbs[ncbs].id = (int)ARG(1); ncbs++; }
    pthread_mutex_unlock(&cb_mu);
    return 0;
}
CSHIM(steam_api_SteamAPI_UnregisterCallback) {
    pthread_mutex_lock(&cb_mu);
    for (int k = 0; k < ncbs; k++) if (cbs[k].obj == ARG(0)) { cbs[k] = cbs[--ncbs]; break; }
    pthread_mutex_unlock(&cb_mu);
    return 0;
}
CSHIM(steam_api_SteamAPI_RegisterCallResult) { return 0; }
CSHIM(steam_api_SteamAPI_UnregisterCallResult) { return 0; }

// ---------------- older flat API (Blacklight: Retribution's steam_api.dll) ----------------
CSHIM(steam_api_SteamAPI_Init) { connect_client(); return 1; }                 // bool: initialized
CSHIM(steam_api_SteamAPI_RestartAppIfNecessary) { return 0; }                  // already running under Steam
CSHIM(steam_api_SteamAPI_GetHSteamPipe) { return 1; }
CSHIM(steam_api_SteamGameServer_Shutdown) { return 0; }

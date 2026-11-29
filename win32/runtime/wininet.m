// WinINet (W functions) on NSURLSession: synchronous HTTP(S) requests. A request runs when HttpSendRequestW is
// called and its whole body is kept for InternetReadFile. Async mode (INTERNET_FLAG_ASYNC) is not implemented: the
// calls complete before they return. Added for BLR Classic. Claude Opus - 2026-11-28
#import <Foundation/Foundation.h>
#include "rt32.h"

typedef struct { int used, kind; char host[256]; uint16_t port; char verb[16], path[1024]; int secure;
                 uint8_t *body; size_t len, pos; int status; } Inet;
enum { K_SESSION = 1, K_CONNECT, K_REQUEST };
static Inet inets[64];
#define H_OF(i) (0x00CC0000u + (uint32_t)(i))
static Inet *iget(uint32_t h) { uint32_t i = h - 0x00CC0000u; return i < 64 && inets[i].used ? &inets[i] : NULL; }
static uint32_t inew(int kind) {
    for (int i = 1; i < 64; i++) if (!inets[i].used) { memset(&inets[i], 0, sizeof inets[i]); inets[i].used = 1; inets[i].kind = kind; return H_OF(i); }
    return 0;
}
static int trace(void) { static int v = -1; if (v < 0) v = getenv("RT_NET_TRACE") != NULL; return v; }
static void w8(uint32_t w, char *out, size_t n) { if (w) w_to_utf8((const uint16_t *)G2H(w), out, n); else if (n) out[0] = 0; }

SHIM(wininet_InternetOpenW, 5) {   // (agent, access type, proxy, bypass, flags)
    if (trace()) rt_log("[inet] InternetOpenW flags 0x%x", ARG(4));
    return inew(K_SESSION);
}
SHIM(wininet_InternetConnectW, 8) {   // (session, server, port, user, password, service, flags, context)
    uint32_t h = inew(K_CONNECT); Inet *n = iget(h); if (!n) return 0;
    w8(ARG(1), n->host, sizeof n->host); n->port = (uint16_t)ARG(2);
    if (trace()) rt_log("[inet] InternetConnectW %s:%u", n->host, n->port);
    return h;
}
SHIM(wininet_HttpOpenRequestW, 8) {   // (connection, verb, object, version, referrer, accept types, flags, context)
    Inet *cn = iget(ARG(0)); if (!cn) { LAST_ERROR = 6; return 0; }
    uint32_t h = inew(K_REQUEST); Inet *r = iget(h); if (!r) return 0;
    snprintf(r->host, sizeof r->host, "%s", cn->host); r->port = cn->port;
    w8(ARG(1), r->verb, sizeof r->verb); if (!r->verb[0]) snprintf(r->verb, sizeof r->verb, "GET");
    w8(ARG(2), r->path, sizeof r->path); r->secure = (ARG(6) & 0x00800000u) != 0 || r->port == 443;
    return h;
}
SHIM(wininet_HttpSendRequestW, 5) {   // (request, headers, headers length, optional data, optional length)
    Inet *r = iget(ARG(0)); if (!r) { LAST_ERROR = 6; return 0; }
    char hdr[2048] = ""; w8(ARG(1), hdr, sizeof hdr);
    char url[1400]; snprintf(url, sizeof url, "%s://%s:%u%s%s", r->secure ? "https" : "http", r->host, r->port ? r->port : (r->secure ? 443 : 80), r->path[0] == '/' ? "" : "/", r->path);
    NSMutableURLRequest *q = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:[NSString stringWithUTF8String:url]]];
    if (!q) { LAST_ERROR = 12005; return 0; }   // ERROR_INTERNET_INVALID_URL
    q.HTTPMethod = [NSString stringWithUTF8String:r->verb]; q.timeoutInterval = 15;
    for (char *line = strtok(hdr, "\r\n"); line; line = strtok(NULL, "\r\n")) {
        char *colon = strchr(line, ':'); if (!colon) continue; *colon = 0; char *v = colon + 1; while (*v == ' ') v++;
        [q setValue:[NSString stringWithUTF8String:v] forHTTPHeaderField:[NSString stringWithUTF8String:line]];
    }
    if (ARG(3) && ARG(4)) q.HTTPBody = [NSData dataWithBytes:G2H(ARG(3)) length:ARG(4)];
    __block NSData *got = nil; __block NSInteger status = 0; __block NSError *err = nil;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [[NSURLSession.sharedSession dataTaskWithRequest:q completionHandler:^(NSData *d, NSURLResponse *resp, NSError *e) {
        got = d; err = e; status = [resp isKindOfClass:NSHTTPURLResponse.class] ? ((NSHTTPURLResponse *)resp).statusCode : 0;
        dispatch_semaphore_signal(done);
    }] resume];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    if (trace()) rt_log("[inet] %s %s -> %ld, %lu bytes%s", r->verb, url, (long)status, (unsigned long)got.length, err ? " (error)" : "");
    if (err) { LAST_ERROR = 12029; return 0; }   // ERROR_INTERNET_CANNOT_CONNECT
    free(r->body); r->len = got.length; r->pos = 0; r->status = (int)status;
    r->body = malloc(r->len ? r->len : 1); if (r->len) memcpy(r->body, got.bytes, r->len);
    return 1;
}
SHIM(wininet_InternetReadFile, 4) {   // (request, buffer, bytes wanted, bytes read*)
    Inet *r = iget(ARG(0)); if (!r) { LAST_ERROR = 6; return 0; }
    size_t n = r->len - r->pos; if (n > ARG(2)) n = ARG(2);
    if (n) memcpy(G2H(ARG(1)), r->body + r->pos, n);
    r->pos += n; if (ARG(3)) wr32(ARG(3), (uint32_t)n);
    return 1;
}
SHIM(wininet_InternetCloseHandle, 1) { Inet *r = iget(ARG(0)); if (r) { free(r->body); r->used = 0; } return 1; }
SHIM(wininet_InternetSetOptionW, 4) { return 1; }
SHIM(wininet_InternetQueryOptionW, 4) { LAST_ERROR = 12018; return 0; }   // ERROR_INTERNET_INCORRECT_HANDLE_TYPE
SHIM(wininet_InternetSetStatusCallbackW, 2) { return 0; }
// InternetCrackUrlW(url, length, flags, URL_COMPONENTSW *): a part whose pointer is NULL and length nonzero gets a
// pointer into the URL and its length; a buffer gets a copy
static void part(uint32_t uc, int off_ptr, uint32_t url, const uint16_t *start, size_t len) {
    uint32_t p = rd32(uc + (uint32_t)off_ptr), n = rd32(uc + (uint32_t)off_ptr + 4);
    if (!p) { if (n) { wr32(uc + (uint32_t)off_ptr, start ? url + (uint32_t)((const uint8_t *)start - (const uint8_t *)G2H(url)) : 0); wr32(uc + (uint32_t)off_ptr + 4, (uint32_t)len); } return; }
    size_t k = len < n ? len : (n ? n - 1 : 0);
    if (start) memcpy(G2H(p), start, 2 * k); wr16(p + 2 * (uint32_t)k, 0); wr32(uc + (uint32_t)off_ptr + 4, (uint32_t)k);
}
SHIM(wininet_InternetCrackUrlW, 4) {
    uint32_t url = ARG(0), uc = ARG(3);
    const uint16_t *u = (const uint16_t *)G2H(url); size_t L = ARG(1) ? ARG(1) : w_len(u);
    size_t i = 0; while (i + 2 < L && !(u[i] == ':' && u[i + 1] == '/' && u[i + 2] == '/')) i++;
    if (i + 2 >= L) { LAST_ERROR = 12006; return 0; }   // ERROR_INTERNET_UNRECOGNIZED_SCHEME
    int secure = i == 5 && (u[4] == 's' || u[4] == 'S');
    part(uc, 4, url, u, i); wr32(uc + 12, secure ? 4 : 3);   // INTERNET_SCHEME_HTTPS / HTTP
    size_t hs = i + 3, he = hs; while (he < L && u[he] != '/' && u[he] != ':' && u[he] != '?') he++;
    part(uc, 16, url, u + hs, he - hs);
    uint16_t port = secure ? 443 : 80; size_t ps = he;
    if (he < L && u[he] == ':') { port = 0; ps = he + 1; while (ps < L && u[ps] >= '0' && u[ps] <= '9') port = (uint16_t)(port * 10 + (u[ps++] - '0')); }
    wr16(uc + 24, port);
    part(uc, 28, url, NULL, 0); part(uc, 36, url, NULL, 0);
    size_t qs = ps; while (qs < L && u[qs] != '?' && u[qs] != '#') qs++;
    part(uc, 44, url, u + ps, qs - ps); part(uc, 52, url, u + qs, L - qs);
    return 1;
}

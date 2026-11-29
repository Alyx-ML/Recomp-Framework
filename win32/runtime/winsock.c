// Winsock (wsock32 by ordinal, ws2_32 by name) on BSD sockets. A SOCKET is the host file descriptor.
// Translated: sockaddr (Windows has no sa_len byte; AF_INET6 is 23 there), fd_set (count + array of handles,
// done with poll), millisecond SO_RCVTIMEO/SO_SNDTIMEO, FIONBIO/FIONREAD, and errno -> WSAE* codes (in LAST_ERROR,
// which WSAGetLastError returns). Sockets get SO_NOSIGPIPE: a closed peer is an error, never a signal.
#include "rt32.h"
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>

#define SOCKET_ERROR 0xFFFFFFFFu
static int trace = -1;
#define WS_TRACE(...) do { if (trace < 0) trace = getenv("RT_TRACE_NET") != NULL; if (trace) rt_log(__VA_ARGS__); } while (0)

static uint32_t wsa_err(int e) {
    switch (e) {
    case EWOULDBLOCK: return 10035; case EINPROGRESS: return 10035;   // a non-blocking connect reports "would block"
    case EALREADY: return 10037; case EBADF: case ENOTSOCK: return 10038; case EDESTADDRREQ: return 10039;
    case EMSGSIZE: return 10040; case EPROTOTYPE: return 10041; case ENOPROTOOPT: return 10042;
    case EPROTONOSUPPORT: return 10043; case EOPNOTSUPP: return 10045; case EAFNOSUPPORT: return 10047;
    case EADDRINUSE: return 10048; case EADDRNOTAVAIL: return 10049; case ENETDOWN: return 10050;
    case ENETUNREACH: return 10051; case ECONNABORTED: return 10053; case ECONNRESET: return 10054;
    case ENOBUFS: return 10055; case EISCONN: return 10056; case ENOTCONN: return 10057; case ETIMEDOUT: return 10060;
    case ECONNREFUSED: return 10061; case EHOSTUNREACH: return 10065; case EINTR: return 10004;
    case EACCES: return 10013; case EFAULT: return 10014; case EMFILE: return 10024; default: return 10022;   // WSAEINVAL
    }
}
static uint32_t fail(void) { LAST_ERROR = wsa_err(errno); return SOCKET_ERROR; }

// sockaddr: guest (Windows) <-> host
static socklen_t sa_in(uint32_t g, int glen, struct sockaddr_storage *h) {
    memset(h, 0, sizeof *h);
    if (!g) return 0;
    uint16_t fam = rd16(g);
    if (fam == 2 && glen >= 16) {
        struct sockaddr_in *s = (struct sockaddr_in *)h;
        s->sin_len = sizeof *s; s->sin_family = AF_INET;
        memcpy(&s->sin_port, G2H(g + 2), 2); memcpy(&s->sin_addr, G2H(g + 4), 4);
        return sizeof *s;
    }
    if (fam == 23 && glen >= 28) {
        struct sockaddr_in6 *s = (struct sockaddr_in6 *)h;
        s->sin6_len = sizeof *s; s->sin6_family = AF_INET6;
        memcpy(&s->sin6_port, G2H(g + 2), 2); memcpy(&s->sin6_flowinfo, G2H(g + 4), 4);
        memcpy(&s->sin6_addr, G2H(g + 8), 16); memcpy(&s->sin6_scope_id, G2H(g + 24), 4);
        return sizeof *s;
    }
    return 0;
}
static void sa_out(const struct sockaddr_storage *h, uint32_t g, uint32_t glenp) {
    if (!g || !glenp) return;
    int cap = (int)rd32(glenp);
    if (h->ss_family == AF_INET && cap >= 16) {
        const struct sockaddr_in *s = (const struct sockaddr_in *)h;
        memset(G2H(g), 0, 16); wr16(g, 2); memcpy(G2H(g + 2), &s->sin_port, 2); memcpy(G2H(g + 4), &s->sin_addr, 4);
        wr32(glenp, 16);
    } else if (h->ss_family == AF_INET6 && cap >= 28) {
        const struct sockaddr_in6 *s = (const struct sockaddr_in6 *)h;
        memset(G2H(g), 0, 28); wr16(g, 23); memcpy(G2H(g + 2), &s->sin6_port, 2); memcpy(G2H(g + 4), &s->sin6_flowinfo, 4);
        memcpy(G2H(g + 8), &s->sin6_addr, 16); memcpy(G2H(g + 24), &s->sin6_scope_id, 4);
        wr32(glenp, 28);
    }
}
static int host_af(uint32_t af) { return af == 2 ? AF_INET : af == 23 ? AF_INET6 : af == 0 ? AF_UNSPEC : -1; }

// ---- sockets ----
static uint32_t ws_socket(uint32_t af, uint32_t type, uint32_t proto) {
    int haf = host_af(af); if (haf < 0) { LAST_ERROR = 10047; return SOCKET_ERROR; }
    int fd = socket(haf, (int)type, (int)proto);
    if (fd < 0) return fail();
    int one = 1; setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    WS_TRACE("[net] socket(%u, %u, %u) -> %d", af, type, proto, fd);
    return (uint32_t)fd;
}
static uint32_t ws_bind(uint32_t s, uint32_t a, uint32_t l) { struct sockaddr_storage h; socklen_t n = sa_in(a, (int)l, &h);
    if (!n) { LAST_ERROR = 10047; return SOCKET_ERROR; } return bind((int)s, (struct sockaddr *)&h, n) ? fail() : 0; }
static uint32_t ws_connect(uint32_t s, uint32_t a, uint32_t l) {
    struct sockaddr_storage h; socklen_t n = sa_in(a, (int)l, &h);
    if (!n) { LAST_ERROR = 10047; return SOCKET_ERROR; }
    if (h.ss_family == AF_INET) { char ip[32]; inet_ntop(AF_INET, &((struct sockaddr_in *)&h)->sin_addr, ip, sizeof ip);
        WS_TRACE("[net] connect(%u, %s:%u)", s, ip, ntohs(((struct sockaddr_in *)&h)->sin_port)); }
    uint32_t r = connect((int)s, (struct sockaddr *)&h, n) ? fail() : 0;
    WS_TRACE("[net] connect(%u) -> %d (error %u)", s, (int)r, r ? LAST_ERROR : 0);
    { const char *dw = getenv("RT_DEBUG_WORDS");   // debugging: guest dwords to print with each connect ("addr,addr")
      if (dw) { char b[256]; snprintf(b, sizeof b, "%s", dw); for (char *t = strtok(b, ","); t; t = strtok(NULL, ",")) { uint32_t a = (uint32_t)strtoul(t, NULL, 16); rt_log("[net]   [0x%x] = %u", a, rd32(a)); } } }
    return r;
}
static uint32_t ws_accept(uint32_t s, uint32_t a, uint32_t lp) {
    struct sockaddr_storage h; socklen_t n = sizeof h;
    int fd = accept((int)s, (struct sockaddr *)&h, &n);
    if (fd < 0) return fail();
    int one = 1; setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    sa_out(&h, a, lp); return (uint32_t)fd;
}
static uint32_t ws_name(uint32_t s, uint32_t a, uint32_t lp, int peer) {
    struct sockaddr_storage h; socklen_t n = sizeof h;
    if ((peer ? getpeername : getsockname)((int)s, (struct sockaddr *)&h, &n)) return fail();
    sa_out(&h, a, lp); return 0;
}
static uint32_t ws_ret(ssize_t r) { return r < 0 ? fail() : (uint32_t)r; }
static int host_flags(uint32_t f) { return (int)(f & 3); }   // MSG_OOB 1, MSG_PEEK 2: the same values
static uint32_t ws_recvfrom(uint32_t s, uint32_t buf, uint32_t len, uint32_t fl, uint32_t a, uint32_t lp) {
    struct sockaddr_storage h; socklen_t n = sizeof h;
    ssize_t r = recvfrom((int)s, len ? G2H(buf) : NULL, len, host_flags(fl), (struct sockaddr *)&h, &n);
    if (r >= 0 && a) sa_out(&h, a, lp);
    return ws_ret(r);
}
static uint32_t ws_sendto(uint32_t s, uint32_t buf, uint32_t len, uint32_t fl, uint32_t a, uint32_t l) {
    struct sockaddr_storage h; socklen_t n = a ? sa_in(a, (int)l, &h) : 0;
    return ws_ret(sendto((int)s, len ? G2H(buf) : NULL, len, host_flags(fl), n ? (struct sockaddr *)&h : NULL, n));
}
// options: SOL_SOCKET (0xFFFF) and its SO_* values match the BSD ones; timeouts are milliseconds on Windows
static uint32_t ws_setsockopt(uint32_t s, uint32_t level, uint32_t opt, uint32_t val, uint32_t len) {
    WS_TRACE("[net] setsockopt(%u, 0x%x, 0x%x, %u bytes)", s, level, opt, len);
    if (level == 0xFFFF && (opt == 0x1005 || opt == 0x1006)) {   // SO_SNDTIMEO, SO_RCVTIMEO
        uint32_t ms = len >= 4 ? rd32(val) : 0; struct timeval tv = {ms / 1000, (ms % 1000) * 1000};
        return setsockopt((int)s, SOL_SOCKET, opt == 0x1005 ? SO_SNDTIMEO : SO_RCVTIMEO, &tv, sizeof tv) ? fail() : 0;
    }
    if (level == 0xFFFF && (opt == 0xFFFFFFFBu || opt == 0x3)) return 0;   // SO_EXCLUSIVEADDRUSE, SO_DEBUG: accept
    if (level == 0 /* IPPROTO_IP */) return 0;                             // winsock-1 IP_* numbering differs: accept
    int hl = level == 0xFFFF ? SOL_SOCKET : (int)level;
    return setsockopt((int)s, hl, (int)opt, len ? G2H(val) : NULL, len) ? fail() : 0;
}
static uint32_t ws_getsockopt(uint32_t s, uint32_t level, uint32_t opt, uint32_t val, uint32_t lenp) {
    WS_TRACE("[net] getsockopt(%u, 0x%x, 0x%x)", s, level, opt);
    int hl = level == 0xFFFF ? SOL_SOCKET : (int)level;
    if (level == 0xFFFF && opt == 0x1007) {   // SO_ERROR: report the WSAE* code
        int e = 0; socklen_t n = sizeof e;
        if (getsockopt((int)s, SOL_SOCKET, SO_ERROR, &e, &n)) return fail();
        wr32(val, e ? wsa_err(e) : 0); if (lenp) wr32(lenp, 4); return 0;
    }
    if (level == 0xFFFF && (opt == 0x1005 || opt == 0x1006)) {
        struct timeval tv; socklen_t n = sizeof tv;
        if (getsockopt((int)s, SOL_SOCKET, opt == 0x1005 ? SO_SNDTIMEO : SO_RCVTIMEO, &tv, &n)) return fail();
        wr32(val, (uint32_t)(tv.tv_sec * 1000 + tv.tv_usec / 1000)); if (lenp) wr32(lenp, 4); return 0;
    }
    socklen_t n = lenp ? (socklen_t)rd32(lenp) : 0;
    if (getsockopt((int)s, hl, (int)opt, n ? G2H(val) : NULL, &n)) return fail();
    if (lenp) wr32(lenp, n); return 0;
}
static uint32_t ws_ioctl(uint32_t s, uint32_t cmd, uint32_t argp) {
    WS_TRACE("[net] ioctlsocket(%u, 0x%x)", s, cmd);
    if (cmd == 0x8004667Eu) {   // FIONBIO
        int fl = fcntl((int)s, F_GETFL); if (fl < 0) return fail();
        fl = argp && rd32(argp) ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK);
        return fcntl((int)s, F_SETFL, fl) ? fail() : 0;
    }
    if (cmd == 0x4004667Fu) {   // FIONREAD
        int n = 0; if (ioctl((int)s, FIONREAD, &n)) return fail();
        if (argp) wr32(argp, (uint32_t)n); return 0;
    }
    LAST_ERROR = 10045; return SOCKET_ERROR;
}
// select: Windows fd_set = { u_int count; SOCKET fd[64] }, timeval = { long sec, usec } (32-bit). One pollfd per socket
// with the events of every set it is in: macOS poll() mishandles a descriptor listed twice (curl passes its socket in
// both the read and the except set) and reports neither entry ready.
static uint32_t ws_select(uint32_t rs, uint32_t wsets, uint32_t es, uint32_t tvp) {
    struct pollfd pf[192]; int n = 0;
    uint32_t sets[3] = {rs, wsets, es}; const short ev[3] = {POLLIN, POLLOUT, POLLPRI};
    for (int k = 0; k < 3; k++) {
        if (!sets[k]) continue;
        uint32_t cnt = rd32(sets[k]); if (cnt > 64) cnt = 64;
        for (uint32_t i = 0; i < cnt; i++) {
            int fd = (int)rd32(sets[k] + 4 + 4 * i), j = 0;
            while (j < n && pf[j].fd != fd) j++;
            if (j == n) { if (n == 192) continue; pf[n].fd = fd; pf[n].events = 0; pf[n].revents = 0; n++; }
            pf[j].events |= ev[k];
        }
    }
    int ms = -1;
    if (tvp) ms = (int)(rd32(tvp) * 1000 + rd32(tvp + 4) / 1000);
    int r = poll(pf, (nfds_t)n, ms);
    if (r < 0) return fail();
    // rewrite each set with only its ready handles
    int total = 0;
    for (int k = 0; k < 3; k++) {
        if (!sets[k]) continue;
        uint32_t cnt = rd32(sets[k]); if (cnt > 64) cnt = 64;
        uint32_t fds[64], out = 0;
        for (uint32_t i = 0; i < cnt; i++) fds[i] = rd32(sets[k] + 4 + 4 * i);
        for (uint32_t i = 0; i < cnt; i++) {
            int j = 0; while (j < n && pf[j].fd != (int)fds[i]) j++;
            if (j == n) continue;
            short re = pf[j].revents;
            int ready = k == 0 ? (re & (POLLIN | POLLHUP | POLLERR)) != 0 : k == 1 ? (re & (POLLOUT | POLLERR | POLLHUP)) != 0 : (re & POLLPRI) != 0;
            if (ready) wr32(sets[k] + 4 + 4 * out++, fds[i]);
        }
        wr32(sets[k], out); total += (int)out;
    }
    { static int logged; if (logged < 12 && r) { logged++; WS_TRACE("[net] select(%d sockets, %d ms) -> %d set entries ready", n, ms, total); } }
    return (uint32_t)total;
}
static uint32_t ws_fdisset(uint32_t s, uint32_t set) {
    uint32_t cnt = rd32(set); if (cnt > 64) cnt = 64;
    for (uint32_t i = 0; i < cnt; i++) if (rd32(set + 4 + 4 * i) == s) return 1;
    return 0;
}
// gethostbyname: one per-thread hostent block, as on Windows (valid until the thread's next call)
static __thread uint32_t hostent_blk;
static uint32_t ws_gethostbyname(const char *name) {
    struct addrinfo hints = {0}, *res = NULL; hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM;
    if (!name || getaddrinfo(name, NULL, &hints, &res) || !res) { LAST_ERROR = 11001; WS_TRACE("[net] gethostbyname(%s) -> not found", name ? name : "?"); return 0; }
    if (!hostent_blk) hostent_blk = gcalloc(1, 1024);
    uint32_t b = hostent_blk; memset(G2H(b), 0, 1024);
    // layout: hostent (16) | aliases[1] (4) | addr_list[9] (36) | addrs 8 x 4 | name
    uint32_t aliases = b + 16, list = b + 20, addrs = b + 56, nm = b + 88;
    snprintf(G2H(nm), 900, "%s", name);
    int k = 0;
    for (struct addrinfo *a = res; a && k < 8; a = a->ai_next) {
        if (a->ai_family != AF_INET) continue;
        memcpy(G2H(addrs + 4 * k), &((struct sockaddr_in *)a->ai_addr)->sin_addr, 4);
        wr32(list + 4 * k, addrs + 4 * k); k++;
    }
    freeaddrinfo(res);
    wr32(b, nm); wr32(b + 4, aliases); wr16(b + 8, 2); wr16(b + 10, 4); wr32(b + 12, list);
    WS_TRACE("[net] gethostbyname(%s) -> %d address(es)", name, k);
    return k ? b : 0;
}

// ---- wsock32, by ordinal ----
SHIM(wsock32_ord1, 3)   { return ws_accept(ARG(0), ARG(1), ARG(2)); }
SHIM(wsock32_ord2, 3)   { return ws_bind(ARG(0), ARG(1), ARG(2)); }
SHIM(wsock32_ord3, 1)   { WS_TRACE("[net] closesocket(%u)", ARG(0)); return close((int)ARG(0)) ? fail() : 0; }
SHIM(wsock32_ord4, 3)   { return ws_connect(ARG(0), ARG(1), ARG(2)); }
SHIM(wsock32_ord5, 3)   { return ws_name(ARG(0), ARG(1), ARG(2), 1); }
SHIM(wsock32_ord6, 3)   { return ws_name(ARG(0), ARG(1), ARG(2), 0); }
SHIM(wsock32_ord7, 5)   { return ws_getsockopt(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4)); }
SHIM(wsock32_ord8, 1)   { return htonl(ARG(0)); }
SHIM(wsock32_ord9, 1)   { return htons((uint16_t)ARG(0)); }
SHIM(wsock32_ord10, 1)  { return STR(0) ? (uint32_t)inet_addr(STR(0)) : 0xFFFFFFFFu; }
SHIM(wsock32_ord12, 3)  { return ws_ioctl(ARG(0), ARG(1), ARG(2)); }
SHIM(wsock32_ord13, 2)  { return listen((int)ARG(0), (int)ARG(1)) ? fail() : 0; }
SHIM(wsock32_ord14, 1)  { return ntohl(ARG(0)); }
SHIM(wsock32_ord15, 1)  { return ntohs((uint16_t)ARG(0)); }
SHIM(wsock32_ord16, 4)  {
    ssize_t r = recv((int)ARG(0), ARG(2) ? G2H(ARG(1)) : NULL, ARG(2), host_flags(ARG(3)));
    if (r != 0 || errno != EAGAIN) WS_TRACE("[net] recv(%u, %u) -> %d%s", ARG(0), ARG(2), (int)r, r < 0 && errno == EAGAIN ? " (would block)" : "");
    return ws_ret(r);
}
SHIM(wsock32_ord17, 6)  { return ws_recvfrom(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5)); }
SHIM(wsock32_ord18, 5)  { return ws_select(ARG(1), ARG(2), ARG(3), ARG(4)); }
SHIM(wsock32_ord19, 4)  {
    ssize_t r = send((int)ARG(0), ARG(2) ? G2H(ARG(1)) : NULL, ARG(2), host_flags(ARG(3)));
    WS_TRACE("[net] send(%u, %u) -> %d", ARG(0), ARG(2), (int)r);
    if (r > 0) { static int trace = -1; if (trace < 0) trace = getenv("RT_TRACE_NET") != NULL;
        if (trace) { char t[1200]; int k = 0; const uint8_t *b = G2H(ARG(1));
            for (ssize_t i = 0; i < r && k < 1100; i++) k += snprintf(t + k, sizeof t - (size_t)k, b[i] >= 32 && b[i] < 127 ? "%c" : "\\x%02x", b[i]);
            rt_log("[net]   data: %s", t); } }
    return ws_ret(r);
}
SHIM(wsock32_ord20, 6)  { return ws_sendto(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5)); }
SHIM(wsock32_ord21, 5)  { return ws_setsockopt(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4)); }
SHIM(wsock32_ord23, 3)  { return ws_socket(ARG(0), ARG(1), ARG(2)); }
SHIM(wsock32_ord52, 1)  { return ws_gethostbyname(STR(0)); }
SHIM(wsock32_ord57, 2)  {   // gethostname
    char h[256]; if (gethostname(h, sizeof h)) snprintf(h, sizeof h, "mac");
    if (strlen(h) + 1 > ARG(1)) { LAST_ERROR = 10014; return SOCKET_ERROR; }
    memcpy(G2H(ARG(0)), h, strlen(h) + 1); return 0;
}
SHIM(wsock32_ord111, 0) { return LAST_ERROR; }                 // WSAGetLastError
SHIM(wsock32_ord112, 1) { LAST_ERROR = ARG(0); return 0; }      // WSASetLastError
SHIM(wsock32_ord115, 2) { if (ARG(1)) { memset(G2H(ARG(1)), 0, 400); wr16(ARG(1), 0x0202); wr16(ARG(1) + 2, 0x0202); } return 0; }   // WSAStartup
SHIM(wsock32_ord116, 0) { return 0; }                           // WSACleanup
SHIM(wsock32_ord151, 2) { return ws_fdisset(ARG(0), ARG(1)); }  // __WSAFDIsSet

// ---- ws2_32, by name ----
SHIM(ws2_32_WSAIoctl, 9) {   // (s, code, in, inlen, out, outlen, *returned, overlapped, completion)
    WS_TRACE("[net] WSAIoctl(%u, 0x%x): not supported", ARG(0), ARG(1));
    if (ARG(6)) wr32(ARG(6), 0);
    LAST_ERROR = 10045; return SOCKET_ERROR;
}
SHIM(ws2_32_getnameinfo, 7) {   // (sa, salen, host, hostlen, serv, servlen, flags): NI_* values match
    struct sockaddr_storage h; socklen_t n = sa_in(ARG(0), (int)ARG(1), &h);
    if (!n) return 10047;
    char host[1025] = "", serv[32] = "";
    int r = getnameinfo((struct sockaddr *)&h, n, ARG(2) ? host : NULL, ARG(2) ? sizeof host : 0, ARG(4) ? serv : NULL, ARG(4) ? sizeof serv : 0, (int)ARG(6));
    if (r) return 11001;   // WSAHOST_NOT_FOUND
    if (ARG(2)) { if (strlen(host) + 1 > ARG(3)) return 10014; memcpy(G2H(ARG(2)), host, strlen(host) + 1); }
    if (ARG(4)) { if (strlen(serv) + 1 > ARG(5)) return 10014; memcpy(G2H(ARG(4)), serv, strlen(serv) + 1); }
    return 0;
}

// ---- ws2_32 by ordinal (OpenSSL): the same numbering as wsock32 for 1-23, 51-57, 111-116 ----
SHIM(wsock32_ord22, 2)  { return shutdown((int)ARG(0), (int)ARG(1)) ? fail() : 0; }   // SD_RECEIVE/SEND/BOTH = SHUT_*
SHIM(wsock32_ord51, 3)  { LAST_ERROR = 11001; return 0; }                            // gethostbyaddr: not resolved
SHIM(wsock32_ord55, 2)  { LAST_ERROR = 11001; return 0; }                            // getservbyname
#define WS2(n) void I_wsock32_ord##n(CPU *); void I_ws2_32_ord##n(CPU *c) { I_wsock32_ord##n(c); }
WS2(1) WS2(2) WS2(3) WS2(4) WS2(5) WS2(6) WS2(7) WS2(8) WS2(9) WS2(13) WS2(14) WS2(15) WS2(16) WS2(17) WS2(18) WS2(19) WS2(20)
WS2(21) WS2(22) WS2(23) WS2(51) WS2(52) WS2(55) WS2(57) WS2(111) WS2(112) WS2(151)
// 10-12 differ: ws2_32 has ioctlsocket, inet_addr, inet_ntoa where wsock32 has inet_addr, inet_ntoa, ioctlsocket
SHIM(wsock32_ord11, 1) {   // inet_ntoa(struct in_addr): a buffer of its own (per thread on Windows; one here)
    static uint32_t buf; if (!buf) buf = gcalloc(1, 16);
    uint32_t a = ARG(0); char t[16]; snprintf(t, sizeof t, "%u.%u.%u.%u", a & 255, a >> 8 & 255, a >> 16 & 255, a >> 24);
    memcpy(G2H(buf), t, strlen(t) + 1); return buf;
}
void I_wsock32_ord10(CPU *); void I_wsock32_ord12(CPU *);
void I_ws2_32_ord10(CPU *c) { I_wsock32_ord12(c); }
void I_ws2_32_ord11(CPU *c) { I_wsock32_ord10(c); }
void I_ws2_32_ord12(CPU *c) { I_wsock32_ord11(c); }
// getaddrinfo / freeaddrinfo: the host's resolver, results as 32-bit ADDRINFOA lists (flags, family, socktype,
// protocol, addrlen, canonname, addr, next) with sockaddr_in copied after each entry. Claude Opus - 2026-11-28
SHIM(ws2_32_getaddrinfo, 4) {   // (node, service, hints, ADDRINFOA **result) -> 0 or a WSA error
    struct addrinfo h, *res = NULL; memset(&h, 0, sizeof h);
    if (ARG(2)) { h.ai_flags = (int)(rd32(ARG(2)) & 0x3); h.ai_family = (int)rd32(ARG(2) + 4) == 23 ? AF_INET6 : (int)rd32(ARG(2) + 4) == 2 ? AF_INET : AF_UNSPEC;
                  h.ai_socktype = (int)rd32(ARG(2) + 8); h.ai_protocol = (int)rd32(ARG(2) + 12); }
    if (h.ai_family == AF_UNSPEC) h.ai_family = AF_INET;   // IPv4 only: the guest's sockaddrs are IPv4
    int r = getaddrinfo(ARG(0) ? STR(0) : NULL, ARG(1) ? STR(1) : NULL, &h, &res);
    if (r) { wr32(ARG(3), 0); return 11001; }   // WSAHOST_NOT_FOUND
    uint32_t first = 0, prev = 0;
    for (struct addrinfo *a = res; a; a = a->ai_next) {
        if (a->ai_family != AF_INET) continue;
        uint32_t e = gcalloc(1, 32 + 16);
        wr32(e + 4, 2); wr32(e + 8, (uint32_t)a->ai_socktype); wr32(e + 12, (uint32_t)a->ai_protocol); wr32(e + 16, 16);
        const struct sockaddr_in *sin = (const struct sockaddr_in *)a->ai_addr;
        wr16(e + 32, 2); memcpy(G2H(e + 34), &sin->sin_port, 2); memcpy(G2H(e + 36), &sin->sin_addr, 4);
        wr32(e + 24, e + 32);
        if (prev) wr32(prev + 28, e); else first = e;
        prev = e;
    }
    freeaddrinfo(res);
    wr32(ARG(3), first);
    return first ? 0 : 11001;
}
SHIM(ws2_32_freeaddrinfo, 1) { for (uint32_t e = ARG(0); e; ) { uint32_t n = rd32(e + 28); gfree(e); e = n; } return 0; }

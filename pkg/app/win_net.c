// The browser's half of the network for page processes that have none (win_page_net.c is the page's half).
//
// A page process sits in a container that Windows lets connect nowhere. It makes a loopback connection inside
// itself and names one end of it here, with the host it wants. The browser takes that end, looks up the name,
// judges every address right before connecting to it, and copies bytes (win_relay.c). The real connection never
// reaches the page: a socket that was made outside can be disconnected and connected elsewhere.
//
// Everything a page sends is hostile. A request it could not have made by mistake ends its channel for good.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <stdlib.h>
#include <string.h>

#define BN_MAGIC 0x314E4542u
#define BN_MAX_ALLOW 64

typedef struct br_relay br_relay;
typedef int (*br_rule)(void *ctx, unsigned owner, const char *name, int port, const struct sockaddr *to);
extern br_relay *br_start(void);
extern int br_open(br_relay *r, unsigned owner, SOCKET pair, const char *name, int port, br_rule rule, void *ctx);
extern int br_link(br_relay *r, unsigned owner, SOCKET pair, int port);
extern void br_end(br_relay *r, unsigned owner, int only_local);
extern int br_owned(br_relay *r, unsigned owner);
extern int br_count(br_relay *r);

typedef struct bn_request {
    unsigned char op;
    unsigned char namelen;
    unsigned short port;
    ULONGLONG handle;
} bn_request;

// where: what the name led to first, 1 this PC, 2 another device, 0 not used yet.
// kind: 0 a proxy or a further address the client allowed, 1 offered, 2 the page's own. Of the offered ones the
// page gets the first it uses, in place of its own; the rest are gone then.
typedef struct bn_allow { char host[256]; int port; int where; int kind; } bn_allow;
typedef struct bn_page bn_page;
struct bn_page {
    unsigned owner; // in the relay; never used twice, unlike a process id
    DWORD pid;
    HANDLE process;
    HANDLE pipe;
    SRWLOCK lock; // for the allowed addresses
    bn_allow allows[BN_MAX_ALLOW];
    int nallow;
    int link_used;
    int link_port;
    bn_page *next;
};

static SRWLOCK g_pages_lock = SRWLOCK_INIT;
static bn_page *g_pages = NULL;
static unsigned g_owners = 0;
static SRWLOCK g_extra_lock = SRWLOCK_INIT;
static unsigned short g_extra[64];
static int g_extra_count = 0;
static volatile LONG g_live_pages = 0;
static br_relay *g_relay = NULL;
static INIT_ONCE g_relay_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK relay_start(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    WSADATA data;
    (void)once; (void)param; (void)ctx;
    if (WSAStartup(MAKEWORD(2, 2), &data) == 0)
        g_relay = br_start();
    return TRUE;
}

#ifdef BLOOD_NET_TEST
int (*bn_test_local)(const struct sockaddr *a) = NULL;
int bn_test_no_table = 0;
long bn_test_live(void)
{
    return InterlockedCompareExchange(&g_live_pages, 0, 0) + br_count(g_relay);
}
#endif

static unsigned int rd32(const unsigned char *p)
{
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
           ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

static unsigned short rd16(const unsigned char *p)
{
    return (unsigned short)((unsigned int)p[0] | ((unsigned int)p[1] << 8));
}

static ULONGLONG rd64(const unsigned char *p)
{
    ULONGLONG v = 0;
    int i;
    for (i = 7; i >= 0; --i)
        v = (v << 8) | p[i];
    return v;
}

int bn_name_ok(const unsigned char *name, size_t n)
{
    size_t i;
    if (!name || n < 1 || n > 253)
        return 0;
    for (i = 0; i < n; ++i) {
        unsigned char c = name[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '.' || c == '-' ||
            c == '_' || c == ':' || c == ',')
            continue;
        return 0;
    }
    return 1;
}

int bn_parse(const unsigned char *head16, bn_request *out)
{
    unsigned int magic;
    unsigned char op, nl;
    unsigned short port;
    ULONGLONG h;
    if (!head16 || !out)
        return 0;
    magic = rd32(head16);
    op = head16[4];
    nl = head16[5];
    port = rd16(head16 + 6);
    h = rd64(head16 + 8);
    if (magic != BN_MAGIC)
        return 0;
    if (op == 1) {
        if (nl < 1 || nl > 253 || port == 0)
            return 0;
    } else if (op == 2) {
        if (nl != 0 || port != 0)
            return 0;
    } else {
        return 0;
    }
    out->op = op;
    out->namelen = nl;
    out->port = port;
    out->handle = h;
    return 1;
}

static unsigned int v4(const unsigned char *b)
{
    return ((unsigned int)b[0] << 24) | ((unsigned int)b[1] << 16) |
           ((unsigned int)b[2] << 8) | (unsigned int)b[3];
}

static int v4_local(unsigned int a)
{
    unsigned int hi = a >> 24;
    unsigned int b1 = (a >> 16) & 255;
    unsigned int b2 = (a >> 8) & 255;
    unsigned int b3 = a & 255;
    if (hi == 0) return 1;
    if (hi == 10) return 1;
    if (hi == 100 && b1 >= 64 && b1 <= 127) return 1;
    if (hi == 127) return 1;
    if (hi == 169 && b1 == 254) return 1;
    if (hi == 172 && b1 >= 16 && b1 <= 31) return 1;
    if (hi == 192 && b1 == 0 && b2 == 0) return 1;
    if (hi == 192 && b1 == 0 && b2 == 2) return 1;
    if (hi == 192 && b1 == 88 && b2 == 99) return 1;
    if (hi == 192 && b1 == 168) return 1;
    if (hi == 198 && (b1 == 18 || b1 == 19)) return 1;
    if (hi == 198 && b1 == 51 && b2 == 100) return 1;
    if (hi == 203 && b1 == 0 && b2 == 113) return 1;
    if (hi >= 224) return 1;
    (void)b3;
    return 0;
}

static int v6_is_zero16(const unsigned char *a, int n)
{
    int i;
    for (i = 0; i < n; ++i)
        if (a[i] != 0) return 0;
    return 1;
}

int bn_is_local(const struct sockaddr *a)
{
    if (!a)
        return 1;
    if (a->sa_family == AF_INET) {
        const struct sockaddr_in *s = (const struct sockaddr_in *)a;
        unsigned char b[4];
        memcpy(b, &s->sin_addr, 4);
        return v4_local(v4(b));
    }
    if (a->sa_family == AF_INET6) {
        const struct sockaddr_in6 *s = (const struct sockaddr_in6 *)a;
        const unsigned char *b = (const unsigned char *)&s->sin6_addr;
        unsigned int first;
        if (v6_is_zero16(b, 10) && b[10] == 0xff && b[11] == 0xff)
            return v4_local(v4(b + 12));
        if (b[0] == 0x00 && b[1] == 0x64 && b[2] == 0xff && b[3] == 0x9b &&
            v6_is_zero16(b + 4, 8))
            return v4_local(v4(b + 12));
        if (b[0] == 0x20 && b[1] == 0x02) {
            unsigned char x[4];
            x[0] = b[2]; x[1] = b[3]; x[2] = b[4]; x[3] = b[5];
            return v4_local(v4(x));
        }
        first = ((unsigned int)b[0] << 8) | b[1];
        if ((first & 0xE000u) != 0x2000u)
            return 1;
        if (first == 0x2001 && (b[2] & 0xFE) == 0)
            return 1;
        if (first == 0x2001 && b[2] == 0x0d && b[3] == 0xb8)
            return 1;
        if (first == 0x3fff && (b[2] & 0xF0) == 0)
            return 1;
        return 0;
    }
    return 1;
}

// The IPv4 address that an IPv6 address stands for: mapped, NAT64 or 6to4. NULL when none.
static const unsigned char *inner_v4(const unsigned char *b)
{
    if (v6_is_zero16(b, 10) && b[10] == 0xff && b[11] == 0xff)
        return b + 12;
    if (b[0] == 0x00 && b[1] == 0x64 && b[2] == 0xff && b[3] == 0x9b && v6_is_zero16(b + 4, 8))
        return b + 12;
    return b[0] == 0x20 && b[1] == 0x02 ? b + 2 : NULL;
}

static int same_prefix(const unsigned char *a, const unsigned char *b, int bits)
{
    int n = bits / 8, rest = bits % 8;
    return memcmp(a, b, (size_t)n) == 0 && (rest == 0 || ((a[n] ^ b[n]) >> (8 - rest)) == 0);
}

// Whether a public address belongs to this PC or to a device on its own IPv6 network. Programs that listen on
// every interface answer there too. Windows is asked each time, because addresses come and go. 1 when it can't say.
int bn_is_own(const struct sockaddr *a)
{
    MIB_UNICASTIPADDRESS_TABLE *own = NULL;
    MIB_IPFORWARD_TABLE2 *routes = NULL;
    const unsigned char *four = NULL, *six = NULL;
    ULONG i;
    int found = 0;
    if (a->sa_family == AF_INET) {
        four = (const unsigned char *)&((const struct sockaddr_in *)a)->sin_addr;
    } else {
        six = (const unsigned char *)&((const struct sockaddr_in6 *)a)->sin6_addr;
        four = inner_v4(six);
    }
#ifdef BLOOD_NET_TEST
    if (bn_test_no_table)
        return 1;
#endif
    if (GetUnicastIpAddressTable(AF_UNSPEC, &own) != NO_ERROR)
        return 1;
    for (i = 0; i < own->NumEntries && !found; ++i) {
        const SOCKADDR_INET *x = &own->Table[i].Address;
        if (x->si_family == AF_INET)
            found = four && memcmp(four, &x->Ipv4.sin_addr, 4) == 0;
        else
            found = six && memcmp(six, &x->Ipv6.sin6_addr, 16) == 0;
    }
    FreeMibTable(own);
    if (found || !six)
        return found;
    if (GetIpForwardTable2(AF_INET6, &routes) != NO_ERROR)
        return 1;
    for (i = 0; i < routes->NumEntries && !found; ++i) {
        const MIB_IPFORWARD_ROW2 *r = &routes->Table[i];
        // Without a next hop the prefix is on the link itself. A shorter one is a VPN that takes everything.
        if (r->DestinationPrefix.PrefixLength >= 48 && r->DestinationPrefix.PrefixLength <= 128 &&
            v6_is_zero16((const unsigned char *)&r->NextHop.Ipv6.sin6_addr, 16))
            found = same_prefix(six, (const unsigned char *)&r->DestinationPrefix.Prefix.Ipv6.sin6_addr, r->DestinationPrefix.PrefixLength);
    }
    FreeMibTable(routes);
    return found;
}

// Whether a local address leads to this PC itself. 1 when Windows can't say.
static int is_this_pc(const struct sockaddr *a)
{
    MIB_UNICASTIPADDRESS_TABLE *own = NULL;
    const unsigned char *four = NULL, *six = NULL;
    ULONG i;
    int found = 0;
    if (a->sa_family == AF_INET) {
        four = (const unsigned char *)&((const struct sockaddr_in *)a)->sin_addr;
    } else {
        six = (const unsigned char *)&((const struct sockaddr_in6 *)a)->sin6_addr;
        four = inner_v4(six);
        if (v6_is_zero16(six, 15) && six[15] <= 1)
            return 1;
    }
    if (four && (four[0] == 127 || four[0] == 0))
        return 1;
    if (GetUnicastIpAddressTable(AF_UNSPEC, &own) != NO_ERROR)
        return 1;
    for (i = 0; i < own->NumEntries && !found; ++i) {
        const SOCKADDR_INET *x = &own->Table[i].Address;
        if (x->si_family == AF_INET)
            found = four && memcmp(four, &x->Ipv4.sin_addr, 4) == 0;
        else
            found = six && memcmp(six, &x->Ipv6.sin6_addr, 16) == 0;
    }
    FreeMibTable(own);
    return found;
}

static int is_local_eff(const struct sockaddr *a)
{
#ifdef BLOOD_NET_TEST
    if (bn_test_local) {
        int r = bn_test_local(a);
        if (r == 0 || r == 1)
            return r;
    }
#endif
    return bn_is_local(a) || bn_is_own(a);
}

static int host_norm_len(const char *s, size_t n)
{
    if (n > 1 && s[n - 1] == '.')
        --n;
    return (int)n;
}

static int ci_equal(const char *a, size_t an, const char *b, size_t bn)
{
    size_t i;
    if (an != bn)
        return 0;
    for (i = 0; i < an; ++i) {
        unsigned char x = (unsigned char)a[i], y = (unsigned char)b[i];
        if (x >= 'A' && x <= 'Z') x = (unsigned char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (unsigned char)(y + 32);
        if (x != y)
            return 0;
    }
    return 1;
}

static int is_loopback_name(const char *s, size_t n)
{
    int l = host_norm_len(s, n);
    if (l <= 0) return 0;
    if (l == 9 && ci_equal(s, 9, "localhost", 9)) return 1;
    if (l > 10 && ci_equal(s + l - 10, 10, ".localhost", 10)) return 1;
    if (l == 9 && ci_equal(s, 9, "127.0.0.1", 9)) return 1;
    if (l == 3 && ci_equal(s, 3, "::1", 3)) return 1;
    return 0;
}

static int host_same(const char *a, size_t an, const char *b, size_t bn)
{
    int al, bl;
    if (is_loopback_name(a, an) && is_loopback_name(b, bn))
        return 1;
    al = host_norm_len(a, an);
    bl = host_norm_len(b, bn);
    return ci_equal(a, (size_t)al, b, (size_t)bl);
}

int blood_windows_net_ports(const unsigned short *ports, size_t count)
{
    int i, n = ports && count < 64 ? (int)count : ports ? 64 : 0;
    AcquireSRWLockExclusive(&g_extra_lock);
    g_extra_count = n;
    for (i = 0; i < n; ++i)
        g_extra[i] = ports[i];
    ReleaseSRWLockExclusive(&g_extra_lock);
    return 0;
}

static int extra_port(int port)
{
    int i, ok = 0;
    AcquireSRWLockShared(&g_extra_lock);
    for (i = 0; i < g_extra_count; ++i) {
        if ((int)g_extra[i] == port) {
            ok = 1;
            break;
        }
    }
    ReleaseSRWLockShared(&g_extra_lock);
    return ok;
}

static int addr_loopback(const struct sockaddr *a)
{
    if (a->sa_family == AF_INET) {
        const struct sockaddr_in *s = (const struct sockaddr_in *)a;
        return s->sin_addr.s_addr == htonl(INADDR_LOOPBACK);
    }
    if (a->sa_family == AF_INET6) {
        const struct sockaddr_in6 *s = (const struct sockaddr_in6 *)a;
        const unsigned char *b = (const unsigned char *)&s->sin6_addr;
        return v6_is_zero16(b, 15) && b[15] == 1;
    }
    return 0;
}

// Called by the relay right before every connect: 1 for a public address, 2 for a local one the page may
// use, 3 for one that it gets with this connection in place of the one it had, 0 for no. A name that leads to a
// local address counts only when the client opened that very name.
// Whoever answers for a name on the network could change the answer later: a name that led to another device may
// not lead to this PC afterwards, nor the other way round.
static int page_rule(void *ctx, unsigned owner, const char *name, int port, const struct sockaddr *to)
{
    bn_page *p = (bn_page *)ctx;
    size_t n = strlen(name);
    int i, where, ok = 0;
    (void)owner;
    if (!is_local_eff(to))
        return 1;
    if (addr_loopback(to) && extra_port(port) && is_loopback_name(name, n))
        return 2;
    where = is_this_pc(to) ? 1 : 2;
    AcquireSRWLockExclusive(&p->lock);
    for (i = 0; i < p->nallow; ++i) {
        bn_allow *a = &p->allows[i];
        if (a->port != port || !host_same(name, n, a->host, strlen(a->host)))
            continue;
        if (!a->where)
            a->where = where;
        ok = a->where == where;
        break;
    }
    if (ok && p->allows[i].kind == 1) {
        bn_allow own = p->allows[i];
        int k, kept = 0;
        for (k = 0; k < p->nallow; ++k)
            if (!p->allows[k].kind)
                p->allows[kept++] = p->allows[k];
        own.kind = 2;
        p->allows[kept++] = own;
        p->nallow = kept;
        ok = 3;
    }
    ReleaseSRWLockExclusive(&p->lock);
    return ok == 3 ? 3 : ok ? 2 : 0;
}

static bn_page *page_find_locked(DWORD pid)
{
    bn_page *p = g_pages;
    while (p) {
        if (p->pid == pid)
            return p;
        p = p->next;
    }
    return NULL;
}

static int read_all_handle(HANDLE h, void *buf, DWORD n)
{
    unsigned char *p = (unsigned char *)buf;
    while (n) {
        DWORD r = 0;
        if (!ReadFile(h, p, n, &r, NULL) || r == 0)
            return 0;
        p += r;
        n -= r;
    }
    return 1;
}

// Takes the page's end of a connection out of the page. INVALID_SOCKET when it isn't a loopback TCP socket.
static SOCKET take_pair(HANDLE process, ULONGLONG value)
{
    HANDLE dup = NULL;
    SOCKET s;
    int type = 0, tl = (int)sizeof(type);
    struct sockaddr_in own, peer;
    int ol = (int)sizeof(own), pl = (int)sizeof(peer);
    // Real handle values are small; the large ones mean "this process" and the like.
    if (value == 0 || value > 0x7FFFFFFFULL)
        return INVALID_SOCKET;
    if (!DuplicateHandle(process, (HANDLE)(ULONG_PTR)value, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_CLOSE_SOURCE | DUPLICATE_SAME_ACCESS))
        return INVALID_SOCKET;
    s = (SOCKET)(ULONG_PTR)dup;
    memset(&own, 0, sizeof(own));
    memset(&peer, 0, sizeof(peer));
    if (GetFileType(dup) != FILE_TYPE_PIPE || getsockopt(s, SOL_SOCKET, SO_TYPE, (char *)&type, &tl) != 0) {
        CloseHandle(dup);
        return INVALID_SOCKET;
    }
    if (type != SOCK_STREAM || getsockname(s, (struct sockaddr *)&own, &ol) != 0 || getpeername(s, (struct sockaddr *)&peer, &pl) != 0 ||
        own.sin_family != AF_INET || peer.sin_family != AF_INET ||
        own.sin_addr.s_addr != htonl(INADDR_LOOPBACK) || peer.sin_addr.s_addr != htonl(INADDR_LOOPBACK)) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

static void page_close(bn_page *pg)
{
    bn_page **pp;
    int i;
    AcquireSRWLockExclusive(&g_pages_lock);
    for (pp = &g_pages; *pp && *pp != pg; pp = &(*pp)->next) {}
    if (*pp == pg)
        *pp = pg->next;
    ReleaseSRWLockExclusive(&g_pages_lock);
    br_end(g_relay, pg->owner, 0);
    CloseHandle(pg->pipe);
    CloseHandle(pg->process);
    for (i = 0; i < 1000 && br_owned(g_relay, pg->owner) != 0; ++i)
        Sleep(5);
    // The rule may still be called for a connection that is left, so then the memory stays.
    if (br_owned(g_relay, pg->owner) == 0)
        HeapFree(GetProcessHeap(), 0, pg);
    InterlockedDecrement(&g_live_pages);
}

static DWORD WINAPI reader_proc(LPVOID param)
{
    bn_page *pg = (bn_page *)param;
    for (;;) {
        unsigned char head[16];
        unsigned char name[254];
        bn_request req;
        SOCKET s;
        if (!read_all_handle(pg->pipe, head, 16) || !bn_parse(head, &req))
            break;
        if (req.op == 1 && (!read_all_handle(pg->pipe, name, req.namelen) || !bn_name_ok(name, req.namelen)))
            break;
        if (req.op == 2 && pg->link_used++)
            break;
        s = take_pair(pg->process, req.handle);
        if (s == INVALID_SOCKET)
            continue;
        // The relay owns the socket from here, also when it refuses.
        if (req.op == 1) {
            name[req.namelen] = 0;
            br_open(g_relay, pg->owner, s, (const char *)name, req.port, page_rule, pg);
        } else {
            br_link(g_relay, pg->owner, s, pg->link_port);
        }
    }
    page_close(pg);
    return 0;
}

// Serves the page `process`. Takes `request_read`, also when it fails.
int blood_windows_net_serve(HANDLE process, DWORD pid, HANDLE request_read, unsigned short link_port)
{
    bn_page *pg = NULL;
    HANDLE thread;
    InitOnceExecuteOnce(&g_relay_once, relay_start, NULL, NULL);
    if (g_relay && process && request_read)
        pg = (bn_page *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(bn_page));
    if (!pg || !DuplicateHandle(GetCurrentProcess(), process, GetCurrentProcess(), &pg->process, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        if (pg)
            HeapFree(GetProcessHeap(), 0, pg);
        if (request_read)
            CloseHandle(request_read);
        return 0;
    }
    pg->pid = pid;
    pg->pipe = request_read;
    pg->link_port = link_port;
    InitializeSRWLock(&pg->lock);
    AcquireSRWLockExclusive(&g_pages_lock);
    pg->owner = ++g_owners;
    pg->next = g_pages;
    g_pages = pg;
    ReleaseSRWLockExclusive(&g_pages_lock);
    InterlockedIncrement(&g_live_pages);
    thread = CreateThread(NULL, 64 * 1024, reader_proc, pg, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!thread) {
        page_close(pg);
        return 0;
    }
    CloseHandle(thread);
    return 1;
}

static int net_add(int pid, const unsigned char *host, size_t len, int port, int kind)
{
    bn_page *pg;
    int i, n;
    if (!host || len < 1 || len > 255 || port <= 0 || port > 65535)
        return 0;
    n = (int)len;
    if (n > 1 && host[n - 1] == '.')
        --n;
    if (n < 1)
        return 0;
    AcquireSRWLockExclusive(&g_pages_lock);
    pg = page_find_locked((DWORD)pid);
    if (!pg) {
        ReleaseSRWLockExclusive(&g_pages_lock);
        return 0;
    }
    AcquireSRWLockExclusive(&pg->lock);
    for (i = 0; i < pg->nallow; ++i) {
        if (pg->allows[i].port == port &&
            host_same((const char *)host, (size_t)n,
                      pg->allows[i].host, strlen(pg->allows[i].host))) {
            if (kind == 2)
                pg->allows[i].kind = 2;
            ReleaseSRWLockExclusive(&pg->lock);
            ReleaseSRWLockExclusive(&g_pages_lock);
            return 1;
        }
    }
    if (pg->nallow >= BN_MAX_ALLOW) {
        ReleaseSRWLockExclusive(&pg->lock);
        ReleaseSRWLockExclusive(&g_pages_lock);
        return 0;
    }
    {
        int k;
        for (k = 0; k < n; ++k) {
            unsigned char ch = host[k];
            if (ch >= 'A' && ch <= 'Z') ch = (unsigned char)(ch + 32);
            pg->allows[pg->nallow].host[k] = (char)ch;
        }
        pg->allows[pg->nallow].host[n] = 0;
        pg->allows[pg->nallow].port = port;
        pg->allows[pg->nallow].where = 0;
        pg->allows[pg->nallow].kind = kind;
        pg->nallow++;
    }
    ReleaseSRWLockExclusive(&pg->lock);
    ReleaseSRWLockExclusive(&g_pages_lock);
    return 1;
}

// A proxy, or an address that the client allowed besides the page's own.
int blood_windows_net_allow(int pid, const unsigned char *host, size_t len, int port)
{
    return net_add(pid, host, len, port, 0);
}

// A local address the client opened. own 1: the page is going there now. 0: it may be where the client goes in
// the history; only the page knows, so it gets one of those offered. Its connections to local addresses end, so
// that it has to ask again.
int blood_windows_net_offer(int pid, const unsigned char *host, size_t len, int port, int own)
{
    int ok = net_add(pid, host, len, port, own ? 2 : 1);
    if (ok && !own) {
        bn_page *pg;
        AcquireSRWLockExclusive(&g_pages_lock);
        pg = page_find_locked((DWORD)pid);
        if (pg)
            br_end(g_relay, pg->owner, 1);
        ReleaseSRWLockExclusive(&g_pages_lock);
    }
    return ok;
}

// Forgets what was allowed besides the page's own address and the offered ones, and ends the page's connections
// to local addresses.
int blood_windows_net_trim(int pid)
{
    bn_page *pg;
    int i, kept = 0;
    AcquireSRWLockExclusive(&g_pages_lock);
    pg = page_find_locked((DWORD)pid);
    if (pg) {
        AcquireSRWLockExclusive(&pg->lock);
        for (i = 0; i < pg->nallow; ++i)
            if (pg->allows[i].kind)
                pg->allows[kept++] = pg->allows[i];
        pg->nallow = kept;
        ReleaseSRWLockExclusive(&pg->lock);
        br_end(g_relay, pg->owner, 1);
    }
    ReleaseSRWLockExclusive(&g_pages_lock);
    return pg != NULL;
}

// Forgets the local addresses of a page and ends its connections to them. The relay asks the rule and ends
// connections in one thread, so after the list is cleared nothing local gets past this.
int blood_windows_net_drop(int pid)
{
    bn_page *pg;
    AcquireSRWLockExclusive(&g_pages_lock);
    pg = page_find_locked((DWORD)pid);
    if (pg) {
        AcquireSRWLockExclusive(&pg->lock);
        pg->nallow = 0;
        ReleaseSRWLockExclusive(&pg->lock);
        br_end(g_relay, pg->owner, 1);
    }
    ReleaseSRWLockExclusive(&g_pages_lock);
    return pg != NULL;
}

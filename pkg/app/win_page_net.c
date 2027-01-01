// A page process without a network: a listener inside it takes the connections of its network thread and
// passes each one to the browser, which connects for it (win_net.c). The page's own socket never leaves it.
//
// A connection begins with the secret, one byte of name length, the port (big endian) and the name. No
// name and port 0 mean the page's link to the browser. Then the browser's answer follows.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#define FD_SETSIZE 130
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdlib.h>
#include <string.h>

#define PN_SECRET 16
#define PN_HEAD (PN_SECRET + 3)
#define PN_WAITING 128 // connections that have not said yet where they go
#define PN_WAIT_MS 5000

extern BOOLEAN NTAPI SystemFunction036(PVOID buffer, ULONG length); // RtlGenRandom

typedef struct {
    SOCKET s;
    ULONGLONG since;
    int got;
    unsigned char b[PN_HEAD + 255];
} pn_conn;

static HANDLE pn_pipe;
static SOCKET pn_listener = INVALID_SOCKET;
static unsigned char pn_secret[PN_SECRET];
static pn_conn pn_all[PN_WAITING];
static int pn_count;

// Sends the browser a handle of the connection that Winsock here knows nothing about, because the browser
// takes it away from this process.
static void pn_pass(pn_conn *c)
{
    unsigned char m[16 + 255];
    unsigned int magic = 0x314E4542, n = c->b[PN_SECRET];
    unsigned short port = (unsigned short)(c->b[PN_SECRET + 1] << 8 | c->b[PN_SECRET + 2]);
    HANDLE plain = NULL;
    unsigned long long value;
    DWORD sent = 0;
    BOOL ok = DuplicateHandle(GetCurrentProcess(), (HANDLE)c->s, GetCurrentProcess(), &plain, 0, FALSE, DUPLICATE_SAME_ACCESS);
    closesocket(c->s);
    if (!ok)
        return;
    value = (unsigned long long)(ULONG_PTR)plain;
    memcpy(m, &magic, 4);
    m[4] = n ? 1 : 2;
    m[5] = (unsigned char)n;
    memcpy(m + 6, &port, 2);
    memcpy(m + 8, &value, 8);
    memcpy(m + 16, c->b + PN_HEAD, n);
    // One write is one request. A pipe that takes nothing more means the browser gave up on this page.
    if (!WriteFile(pn_pipe, m, 16 + n, &sent, NULL) || sent != 16 + n)
        CloseHandle(plain);
}

// 1: passed on or refused, 0: more bytes are needed.
static int pn_read(pn_conn *c)
{
    for (;;) {
        int want = c->got < PN_HEAD ? PN_HEAD : PN_HEAD + c->b[PN_SECRET];
        int n;
        if (c->got == want)
            break;
        n = recv(c->s, (char *)c->b + c->got, want - c->got, 0);
        if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK)
            return 0;
        if (n <= 0) {
            closesocket(c->s);
            return 1;
        }
        c->got += n;
        // Another program on this PC can reach the listener too, but doesn't know the secret.
        if (c->got >= PN_SECRET && memcmp(c->b, pn_secret, PN_SECRET) != 0) {
            closesocket(c->s);
            return 1;
        }
    }
    pn_pass(c);
    return 1;
}

static DWORD WINAPI pn_loop(LPVOID unused)
{
    (void)unused;
    for (;;) {
        fd_set in;
        struct timeval wait = { 1, 0 };
        ULONGLONG now;
        int i;
        FD_ZERO(&in);
        if (pn_count < PN_WAITING)
            FD_SET(pn_listener, &in);
        for (i = 0; i < pn_count; i++)
            FD_SET(pn_all[i].s, &in);
        if (select(0, &in, NULL, NULL, pn_count ? &wait : NULL) == SOCKET_ERROR)
            return 1;
        now = GetTickCount64();
        for (i = pn_count - 1; i >= 0; i--) {
            int done = FD_ISSET(pn_all[i].s, &in) && pn_read(&pn_all[i]);
            if (!done && now - pn_all[i].since > PN_WAIT_MS) {
                closesocket(pn_all[i].s);
                done = 1;
            }
            if (done && i != --pn_count)
                pn_all[i] = pn_all[pn_count];
        }
        if (FD_ISSET(pn_listener, &in) && pn_count < PN_WAITING) {
            SOCKET s = accept(pn_listener, NULL, NULL);
            u_long on = 1;
            int yes = 1;
            if (s == INVALID_SOCKET)
                continue;
            ioctlsocket(s, FIONBIO, &on);
            setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&yes, sizeof(yes));
            pn_all[pn_count].s = s;
            pn_all[pn_count].since = now;
            pn_all[pn_count].got = 0;
            pn_count++;
        }
    }
}

static int pn_start(void)
{
    WCHAR text[32];
    DWORD n = GetEnvironmentVariableW(L"BLOOD_PAGE_NET", text, 32);
    struct sockaddr_in a;
    int len = sizeof(a), yes = 1;
    WSADATA data;
    HANDLE thread;
    if (!n)
        return 0;
    if (n >= 32)
        return -1;
    SetEnvironmentVariableW(L"BLOOD_PAGE_NET", NULL);
    pn_pipe = (HANDLE)(ULONG_PTR)_wcstoui64(text, NULL, 10);
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0 || !SystemFunction036(pn_secret, PN_SECRET))
        return -1;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    pn_listener = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (pn_listener == INVALID_SOCKET)
        return -1;
    setsockopt(pn_listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&yes, sizeof(yes));
    if (bind(pn_listener, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(pn_listener, SOMAXCONN) != 0 ||
        getsockname(pn_listener, (struct sockaddr *)&a, &len) != 0)
        return -1;
    thread = CreateThread(NULL, 64 * 1024, pn_loop, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!thread)
        return -1;
    CloseHandle(thread);
    return ntohs(a.sin_port);
}

// The listener's port, started at the first call. 0: this process has a network of its own. -1: failed,
// and the page must not go on.
int blood_windows_net_page(unsigned char *secret, size_t size)
{
    static SRWLOCK lock = SRWLOCK_INIT;
    static int port = -2;
    int p;
    AcquireSRWLockExclusive(&lock);
    if (port == -2)
        port = pn_start();
    p = port;
    ReleaseSRWLockExclusive(&lock);
    if (p > 0) {
        if (size < PN_SECRET)
            return -1;
        memcpy(secret, pn_secret, PN_SECRET);
    }
    return p;
}

#define _WIN32_WINNT 0x0602
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <string.h>

#ifndef WSA_FLAG_NO_HANDLE_INHERIT
#define WSA_FLAG_NO_HANDLE_INHERIT 0x80
#endif
#ifndef SO_EXCLUSIVEADDRUSE
#define SO_EXCLUSIVEADDRUSE ((int)0xFFFFFFFB)
#endif

#define PIPE_FOPEN 0x01
#define PIPE_BUFSIZE 65536

typedef struct PipeState {
    SOCKET prog;
    SOCKET inner;
    HANDLE hIn;
    HANDLE hOut;
    HANDLE tIn;
    HANDLE tOut;
} PipeState;

static PipeState g_pipe;
static int g_active;

static int parse_pipe_handles(HANDLE *hIn, HANDLE *hOut)
{
    STARTUPINFOW si;
    DWORD cb;
    const BYTE *base;
    const BYTE *flags;
    const BYTE *handles;
    int count;
    size_t need;
    HANDLE h[2];
    static const int idx[2] = { 3, 4 };
    int j;

    ZeroMemory(&si, sizeof(si));
    si.cb = (DWORD)sizeof(si);
    GetStartupInfoW(&si);

    if (si.lpReserved2 == NULL) return 0;
    cb = si.cbReserved2;
    if (cb < sizeof(int)) return 0;

    base = (const BYTE *)si.lpReserved2;
    memcpy(&count, base, sizeof(count));
    if (count < 5) return 0;

    need = sizeof(int) + (size_t)count + (size_t)count * sizeof(HANDLE);
    if ((size_t)cb < need) return 0;

    flags = base + sizeof(int);
    handles = flags + (size_t)count;

    for (j = 0; j < 2; ++j) {
        int i = idx[j];
        if ((flags[i] & PIPE_FOPEN) == 0) return 0;
        memcpy(&h[j], handles + (size_t)i * sizeof(HANDLE), sizeof(HANDLE));
        if (h[j] == NULL || h[j] == INVALID_HANDLE_VALUE ||
            h[j] == (HANDLE)(LONG_PTR)(-2)) {
            return 0;
        }
        if (GetFileType(h[j]) != FILE_TYPE_PIPE) return 0;
    }

    for (j = 0; j < 2; ++j) {
        if (!SetHandleInformation(h[j], HANDLE_FLAG_INHERIT, 0)) return 0;
    }

    *hIn = h[0];
    *hOut = h[1];
    return 1;
}

static BOOL send_all(SOCKET s, const char *buf, int len)
{
    while (len > 0) {
        int n = send(s, buf, len, 0);
        if (n <= 0) {
            if (n < 0 && WSAGetLastError() == WSAEINTR) continue;
            return FALSE;
        }
        buf += n;
        len -= n;
    }
    return TRUE;
}

static BOOL write_all(HANDLE h, const char *buf, DWORD len)
{
    while (len > 0) {
        DWORD written = 0;
        if (!WriteFile(h, buf, len, &written, NULL) || written == 0) {
            return FALSE;
        }
        buf += (size_t)written;
        len -= written;
    }
    return TRUE;
}

static DWORD WINAPI pipe_to_sock(LPVOID ctx)
{
    char buf[PIPE_BUFSIZE];
    (void)ctx;

    for (;;) {
        DWORD got = 0;
        if (!ReadFile(g_pipe.hIn, buf, (DWORD)sizeof(buf), &got, NULL) ||
            got == 0) {
            break;
        }
        if (!send_all(g_pipe.inner, buf, (int)got)) break;
    }

    /* The program sees EOF when the command pipe ends. */
    shutdown(g_pipe.inner, SD_SEND);
    return 0;
}

static DWORD WINAPI sock_to_pipe(LPVOID ctx)
{
    char buf[PIPE_BUFSIZE];
    (void)ctx;

    for (;;) {
        int n = recv(g_pipe.inner, buf, (int)sizeof(buf), 0);
        if (n <= 0) {
            if (n < 0 && WSAGetLastError() == WSAEINTR) continue;
            break;
        }
        if (!write_all(g_pipe.hOut, buf, (DWORD)n)) {
            /* Broken reply pipe: signal EOF to the program. */
            shutdown(g_pipe.inner, SD_BOTH);
            break;
        }
    }
    return 0;
}

static SOCKET g_listener = INVALID_SOCKET;
static HANDLE g_in;
static HANDLE g_out;

static SOCKET new_socket(void)
{
    /* Overlapped, also for the accepted socket: otherwise send waits for the recv of the other thread. */
    return WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0,
                      WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
}

/* Takes descriptors 3 and 4 and returns a loopback port for the program to connect to, or -1.
   The program connects itself because its library numbers its own sockets. */
int blood_windows_pipe_listen(void)
{
    WSADATA wsa;
    struct sockaddr_in addr;
    int len = (int)sizeof(addr);
    BOOL excl = TRUE;

    if (g_active || g_listener != INVALID_SOCKET) return -1;
    if (!parse_pipe_handles(&g_in, &g_out)) return -1;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return -1;

    ZeroMemory(&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    g_listener = new_socket();
    if (g_listener != INVALID_SOCKET &&
        setsockopt(g_listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                   (const char *)&excl, (int)sizeof(excl)) == 0 &&
        bind(g_listener, (struct sockaddr *)&addr, (int)sizeof(addr)) == 0 &&
        listen(g_listener, SOMAXCONN) == 0 &&
        getsockname(g_listener, (struct sockaddr *)&addr, &len) == 0) {
        return (int)ntohs(addr.sin_port);
    }
    if (g_listener != INVALID_SOCKET) closesocket(g_listener);
    g_listener = INVALID_SOCKET;
    WSACleanup();
    return -1;
}

/* Bridges the pipes to the connection that comes from `port`, and to no other. 0, or -1. */
int blood_windows_pipe_accept(int port)
{
    SOCKET accepted = INVALID_SOCKET;
    int one = 1;
    int i;

    if (g_active || g_listener == INVALID_SOCKET) return -1;
    for (i = 0; i < 16 && accepted == INVALID_SOCKET; ++i) {
        struct sockaddr_in peer;
        int len = (int)sizeof(peer);
        SOCKET a = accept(g_listener, NULL, NULL);

        if (a == INVALID_SOCKET) break;
        ZeroMemory(&peer, sizeof(peer));
        if (SetHandleInformation((HANDLE)a, HANDLE_FLAG_INHERIT, 0) &&
            getpeername(a, (struct sockaddr *)&peer, &len) == 0 &&
            peer.sin_family == AF_INET &&
            peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK) &&
            (int)ntohs(peer.sin_port) == port) {
            accepted = a;
        } else {
            closesocket(a);
        }
    }
    closesocket(g_listener);
    g_listener = INVALID_SOCKET;
    if (accepted == INVALID_SOCKET) goto fail;
    if (setsockopt(accepted, IPPROTO_TCP, TCP_NODELAY,
                   (const char *)&one, (int)sizeof(one)) == SOCKET_ERROR) goto fail;

    g_pipe.prog = INVALID_SOCKET;
    g_pipe.inner = accepted;
    g_pipe.hIn = g_in;
    g_pipe.hOut = g_out;
    g_pipe.tIn = CreateThread(NULL, 0, pipe_to_sock, NULL, CREATE_SUSPENDED, NULL);
    if (g_pipe.tIn == NULL) goto fail;
    g_pipe.tOut = CreateThread(NULL, 0, sock_to_pipe, NULL, 0, NULL);
    if (g_pipe.tOut == NULL || ResumeThread(g_pipe.tIn) == (DWORD)-1) {
        /* The process ends after this failure, so a thread that already runs needs no unwinding. */
        return -1;
    }
    g_active = 1;
    return 0;

fail:
    if (accepted != INVALID_SOCKET) closesocket(accepted);
    ZeroMemory(&g_pipe, sizeof(g_pipe));
    WSACleanup();
    return -1;
}

/* `sv` is the program's own socket (the Winsock value), or -1 when it has already closed it. */
void blood_windows_pipe_stop(long long sv)
{
    SOCKET s = (SOCKET)(UINT_PTR)sv;
    HANDLE t1;
    HANDLE t2;
    ULONGLONG deadline;
    int done1;
    int done2;

    if (!g_active) {
        if (s != INVALID_SOCKET) shutdown(s, SD_SEND);
        return;
    }

    /* The program has already closed its end, so that handle value must not be used again. */
    if (s == INVALID_SOCKET) g_pipe.prog = INVALID_SOCKET;
    if (s != INVALID_SOCKET) shutdown(s, SD_SEND);

    t1 = g_pipe.tIn;
    t2 = g_pipe.tOut;

    /* Let queued program replies drain into descriptor 4. */
    if (t2 != NULL) WaitForSingleObject(t2, 500);

    /* Closing the program end also unblocks a sender stuck on TCP. */
    if (g_pipe.prog != INVALID_SOCKET) closesocket(g_pipe.prog);
    if (s != INVALID_SOCKET && s != g_pipe.prog) closesocket(s);

    if (t1 != NULL) CancelSynchronousIo(t1);
    if (t2 != NULL) CancelSynchronousIo(t2);

    deadline = GetTickCount64() + 100;
    if (t1 != NULL) {
        ULONGLONG now = GetTickCount64();
        DWORD ms = now < deadline ? (DWORD)(deadline - now) : 0;
        WaitForSingleObject(t1, ms);
    }
    if (t2 != NULL) {
        ULONGLONG now = GetTickCount64();
        DWORD ms = now < deadline ? (DWORD)(deadline - now) : 0;
        WaitForSingleObject(t2, ms);
    }

    done1 = (t1 == NULL) || (WaitForSingleObject(t1, 0) == WAIT_OBJECT_0);
    done2 = (t2 == NULL) || (WaitForSingleObject(t2, 0) == WAIT_OBJECT_0);

    /* Close the inner end only once no bridge thread can still use it. */
    if (done1 && done2) {
        if (g_pipe.inner != INVALID_SOCKET) closesocket(g_pipe.inner);
        WSACleanup();
    }

    if (t1 != NULL) CloseHandle(t1);
    if (t2 != NULL) CloseHandle(t2);

    g_pipe.tIn = NULL;
    g_pipe.tOut = NULL;
    g_pipe.prog = INVALID_SOCKET;
    g_pipe.inner = INVALID_SOCKET;
    g_active = 0;
}

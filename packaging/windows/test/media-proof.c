/*
 * From a disposable directory with the x64 MSVC and Windows SDK environment,
 * set R to the checkout root and run the following in cmd.exe.
 *
 * set A=%R%\pkg\app
 * set T=%R%\packaging\windows\test
 * cl /nologo /W3 /O1 /MT /c "%A%\win_spawn.c" "%A%\win_files.c" "%A%\win_net.c" "%A%\win_page_net.c" "%A%\win_relay.c" "%T%\media-proof.c"
 * set OBJ=win_spawn.obj win_files.obj win_net.obj win_page_net.obj win_relay.obj media-proof.obj
 * set LIBS=advapi32.lib userenv.lib ws2_32.lib iphlpapi.lib runtimeobject.lib windowsapp.lib uuid.lib delayimp.lib
 * cl /nologo /W3 /O1 /MT "%T%\media-pdf.c" %OBJ% shlwapi.lib shcore.lib windowscodecs.lib %LIBS% /Fe:pdf.exe /link /delayload:shlwapi.dll /delayload:api-ms-win-shcore-stream-winrt-l1-1-0.dll
 * cl /nologo /W3 /O1 /MT "%T%\media-h264.c" %OBJ% mfplat.lib mfuuid.lib %LIBS% /Fe:h264.exe /link /delayload:mfplat.dll
 * cl /nologo /W3 /O1 /MT "%T%\media-avc.c" "%A%\win_video.c" %OBJ% mfuuid.lib %LIBS% /Fe:avc.exe
 * cl /nologo /W3 /O1 /MT /DMEDIA_AVC_PROBE_ONLY "%T%\media-avc.c" "%A%\win_video.c" %OBJ% mfuuid.lib %LIBS% /Fe:avc-probe.exe
 * avc-probe.exe blue.h264 --msys-dacl
 * avc.exe blue.h264
 * avc.exe blue.h264 --msys-dacl
 *
 * The probe regression requires token_open_error=5 and success at availability-only.
 * The two full runs separately test COM activation, decoding and release.
 * pdf.exe two.pdf
 * h264.exe blue.h264
 *
 * Use local fixtures inaccessible to the child (at most 4096 bytes each).
 * Expected: two pages with red left and blue centre respectively, or ten
 * 320x240 blue frames. A nonzero exit or missing result is a failed proof.
 * The module snapshots are for this child before input and after decoding,
 * so transient loads may be absent. Use WindowsApp COM imports, not ole32.
 */
// Standalone x64 test. Build with the five unmodified page sources. The
// parent reads opaque bytes only. No direct decoder mode, file or host grants.
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
extern int blood_windows_spawn_page(const unsigned char *, size_t, const unsigned char *, size_t, int);
extern void blood_windows_files_hook(void);
extern int blood_windows_net_page(unsigned char *, size_t);
extern BOOLEAN NTAPI SystemFunction036(PVOID, ULONG);
extern HRESULT decode(const BYTE *, DWORD, char *, size_t, const char **);
static HANDLE job;

HANDLE blood_windows_job_handle(void)
{
    return job;
}

static struct sockaddr_in local(int port)
{
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((u_short)port);
    return a;
}

static SOCKET listener(int *port)
{
    struct sockaddr_in a = local(0);
    int n = sizeof(a);
    SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
    if (bind(s, (struct sockaddr *)&a, n) || listen(s, 2) ||
        getsockname(s, (struct sockaddr *)&a, &n)) return INVALID_SOCKET;
    *port = ntohs(a.sin_port);
    return s;
}

static int transfer(SOCKET s, void *data, int n, int sending)
{
    char *p = data;
    while (n > 0) {
        int r = sending ? send(s, p, n, 0) : recv(s, p, n, 0);
        if (r <= 0) return 0;
        p += r;
        n -= r;
    }
    return 1;
}

// A timeout establishes only that this attempt did not connect in one second.
// Report it separately from an explicit Winsock access denial.
static int probe_result(int port)
{
    struct sockaddr_in a = local(port);
    SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
    u_long nonblocking = 1;
    fd_set w, x;
    struct timeval tv = {1, 0};
    if (s == INVALID_SOCKET || ioctlsocket(s, FIONBIO, &nonblocking)) return 0;
    int r = connect(s, (struct sockaddr *)&a, sizeof(a));
    int err = WSAGetLastError();
    FD_ZERO(&w); FD_SET(s, &w); x = w;
    int result = 0;
    if (r == SOCKET_ERROR && err == WSAEACCES) result = 1;
    if (r == SOCKET_ERROR && err == WSAEWOULDBLOCK) {
        int count = select(0, NULL, &w, &x, &tv);
        if (!count) result = 2;
        int len = sizeof(err);
        if (count > 0 && !FD_ISSET(s, &w) && FD_ISSET(s, &x) &&
            !getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &len) && err == WSAEACCES) result = 1;
    }
    closesocket(s);
    return result;
}

// Reproduce the missing logon SID independently of the shell. Change only this
// one-shot proof parent's default DACL, before it creates the real page token.
static int msys_dacl(void)
{
    HANDLE token;
    union { TOKEN_USER user; BYTE bytes[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]; } owner;
    BYTE admins[SECURITY_MAX_SID_SIZE], system[SECURITY_MAX_SID_SIZE];
    DWORD a = sizeof(admins), s = sizeof(system), n;
    DWORD storage[128];
    TOKEN_DEFAULT_DACL dacl = { (PACL)storage };
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_ADJUST_DEFAULT, &token)) return 0;
    int ok = GetTokenInformation(token, TokenUser, &owner, sizeof(owner), &n) &&
        CreateWellKnownSid(WinBuiltinAdministratorsSid, NULL, admins, &a) &&
        CreateWellKnownSid(WinLocalSystemSid, NULL, system, &s) &&
        InitializeAcl(dacl.DefaultDacl, sizeof(storage), ACL_REVISION) &&
        AddAccessAllowedAce(dacl.DefaultDacl, ACL_REVISION, GENERIC_ALL, owner.user.User.Sid) &&
        AddAccessAllowedAce(dacl.DefaultDacl, ACL_REVISION, GENERIC_ALL, admins) &&
        AddAccessAllowedAce(dacl.DefaultDacl, ACL_REVISION, GENERIC_ALL, system) &&
        SetTokenInformation(token, TokenDefaultDacl, &dacl, sizeof(dacl));
    CloseHandle(token);
    return ok;
}

static int sealed(void)
{
    HANDLE token = (HANDLE)(LONG_PTR)-4;
    DWORD app = 0, n;
    TOKEN_GROUPS caps;
    PROCESS_MITIGATION_SYSTEM_CALL_DISABLE_POLICY policy;
    int ok = GetTokenInformation(token, TokenIsAppContainer, &app, sizeof(app), &n) && app &&
        GetTokenInformation(token, TokenCapabilities, &caps, sizeof(caps), &n) && !caps.GroupCount &&
        GetProcessMitigationPolicy(GetCurrentProcess(), ProcessSystemCallDisablePolicy, &policy, sizeof(policy)) &&
        policy.DisallowWin32kSystemCalls;
    if (!ok) return 0;
    char file[MAX_PATH], port[16];
    if (!GetEnvironmentVariableA("TEST_FILE", file, sizeof(file)) ||
        !GetEnvironmentVariableA("TEST_PORT", port, sizeof(port))) return 0;
    HANDLE f = CreateFileA(file, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f != INVALID_HANDLE_VALUE) { CloseHandle(f); return 0; }
    if (GetLastError() != ERROR_ACCESS_DENIED) return 0;
    int a = probe_result(atoi(port)), b = probe_result(atoi(port));
    return a && b ? a + b - 1 : 0;
}

static int page(void)
{
    BYTE header[19] = {0}, bytes[4096];
    DWORD size;
    char cookie[33], report[512] = {0}, result[256] = {0};
    if (GetEnvironmentVariableA("TEST_COOKIE", cookie, sizeof(cookie)) != 32) return 2;
    blood_windows_files_hook();
    int port = blood_windows_net_page(header, 16);
    if (port <= 0) return 3;
    struct sockaddr_in a = local(port);
    SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(s, (struct sockaddr *)&a, sizeof(a)) ||
        !transfer(s, header, sizeof(header), 1) || !transfer(s, cookie, 32, 1)) return 4;
    // The old availability check would have stopped at this open.
    HANDLE token;
    DWORD open_error = ERROR_SUCCESS;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) CloseHandle(token);
    else open_error = GetLastError();
    BYTE ready = (BYTE)sealed();
    if (!transfer(s, &ready, 1, 1) || !transfer(s, &open_error, sizeof(open_error), 1) || !ready) return 5;
    if (!transfer(s, &size, sizeof(size), 0) || !size || size > sizeof(bytes) ||
        !transfer(s, bytes, size, 0)) return 6;
    const char *step = "init";
    HRESULT hr = decode(bytes, size, result, sizeof(result), &step);
    sprintf_s(report, sizeof(report), "%s step=%s hr=0x%08lx %s", SUCCEEDED(hr) ? "ok" : "failed", step, hr, result);
    if (!transfer(s, report, sizeof(report), 1) || !transfer(s, &ready, 1, 0)) return 7;
    return FAILED(hr);
}

// Sample this child only, while it waits at the input and output barriers.
static void modules(HANDLE child, const char *label)
{
    HMODULE dll[256];
    DWORD n;
    printf("%s:", label);
    if (!EnumProcessModules(child, dll, sizeof(dll), &n) || n > sizeof(dll)) {
        printf(" snapshot failed %lu\n", GetLastError());
        return;
    }
    for (DWORD i = 0; i < n / sizeof(HMODULE); i++) {
        char name[MAX_PATH];
        if (GetModuleBaseNameA(child, dll[i], name, MAX_PATH)) printf(" %s", name);
    }
    puts("");
}

int main(int argc, char **argv)
{
    WSADATA w;
    if (WSAStartup(MAKEWORD(2,2), &w)) return 1;
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    if (argc == 2 && !strcmp(argv[1], "page")) return page();
    int restricted_default = argc == 3 && !strcmp(argv[2], "--msys-dacl");
    if (argc != 2 && !restricted_default) return 2;
    setvbuf(stdout, NULL, _IONBF, 0);
    char file[MAX_PATH], args[MAX_PATH + 8], root[MAX_PATH], env[1024], cookie[33], check[32], report[512];
    BYTE bytes[4097], random[16], ready = 0;
    DWORD n = GetFullPathNameA(argv[1], MAX_PATH, file, NULL);
    FILE *f;
    if (!n || n >= MAX_PATH || fopen_s(&f, file, "rb")) return 3;
    DWORD size = (DWORD)fread(bytes, 1, sizeof(bytes), f);
    if (!size || size > 4096 || ferror(f)) return 4;
    fclose(f);
    int port, other;
    SOCKET l = listener(&port), probe = listener(&other);
    if (l == INVALID_SOCKET || probe == INVALID_SOCKET || !SystemFunction036(random, 16)) return 5;
    for (int i = 0; i < 16; i++) sprintf_s(cookie + i*2, 3, "%02x", random[i]);
    n = GetModuleFileNameA(NULL, args, MAX_PATH);
    if (!n || n >= MAX_PATH || !GetEnvironmentVariableA("SystemRoot", root, MAX_PATH)) return 6;
    memcpy(args+n+1, "page", 5);
    int len = sprintf_s(env, sizeof(env), "SystemRoot=%s%cTEST_FILE=%s%cTEST_PORT=%d%cTEST_COOKIE=%s%cBLOOD_BROWSER_LINK=%d:x",
        root, 0, file, 0, other, 0, cookie, 0, port) + 1;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    limits.ProcessMemoryLimit = 256 * 1024 * 1024;
    job = CreateJobObjectW(NULL, NULL);
    if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) return 7;
    if (restricted_default && !msys_dacl()) { puts("default DACL setup failed"); return 11; }
    int pid = blood_windows_spawn_page((BYTE *)args, n+6, (BYTE *)env, len, 1);
    if (!pid) { printf("spawn failed %lu\n", GetLastError()); return 8; }
    HANDLE child = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    if (!child) { printf("child query failed %lu\n", GetLastError()); return 9; }
    fd_set rd;
    FD_ZERO(&rd); FD_SET(l, &rd);
    struct timeval tv = {7, 0};
    DWORD code = 0, timeout = 25000;
    if (select(0, &rd, NULL, NULL, &tv) != 1) goto failure;
    SOCKET s = accept(l, NULL, NULL);
    if (setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof(timeout)) ||
        !transfer(s, check, 32, 0) || memcmp(check, cookie, 32) || !transfer(s, &ready, 1, 0) || ready < 1 || ready > 3) goto failure;
    DWORD open_error;
    if (!transfer(s, &open_error, sizeof(open_error), 0)) goto failure;
    printf("token_open_error=%lu pseudo_query=ok\n", open_error);
    if (restricted_default && open_error != ERROR_ACCESS_DENIED) goto failure;
    struct timeval immediate = {0, 0};
    FD_ZERO(&rd); FD_SET(probe, &rd);
    if (select(0, &rd, NULL, NULL, &immediate) != 0) goto failure;
    printf("sealed=1 AppContainer caps=0 win32k=off file=denied loopback_denials=%u timeouts_1s=%u bytes=%lu\n",
        3 - ready, ready - 1, size);
    modules(child, "before");
    if (!transfer(s, &size, sizeof(size), 1) || !transfer(s, bytes, size, 1) ||
        !transfer(s, report, sizeof(report), 0)) goto failure;
    modules(child, "after");
    printf("%.511s\n", report);
    if (transfer(s, &ready, 1, 1) && WaitForSingleObject(child, 3000) == WAIT_OBJECT_0 &&
        GetExitCodeProcess(child, &code)) return code == 0 ? 0 : 1;
failure:
    GetExitCodeProcess(child, &code);
    printf("incomplete handshake=%u exit=0x%08lx err=%d\n", ready, code, WSAGetLastError());
    return 10;
}

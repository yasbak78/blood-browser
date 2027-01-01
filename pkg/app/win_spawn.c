// Starts a page process that can't read the user's files, write anywhere or start programs.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <sddl.h>
#include <userenv.h>
#include <string.h>
#include <stdio.h>
#include <wchar.h>
#include <stdlib.h>
#pragma comment(lib,"advapi32.lib")

extern HANDLE blood_windows_job_handle(void);
extern int blood_windows_net_serve(HANDLE process, DWORD pid, HANDLE request_read, unsigned short link_port);
extern BOOLEAN NTAPI SystemFunction036(PVOID buffer, ULONG length); // RtlGenRandom
extern int blood_windows_files_serve(HANDLE process, DWORD pid, HANDLE request_read, HANDLE reply_write);
extern int blood_windows_grant_file(int pid, const unsigned char *path, size_t len, int tree);
extern void blood_windows_files_hook(void);

#define WS_MAX_INPUT ((size_t)1024 * 1024)
#define WS_CMD_CAP 32767

// The system's trusted certificates, read by the browser and lent to every page process:
// a confined process can't open the Windows certificate store itself.
// Layout: 8 bytes length, then the data. Pages get a read-only handle.
static HANDLE page_roots = NULL;
static ULONGLONG page_roots_at = 0;
// The system's font list and index, lent to every page process the same way.
static HANDLE page_fonts = NULL;
static ULONGLONG page_fonts_at = 0;

static int page_slot_due(HANDLE h, ULONGLONG at)
{
    return !h || GetTickCount64() - at > 600000;
}

static int page_slot_set(HANDLE *slot, ULONGLONG *at, const unsigned char *data, size_t size)
{
    HANDLE map, view_only = NULL;
    unsigned char *p;
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, FALSE };
    if (!data || !size || size > 64u * 1024 * 1024)
        return 0;
    // Memory without a name has no access list unless it is given one, and then a page could turn its
    // read-only handle into a writable one. This list lets everyone, the owner too, only read.
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;0x4;;;WD)(A;;0x4;;;OW)", SDDL_REVISION_1, &sa.lpSecurityDescriptor, NULL))
        return 0;
    map = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, (DWORD)(size + 8), NULL);
    LocalFree(sa.lpSecurityDescriptor);
    if (!map)
        return 0;
    p = (unsigned char *)MapViewOfFile(map, FILE_MAP_WRITE, 0, 0, 0);
    if (p) {
        ULONGLONG n = size;
        memcpy(p, &n, 8);
        memcpy(p + 8, data, size);
        UnmapViewOfFile(p);
        DuplicateHandle(GetCurrentProcess(), map, GetCurrentProcess(), &view_only, FILE_MAP_READ, TRUE, 0);
    }
    CloseHandle(map);
    if (!view_only)
        return 0;
    if (*slot)
        CloseHandle(*slot);
    *slot = view_only;
    *at = GetTickCount64();
    return 1;
}

static long long page_slot_get(const WCHAR *name, unsigned char *into, size_t cap)
{
    WCHAR text[32];
    DWORD got = GetEnvironmentVariableW(name, text, 32);
    const unsigned char *at;
    ULONGLONG n = 0;
    if (!got || got >= 32)
        return 0;
    at = (const unsigned char *)MapViewOfFile((HANDLE)(ULONG_PTR)_wcstoui64(text, NULL, 10), FILE_MAP_READ, 0, 0, 0);
    if (!at)
        return 0;
    memcpy(&n, at, 8);
    if (n <= cap)
        memcpy(into, at + 8, (size_t)n);
    UnmapViewOfFile(at);
    return (long long)n;
}

// Whether the certificates were never read, or longer than ten minutes ago.
int blood_windows_roots_due(void)
{
    return page_slot_due(page_roots, page_roots_at);
}

int blood_windows_roots_set(const unsigned char *data, size_t size)
{
    return page_slot_set(&page_roots, &page_roots_at, data, size);
}

// In a page process: copies the lent certificates when `cap` is enough. Returns their size, 0 without any.
long long blood_windows_roots_get(unsigned char *into, size_t cap)
{
    return page_slot_get(L"BLOOD_PAGE_ROOTS", into, cap);
}

// Once per run: new fonts count after the browser starts again.
int blood_windows_fonts_due(void)
{
    return !page_fonts;
}

int blood_windows_fonts_set(const unsigned char *data, size_t size)
{
    return page_slot_set(&page_fonts, &page_fonts_at, data, size);
}

long long blood_windows_fonts_get(unsigned char *into, size_t cap)
{
    return page_slot_get(L"BLOOD_PAGE_FONTS", into, cap);
}

static int ws_append_ch(WCHAR *buf, size_t cap, size_t *pos, WCHAR ch)
{
    if (*pos + 1 >= cap)
        return 0;
    buf[(*pos)++] = ch;
    return 1;
}

static int ws_append_arg(WCHAR *buf, size_t cap, size_t *pos, const WCHAR *arg, int force_quote)
{
    int need = force_quote || (*arg == 0);
    const WCHAR *q;
    size_t bs = 0, i;

    for (q = arg; *q; ++q) {
        if (*q == L' ' || *q == L'\t' || *q == L'"') {
            need = 1;
            break;
        }
    }
    if (need && !ws_append_ch(buf, cap, pos, L'"'))
        return 0;
    for (q = arg; ; ++q) {
        WCHAR c = *q;
        if (c == L'\\') {
            bs++;
            continue;
        }
        if (c == L'"') {
            for (i = 0; i < bs * 2 + 1; ++i)
                if (!ws_append_ch(buf, cap, pos, L'\\'))
                    return 0;
            if (!ws_append_ch(buf, cap, pos, L'"'))
                return 0;
            bs = 0;
            continue;
        }
        if (c == 0) {
            if (need) {
                for (i = 0; i < bs * 2; ++i)
                    if (!ws_append_ch(buf, cap, pos, L'\\'))
                        return 0;
                if (!ws_append_ch(buf, cap, pos, L'"'))
                    return 0;
            } else {
                for (i = 0; i < bs; ++i)
                    if (!ws_append_ch(buf, cap, pos, L'\\'))
                        return 0;
            }
            break;
        }
        for (i = 0; i < bs; ++i)
            if (!ws_append_ch(buf, cap, pos, L'\\'))
                return 0;
        bs = 0;
        if (!ws_append_ch(buf, cap, pos, c))
            return 0;
    }
    return 1;
}

// Puts `token` into an AppContainer without capabilities: Windows then refuses it every connection that
// leaves the process's own container. Done in the token, because the process attribute works only with a
// profile registered on the PC. There is no way on without it: 0 means the page must not start.
#ifdef BLOOD_NET_TEST
int ws_test_fail = 0; // 1: this Windows has no such function, 2: the call fails
#endif

static int ws_no_network(HANDLE *token)
{
    typedef LONG (NTAPI *CreateBox)(HANDLE *, HANDLE, ACCESS_MASK, void *, PSID, ULONG, SID_AND_ATTRIBUTES *, ULONG, HANDLE *);
    typedef ULONG (NTAPI *ToError)(LONG);
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    CreateBox create = nt ? (CreateBox)(void *)GetProcAddress(nt, "NtCreateLowBoxToken") : NULL;
    ToError toError = nt ? (ToError)(void *)GetProcAddress(nt, "RtlNtStatusToDosError") : NULL;
    PSID sid = NULL;
    HANDLE box = NULL;
    unsigned long random[3];
    WCHAR name[48];
    LONG status;
    HRESULT hr;
#ifdef BLOOD_NET_TEST
    if (ws_test_fail == 1)
        create = NULL;
#endif
    if (!create || !toError) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return 0;
    }
    // A name of its own for every page, so that pages can't reach each other.
    if (!SystemFunction036(random, sizeof(random))) {
        SetLastError(ERROR_GEN_FAILURE);
        return 0;
    }
    _snwprintf_s(name, 48, _TRUNCATE, L"Blood.Page.%08lx%08lx%08lx", random[0], random[1], random[2]);
    hr = DeriveAppContainerSidFromAppContainerName(name, &sid);
    if (FAILED(hr)) {
        SetLastError((DWORD)hr);
        return 0;
    }
#ifdef BLOOD_NET_TEST
    if (ws_test_fail == 2)
        status = create(&box, NULL, TOKEN_ALL_ACCESS, NULL, sid, 0, NULL, 0, NULL);
    else
#endif
    status = create(&box, *token, TOKEN_ALL_ACCESS, NULL, sid, 0, NULL, 0, NULL);
    FreeSid(sid);
    if (status < 0) {
        SetLastError(toError(status));
        return 0;
    }
    CloseHandle(*token);
    *token = box;
    return 1;
}

// The port of the browser's listener for page links, from BLOOD_BROWSER_LINK=port:secret. 0 without one.
static unsigned short ws_link_port(const unsigned char *env, size_t len)
{
    static const char name[] = "BLOOD_BROWSER_LINK=";
    const char *p = (const char *)env, *end = p + len;
    for (; p < end; p += strlen(p) + 1)
        if (strncmp(p, name, sizeof(name) - 1) == 0)
            return (unsigned short)strtoul(p + sizeof(name) - 1, NULL, 10);
    return 0;
}

// confine 0: as the browser itself. 2: can read, but not write, start programs or reach the desktop.
// 1: can also read only what the system lets everyone read, and files granted to it, and has no network:
// its connections go through the browser (win_net.c).
int blood_windows_spawn_page(
    const unsigned char *args, size_t args_len,
    const unsigned char *env, size_t env_len, int confine)
{
    int ok = 0;
    DWORD pid = 0;
    DWORD saved_err = 0;
    HANDLE hToken = NULL, hRestricted = NULL, hNul = NULL;
    PROCESS_INFORMATION pi;
    STARTUPINFOEXW si;
    PPROC_THREAD_ATTRIBUTE_LIST attrList = NULL;
    BOOL attrInit = FALSE;
    WCHAR *wideArgs = NULL, *wideEnv = NULL, *cmd = NULL;
    int wa = 0, we = 0;
    PSID lowSid = NULL;
    PVOID tokenUser = NULL, tokenGroups = NULL;
    SID_AND_ATTRIBUTES *disableSids = NULL, *restrictSids = NULL;
    DWORD disableCount = 0, restrictCount = 0;
    DWORD childPolicy = PROCESS_CREATION_CHILD_PROCESS_RESTRICTED;
    DWORD64 mitigation =
        PROCESS_CREATION_MITIGATION_POLICY_WIN32K_SYSTEM_CALL_DISABLE_ALWAYS_ON |
        PROCESS_CREATION_MITIGATION_POLICY_EXTENSION_POINT_DISABLE_ALWAYS_ON |
        PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_REMOTE_ALWAYS_ON |
        PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_LOW_LABEL_ALWAYS_ON |
        PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_PREFER_SYSTEM32_ALWAYS_ON |
        PROCESS_CREATION_MITIGATION_POLICY_FONT_DISABLE_ALWAYS_ON;
    BYTE sidEveryone[SECURITY_MAX_SID_SIZE];
    BYTE sidUsers[SECURITY_MAX_SID_SIZE];
    BYTE sidInteractive[SECURITY_MAX_SID_SIZE];
    BYTE sidRestricted[SECURITY_MAX_SID_SIZE];
    PSID logonSid = NULL;
    WCHAR sysDir[MAX_PATH + 2];
    SIZE_T attrSize = 0;
    size_t pos = 0;
    DWORD flags;
    HANDLE job;
    SECURITY_ATTRIBUTES sa;
    HANDLE inheritList[6];
    WCHAR rootsVar[48] = L"";
    size_t rootsLen = 0;
    WCHAR fontsVar[48] = L"";
    size_t fontsLen = 0;
    WCHAR filesVar[112] = L"";
    size_t filesLen = 0;
    HANDLE reqRead = NULL, reqWrite = NULL, repRead = NULL, repWrite = NULL;
    HANDLE netRead = NULL, netWrite = NULL;

    ZeroMemory(&pi, sizeof(pi));
    ZeroMemory(&si, sizeof(si));

    if (!args || args_len == 0 || args_len > WS_MAX_INPUT || args[args_len - 1] != 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        goto cleanup;
    }
    if (env_len > WS_MAX_INPUT || (env_len > 0 && (!env || env[env_len - 1] != 0))) {
        SetLastError(ERROR_INVALID_PARAMETER);
        goto cleanup;
    }

    wa = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                             (const char *)args, (int)args_len, NULL, 0);
    if (wa <= 0)
        goto cleanup;
    wideArgs = (WCHAR *)HeapAlloc(GetProcessHeap(), 0, (size_t)wa * sizeof(WCHAR));
    if (!wideArgs) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        goto cleanup;
    }
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                            (const char *)args, (int)args_len, wideArgs, wa) <= 0)
        goto cleanup;
    if (wideArgs[0] == 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        goto cleanup;
    }

    if (confine) {
        SECURITY_ATTRIBUTES psa;
        ZeroMemory(&psa, sizeof(psa));
        psa.nLength = (DWORD)sizeof(psa);
        psa.bInheritHandle = TRUE;
        if (!CreatePipe(&reqRead, &reqWrite, &psa, 0))
            goto cleanup;
        if (!CreatePipe(&repRead, &repWrite, &psa, 0))
            goto cleanup;
        if (!SetHandleInformation(reqRead, HANDLE_FLAG_INHERIT, 0) ||
            !SetHandleInformation(repWrite, HANDLE_FLAG_INHERIT, 0))
            goto cleanup;
        _snwprintf_s(filesVar, 64, _TRUNCATE, L"BLOOD_PAGE_FILES=%llu:%llu",
                     (unsigned long long)(ULONG_PTR)reqWrite,
                     (unsigned long long)(ULONG_PTR)repRead);
        filesLen = wcslen(filesVar) + 1;
        if (confine == 1) {
            if (!CreatePipe(&netRead, &netWrite, &psa, 0) || !SetHandleInformation(netRead, HANDLE_FLAG_INHERIT, 0))
                goto cleanup;
            _snwprintf_s(filesVar + filesLen, 48, _TRUNCATE, L"BLOOD_PAGE_NET=%llu", (unsigned long long)(ULONG_PTR)netWrite);
            filesLen += wcslen(filesVar + filesLen) + 1;
        }
    }

    if (page_roots) {
        _snwprintf_s(rootsVar, 48, _TRUNCATE, L"BLOOD_PAGE_ROOTS=%llu", (unsigned long long)(ULONG_PTR)page_roots);
        rootsLen = wcslen(rootsVar) + 1;
    }
    if (page_fonts) {
        _snwprintf_s(fontsVar, 48, _TRUNCATE, L"BLOOD_PAGE_FONTS=%llu", (unsigned long long)(ULONG_PTR)page_fonts);
        fontsLen = wcslen(fontsVar) + 1;
    }
    {
        size_t addLen = rootsLen + fontsLen + filesLen;
        if (env_len == 0) {
            wideEnv = (WCHAR *)HeapAlloc(GetProcessHeap(), 0, (addLen + 2) * sizeof(WCHAR));
            if (!wideEnv) {
                SetLastError(ERROR_NOT_ENOUGH_MEMORY);
                goto cleanup;
            }
            {
                size_t posw = 0;
                if (rootsLen) {
                    memcpy(wideEnv + posw, rootsVar, rootsLen * sizeof(WCHAR));
                    posw += rootsLen;
                }
                if (fontsLen) {
                    memcpy(wideEnv + posw, fontsVar, fontsLen * sizeof(WCHAR));
                    posw += fontsLen;
                }
                if (filesLen) {
                    memcpy(wideEnv + posw, filesVar, filesLen * sizeof(WCHAR));
                    posw += filesLen;
                }
                wideEnv[posw] = 0;
                wideEnv[posw + 1] = 0;
            }
        } else {
            we = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                     (const char *)env, (int)env_len, NULL, 0);
            if (we <= 0)
                goto cleanup;
            wideEnv = (WCHAR *)HeapAlloc(GetProcessHeap(), 0, ((size_t)we + addLen + 1) * sizeof(WCHAR));
            if (!wideEnv) {
                SetLastError(ERROR_NOT_ENOUGH_MEMORY);
                goto cleanup;
            }
            if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                    (const char *)env, (int)env_len, wideEnv, we) <= 0)
                goto cleanup;
            {
                size_t posw = (size_t)we;
                if (rootsLen) {
                    memcpy(wideEnv + posw, rootsVar, rootsLen * sizeof(WCHAR));
                    posw += rootsLen;
                }
                if (fontsLen) {
                    memcpy(wideEnv + posw, fontsVar, fontsLen * sizeof(WCHAR));
                    posw += fontsLen;
                }
                if (filesLen) {
                    memcpy(wideEnv + posw, filesVar, filesLen * sizeof(WCHAR));
                    posw += filesLen;
                }
                wideEnv[posw] = 0;
            }
        }
    }

    cmd = (WCHAR *)HeapAlloc(GetProcessHeap(), 0, (size_t)WS_CMD_CAP * sizeof(WCHAR));
    if (!cmd) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        goto cleanup;
    }
    cmd[0] = 0;

    {
        WCHAR *p = wideArgs;
        WCHAR *end = wideArgs + wa;
        if (!ws_append_arg(cmd, WS_CMD_CAP, &pos, p, 1)) {
            SetLastError(ERROR_INVALID_PARAMETER);
            goto cleanup;
        }
        p += wcslen(p) + 1;
        while (p < end) {
            if (!ws_append_ch(cmd, WS_CMD_CAP, &pos, L' ')) {
                SetLastError(ERROR_INVALID_PARAMETER);
                goto cleanup;
            }
            if (!ws_append_arg(cmd, WS_CMD_CAP, &pos, p, 0)) {
                SetLastError(ERROR_INVALID_PARAMETER);
                goto cleanup;
            }
            p += wcslen(p) + 1;
        }
        cmd[pos] = 0;
    }

    ZeroMemory(&sa, sizeof(sa));
    sa.nLength = (DWORD)sizeof(sa);
    sa.bInheritHandle = TRUE;
    hNul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                       OPEN_EXISTING, 0, NULL);
    if (hNul == INVALID_HANDLE_VALUE) {
        hNul = NULL;
        goto cleanup;
    }

    InitializeProcThreadAttributeList(NULL, confine ? 3u : 1u, 0, &attrSize);
    attrList = (PPROC_THREAD_ATTRIBUTE_LIST)HeapAlloc(GetProcessHeap(), 0, attrSize);
    if (!attrList) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        goto cleanup;
    }
    if (!InitializeProcThreadAttributeList(attrList, confine ? 3u : 1u, 0, &attrSize))
        goto cleanup;
    attrInit = TRUE;

    {
        DWORD inhCount = 0;
        inheritList[inhCount++] = hNul;
        if (page_roots)
            inheritList[inhCount++] = page_roots;
        if (page_fonts)
            inheritList[inhCount++] = page_fonts;
        if (confine) {
            inheritList[inhCount++] = reqWrite;
            inheritList[inhCount++] = repRead;
            if (netWrite)
                inheritList[inhCount++] = netWrite;
        }
        if (!UpdateProcThreadAttribute(attrList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                       inheritList, inhCount * sizeof(HANDLE), NULL, NULL))
            goto cleanup;
    }
    if (confine) {
        if (!UpdateProcThreadAttribute(attrList, 0,
                                       PROC_THREAD_ATTRIBUTE_CHILD_PROCESS_POLICY,
                                       &childPolicy, sizeof(childPolicy), NULL, NULL))
            goto cleanup;
        if (!UpdateProcThreadAttribute(attrList, 0,
                                       PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY,
                                       &mitigation, sizeof(mitigation), NULL, NULL))
            goto cleanup;
    }

    if (confine) {
        DWORD tokSize = 0;
        DWORD sz;
        TOKEN_GROUPS *tg;
        DWORD i;

        if (!OpenProcessToken(GetCurrentProcess(),
                              TOKEN_DUPLICATE | TOKEN_QUERY |
                              TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT,
                              &hToken))
            goto cleanup;

        GetTokenInformation(hToken, TokenUser, NULL, 0, &tokSize);
        if (tokSize == 0) {
            SetLastError(ERROR_INVALID_DATA);
            goto cleanup;
        }
        tokenUser = HeapAlloc(GetProcessHeap(), 0, tokSize);
        if (!tokenUser) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            goto cleanup;
        }
        if (!GetTokenInformation(hToken, TokenUser, tokenUser, tokSize, &tokSize))
            goto cleanup;

        tokSize = 0;
        GetTokenInformation(hToken, TokenGroups, NULL, 0, &tokSize);
        if (tokSize == 0) {
            SetLastError(ERROR_INVALID_DATA);
            goto cleanup;
        }
        tokenGroups = HeapAlloc(GetProcessHeap(), 0, tokSize);
        if (!tokenGroups) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            goto cleanup;
        }
        if (!GetTokenInformation(hToken, TokenGroups, tokenGroups, tokSize, &tokSize))
            goto cleanup;

        sz = sizeof(sidEveryone);
        if (!CreateWellKnownSid(WinWorldSid, NULL, sidEveryone, &sz))
            goto cleanup;
        sz = sizeof(sidUsers);
        if (!CreateWellKnownSid(WinBuiltinUsersSid, NULL, sidUsers, &sz))
            goto cleanup;
        sz = sizeof(sidInteractive);
        if (!CreateWellKnownSid(WinInteractiveSid, NULL, sidInteractive, &sz))
            goto cleanup;
        sz = sizeof(sidRestricted);
        if (!CreateWellKnownSid(WinRestrictedCodeSid, NULL, sidRestricted, &sz))
            goto cleanup;

        tg = (TOKEN_GROUPS *)tokenGroups;
        disableSids = (SID_AND_ATTRIBUTES *)HeapAlloc(
            GetProcessHeap(), 0,
            ((size_t)tg->GroupCount + 1) * sizeof(SID_AND_ATTRIBUTES));
        if (!disableSids) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            goto cleanup;
        }
        disableSids[0].Sid = ((TOKEN_USER *)tokenUser)->User.Sid;
        disableSids[0].Attributes = 0;
        disableCount = 1;
        for (i = 0; i < tg->GroupCount; ++i) {
            if (tg->Groups[i].Attributes & SE_GROUP_INTEGRITY)
                continue;
            if (tg->Groups[i].Attributes & SE_GROUP_LOGON_ID) {
                logonSid = tg->Groups[i].Sid;
                continue;
            }
            if (EqualSid(tg->Groups[i].Sid, sidEveryone) ||
                EqualSid(tg->Groups[i].Sid, sidUsers) ||
                EqualSid(tg->Groups[i].Sid, sidInteractive))
                continue;
            disableSids[disableCount].Sid = tg->Groups[i].Sid;
            disableSids[disableCount].Attributes = 0;
            disableCount++;
        }

        restrictSids = (SID_AND_ATTRIBUTES *)HeapAlloc(
            GetProcessHeap(), 0, 4 * sizeof(SID_AND_ATTRIBUTES));
        if (!restrictSids) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            goto cleanup;
        }
        restrictCount = 0;
        restrictSids[restrictCount].Sid = sidEveryone;
        restrictSids[restrictCount].Attributes = 0;
        restrictCount++;
        restrictSids[restrictCount].Sid = sidUsers;
        restrictSids[restrictCount].Attributes = 0;
        restrictCount++;
        restrictSids[restrictCount].Sid = sidRestricted;
        restrictSids[restrictCount].Attributes = 0;
        restrictCount++;
        if (logonSid) {
            restrictSids[restrictCount].Sid = logonSid;
            restrictSids[restrictCount].Attributes = 0;
            restrictCount++;
        }

        if (!CreateRestrictedToken(hToken, DISABLE_MAX_PRIVILEGE,
                                   confine == 1 ? disableCount : 0, confine == 1 ? disableSids : NULL,
                                   0, NULL,
                                   confine == 1 ? restrictCount : 0, confine == 1 ? restrictSids : NULL,
                                   &hRestricted))
            goto cleanup;

        if (!ConvertStringSidToSidW(L"S-1-16-4096", &lowSid))
            goto cleanup;
        {
            TOKEN_MANDATORY_LABEL tml;
            ZeroMemory(&tml, sizeof(tml));
            tml.Label.Attributes = SE_GROUP_INTEGRITY;
            tml.Label.Sid = lowSid;
            if (!SetTokenInformation(hRestricted, TokenIntegrityLevel, &tml,
                                     (DWORD)(sizeof(TOKEN_MANDATORY_LABEL) +
                                             GetLengthSid(lowSid))))
                goto cleanup;
        }
        if (confine == 1 && !ws_no_network(&hRestricted))
            goto cleanup;
    }

    {
        DWORD sd = GetSystemDirectoryW(sysDir, (UINT)(MAX_PATH + 2));
        if (sd == 0 || sd >= (DWORD)(MAX_PATH + 2)) {
            SetLastError(ERROR_BUFFER_OVERFLOW);
            goto cleanup;
        }
    }

    si.StartupInfo.cb = (DWORD)sizeof(STARTUPINFOEXW);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = hNul;
    si.StartupInfo.hStdOutput = hNul;
    si.StartupInfo.hStdError = hNul;
    si.lpAttributeList = attrList;

    flags = CREATE_SUSPENDED | DETACHED_PROCESS |
            CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT;
    if (confine) {
        if (!CreateProcessAsUserW(hRestricted, wideArgs, cmd, NULL, NULL, TRUE,
                                  flags, wideEnv, sysDir, &si.StartupInfo, &pi))
            goto cleanup;
    } else {
        if (!CreateProcessW(wideArgs, cmd, NULL, NULL, TRUE,
                            flags, wideEnv, sysDir, &si.StartupInfo, &pi))
            goto cleanup;
    }

    if (confine) {
        CloseHandle(reqWrite);
        reqWrite = NULL;
        CloseHandle(repRead);
        repRead = NULL;
        if (netWrite)
            CloseHandle(netWrite);
        netWrite = NULL;
    }

    job = blood_windows_job_handle();
    if (!job) {
        SetLastError(ERROR_INVALID_HANDLE);
        goto cleanup;
    }
    if (!AssignProcessToJobObject(job, pi.hProcess))
        goto cleanup;
    if (confine) {
        if (!blood_windows_files_serve(pi.hProcess, pi.dwProcessId, reqRead, repWrite)) {
            reqRead = NULL;
            repWrite = NULL;
            goto cleanup;
        }
        reqRead = NULL;
        repWrite = NULL;
        if (netRead) {
            HANDLE channel = netRead;
            netRead = NULL;
            if (!blood_windows_net_serve(pi.hProcess, pi.dwProcessId, channel, ws_link_port(env, env_len)))
                goto cleanup;
        }
    }
    if (ResumeThread(pi.hThread) == (DWORD)-1)
        goto cleanup;

    pid = pi.dwProcessId;
    ok = 1;

cleanup:
    saved_err = GetLastError();
    if (!ok && pi.hProcess)
        TerminateProcess(pi.hProcess, 1);

    if (attrInit)
        DeleteProcThreadAttributeList(attrList);
    if (attrList)
        HeapFree(GetProcessHeap(), 0, attrList);
    if (lowSid)
        LocalFree(lowSid);
    if (disableSids)
        HeapFree(GetProcessHeap(), 0, disableSids);
    if (restrictSids)
        HeapFree(GetProcessHeap(), 0, restrictSids);
    if (tokenUser)
        HeapFree(GetProcessHeap(), 0, tokenUser);
    if (tokenGroups)
        HeapFree(GetProcessHeap(), 0, tokenGroups);
    if (hToken)
        CloseHandle(hToken);
    if (hRestricted)
        CloseHandle(hRestricted);
    if (hNul)
        CloseHandle(hNul);
    if (reqRead)
        CloseHandle(reqRead);
    if (reqWrite)
        CloseHandle(reqWrite);
    if (repRead)
        CloseHandle(repRead);
    if (repWrite)
        CloseHandle(repWrite);
    if (netRead)
        CloseHandle(netRead);
    if (netWrite)
        CloseHandle(netWrite);
    if (pi.hThread)
        CloseHandle(pi.hThread);
    if (pi.hProcess)
        CloseHandle(pi.hProcess);
    if (wideArgs)
        HeapFree(GetProcessHeap(), 0, wideArgs);
    if (wideEnv)
        HeapFree(GetProcessHeap(), 0, wideEnv);
    if (cmd)
        HeapFree(GetProcessHeap(), 0, cmd);

    if (!ok)
        SetLastError(saved_err);
    return ok ? (int)pid : 0;
}

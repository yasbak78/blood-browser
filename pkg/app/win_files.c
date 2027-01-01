#define _WIN32_WINNT 0x0A00
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <stdio.h>

/* ---------- common pipe helpers ---------- */

static int wf_write_all(HANDLE h, const void *buf, DWORD n)
{
    const unsigned char *p = (const unsigned char *)buf;
    while (n) {
        DWORD w = 0;
        if (!WriteFile(h, p, n, &w, NULL) || w == 0)
            return 0;
        p += w;
        n -= w;
    }
    return 1;
}

static int wf_read_all(HANDLE h, void *buf, DWORD n)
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

/* ---------- path helpers ---------- */

static int wf_is_local_drive(const WCHAR *p, size_t len)
{
    if (len < 3)
        return 0;
    if (!((p[0] >= L'A' && p[0] <= L'Z') || (p[0] >= L'a' && p[0] <= L'z')))
        return 0;
    if (p[1] != L':')
        return 0;
    if (p[2] != L'\\' && p[2] != L'/')
        return 0;
    return 1;
}

static void wf_strip_prefix(WCHAR *s)
{
    if (wcsncmp(s, L"\\\\?\\", 4) == 0) {
        size_t l = wcslen(s + 4);
        memmove(s, s + 4, (l + 1) * sizeof(WCHAR));
    }
}

static int wf_path_equal_ci(const WCHAR *a, const WCHAR *b)
{
    return CompareStringOrdinal(a, -1, b, -1, TRUE) == CSTR_EQUAL;
}

static int wf_under_grant(const WCHAR *final, const WCHAR *grant, int tree)
{
    size_t fl = wcslen(final), gl = wcslen(grant);
    if (!tree)
        return wf_path_equal_ci(final, grant);
    if (gl == 0 || fl < gl)
        return 0;
    if (CompareStringOrdinal(final, (int)gl, grant, (int)gl, TRUE) != CSTR_EQUAL)
        return 0;
    if (fl == gl)
        return 1;
    if (grant[gl - 1] == L'\\')
        return 1;
    return final[gl] == L'\\';
}

static WCHAR *wf_dup_wstr(const WCHAR *s)
{
    size_t len = wcslen(s);
    WCHAR *r = (WCHAR *)HeapAlloc(GetProcessHeap(), 0, (len + 1) * sizeof(WCHAR));
    if (r)
        memcpy(r, s, (len + 1) * sizeof(WCHAR));
    return r;
}

/* ---------- server side ---------- */

typedef struct wf_grant {
    WCHAR *path;
    int tree;
    struct wf_grant *next;
} wf_grant;

typedef struct wf_entry {
    DWORD pid;
    HANDLE process;
    HANDLE request_read;
    HANDLE reply_write;
    wf_grant *grants;
    int grant_count;
    struct wf_entry *next;
} wf_entry;

static SRWLOCK g_list_lock = SRWLOCK_INIT;
static wf_entry *g_entries = NULL;

static wf_entry *wf_find_entry(DWORD pid)
{
    wf_entry *e = g_entries;
    while (e) {
        if (e->pid == pid)
            return e;
        e = e->next;
    }
    return NULL;
}

static int wf_allowed(wf_entry *e, const WCHAR *final)
{
    wf_grant *g;
    for (g = e->grants; g; g = g->next) {
        if (wf_under_grant(final, g->path, g->tree))
            return 1;
    }
    return 0;
}

static int wf_add_grant(wf_entry *e, const WCHAR *path, int tree)
{
    wf_grant *g;
    for (g = e->grants; g; g = g->next) {
        if (wf_path_equal_ci(g->path, path)) {
            if (tree > g->tree)
                g->tree = tree;
            return 1;
        }
    }
    if (e->grant_count >= 4096)
        return 0;
    {
        size_t len = wcslen(path);
        g = (wf_grant *)HeapAlloc(GetProcessHeap(), 0, sizeof(wf_grant));
        if (!g)
            return 0;
        g->path = (WCHAR *)HeapAlloc(GetProcessHeap(), 0, (len + 1) * sizeof(WCHAR));
        if (!g->path) {
            HeapFree(GetProcessHeap(), 0, g);
            return 0;
        }
        memcpy(g->path, path, (len + 1) * sizeof(WCHAR));
        g->tree = tree;
        g->next = e->grants;
        e->grants = g;
        e->grant_count++;
    }
    return 1;
}

static int wf_has_git(const WCHAR *folder)
{
    WCHAR at[1024];
    if (_snwprintf_s(at, 1024, _TRUNCATE, L"%s\\.git", folder) < 0)
        return 0;
    return GetFileAttributesW(at) != INVALID_FILE_ATTRIBUTES;
}

// A drive root, or the folder of the user or above it.
static int wf_too_wide(const WCHAR *folder)
{
    WCHAR home[1024];
    DWORD n = GetEnvironmentVariableW(L"USERPROFILE", home, 1024);
    if (wcslen(folder) <= 3)
        return 1;
    return n > 0 && n < 1024 && wf_under_grant(home, folder, 1);
}

int blood_windows_grant_file(int pid, const unsigned char *path, size_t len, int tree)
{
    int ok = 0;
    int n;
    WCHAR *wpath = NULL;
    HANDLE h = INVALID_HANDLE_VALUE;
    WCHAR *final = NULL;
    WCHAR *folder = NULL;
    wf_entry *e = NULL;
    int wantTree;

    if (!path || !len || len > 0x7fffffffu)
        return 0;
    n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                            (const char *)path, (int)len, NULL, 0);
    if (n <= 0)
        return 0;
    wpath = (WCHAR *)HeapAlloc(GetProcessHeap(), 0, ((size_t)n + 1) * sizeof(WCHAR));
    if (!wpath)
        return 0;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                            (const char *)path, (int)len, wpath, n) <= 0)
        goto done;
    wpath[n] = 0;
    if (!wf_is_local_drive(wpath, (size_t)n))
        goto done;
    {
        int i;
        for (i = 0; i < n; ++i) {
            if (wpath[i] == L'/')
                wpath[i] = L'\\';
        }
    }

    h = CreateFileW(wpath, FILE_READ_ATTRIBUTES,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE)
        goto done;

    {
        DWORD cap = 512;
        for (;;) {
            DWORD got;
            if (final) {
                HeapFree(GetProcessHeap(), 0, final);
                final = NULL;
            }
            final = (WCHAR *)HeapAlloc(GetProcessHeap(), 0, (size_t)cap * sizeof(WCHAR));
            if (!final)
                goto done;
            got = GetFinalPathNameByHandleW(h, final, cap, FILE_NAME_NORMALIZED);
            if (got == 0)
                goto done;
            if (got < cap)
                break;
            cap = got + 1;
        }
    }
    wf_strip_prefix(final);

    {
        BY_HANDLE_FILE_INFORMATION fi;
        int isDir = 0;
        if (GetFileInformationByHandle(h, &fi)) {
            if (fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                isDir = 1;
        }

        wantTree = (tree != 0);
        if (wantTree && !isDir) {
            WCHAR *slash = wcsrchr(final, L'\\');
            if (!slash)
                goto done;
            {
                size_t plen = (size_t)(slash - final);
                if (plen == 2) {
                    folder = (WCHAR *)HeapAlloc(GetProcessHeap(), 0, 4 * sizeof(WCHAR));
                    if (!folder)
                        goto done;
                    folder[0] = final[0];
                    folder[1] = L':';
                    folder[2] = L'\\';
                    folder[3] = 0;
                } else {
                    folder = (WCHAR *)HeapAlloc(GetProcessHeap(), 0, (plen + 1) * sizeof(WCHAR));
                    if (!folder)
                        goto done;
                    memcpy(folder, final, plen * sizeof(WCHAR));
                    folder[plen] = 0;
                }
            }
        } else if (!wantTree && isDir) {
            wantTree = 1;
            folder = wf_dup_wstr(final);
            if (!folder)
                goto done;
        } else if (wantTree) {
            folder = wf_dup_wstr(final);
            if (!folder)
                goto done;
        }
    }

    // A file at the top of a drive or of the user's folder gives only itself.
    if (tree && folder && wf_too_wide(folder)) {
        HeapFree(GetProcessHeap(), 0, folder);
        folder = NULL;
        wantTree = 0;
    }
    // The folder of a local document grows to its repository. An uploaded folder stays as it is.
    if (tree && folder && !wf_has_git(folder)) {
        WCHAR *work = wf_dup_wstr(folder);
        if (work) {
            int found = 0;
            int step;
            for (step = 0; step < 6; ++step) {
                WCHAR *slash = wcsrchr(work, L'\\');
                if (!slash)
                    break;
                if (slash - work == 2)
                    break;
                *slash = 0;
                if (wf_too_wide(work))
                    break;
                if (wf_has_git(work)) {
                    found = 1;
                    break;
                }
            }
            if (found) {
                HeapFree(GetProcessHeap(), 0, folder);
                folder = work;
            } else {
                HeapFree(GetProcessHeap(), 0, work);
            }
        }
    }

    AcquireSRWLockExclusive(&g_list_lock);
    e = wf_find_entry((DWORD)pid);
    if (e) {
        if (wantTree && folder)
            ok = wf_add_grant(e, folder, 1);
        else
            ok = wf_add_grant(e, final, 0);
    }
    ReleaseSRWLockExclusive(&g_list_lock);

done:
    if (h != INVALID_HANDLE_VALUE)
        CloseHandle(h);
    if (final)
        HeapFree(GetProcessHeap(), 0, final);
    if (folder)
        HeapFree(GetProcessHeap(), 0, folder);
    if (wpath)
        HeapFree(GetProcessHeap(), 0, wpath);
    return ok;
}

static void wf_reply_error(HANDLE reply, DWORD err)
{
    wf_write_all(reply, &err, (DWORD)sizeof(err));
}

static DWORD WINAPI wf_thread_proc(LPVOID param)
{
    wf_entry *e = (wf_entry *)param;
    WCHAR *path = (WCHAR *)HeapAlloc(GetProcessHeap(), 0, 32768 * sizeof(WCHAR));
    if (!path)
        goto cleanup_no_path;

    for (;;) {
        BYTE op;
        DWORD n;
        if (!wf_read_all(e->request_read, &op, 1))
            break;
        if (!wf_read_all(e->request_read, &n, (DWORD)sizeof(n)))
            break;
        if (n < 1 || n > 32767)
            break;
        if (!wf_read_all(e->request_read, path, n * (DWORD)sizeof(WCHAR)))
            break;
        path[n] = 0;

        if (!wf_is_local_drive(path, (size_t)n)) {
            wf_reply_error(e->reply_write, ERROR_ACCESS_DENIED);
            continue;
        }
        {
            DWORD i;
            for (i = 0; i < n; ++i) {
                if (path[i] == L'/')
                    path[i] = L'\\';
            }
        }

        {
            DWORD access = (op == 1) ? GENERIC_READ : FILE_READ_ATTRIBUTES;
            HANDLE h = CreateFileW(path, access,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
            if (h == INVALID_HANDLE_VALUE) {
                DWORD openErr = GetLastError();
                WCHAR full[32768];
                DWORD fl = GetFullPathNameW(path, 32768, full, NULL);
                int allowed = 0;
                if (fl > 0 && fl < 32768) {
                    wf_strip_prefix(full);
                    AcquireSRWLockExclusive(&g_list_lock);
                    if (wf_allowed(e, full))
                        allowed = 1;
                    ReleaseSRWLockExclusive(&g_list_lock);
                }
                if (allowed)
                    wf_reply_error(e->reply_write, openErr);
                else
                    wf_reply_error(e->reply_write, ERROR_ACCESS_DENIED);
                continue;
            }

            {
                WCHAR final[32768];
                DWORD got = GetFinalPathNameByHandleW(h, final, 32768, FILE_NAME_NORMALIZED);
                if (got == 0 || got >= 32768) {
                    CloseHandle(h);
                    wf_reply_error(e->reply_write, ERROR_ACCESS_DENIED);
                    continue;
                }
                wf_strip_prefix(final);
                {
                    int allowed;
                    AcquireSRWLockExclusive(&g_list_lock);
                    allowed = wf_allowed(e, final);
                    ReleaseSRWLockExclusive(&g_list_lock);
                    if (!allowed) {
                        CloseHandle(h);
                        wf_reply_error(e->reply_write, ERROR_ACCESS_DENIED);
                        continue;
                    }
                }

                if (op == 1) {
                    HANDLE dup = NULL;
                    if (DuplicateHandle(GetCurrentProcess(), h, e->process, &dup,
                                        FILE_GENERIC_READ, FALSE, 0)) {
                        ULONGLONG v = (ULONGLONG)(ULONG_PTR)dup;
                        DWORD z = 0;
                        CloseHandle(h);
                        if (wf_write_all(e->reply_write, &z, (DWORD)sizeof(z)))
                            wf_write_all(e->reply_write, &v, (DWORD)sizeof(v));
                    } else {
                        DWORD de = GetLastError();
                        CloseHandle(h);
                        wf_reply_error(e->reply_write, de);
                    }
                } else if (op == 2) {
                    BY_HANDLE_FILE_INFORMATION fi;
                    if (GetFileInformationByHandle(h, &fi)) {
                        WIN32_FILE_ATTRIBUTE_DATA fad;
                        DWORD z = 0;
                        ZeroMemory(&fad, sizeof(fad));
                        fad.dwFileAttributes = fi.dwFileAttributes;
                        fad.ftCreationTime = fi.ftCreationTime;
                        fad.ftLastAccessTime = fi.ftLastAccessTime;
                        fad.ftLastWriteTime = fi.ftLastWriteTime;
                        fad.nFileSizeHigh = fi.nFileSizeHigh;
                        fad.nFileSizeLow = fi.nFileSizeLow;
                        CloseHandle(h);
                        if (wf_write_all(e->reply_write, &z, (DWORD)sizeof(z)))
                            wf_write_all(e->reply_write, &fad, (DWORD)sizeof(fad));
                    } else {
                        DWORD de = GetLastError();
                        CloseHandle(h);
                        wf_reply_error(e->reply_write, de);
                    }
                } else if (op == 3) {
                    WCHAR search[32768];
                    size_t flen = wcslen(final);
                    WIN32_FIND_DATAW fd;
                    HANDLE fh;
                    if (flen + 3 >= 32768) {
                        CloseHandle(h);
                        wf_reply_error(e->reply_write, ERROR_FILENAME_EXCED_RANGE);
                        continue;
                    }
                    memcpy(search, final, (flen + 1) * sizeof(WCHAR));
                    if (flen > 0 && search[flen - 1] != L'\\') {
                        search[flen] = L'\\';
                        search[flen + 1] = L'*';
                        search[flen + 2] = 0;
                    } else {
                        search[flen] = L'*';
                        search[flen + 1] = 0;
                    }
                    fh = FindFirstFileW(search, &fd);
                    CloseHandle(h);
                    if (fh == INVALID_HANDLE_VALUE) {
                        DWORD fe = GetLastError();
                        if (fe == ERROR_FILE_NOT_FOUND || fe == ERROR_NO_MORE_FILES) {
                            DWORD z = 0, cnt = 0;
                            if (wf_write_all(e->reply_write, &z, (DWORD)sizeof(z)))
                                wf_write_all(e->reply_write, &cnt, (DWORD)sizeof(cnt));
                        } else {
                            wf_reply_error(e->reply_write, fe);
                        }
                        continue;
                    }
                    {
                        DWORD maxRec = 20000;
                        WIN32_FIND_DATAW *recs = (WIN32_FIND_DATAW *)HeapAlloc(
                            GetProcessHeap(), 0, (size_t)maxRec * sizeof(WIN32_FIND_DATAW));
                        if (!recs) {
                            FindClose(fh);
                            wf_reply_error(e->reply_write, ERROR_NOT_ENOUGH_MEMORY);
                            continue;
                        }
                        {
                            DWORD count = 0;
                            do {
                                if (count < maxRec)
                                    recs[count++] = fd;
                                else
                                    break;
                            } while (FindNextFileW(fh, &fd));
                            FindClose(fh);
                            {
                                DWORD z = 0;
                                if (wf_write_all(e->reply_write, &z, (DWORD)sizeof(z))) {
                                    if (wf_write_all(e->reply_write, &count, (DWORD)sizeof(count))) {
                                        if (count)
                                            wf_write_all(e->reply_write, recs,
                                                         count * (DWORD)sizeof(WIN32_FIND_DATAW));
                                    }
                                }
                            }
                        }
                        HeapFree(GetProcessHeap(), 0, recs);
                    }
                } else {
                    CloseHandle(h);
                    wf_reply_error(e->reply_write, ERROR_INVALID_FUNCTION);
                }
            }
        }
    }
    HeapFree(GetProcessHeap(), 0, path);

cleanup_no_path:
    AcquireSRWLockExclusive(&g_list_lock);
    {
        wf_entry **pp = &g_entries;
        while (*pp && *pp != e)
            pp = &(*pp)->next;
        if (*pp == e)
            *pp = e->next;
    }
    ReleaseSRWLockExclusive(&g_list_lock);

    CloseHandle(e->request_read);
    CloseHandle(e->reply_write);
    if (e->process)
        CloseHandle(e->process);
    {
        wf_grant *g = e->grants;
        while (g) {
            wf_grant *nx = g->next;
            if (g->path)
                HeapFree(GetProcessHeap(), 0, g->path);
            HeapFree(GetProcessHeap(), 0, g);
            g = nx;
        }
    }
    HeapFree(GetProcessHeap(), 0, e);
    return 0;
}

int blood_windows_files_serve(HANDLE process, DWORD pid, HANDLE request_read, HANDLE reply_write)
{
    wf_entry *e = NULL;
    HANDLE dup = NULL;
    if (!process || !request_read || !reply_write)
        goto fail;
    if (!DuplicateHandle(GetCurrentProcess(), process, GetCurrentProcess(), &dup,
                         0, FALSE, DUPLICATE_SAME_ACCESS))
        goto fail;
    e = (wf_entry *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(wf_entry));
    if (!e) {
        CloseHandle(dup);
        goto fail;
    }
    e->pid = pid;
    e->process = dup;
    e->request_read = request_read;
    e->reply_write = reply_write;
    AcquireSRWLockExclusive(&g_list_lock);
    e->next = g_entries;
    g_entries = e;
    ReleaseSRWLockExclusive(&g_list_lock);
    {
        HANDLE th = CreateThread(NULL, 512 * 1024, wf_thread_proc, e,
                                 STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
        if (!th) {
            AcquireSRWLockExclusive(&g_list_lock);
            {
                wf_entry **pp = &g_entries;
                while (*pp && *pp != e)
                    pp = &(*pp)->next;
                if (*pp == e)
                    *pp = e->next;
            }
            ReleaseSRWLockExclusive(&g_list_lock);
            CloseHandle(e->process);
            HeapFree(GetProcessHeap(), 0, e);
            goto fail;
        }
        CloseHandle(th);
    }
    return 1;

fail:
    if (request_read)
        CloseHandle(request_read);
    if (reply_write)
        CloseHandle(reply_write);
    return 0;
}

/* ---------- page side ---------- */

static HANDLE g_req = INVALID_HANDLE_VALUE;
static HANDLE g_rep = INVALID_HANDLE_VALUE;
static SRWLOCK g_lock = SRWLOCK_INIT;
static int g_hooked = 0;

typedef HANDLE (WINAPI *CreateFileW_t)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
typedef BOOL (WINAPI *GetFileAttributesExW_t)(LPCWSTR, GET_FILEEX_INFO_LEVELS, LPVOID);
typedef HANDLE (WINAPI *FindFirstFileW_t)(LPCWSTR, LPWIN32_FIND_DATAW);
typedef BOOL (WINAPI *FindNextFileW_t)(HANDLE, LPWIN32_FIND_DATAW);
typedef BOOL (WINAPI *FindClose_t)(HANDLE);

static CreateFileW_t real_CreateFileW = NULL;
static GetFileAttributesExW_t real_GetFileAttributesExW = NULL;
static FindFirstFileW_t real_FindFirstFileW = NULL;
static FindNextFileW_t real_FindNextFileW = NULL;
static FindClose_t real_FindClose = NULL;

typedef struct wf_find_node {
    HANDLE h;
    struct wf_find_node *next;
} wf_find_node;

static wf_find_node *g_finds = NULL;
static SRWLOCK g_find_lock = SRWLOCK_INIT;

static int wf_find_list_add(HANDLE h)
{
    wf_find_node *n = (wf_find_node *)HeapAlloc(GetProcessHeap(), 0, sizeof(wf_find_node));
    if (!n)
        return 0;
    n->h = h;
    AcquireSRWLockExclusive(&g_find_lock);
    n->next = g_finds;
    g_finds = n;
    ReleaseSRWLockExclusive(&g_find_lock);
    return 1;
}

static int wf_find_list_remove(HANDLE h)
{
    int found = 0;
    AcquireSRWLockExclusive(&g_find_lock);
    {
        wf_find_node **pp = &g_finds;
        while (*pp) {
            if ((*pp)->h == h) {
                wf_find_node *d = *pp;
                *pp = d->next;
                HeapFree(GetProcessHeap(), 0, d);
                found = 1;
                break;
            }
            pp = &(*pp)->next;
        }
    }
    ReleaseSRWLockExclusive(&g_find_lock);
    return found;
}

static int wf_find_list_contains(HANDLE h)
{
    int found = 0;
    wf_find_node *n;
    AcquireSRWLockExclusive(&g_find_lock);
    n = g_finds;
    while (n) {
        if (n->h == h) {
            found = 1;
            break;
        }
        n = n->next;
    }
    ReleaseSRWLockExclusive(&g_find_lock);
    return found;
}

static int page_full_path(const WCHAR *in, WCHAR *out, DWORD cap)
{
    DWORD n = GetFullPathNameW(in, cap, out, NULL);
    if (n == 0 || n >= cap)
        return 0;
    wf_strip_prefix(out);
    return 1;
}

static int page_send_req(BYTE op, const WCHAR *path)
{
    DWORD n = (DWORD)wcslen(path);
    if (n < 1 || n > 4095)
        return 0;
    if (!wf_write_all(g_req, &op, 1))
        return 0;
    if (!wf_write_all(g_req, &n, (DWORD)sizeof(n)))
        return 0;
    if (!wf_write_all(g_req, path, n * (DWORD)sizeof(WCHAR)))
        return 0;
    return 1;
}

static DWORD page_open_path(const WCHAR *path, ULONGLONG *hout)
{
    DWORD err = ERROR_ACCESS_DENIED;
    AcquireSRWLockExclusive(&g_lock);
    if (g_req != INVALID_HANDLE_VALUE && g_rep != INVALID_HANDLE_VALUE &&
        page_send_req(1, path)) {
        if (wf_read_all(g_rep, &err, (DWORD)sizeof(err)) && err == 0) {
            ULONGLONG v = 0;
            if (wf_read_all(g_rep, &v, (DWORD)sizeof(v)))
                *hout = v;
            else
                err = ERROR_ACCESS_DENIED;
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    return err;
}

static DWORD page_get_attrs(const WCHAR *path, WIN32_FILE_ATTRIBUTE_DATA *out)
{
    DWORD err = ERROR_ACCESS_DENIED;
    AcquireSRWLockExclusive(&g_lock);
    if (g_req != INVALID_HANDLE_VALUE && g_rep != INVALID_HANDLE_VALUE &&
        page_send_req(2, path)) {
        if (wf_read_all(g_rep, &err, (DWORD)sizeof(err)) && err == 0) {
            if (!wf_read_all(g_rep, out, (DWORD)sizeof(*out)))
                err = ERROR_ACCESS_DENIED;
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    return err;
}

static DWORD page_list(const WCHAR *path, WIN32_FIND_DATAW **recs_out, DWORD *count_out)
{
    DWORD err = ERROR_ACCESS_DENIED;
    AcquireSRWLockExclusive(&g_lock);
    if (g_req != INVALID_HANDLE_VALUE && g_rep != INVALID_HANDLE_VALUE &&
        page_send_req(3, path)) {
        if (wf_read_all(g_rep, &err, (DWORD)sizeof(err)) && err == 0) {
            DWORD count = 0;
            if (wf_read_all(g_rep, &count, (DWORD)sizeof(count))) {
                WIN32_FIND_DATAW *recs = NULL;
                if (count > 20000)
                    count = 20000;
                if (count) {
                    recs = (WIN32_FIND_DATAW *)HeapAlloc(
                        GetProcessHeap(), 0, (size_t)count * sizeof(WIN32_FIND_DATAW));
                    if (!recs) {
                        err = ERROR_NOT_ENOUGH_MEMORY;
                    } else if (!wf_read_all(g_rep, recs,
                                            count * (DWORD)sizeof(WIN32_FIND_DATAW))) {
                        HeapFree(GetProcessHeap(), 0, recs);
                        recs = NULL;
                        err = ERROR_ACCESS_DENIED;
                    }
                }
                if (err == 0) {
                    *recs_out = recs;
                    *count_out = count;
                }
            } else {
                err = ERROR_ACCESS_DENIED;
            }
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    return err;
}

static HANDLE WINAPI hook_CreateFileW(LPCWSTR lpFileName, DWORD dwDesiredAccess,
                                      DWORD dwShareMode, LPSECURITY_ATTRIBUTES lpSecurityAttributes,
                                      DWORD dwCreationDisposition, DWORD dwFlagsAndAttributes,
                                      HANDLE hTemplateFile)
{
    HANDLE h;
    DWORD err;
    if (!real_CreateFileW) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return INVALID_HANDLE_VALUE;
    }
    h = real_CreateFileW(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                         dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
    if (h != INVALID_HANDLE_VALUE)
        return h;
    err = GetLastError();
    if (err != ERROR_ACCESS_DENIED)
        return h;
    if (dwDesiredAccess & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA | DELETE))
        return h;
    if (dwCreationDisposition != OPEN_EXISTING)
        return h;
    if (!lpFileName)
        return h;
    {
        WCHAR full[4096];
        ULONGLONG hv = 0;
        DWORD be;
        if (!page_full_path(lpFileName, full, 4096))
            return h;
        be = page_open_path(full, &hv);
        if (be == 0) {
            SetLastError(0);
            return (HANDLE)(ULONG_PTR)hv;
        }
        SetLastError(be);
        return INVALID_HANDLE_VALUE;
    }
}

static BOOL WINAPI hook_GetFileAttributesExW(LPCWSTR lpFileName,
                                             GET_FILEEX_INFO_LEVELS fInfoLevelId,
                                             LPVOID lpFileInformation)
{
    BOOL r;
    DWORD err;
    if (!real_GetFileAttributesExW) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    r = real_GetFileAttributesExW(lpFileName, fInfoLevelId, lpFileInformation);
    if (r)
        return r;
    err = GetLastError();
    if (err != ERROR_ACCESS_DENIED)
        return r;
    if (fInfoLevelId != GetFileExInfoStandard)
        return r;
    if (!lpFileName || !lpFileInformation)
        return r;
    {
        WCHAR full[4096];
        WIN32_FILE_ATTRIBUTE_DATA data;
        DWORD be;
        if (!page_full_path(lpFileName, full, 4096))
            return r;
        be = page_get_attrs(full, &data);
        if (be == 0) {
            memcpy(lpFileInformation, &data, sizeof(data));
            return TRUE;
        }
        SetLastError(be);
        return FALSE;
    }
}

static HANDLE WINAPI hook_FindFirstFileW(LPCWSTR lpFileName, LPWIN32_FIND_DATAW lpFindFileData)
{
    HANDLE h;
    DWORD err;
    if (!real_FindFirstFileW) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return INVALID_HANDLE_VALUE;
    }
    h = real_FindFirstFileW(lpFileName, lpFindFileData);
    if (h != INVALID_HANDLE_VALUE)
        return h;
    err = GetLastError();
    if (err != ERROR_ACCESS_DENIED)
        return h;
    if (!lpFileName || !lpFindFileData)
        return h;
    {
        size_t len = wcslen(lpFileName);
        WCHAR folder[4096];
        WCHAR full[4096];
        WIN32_FIND_DATAW *recs = NULL;
        DWORD count = 0;
        DWORD be;
        if (len < 2 || len > 4095)
            return h;
        if (lpFileName[len - 1] != L'*')
            return h;
        if (lpFileName[len - 2] != L'\\' && lpFileName[len - 2] != L'/')
            return h;
        memcpy(folder, lpFileName, (len - 1) * sizeof(WCHAR));
        folder[len - 1] = 0;
        if (!page_full_path(folder, full, 4096))
            return h;
        be = page_list(full, &recs, &count);
        if (be != 0) {
            SetLastError(be);
            return h;
        }
        if (count == 0) {
            if (recs)
                HeapFree(GetProcessHeap(), 0, recs);
            SetLastError(ERROR_FILE_NOT_FOUND);
            return INVALID_HANDLE_VALUE;
        }
        {
            size_t blocksize = (size_t)3 * sizeof(DWORD) +
                               (size_t)count * sizeof(WIN32_FIND_DATAW);
            unsigned char *blk = (unsigned char *)HeapAlloc(GetProcessHeap(), 0, blocksize);
            if (!blk) {
                HeapFree(GetProcessHeap(), 0, recs);
                SetLastError(ERROR_NOT_ENOUGH_MEMORY);
                return INVALID_HANDLE_VALUE;
            }
            {
                DWORD *magic = (DWORD *)blk;
                DWORD *cnt = magic + 1;
                DWORD *idx = magic + 2;
                WIN32_FIND_DATAW *dst = (WIN32_FIND_DATAW *)(blk + 3 * sizeof(DWORD));
                *magic = 0x424C4F44;
                *cnt = count;
                *idx = 0;
                memcpy(dst, recs, (size_t)count * sizeof(WIN32_FIND_DATAW));
                *lpFindFileData = dst[0];
            }
            HeapFree(GetProcessHeap(), 0, recs);
            if (!wf_find_list_add(blk)) {
                HeapFree(GetProcessHeap(), 0, blk);
                SetLastError(ERROR_NOT_ENOUGH_MEMORY);
                return INVALID_HANDLE_VALUE;
            }
            return (HANDLE)blk;
        }
    }
}

static BOOL WINAPI hook_FindNextFileW(HANDLE hFindFile, LPWIN32_FIND_DATAW lpFindFileData)
{
    if (!real_FindNextFileW) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!wf_find_list_contains(hFindFile))
        return real_FindNextFileW(hFindFile, lpFindFileData);
    {
        unsigned char *blk = (unsigned char *)hFindFile;
        DWORD *magic = (DWORD *)blk;
        DWORD *cnt;
        DWORD *idx;
        WIN32_FIND_DATAW *dst;
        if (*magic != 0x424C4F44) {
            return real_FindNextFileW(hFindFile, lpFindFileData);
        }
        cnt = magic + 1;
        idx = magic + 2;
        if (*idx + 1 >= *cnt) {
            SetLastError(ERROR_NO_MORE_FILES);
            return FALSE;
        }
        (*idx)++;
        dst = (WIN32_FIND_DATAW *)(blk + 3 * sizeof(DWORD));
        *lpFindFileData = dst[*idx];
        return TRUE;
    }
}

static BOOL WINAPI hook_FindClose(HANDLE hFindFile)
{
    if (!real_FindClose) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!wf_find_list_remove(hFindFile))
        return real_FindClose(hFindFile);
    HeapFree(GetProcessHeap(), 0, (void *)hFindFile);
    return TRUE;
}

static void patch_iat(HMODULE mod)
{
    unsigned char *base;
    IMAGE_DOS_HEADER *dos;
    IMAGE_NT_HEADERS *nt;
    IMAGE_DATA_DIRECTORY dir;
    IMAGE_IMPORT_DESCRIPTOR *imp;
    if (!mod)
        return;
    base = (unsigned char *)mod;
    dos = (IMAGE_DOS_HEADER *)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return;
    nt = (IMAGE_NT_HEADERS *)(void *)(base + (size_t)dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return;
    dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress)
        return;
    imp = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir.VirtualAddress);
    for (; imp->Name; ++imp) {
        IMAGE_THUNK_DATA *thunk = (IMAGE_THUNK_DATA *)(base + imp->FirstThunk);
        IMAGE_THUNK_DATA *orig = imp->OriginalFirstThunk
            ? (IMAGE_THUNK_DATA *)(base + imp->OriginalFirstThunk)
            : thunk;
        for (; orig->u1.AddressOfData; ++orig, ++thunk) {
            IMAGE_IMPORT_BY_NAME *ibn;
            const char *name;
            void *repl = NULL;
            if (IMAGE_SNAP_BY_ORDINAL(orig->u1.Ordinal))
                continue;
            ibn = (IMAGE_IMPORT_BY_NAME *)(base + orig->u1.AddressOfData);
            name = (const char *)ibn->Name;
            if (strcmp(name, "CreateFileW") == 0)
                repl = (void *)hook_CreateFileW;
            else if (strcmp(name, "GetFileAttributesExW") == 0)
                repl = (void *)hook_GetFileAttributesExW;
            else if (strcmp(name, "FindFirstFileW") == 0)
                repl = (void *)hook_FindFirstFileW;
            else if (strcmp(name, "FindNextFileW") == 0)
                repl = (void *)hook_FindNextFileW;
            else if (strcmp(name, "FindClose") == 0)
                repl = (void *)hook_FindClose;
            if (repl) {
                DWORD oldProt = 0;
                if (VirtualProtect(&thunk->u1.Function, sizeof(void *), PAGE_READWRITE, &oldProt)) {
                    thunk->u1.Function = (ULONG_PTR)repl;
                    VirtualProtect(&thunk->u1.Function, sizeof(void *), oldProt, &oldProt);
                }
            }
        }
    }
}

void blood_windows_files_hook(void)
{
    WCHAR val[128];
    DWORD n;
    WCHAR *end = NULL;
    unsigned __int64 a, b;
    HMODULE k32;

    if (g_hooked)
        return;
    n = GetEnvironmentVariableW(L"BLOOD_PAGE_FILES", val, 128);
    if (n == 0 || n >= 128)
        return;
    a = _wcstoui64(val, &end, 10);
    if (!end || *end != L':')
        return;
    b = _wcstoui64(end + 1, NULL, 10);
    if (a == 0 || b == 0)
        return;
    g_req = (HANDLE)(ULONG_PTR)a;
    g_rep = (HANDLE)(ULONG_PTR)b;

    k32 = GetModuleHandleW(L"kernel32.dll");
    if (!k32)
        return;
    real_CreateFileW = (CreateFileW_t)(void *)GetProcAddress(k32, "CreateFileW");
    real_GetFileAttributesExW = (GetFileAttributesExW_t)(void *)GetProcAddress(k32, "GetFileAttributesExW");
    real_FindFirstFileW = (FindFirstFileW_t)(void *)GetProcAddress(k32, "FindFirstFileW");
    real_FindNextFileW = (FindNextFileW_t)(void *)GetProcAddress(k32, "FindNextFileW");
    real_FindClose = (FindClose_t)(void *)GetProcAddress(k32, "FindClose");
    if (!real_CreateFileW || !real_GetFileAttributesExW ||
        !real_FindFirstFileW || !real_FindNextFileW || !real_FindClose)
        return;

    patch_iat(GetModuleHandleW(NULL));
    g_hooked = 1;
}

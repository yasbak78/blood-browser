// Page-thread only. Opaque generation numbers, never pointers, cross the ABI.
// Load the system software decoder on first play. No device, file, URL, shell,
// DXVA manager or out-of-process activation. Windows N can omit Media Foundation.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <mfapi.h>
#include <mftransform.h>
#include <mferror.h>
#include <string.h>
#include <limits.h>

#define DROP(p) do { if (p) (p)->lpVtbl->Release(p); } while (0)
#define CHECK(call) do { if (FAILED(call)) goto fail; } while (0)
#define MAX_PIXELS 2097152u
#define MAX_DECODERS 4
#define MAX_BUFFER 16777216u

static const CLSID h264 = {0x62ce7e72,0x4c71,0x4d20,{0xb1,0x5d,0x45,0x28,0x31,0xa8,0x7d,0x9d}};
typedef struct {
    IMFTransform *d;
    UINT32 width, height, stride, rows, pending;
    int id, draining, colour;
} Decoder;

typedef struct {
    HMODULE mf, com;
    HRESULT (WINAPI *init)(LPVOID, DWORD);
    void (WINAPI *uninit)(void);
    HRESULT (WINAPI *create)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID *);
    HRESULT (WINAPI *startup)(ULONG, DWORD);
    HRESULT (WINAPI *shutdown)(void);
    HRESULT (WINAPI *media)(IMFMediaType **);
    HRESULT (WINAPI *sample)(IMFSample **);
    HRESULT (WINAPI *buffer)(DWORD, IMFMediaBuffer **);
    Decoder slots[MAX_DECODERS];
    int serial;
} Platform;

#ifdef _MSC_VER
static __declspec(thread) Platform api;
#else
static __thread Platform api;
#endif

static int confined(void)
{
    // GetCurrentProcessToken pseudo handle. A restricted page may lack permission
    // to open its own token under the launcher's default DACL. Do not close it.
    HANDLE token = (HANDLE)(LONG_PTR)-4;
    DWORD app = 0, n;
    TOKEN_GROUPS caps;
    PROCESS_MITIGATION_SYSTEM_CALL_DISABLE_POLICY policy;
    return GetTokenInformation(token, TokenIsAppContainer, &app, sizeof(app), &n) && app &&
        GetTokenInformation(token, TokenCapabilities, &caps, sizeof(caps), &n) && !caps.GroupCount &&
        GetProcessMitigationPolicy(GetCurrentProcess(), ProcessSystemCallDisablePolicy, &policy, sizeof(policy)) &&
        policy.DisallowWin32kSystemCalls;
}

static void unload(void)
{
    if (api.mf) FreeLibrary(api.mf);
    if (api.com) FreeLibrary(api.com);
    api.mf = api.com = NULL;
}

static int start(void)
{
    if (api.mf) return 1;
    if (!confined()) return 0;
    api.mf = LoadLibraryExW(L"mfplat.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    api.com = LoadLibraryExW(L"combase.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!api.mf || !api.com) goto fail;
#define IMPORT(lib, field, name) do { \
    FARPROC fn = GetProcAddress(api.lib, name); \
    if (!fn) goto fail; \
    memcpy(&api.field, &fn, sizeof(fn)); \
} while (0)
    IMPORT(com, init, "CoInitializeEx");
    IMPORT(com, uninit, "CoUninitialize");
    IMPORT(com, create, "CoCreateInstance");
    IMPORT(mf, startup, "MFStartup");
    IMPORT(mf, shutdown, "MFShutdown");
    IMPORT(mf, media, "MFCreateMediaType");
    IMPORT(mf, sample, "MFCreateSample");
    IMPORT(mf, buffer, "MFCreateMemoryBuffer");
    CHECK(api.init(NULL, COINIT_MULTITHREADED));
    if (SUCCEEDED(api.startup(MF_VERSION, MFSTARTUP_LITE))) return 1;
    api.uninit();
fail:
    unload();
    return 0;
}

static void release(Decoder *s)
{
    DROP(s->d);
    memset(s, 0, sizeof(*s));
    for (int i = 0; i < MAX_DECODERS; ++i) if (api.slots[i].d) return;
    if (api.mf) {
        api.shutdown();
        api.uninit();
        unload();
    }
}

static int format(Decoder *s)
{
    IMFMediaType *t = NULL;
    GUID sub;
    UINT64 wh;
    MFVideoArea area;
    for (DWORD i = 0; i < 32; ++i) {
        CHECK(IMFTransform_GetOutputAvailableType(s->d, 0, i, &t));
        CHECK(IMFMediaType_GetGUID(t, &MF_MT_SUBTYPE, &sub));
        if (IsEqualGUID(&sub, &MFVideoFormat_NV12)) break;
        DROP(t); t = NULL;
    }
    if (!t) return 0;
    CHECK(IMFMediaType_GetUINT64(t, &MF_MT_FRAME_SIZE, &wh));
    UINT32 width = (UINT32)(wh >> 32), height = (UINT32)wh;
    if (width < s->width || height < s->height || width > s->width+15 || height > s->height+15 ||
        (width | height) & 1 || width * height > MAX_PIXELS) goto fail;
    s->rows = height;
    if (FAILED(IMFMediaType_GetUINT32(t, &MF_MT_DEFAULT_STRIDE, &s->stride))) s->stride = width;
    if (s->stride < width || s->stride > 8192 || (UINT64)s->stride * height * 3 / 2 > MAX_BUFFER) goto fail;
    if (SUCCEEDED(IMFMediaType_GetBlob(t, &MF_MT_MINIMUM_DISPLAY_APERTURE, (BYTE *)&area, sizeof(area), NULL))) {
        if (area.OffsetX.value || area.OffsetY.value) goto fail;
        width = area.Area.cx; height = area.Area.cy;
    }
    if (width != s->width || height != s->height) goto fail;
    CHECK(IMFTransform_SetOutputType(s->d, 0, t, 0));
    DROP(t);
    return 1;
fail:
    DROP(t);
    return 0;
}

static int open_decoder(UINT32 w, UINT32 h, int colour)
{
    Decoder *s = NULL;
    IMFMediaType *t = NULL;
    if (!w || !h || w > 4096 || h > 4096 || ((w | h) & 1) || api.serial == INT_MAX) return -1;
    UINT32 total = ((w+15)&~15u) * ((h+15)&~15u);
    for (int i = 0; i < MAX_DECODERS; ++i) {
        Decoder *other = &api.slots[i];
        if (!other->d) s = other;
        total += ((other->width+15)&~15u) * ((other->height+15)&~15u);
    }
    if (!s || total > MAX_PIXELS || !start()) return -1;
    s->width = w; s->height = h; s->colour = colour;
    CHECK(api.create(&h264, NULL, CLSCTX_INPROC_SERVER, &IID_IMFTransform, (void **)&s->d));
    CHECK(api.media(&t));
    CHECK(IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Video));
    CHECK(IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, &MFVideoFormat_H264));
    CHECK(IMFMediaType_SetUINT64(t, &MF_MT_FRAME_SIZE, ((UINT64)w << 32) | h));
    CHECK(IMFTransform_SetInputType(s->d, 0, t, 0));
    if (!format(s)) goto fail;
    CHECK(IMFTransform_ProcessMessage(s->d, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0));
    CHECK(IMFTransform_ProcessMessage(s->d, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0));
    DROP(t);
    s->id = ++api.serial;
    return s->id;
fail:
    DROP(t);
    release(s);
    return -1;
}

static IMFSample *sample(DWORD n, const BYTE *data)
{
    IMFMediaBuffer *buf = NULL;
    IMFSample *result = NULL;
    BYTE *p;
    if (!n || n > MAX_BUFFER) return NULL;
    CHECK(api.buffer(n, &buf));
    if (data) {
        CHECK(IMFMediaBuffer_Lock(buf, &p, NULL, NULL));
        memcpy(p, data, n);
        CHECK(IMFMediaBuffer_Unlock(buf));
        CHECK(IMFMediaBuffer_SetCurrentLength(buf, n));
    }
    CHECK(api.sample(&result));
    CHECK(IMFSample_AddBuffer(result, buf));
    DROP(buf);
    return result;
fail:
    DROP(result); DROP(buf);
    return NULL;
}

static BYTE clip(int v) { return v < 0 ? 0 : v > 255 ? 255 : (BYTE)v; }

typedef struct { int y, offset, rv, gu, gv, bu; } Matrix;
// Same 14-bit coefficients and flag order as pkg/video/colour.blood.
static const Matrix matrices[4] = {
    {19077,16,26149,6419,13320,33050}, {19077,16,29372,3494,8731,34610},
    {16384,0,22970,5638,11700,29032}, {16384,0,25802,3069,7670,30402}
};

static int receive(Decoder *s, BYTE *out, size_t capacity)
{
    const Matrix m = matrices[s->colour];
    MFT_OUTPUT_DATA_BUFFER b = {0};
    IMFMediaBuffer *buf = NULL;
    if (!out || capacity != (size_t)s->width*s->height*4) return -1;
    for (int i = 0; i < 4; ++i) {
        MFT_OUTPUT_STREAM_INFO info;
        DWORD status, n;
        BYTE *p;
        CHECK(IMFTransform_GetOutputStreamInfo(s->d, 0, &info));
        if (!(info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
            b.pSample = sample(info.cbSize, NULL);
            if (!b.pSample) goto fail;
        }
        HRESULT hr = IMFTransform_ProcessOutput(s->d, 0, 1, &b, &status);
        DROP(b.pEvents); b.pEvents = NULL;
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) { DROP(b.pSample); return s->draining && s->pending ? -1 : 0; }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            DROP(b.pSample); b.pSample = NULL;
            if (!format(s)) goto fail;
            continue;
        }
        if (FAILED(hr) || !b.pSample || !s->pending) goto fail;
        CHECK(IMFSample_ConvertToContiguousBuffer(b.pSample, &buf));
        CHECK(IMFMediaBuffer_Lock(buf, &p, NULL, &n));
        if (n < s->stride*s->rows*3/2) { IMFMediaBuffer_Unlock(buf); goto fail; }
        for (UINT32 y = 0; y < s->height; ++y) {
            const BYTE *line = p + y*s->stride;
            const BYTE *uv = p + (s->rows + y/2)*s->stride;
            for (UINT32 x = 0; x < s->width; ++x) {
                int c = m.y*(line[x]-m.offset)+8192, u = uv[x & ~1u]-128, v = uv[x | 1u]-128;
                *out++ = clip((c + m.rv*v) >> 14);
                *out++ = clip((c - m.gu*u - m.gv*v) >> 14);
                *out++ = clip((c + m.bu*u) >> 14);
                *out++ = 255;
            }
        }
        CHECK(IMFMediaBuffer_Unlock(buf));
        DROP(buf); DROP(b.pSample);
        --s->pending;
        return 1;
    }
fail:
    DROP(buf); DROP(b.pSample);
    return -1;
}

// Command 0 probes availability without creating the decoder. Command 6 is
// the page boundary, including retained workers. All others address one slot.
int blood_windows_avc(int op, int id, UINT32 w, UINT32 h, LONGLONG pts,
                      const BYTE *data, size_t n, BYTE *rgba, size_t capacity)
{
    if (op == 0) {
        if (!confined()) return 0;
        HMODULE lib = LoadLibraryExW(L"msmpeg2vdec.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_AS_DATAFILE);
        if (!lib) return 0;
        FreeLibrary(lib);
        return 1;
    }
    // Open uses the timestamp slot for the matrix (bit 0) and full range (bit 1).
    if (op == 1) return pts >= 0 && pts < 4 ? open_decoder(w, h, (int)pts) : -1;
    if (op == 6) {
        for (int i = 0; i < MAX_DECODERS; ++i) if (api.slots[i].d) release(&api.slots[i]);
        return 0;
    }
    Decoder *s = NULL;
    for (int i = 0; i < MAX_DECODERS; ++i) if (id > 0 && api.slots[i].id == id) s = &api.slots[i];
    if (!s) return -1;
    if (op == 5) { release(s); return 0; }
    if (op == 3) return receive(s, rgba, capacity);
    if (s->draining) return -1;
    if (op == 4) {
        if (FAILED(IMFTransform_ProcessMessage(s->d, MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0)) ||
            FAILED(IMFTransform_ProcessMessage(s->d, MFT_MESSAGE_COMMAND_DRAIN, 0))) return -1;
        s->draining = 1;
        return 0;
    }
    if (op != 2 || !data || n < 5 || n > 4300000 || memcmp(data, "\0\0\0\1", 4) ||
        s->pending >= 24 || pts < 0 || pts > 864000000000LL) return -1;
    IMFSample *in = sample((DWORD)n, data);
    if (!in) return -1;
    HRESULT hr = IMFSample_SetSampleTime(in, pts);
    if (SUCCEEDED(hr)) hr = IMFTransform_ProcessInput(s->d, 0, in, 0);
    DROP(in);
    if (FAILED(hr)) return -1;
    ++s->pending;
    return 0;
}

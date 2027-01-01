// Native Media Foundation software decoder, in the same page as the input.
#define COBJMACROS
#include <windows.h>
#include <mfapi.h>
#include <mftransform.h>
#include <mferror.h>
#include <stdio.h>

static const CLSID h264 = {0x62ce7e72,0x4c71,0x4d20,{0xb1,0x5d,0x45,0x28,0x31,0xa8,0x7d,0x9d}};
#define TRY(name, call) do { *step = name; hr = (call); if (FAILED(hr)) goto done; } while (0)
#define DROP(p) do { if (p) (p)->lpVtbl->Release(p); } while (0)

typedef struct {
    UINT32 width, height, stride, coded_height, frames;
    BYTE y, u, v;
} Picture;

static HRESULT output_type(IMFTransform *d, Picture *pic, const char **step)
{
    IMFMediaType *t = NULL;
    HRESULT hr;
    GUID sub;
    UINT64 wh;
    MFVideoArea area;
    for (DWORD i = 0; ; i++) {
        TRY("available", IMFTransform_GetOutputAvailableType(d, 0, i, &t));
        TRY("subtype", IMFMediaType_GetGUID(t, &MF_MT_SUBTYPE, &sub));
        if (IsEqualGUID(&sub, &MFVideoFormat_NV12)) break;
        DROP(t); t = NULL;
    }
    TRY("NV12", IMFTransform_SetOutputType(d, 0, t, 0));
    TRY("dimensions", IMFMediaType_GetUINT64(t, &MF_MT_FRAME_SIZE, &wh));
    pic->width = (UINT32)(wh >> 32);
    pic->height = pic->coded_height = (UINT32)wh;
    if (FAILED(IMFMediaType_GetUINT32(t, &MF_MT_DEFAULT_STRIDE, &pic->stride))) pic->stride = pic->width;
    if (SUCCEEDED(IMFMediaType_GetBlob(t, &MF_MT_MINIMUM_DISPLAY_APERTURE, (BYTE *)&area, sizeof(area), NULL))) {
        pic->width = area.Area.cx;
        pic->height = area.Area.cy;
    }
    if (pic->width != 320 || pic->height != 240 || pic->stride < 320 ||
        pic->stride > 4096 || pic->coded_height < 240 || pic->coded_height > 4096) hr = E_FAIL;
done:
    DROP(t);
    return hr;
}

static HRESULT sample(DWORD size, const BYTE *data, IMFSample **result, const char **step)
{
    IMFMediaBuffer *buf = NULL;
    IMFSample *s = NULL;
    BYTE *p;
    HRESULT hr;
    TRY("buffer", MFCreateMemoryBuffer(size, &buf));
    if (data) {
        TRY("lock", IMFMediaBuffer_Lock(buf, &p, NULL, NULL));
        memcpy(p, data, size);
        TRY("unlock", IMFMediaBuffer_Unlock(buf));
        TRY("length", IMFMediaBuffer_SetCurrentLength(buf, size));
    }
    TRY("sample", MFCreateSample(&s));
    TRY("attach", IMFSample_AddBuffer(s, buf));
    *result = s;
    s = NULL;
done:
    DROP(buf); DROP(s);
    return hr;
}

static HRESULT receive(IMFTransform *d, Picture *pic, const char **step)
{
    MFT_OUTPUT_DATA_BUFFER b = {0};
    IMFMediaBuffer *buf = NULL;
    HRESULT hr;
    for (int i = 0; i < 24; i++) {
        MFT_OUTPUT_STREAM_INFO info;
        DWORD status, n;
        BYTE *p;
        TRY("output.info", IMFTransform_GetOutputStreamInfo(d, 0, &info));
        if (!(info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
            hr = sample(info.cbSize, NULL, &b.pSample, step);
            if (FAILED(hr)) goto done;
        }
        *step = "ProcessOutput";
        hr = IMFTransform_ProcessOutput(d, 0, 1, &b, &status);
        DROP(b.pEvents); b.pEvents = NULL;
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) { hr = S_OK; goto done; }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            DROP(b.pSample); b.pSample = NULL;
            hr = output_type(d, pic, step);
            if (FAILED(hr)) goto done;
            continue;
        }
        if (FAILED(hr)) goto done;
        if (!b.pSample) { hr = E_FAIL; goto done; }
        TRY("contiguous", IMFSample_ConvertToContiguousBuffer(b.pSample, &buf));
        TRY("pixels", IMFMediaBuffer_Lock(buf, &p, NULL, &n));
        DWORD mid = 120 * pic->stride + 160;
        DWORD uv = (pic->coded_height + 60) * pic->stride + 160;
        if (uv + 1 >= n) { IMFMediaBuffer_Unlock(buf); hr = E_FAIL; goto done; }
        pic->y = p[mid]; pic->u = p[uv]; pic->v = p[uv + 1];
        TRY("release", IMFMediaBuffer_Unlock(buf));
        *step = "blue";
        if (pic->y < 35 || pic->y > 47 || pic->u < 232 || pic->u > 245 ||
            pic->v < 104 || pic->v > 116) { hr = E_FAIL; goto done; }
        pic->frames++;
        DROP(buf); buf = NULL;
        DROP(b.pSample); b.pSample = NULL;
    }
    hr = E_FAIL;
done:
    DROP(buf); DROP(b.pSample);
    return hr;
}

// This tiny Annex B fixture has one slice per picture. Keep SPS/PPS and
// leading metadata with the first slice. Not a general-purpose demuxer.
static DWORD unit(const BYTE *data, DWORD n)
{
    int seen = 0;
    for (DWORD i = 0; i + 4 < n; i++) {
        if (data[i] || data[i+1] || data[i+2] != 1) continue;
        BYTE type = data[i+3] & 31;
        if (type != 1 && type != 5) continue;
        if (seen) return i && !data[i-1] ? i-1 : i;
        seen = 1;
    }
    return n;
}

static HRESULT frames(IMFTransform *d, const BYTE *bytes, DWORD size, char *out, size_t cap, const char **step)
{
    HRESULT hr;
    IMFMediaType *in = NULL;
    IMFSample *s = NULL;
    Picture pic = {0};
    TRY("media", MFCreateMediaType(&in));
    TRY("major", IMFMediaType_SetGUID(in, &MF_MT_MAJOR_TYPE, &MFMediaType_Video));
    TRY("codec", IMFMediaType_SetGUID(in, &MF_MT_SUBTYPE, &MFVideoFormat_H264));
    TRY("size", IMFMediaType_SetUINT64(in, &MF_MT_FRAME_SIZE, ((UINT64)320 << 32) | 240));
    TRY("rate", IMFMediaType_SetUINT64(in, &MF_MT_FRAME_RATE, ((UINT64)10 << 32) | 1));
    TRY("input", IMFTransform_SetInputType(d, 0, in, 0));
    hr = output_type(d, &pic, step);
    if (FAILED(hr)) goto done;
    TRY("begin", IMFTransform_ProcessMessage(d, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0));
    TRY("start", IMFTransform_ProcessMessage(d, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0));
    for (LONGLONG i = 0; size; i++) {
        DWORD len = unit(bytes, size);
        hr = sample(len, bytes, &s, step);
        if (FAILED(hr)) goto done;
        TRY("time", IMFSample_SetSampleTime(s, i * 1000000));
        TRY("duration", IMFSample_SetSampleDuration(s, 1000000));
        TRY("ProcessInput", IMFTransform_ProcessInput(d, 0, s, 0));
        DROP(s); s = NULL;
        bytes += len;
        size -= len;
        hr = receive(d, &pic, step);
        if (FAILED(hr)) goto done;
    }
    TRY("end", IMFTransform_ProcessMessage(d, MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0));
    TRY("drain", IMFTransform_ProcessMessage(d, MFT_MESSAGE_COMMAND_DRAIN, 0));
    hr = receive(d, &pic, step);
    if (FAILED(hr)) goto done;
    *step = "verify";
    if (pic.frames != 10) hr = E_FAIL;
done:
    sprintf_s(out, cap, "%ux%u frames=%u yuv=%u,%u,%u msmpeg2vdec=%d",
        pic.width, pic.height, pic.frames, pic.y, pic.u, pic.v, GetModuleHandleW(L"msmpeg2vdec.dll") != NULL);
    DROP(s); DROP(in);
    return hr;
}

HRESULT decode(const BYTE *bytes, DWORD size, char *out, size_t cap, const char **step)
{
    IMFTransform *decoder = NULL;
    BOOL started = FALSE;
    *step = "CoInitializeEx";
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr)) return hr;
    *step = "mfplat";
    HMODULE mf = LoadLibraryExW(L"mfplat.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mf) { hr = HRESULT_FROM_WIN32(GetLastError()); goto done; }
    TRY("MFStartup", MFStartup(MF_VERSION, MFSTARTUP_LITE));
    started = TRUE;
    TRY("H264.activate", CoCreateInstance(&h264, NULL, CLSCTX_INPROC_SERVER, &IID_IMFTransform, (void **)&decoder));
    hr = frames(decoder, bytes, size, out, cap, step);
done:
    DROP(decoder);
    if (started) MFShutdown();
    CoUninitialize();
    return hr;
}

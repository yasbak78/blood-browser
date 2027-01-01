// Link with media-proof.c and the real win_video.c instead of media-h264.c.
// Only mfuuid.lib is needed in addition to the platform libraries. Use the
// same ten-frame blue.h264 fixture. Split its one-slice-per-picture units
// inside the sealed page. Alternatively supply RED1 followed by repeated
// little-endian u32 size, u32 100ns PTS, and video.annex_b output for
// the 12-frame red_mp4 test clip. No direct host decoder mode.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
extern int blood_windows_avc(int, int, UINT32, UINT32, LONGLONG, const BYTE *, size_t, BYTE *, size_t);
#define CMD(op,id) blood_windows_avc(op,id,0,0,0,NULL,0,NULL,0)
static BYTE pixels[320*240*4];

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

static HRESULT check_mode(const BYTE *bytes, DWORD size, char *out, size_t cap, const char **step, int mode)
{
    *step = "availability";
    if (CMD(0,0) != 1 || blood_windows_avc(1,0,4096,4096,0,NULL,0,NULL,0) != -1) return E_FAIL;
    int red = size >= 4 && !memcmp(bytes, "RED1", 4);
    UINT32 w = red ? 96 : 320, h = red ? 64 : 240;
    if (red) { bytes += 4; size -= 4; }
    *step = "open";
    int id = blood_windows_avc(1,0,w,h,mode,NULL,0,NULL,0);
    if (id <= 0) return E_FAIL;
    *step = "bounds";
    if (blood_windows_avc(3,id,0,0,0,NULL,0,pixels,sizeof(pixels)-1) != -1) return E_FAIL;
    int frames = 0, sent = 0;
    for (;;) {
        if (size) {
            DWORD len, pts = sent*1000000;
            if (red) {
                if (size < 8) return E_FAIL;
                memcpy(&len,bytes,4); memcpy(&pts,bytes+4,4);
                bytes += 8; size -= 8;
                if (!len || len > size) return E_FAIL;
            } else len = unit(bytes,size);
            *step = "submit";
            if (blood_windows_avc(2,id,0,0,pts,bytes,len,NULL,0)) return E_FAIL;
            bytes += len; size -= len; ++sent;
        } else {
            *step = "drain";
            if (CMD(4,id)) return E_FAIL;
        }
        for (;;) {
            *step = "receive";
            int r = blood_windows_avc(3,id,0,0,0,NULL,0,pixels,w*h*4);
            if (r < 0) return E_FAIL;
            if (!r) break;
            *step = red ? "red" : "blue";
            BYTE *p = pixels + (16*w+16)*4;
            static const BYTE blue[4][3] = {{0,0,255},{0,15,255},{16,15,239},{13,28,249}};
            if (p[3] != 255 || (red ? (p[0] < 230 || p[1] > 20 || p[2] > 20) : memcmp(p,blue[mode],3))) return E_FAIL;
            ++frames;
        }
        if (sent < 0) break;
        if (!size) sent = -1;
    }
    *step = "release";
    if (CMD(5,id) || CMD(5,id) != -1) return E_FAIL;
    int fresh = blood_windows_avc(1,0,320,240,0,NULL,0,NULL,0);
    if (fresh <= id || CMD(6,0) || CMD(5,fresh) != -1) return E_FAIL;
    sprintf_s(out,cap,"frames=%d rgba=%u,%u,%u,%u stale=denied teardown=ok",frames,pixels[0],pixels[1],pixels[2],pixels[3]);
    return frames == (red ? 12 : 10) ? S_OK : E_FAIL;
}

HRESULT decode(const BYTE *bytes, DWORD size, char *out, size_t cap, const char **step)
{
#ifdef MEDIA_AVC_PROBE_ONLY
    // Exercise only the production capability probe, independently of COM
    // activation. The full build below must still decode every frame.
    *step = "availability-only";
    return CMD(0,0) == 1 ? S_OK : E_FAIL;
#else
    if (size < 4 || memcmp(bytes, "RED1", 4)) {
        for (int mode = 3; mode > 0; --mode) {
            HRESULT hr = check_mode(bytes, size, out, cap, step, mode);
            if (FAILED(hr)) return hr;
        }
    }
    return check_mode(bytes, size, out, cap, step, 0);
#endif
}

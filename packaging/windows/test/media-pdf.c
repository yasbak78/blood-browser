// Windows.Data.Pdf, in-memory input and output. Only called in a sealed page.
#define COBJMACROS
#include <windows.h>
#include <roapi.h>
#include <windows.data.pdf.h>
#include <shlwapi.h>
#include <shcore.h>
#include <wincodec.h>
#include <stdio.h>

// WinRT C headers declare these IIDs but the SDK import libraries omit them.
static const IID stream_id = {0x905a0fe1,0xbc53,0x11df,{0x8c,0x49,0x00,0x1e,0x4f,0xc6,0x86,0xda}};
static const IID factory_id = {0x433a0b5f,0xc007,0x4788,{0x90,0xf2,0x08,0x14,0x3d,0x92,0x25,0x99}};

typedef __x_ABI_CWindows_CData_CPdf_CIPdfDocumentStatics Factory;
typedef __x_ABI_CWindows_CData_CPdf_CIPdfDocument Document;
typedef __x_ABI_CWindows_CData_CPdf_CIPdfPage Page;
typedef __FIAsyncOperation_1_Windows__CData__CPdf__CPdfDocument Load;
typedef __x_ABI_CWindows_CStorage_CStreams_CIRandomAccessStream Stream;
typedef __x_ABI_CWindows_CFoundation_CIAsyncAction Action;
#define TRY(name, call) do { *step = name; hr = (call); if (FAILED(hr)) goto done; } while (0)
#define DROP(p) do { if (p) (p)->lpVtbl->Release(p); } while (0)

static HRESULT wait_for(IUnknown *op)
{
    IAsyncInfo *info = NULL;
    HRESULT hr = IUnknown_QueryInterface(op, &IID_IAsyncInfo, (void **)&info);
    if (FAILED(hr)) return hr;
    ULONGLONG until = GetTickCount64() + 10000;
    for (;;) {
        AsyncStatus status;
        hr = IAsyncInfo_get_Status(info, &status);
        if (FAILED(hr) || status == Completed) break;
        if (status != Started) {
            HRESULT error = E_FAIL;
            hr = IAsyncInfo_get_ErrorCode(info, &error);
            if (SUCCEEDED(hr)) hr = FAILED(error) ? error : E_ABORT;
            break;
        }
        if (GetTickCount64() >= until) { hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT); break; }
        Sleep(5);
    }
    DROP(info);
    return hr;
}

static HRESULT stream(IStream *src, Stream **result)
{
    if (!src) return E_OUTOFMEMORY;
    return CreateRandomAccessStreamOverStream(src, BSOS_DEFAULT,
        &stream_id, (void **)result);
}

static HRESULT render(Document *doc, UINT i, BYTE pixel[4], UINT *w, UINT *h, const char **step)
{
    Page *page = NULL;
    IStream *mem = SHCreateMemStream(NULL, 0);
    Stream *target = NULL;
    Action *action = NULL;
    IWICImagingFactory *factory = NULL;
    IWICBitmapDecoder *decoder = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICFormatConverter *bgra = NULL;
    HRESULT hr;
    LARGE_INTEGER zero = {0};
    TRY("output", stream(mem, &target));
    boolean writable = 0;
    TRY("output.writable", target->lpVtbl->get_CanWrite(target, &writable));
    if (!writable) { hr = STG_E_ACCESSDENIED; goto done; }
    TRY("page", doc->lpVtbl->GetPage(doc, i, &page));
    TRY("render", page->lpVtbl->RenderToStreamAsync(page, target, &action));
    TRY("render.wait", wait_for((IUnknown *)action));
    TRY("render.result", action->lpVtbl->GetResults(action));
    TRY("rewind", IStream_Seek(mem, zero, STREAM_SEEK_SET, NULL));
    TRY("wic", CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory, (void **)&factory));
    TRY("image", IWICImagingFactory_CreateDecoderFromStream(factory, mem, NULL, WICDecodeMetadataCacheOnLoad, &decoder));
    TRY("frame", IWICBitmapDecoder_GetFrame(decoder, 0, &frame));
    TRY("size", IWICBitmapFrameDecode_GetSize(frame, w, h));
    TRY("converter", IWICImagingFactory_CreateFormatConverter(factory, &bgra));
    TRY("bgra", IWICFormatConverter_Initialize(bgra, (IWICBitmapSource *)frame,
        &GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, NULL, 0, WICBitmapPaletteTypeCustom));
    WICRect rect = {(INT)(*w / (i ? 2 : 4)), (INT)(*h / 2), 1, 1};
    TRY("sample", IWICFormatConverter_CopyPixels(bgra, &rect, 4, 4, pixel));
done:
    DROP(bgra); DROP(frame); DROP(decoder); DROP(factory);
    DROP(action); DROP(target); DROP(mem); DROP(page);
    return hr;
}

HRESULT decode(const BYTE *bytes, DWORD size, char *out, size_t cap, const char **step)
{
    const WCHAR name[] = L"Windows.Data.Pdf.PdfDocument";
    HSTRING id = NULL;
    Factory *factory = NULL;
    Document *doc = NULL;
    Load *op = NULL;
    IStream *mem = NULL;
    Stream *input = NULL;
    BYTE a[4], b[4];
    UINT count, w, h;
    *step = "RoInitialize";
    HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
    if (FAILED(hr)) return hr;
    TRY("class", WindowsCreateString(name, ARRAYSIZE(name)-1, &id));
    TRY("activate", RoGetActivationFactory(id, &factory_id, (void **)&factory));
    *step = "stream.libraries";
    if (!LoadLibraryExW(L"shlwapi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32) ||
        !LoadLibraryExW(L"shcore.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        hr = HRESULT_FROM_WIN32(GetLastError());
        goto done;
    }
    mem = SHCreateMemStream(bytes, size);
    TRY("input", stream(mem, &input));
    TRY("load", factory->lpVtbl->LoadFromStreamAsync(factory, input, &op));
    TRY("load.wait", wait_for((IUnknown *)op));
    TRY("load.result", op->lpVtbl->GetResults(op, &doc));
    TRY("pages", doc->lpVtbl->get_PageCount(doc, &count));
    sprintf_s(out, cap, "pages=%u", count);
    if (count != 2) { hr = E_FAIL; goto done; }
    hr = render(doc, 0, a, &w, &h, step);
    if (FAILED(hr)) goto done;
    hr = render(doc, 1, b, &w, &h, step);
    if (FAILED(hr)) goto done;
    *step = "pixels";
    sprintf_s(out, cap, "pages=%u left=%u,%u,%u page2=%u,%u,%u size=%ux%u",
        count, a[2], a[1], a[0], b[2], b[1], b[0], w, h);
    if (memcmp(a, "\0\0\xff\xff", 4) || memcmp(b, "\xff\0\0\xff", 4)) hr = E_FAIL;
done:
    DROP(doc); DROP(op); DROP(input); DROP(mem); DROP(factory);
    WindowsDeleteString(id);
    RoUninitialize();
    return hr;
}

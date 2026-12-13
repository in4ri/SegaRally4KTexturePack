/*
 * d3d11.dll add-on for Wanszai's srally_pc.exe (the decompiled Sega Rally port with its
 * own D3D11 renderer): puts the Sega Rally 4K texture pack's 3D textures into the game
 * (replace.inc).
 *
 * Windows loads a program's DLLs from its own folder first, so the game loads this file;
 * it loads the real System32 d3d11.dll and passes every call on, watching only what it
 * needs: the texture sheet's uploads and the binding of the 3D pixel shader.
 *
 * Debug ([debug] trace=1 in d3d11proxy.ini): every 15 s one whole frame is logged (every
 * bind, upload and draw) and the picture plus every texture that is new or was written
 * since the last save go to srallypc_diag\, with the bytecode of every shader.
 */
#define CINTERFACE
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <wincodec.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <math.h>
#include <share.h>
#include "stubs_names.h"

extern void *g_real[REAL_COUNT];

/* ------------------------------------------------------------------ log */
static FILE *g_log;
static CRITICAL_SECTION g_cs;
static wchar_t g_dir[MAX_PATH];        /* folder of this dll (the game folder), with trailing '\' */
static wchar_t g_out[MAX_PATH];        /* srallypc_diag\ */

static void logf_(const char *fmt, ...)
{
    if (!g_log) return;
    EnterCriticalSection(&g_cs);
    va_list ap; va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
    LeaveCriticalSection(&g_cs);
}

/* ------------------------------------------------------- real d3d11 dll */
static HMODULE g_real_mod;
typedef HRESULT (WINAPI *PFN_CreateDevice)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT,
    const D3D_FEATURE_LEVEL *, UINT, UINT, ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
typedef HRESULT (WINAPI *PFN_CreateDeviceAndSwapChain)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT,
    const D3D_FEATURE_LEVEL *, UINT, UINT, const DXGI_SWAP_CHAIN_DESC *, IDXGISwapChain **,
    ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
static PFN_CreateDevice real_CreateDevice;
static PFN_CreateDeviceAndSwapChain real_CreateDeviceAndSwapChain;

static void load_real(void)
{
    wchar_t path[MAX_PATH];
    GetSystemDirectoryW(path, MAX_PATH);
    wcscat_s(path, MAX_PATH, L"\\d3d11.dll");
    g_real_mod = LoadLibraryW(path);
    if (!g_real_mod) return;
    for (int i = 0; i < REAL_COUNT; i++)
        g_real[i] = (void *)GetProcAddress(g_real_mod, g_real_names[i]);
    real_CreateDevice = (PFN_CreateDevice)GetProcAddress(g_real_mod, "D3D11CreateDevice");
    real_CreateDeviceAndSwapChain = (PFN_CreateDeviceAndSwapChain)GetProcAddress(g_real_mod, "D3D11CreateDeviceAndSwapChain");
}

/* ----------------------------------------------------------- hashing */
static unsigned long long fnv64(const void *p, size_t n)
{
    const unsigned char *b = (const unsigned char *)p;
    unsigned long long v = 1469598103934665603ULL;
    while (n--) { v ^= *b++; v *= 1099511628211ULL; }
    return v;
}

/* ------------------------------------------------------- object names */
typedef struct {
    void *p;                 /* resource, view or shader */
    char kind;               /* 'T' texture2d, 'B' buffer, 'S' srv, 'R' rtv, 'P' ps, 'V' vs, 'L' layout */
    int id;
    void *res;               /* for views: the resource */
    char desc[200];
    long writes, writes_total;    /* uploads since the last dump / in all */
    int dumped;
    D3D11_TEXTURE2D_DESC td;
} Obj;
#define MAX_OBJ 8192
static Obj g_obj[MAX_OBJ];
static int g_nobj;
static int g_next_id[128];

static Obj *obj_find(const void *p)
{
    if (!p) return NULL;
    for (int i = g_nobj - 1; i >= 0; i--) if (g_obj[i].p == p) return &g_obj[i];
    return NULL;
}
static Obj *obj_add(void *p, char kind, const char *fmt, ...)
{
    EnterCriticalSection(&g_cs);
    Obj *o = NULL;
    if (g_nobj < MAX_OBJ) {
        o = &g_obj[g_nobj++];
        memset(o, 0, sizeof *o);
        o->p = p; o->kind = kind; o->id = ++g_next_id[(unsigned char)kind];
        va_list ap; va_start(ap, fmt);
        vsnprintf(o->desc, sizeof o->desc, fmt, ap);
        va_end(ap);
    }
    LeaveCriticalSection(&g_cs);
    return o;
}
static const char *obj_name(const void *p, char *buf, size_t n)
{
    Obj *o = obj_find(p);
    if (!p) snprintf(buf, n, "-");
    else if (o) {
        if (o->kind == 'S' || o->kind == 'R') {
            Obj *r = obj_find(o->res);
            if (r) snprintf(buf, n, "%c%d(%c%d %s)", o->kind, o->id, r->kind, r->id, r->desc);
            else snprintf(buf, n, "%c%d(?)", o->kind, o->id);
        } else snprintf(buf, n, "%c%d", o->kind, o->id);
    } else snprintf(buf, n, "?%p", p);
    return buf;
}

/* ------------------------------------------------------ vtable patching */
static void patch(void **vtbl, int idx, void *hook, void **orig)
{
    if (vtbl[idx] == hook) return;
    DWORD old;
    VirtualProtect(&vtbl[idx], sizeof(void *), PAGE_EXECUTE_READWRITE, &old);
    *orig = vtbl[idx];
    vtbl[idx] = hook;
    VirtualProtect(&vtbl[idx], sizeof(void *), old, &old);
}
#define VIDX(T, m) ((int)(offsetof(T##Vtbl, m) / sizeof(void *)))

/* ------------------------------------------------------- global state */
static ID3D11Device *g_dev;
static IDXGISwapChain *g_sc;
static volatile LONG g_trace;            /* 1 = this frame is traced */
static int g_trace_lines;
static long g_frame;
static ULONGLONG g_next_trace, g_last_stats;
static int g_dumps;
static int g_trace_enabled;              /* [debug] trace */

#define TRACE(...) do { if (g_trace && g_trace_lines < 6000) { g_trace_lines++; logf_(__VA_ARGS__); } } while (0)

/* ------------------------------------------------------- DXBC reading */
/* Resource names and bind points from a shader's RDEF chunk ("t0 sheet, t1 paltex ..."). */
static void dxbc_resources(const void *bc, SIZE_T len, char *out, size_t n)
{
    out[0] = 0;
    const unsigned char *b = (const unsigned char *)bc;
    if (len < 32 || memcmp(b, "DXBC", 4)) { snprintf(out, n, "(not DXBC)"); return; }
    unsigned nch = *(const unsigned *)(b + 28);
    for (unsigned c = 0; c < nch && 32 + 4 * c + 4 <= len; c++) {
        unsigned off = *(const unsigned *)(b + 32 + 4 * c);
        if (off + 8 > len || memcmp(b + off, "RDEF", 4)) continue;
        const unsigned char *r = b + off + 8;
        unsigned rlen = *(const unsigned *)(b + off + 4);
        unsigned nres = *(const unsigned *)(r + 8), roff = *(const unsigned *)(r + 12);
        size_t used = 0;
        for (unsigned i = 0; i < nres && roff + 32 * (i + 1) <= rlen; i++) {
            const unsigned *d = (const unsigned *)(r + roff + 32 * i);
            const char *name = d[0] < rlen ? (const char *)(r + d[0]) : "?";
            static const char tc[] = "btts?uuuuuuuu";      /* cbuffer, tbuffer, texture, sampler, uav... */
            char t = d[1] < sizeof tc - 1 ? tc[d[1]] : '?';
            if (d[1] == 0) t = 'b';
            used += snprintf(out + used, n > used ? n - used : 0, "%s%c%u %s", used ? ", " : "", t, d[5], name);
            if (used >= n) break;
        }
        return;
    }
    snprintf(out, n, "(no RDEF)");
}

/* ----------------------------------------------------------- PNG / raw */
static IWICImagingFactory *g_wic;

static int save_png(const wchar_t *path, int w, int h, const unsigned char *px, int gray)
{
    if (!g_wic) {
        CoInitializeEx(NULL, COINIT_MULTITHREADED);
        CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory, (void **)&g_wic);
        if (!g_wic) return 0;
    }
    IWICStream *st = NULL; IWICBitmapEncoder *enc = NULL; IWICBitmapFrameEncode *fr = NULL; IPropertyBag2 *pb = NULL;
    int ok = 0;
    if (FAILED(IWICImagingFactory_CreateStream(g_wic, &st))) goto done;
    if (FAILED(IWICStream_InitializeFromFilename(st, path, GENERIC_WRITE))) goto done;
    if (FAILED(IWICImagingFactory_CreateEncoder(g_wic, &GUID_ContainerFormatPng, NULL, &enc))) goto done;
    if (FAILED(IWICBitmapEncoder_Initialize(enc, (IStream *)st, WICBitmapEncoderNoCache))) goto done;
    if (FAILED(IWICBitmapEncoder_CreateNewFrame(enc, &fr, &pb))) goto done;
    if (FAILED(IWICBitmapFrameEncode_Initialize(fr, pb))) goto done;
    IWICBitmapFrameEncode_SetSize(fr, w, h);
    WICPixelFormatGUID f = gray ? GUID_WICPixelFormat8bppGray : GUID_WICPixelFormat32bppBGRA;
    IWICBitmapFrameEncode_SetPixelFormat(fr, &f);
    UINT stride = gray ? w : w * 4;
    if (FAILED(IWICBitmapFrameEncode_WritePixels(fr, h, stride, stride * h, (BYTE *)px))) goto done;
    if (FAILED(IWICBitmapFrameEncode_Commit(fr))) goto done;
    if (FAILED(IWICBitmapEncoder_Commit(enc))) goto done;
    ok = 1;
done:
    if (pb) IPropertyBag2_Release(pb);
    if (fr) IWICBitmapFrameEncode_Release(fr);
    if (enc) IWICBitmapEncoder_Release(enc);
    if (st) IWICStream_Release(st);
    return ok;
}

static int fmt_bpp(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_A8_UNORM: case DXGI_FORMAT_R8_SINT: return 1;
    case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_SINT: case DXGI_FORMAT_B5G5R5A1_UNORM: case DXGI_FORMAT_B5G6R5_UNORM: return 2;
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_SINT: case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R11G11B10_FLOAT: return 4;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R16G16B16A16_UINT: return 8;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT: return 16;
    default: return 0;
    }
}

static float h2f(unsigned short h)
{
    unsigned s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0 ? ldexpf((float)m, -24) : e == 31 ? 65504.0f : ldexpf((float)(m | 1024), (int)e - 25);
    return s ? -v : v;
}
static unsigned char clamp8(float v) { v = v < 0 ? 0 : v > 1 ? 1 : v; return (unsigned char)(v * 255.0f + 0.5f); }

/* Save one texture (subresource 0 of each array slice): PNG when it is a picture, raw bytes otherwise. */
static void dump_texture(ID3D11DeviceContext *ctx, ID3D11Texture2D *tex, const wchar_t *base)
{
    D3D11_TEXTURE2D_DESC d; ID3D11Texture2D_GetDesc(tex, &d);
    int bpp = fmt_bpp(d.Format);
    if (!bpp) { logf_("  dump: format %d not handled", d.Format); return; }
    ID3D11Texture2D *src = tex, *res = NULL;
    if (d.SampleDesc.Count > 1) {          /* resolve a multisampled picture first */
        D3D11_TEXTURE2D_DESC r = d; r.SampleDesc.Count = 1; r.SampleDesc.Quality = 0; r.BindFlags = 0; r.MiscFlags = 0;
        r.Usage = D3D11_USAGE_DEFAULT; r.CPUAccessFlags = 0; r.MipLevels = 1;
        if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &r, NULL, &res))) return;
        ID3D11DeviceContext_ResolveSubresource(ctx, (ID3D11Resource *)res, 0, (ID3D11Resource *)tex, 0, d.Format);
        src = res; d.SampleDesc.Count = 1; d.MipLevels = 1;
    }
    D3D11_TEXTURE2D_DESC s = d;
    s.Usage = D3D11_USAGE_STAGING; s.BindFlags = 0; s.CPUAccessFlags = D3D11_CPU_ACCESS_READ; s.MiscFlags = 0;
    s.SampleDesc.Count = 1; s.SampleDesc.Quality = 0;
    ID3D11Texture2D *st = NULL;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &s, NULL, &st))) { if (res) ID3D11Texture2D_Release(res); return; }
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)st, (ID3D11Resource *)src);
    for (UINT sl = 0; sl < d.ArraySize; sl++) {
        UINT sub = sl * d.MipLevels;
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)st, sub, D3D11_MAP_READ, 0, &m))) continue;
        wchar_t path[MAX_PATH];
        int W = d.Width, H = d.Height;
        DXGI_FORMAT f = d.Format;
        int rgba8 = f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM ||
                    f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8X8_UNORM || f == DXGI_FORMAT_R10G10B10A2_UNORM ||
                    f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R11G11B10_FLOAT;
        if (rgba8) {
            unsigned char *px = (unsigned char *)malloc((size_t)W * H * 4);
            for (int y = 0; y < H; y++) {
                const unsigned char *r = (const unsigned char *)m.pData + (size_t)y * m.RowPitch;
                unsigned char *o = px + (size_t)y * W * 4;          /* BGRA out */
                for (int x = 0; x < W; x++) {
                    const unsigned char *p = r + (size_t)x * bpp;
                    if (f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) { o[x*4] = p[2]; o[x*4+1] = p[1]; o[x*4+2] = p[0]; o[x*4+3] = p[3]; }
                    else if (f == DXGI_FORMAT_R10G10B10A2_UNORM) {
                        unsigned v = *(const unsigned *)p;
                        o[x*4+2] = (unsigned char)((v & 1023) >> 2); o[x*4+1] = (unsigned char)(((v >> 10) & 1023) >> 2);
                        o[x*4] = (unsigned char)(((v >> 20) & 1023) >> 2); o[x*4+3] = (unsigned char)((v >> 30) * 85);
                    } else if (f == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                        const unsigned short *q = (const unsigned short *)p;
                        o[x*4+2] = clamp8(h2f(q[0])); o[x*4+1] = clamp8(h2f(q[1])); o[x*4] = clamp8(h2f(q[2])); o[x*4+3] = clamp8(h2f(q[3]));
                    } else if (f == DXGI_FORMAT_R11G11B10_FLOAT) {
                        o[x*4] = o[x*4+1] = o[x*4+2] = 128; o[x*4+3] = 255;
                    } else { memcpy(o + x * 4, p, 4); if (f == DXGI_FORMAT_B8G8R8X8_UNORM) o[x*4+3] = 255; }
                }
            }
            if (wcsstr(base, L"_screen")) for (size_t i = 0; i < (size_t)W * H; i++) px[i * 4 + 3] = 255;   /* the screen: as seen */
            swprintf_s(path, MAX_PATH, L"%s_s%u.png", base, sl);
            save_png(path, W, H, px, 0);
            free(px);
        } else {
            /* raw rows, plus a grey preview of the low byte (scaled up when every value is <= 15) */
            size_t rowb = (size_t)W * bpp;
            unsigned char *raw = (unsigned char *)malloc(rowb * H), *g = (unsigned char *)malloc((size_t)W * H);
            unsigned mx = 0;
            for (int y = 0; y < H; y++) {
                memcpy(raw + rowb * y, (const unsigned char *)m.pData + (size_t)y * m.RowPitch, rowb);
                for (int x = 0; x < W; x++) { unsigned v = raw[rowb * y + (size_t)x * bpp]; if (v > mx) mx = v; }
            }
            int k = mx <= 15 ? 17 : 1;
            for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) g[(size_t)y * W + x] = (unsigned char)(raw[rowb * y + (size_t)x * bpp] * k);
            swprintf_s(path, MAX_PATH, L"%s_s%u.raw", base, sl);
            FILE *fo = NULL;
            if (!_wfopen_s(&fo, path, L"wb") && fo) { fwrite(raw, 1, rowb * H, fo); fclose(fo); }
            swprintf_s(path, MAX_PATH, L"%s_s%u_preview.png", base, sl);
            save_png(path, W, H, g, 1);
            free(raw); free(g);
        }
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)st, sub);
    }
    ID3D11Texture2D_Release(st);
    if (res) ID3D11Texture2D_Release(res);
}

/* ------------------------------------------------- texture replacement */
#include "replace.inc"

/* views of the texture sheets: which sheet a bound SRV shows */
typedef struct { void *srv; int sheet; } SheetView;
static SheetView g_sheet_views[16];
static int g_nsheet_views;
static int sheet_of_view(const void *srv)
{
    for (int i = 0; i < g_nsheet_views; i++) if (srv && g_sheet_views[i].srv == srv) return g_sheet_views[i].sheet;
    return -1;
}

/* ------------------------------------------------------- device hooks */
static HRESULT (STDMETHODCALLTYPE *o_CreateTexture2D)(ID3D11Device *, const D3D11_TEXTURE2D_DESC *, const D3D11_SUBRESOURCE_DATA *, ID3D11Texture2D **);
static HRESULT (STDMETHODCALLTYPE *o_CreateBuffer)(ID3D11Device *, const D3D11_BUFFER_DESC *, const D3D11_SUBRESOURCE_DATA *, ID3D11Buffer **);
static HRESULT (STDMETHODCALLTYPE *o_CreateSRV)(ID3D11Device *, ID3D11Resource *, const D3D11_SHADER_RESOURCE_VIEW_DESC *, ID3D11ShaderResourceView **);
static HRESULT (STDMETHODCALLTYPE *o_CreateRTV)(ID3D11Device *, ID3D11Resource *, const D3D11_RENDER_TARGET_VIEW_DESC *, ID3D11RenderTargetView **);
static HRESULT (STDMETHODCALLTYPE *o_CreateVertexShader)(ID3D11Device *, const void *, SIZE_T, ID3D11ClassLinkage *, ID3D11VertexShader **);
static HRESULT (STDMETHODCALLTYPE *o_CreateInputLayout)(ID3D11Device *, const D3D11_INPUT_ELEMENT_DESC *, UINT, const void *, SIZE_T, ID3D11InputLayout **);

/* 2D tile layers: HUD / menu art */
#include "hud.inc"

static HRESULT STDMETHODCALLTYPE h_CreateTexture2D(ID3D11Device *dv, const D3D11_TEXTURE2D_DESC *d, const D3D11_SUBRESOURCE_DATA *init, ID3D11Texture2D **out)
{
    HRESULT hr = o_CreateTexture2D(dv, d, init, out);
    if (SUCCEEDED(hr) && out && *out && d->Usage != D3D11_USAGE_STAGING) {
        Obj *o = obj_add(*out, 'T', "%ux%u fmt%d mips%u arr%u use%d bind0x%x cpu0x%x misc0x%x ms%u%s",
                         d->Width, d->Height, d->Format, d->MipLevels, d->ArraySize, d->Usage, d->BindFlags,
                         d->CPUAccessFlags, d->MiscFlags, d->SampleDesc.Count, init ? " init" : "");
        if (o) { o->td = *d; if (init) o->writes = 1; }
        logf_("CreateTexture2D T%d %s", o ? o->id : -1, o ? o->desc : "");
        sheet_created(*out, d, init);
        atlas_created(*out, d, init);
        hud_texture_created(*out, d);
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CreateBuffer(ID3D11Device *dv, const D3D11_BUFFER_DESC *d, const D3D11_SUBRESOURCE_DATA *init, ID3D11Buffer **out)
{
    HRESULT hr = o_CreateBuffer(dv, d, init, out);
    if (SUCCEEDED(hr) && out && *out && d->Usage != D3D11_USAGE_STAGING) {
        Obj *o = obj_add(*out, 'B', "buf %u bytes use%d bind0x%x cpu0x%x misc0x%x stride%u%s", d->ByteWidth, d->Usage,
                         d->BindFlags, d->CPUAccessFlags, d->MiscFlags, d->StructureByteStride, init ? " init" : "");
        logf_("CreateBuffer B%d %s", o ? o->id : -1, o ? o->desc : "");
        if ((g_cap.port_textures || g_trace_enabled) && init && init->pSysMem && (d->BindFlags & D3D11_BIND_VERTEX_BUFFER) &&
            d->ByteWidth >= (1u << 20)) {
            D3D11_BOX all = { 0, 0, 0, d->ByteWidth, 1, 1 };    /* the 3D data it starts with: port textures in use */
            capture_vertices(&all, init->pSysMem);
        }
        vbm_created(*out, d, init);
        if (g_trace_enabled && init && init->pSysMem && (d->BindFlags & D3D11_BIND_VERTEX_BUFFER) && d->ByteWidth >= (16u << 20)) {
            wchar_t path[MAX_PATH];                 /* debug: the 3D vertex data the game starts with */
            CreateDirectoryW(g_out, NULL);
            swprintf_s(path, MAX_PATH, L"%sB%d_init.bin", g_out, o ? o->id : 0);
            FILE *f = NULL;
            if (!_wfopen_s(&f, path, L"wb") && f) { fwrite(init->pSysMem, 1, d->ByteWidth, f); fclose(f); }
        }
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CreateSRV(ID3D11Device *dv, ID3D11Resource *r, const D3D11_SHADER_RESOURCE_VIEW_DESC *d, ID3D11ShaderResourceView **out)
{
    HRESULT hr = o_CreateSRV(dv, r, d, out);
    if (SUCCEEDED(hr) && out && *out) {
        Obj *o = obj_add(*out, 'S', "srv fmt%d dim%d", d ? d->Format : -1, d ? d->ViewDimension : -1);
        if (o) o->res = r;
        char b[256]; logf_("CreateSRV %s %s", obj_name(*out, b, sizeof b), o ? o->desc : "");
        int si = sheet_index(r);
        if (si >= 0 && g_nsheet_views < 16) { g_sheet_views[g_nsheet_views].srv = *out; g_sheet_views[g_nsheet_views++].sheet = si; }
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CreateRTV(ID3D11Device *dv, ID3D11Resource *r, const D3D11_RENDER_TARGET_VIEW_DESC *d, ID3D11RenderTargetView **out)
{
    HRESULT hr = o_CreateRTV(dv, r, d, out);
    if (SUCCEEDED(hr) && out && *out) {
        Obj *o = obj_add(*out, 'R', "rtv fmt%d", d ? d->Format : -1);
        if (o) o->res = r;
        char b[256]; logf_("CreateRTV %s", obj_name(*out, b, sizeof b));
    }
    return hr;
}
static void save_shader(char kind, int id, const void *bc, SIZE_T len)
{
    if (!g_trace_enabled) return;
    wchar_t path[MAX_PATH];
    CreateDirectoryW(g_out, NULL);
    swprintf_s(path, MAX_PATH, L"%sshaders", g_out);
    CreateDirectoryW(path, NULL);
    swprintf_s(path, MAX_PATH, L"%sshaders\\%c%d_%016llx.dxbc", g_out, kind, id, fnv64(bc, len));
    FILE *f = NULL;
    if (!_wfopen_s(&f, path, L"wb") && f) { fwrite(bc, 1, len, f); fclose(f); }
}
static HRESULT STDMETHODCALLTYPE h_CreatePixelShader(ID3D11Device *dv, const void *bc, SIZE_T len, ID3D11ClassLinkage *cl, ID3D11PixelShader **out)
{
    HRESULT hr = o_CreatePixelShader(dv, bc, len, cl, out);
    if (SUCCEEDED(hr) && out && *out) {
        char res[600]; dxbc_resources(bc, len, res, sizeof res);
        Obj *o = obj_add(*out, 'P', "ps %zu bytes %016llx [%s]", (size_t)len, fnv64(bc, len), res);
        /* the 3D scene shader: the one reading the texture sheet through the colour tables */
        int scene = strstr(res, " sheet") && strstr(res, "lumatex") && strstr(res, "coltex") && strstr(res, "cxtex");
        if (scene) { g_scene_ps = *out; g_scene_ps_hash = fnv64(bc, len); }
        if (strstr(res, "t1 layer") && !strstr(res, "t0 ")) g_layer_ps = *out;   /* plain layer copy (2D filter off) */
        logf_("CreatePixelShader P%d %s%s", o ? o->id : -1, o ? o->desc : "", scene ? "  <== 3D scene shader" : "");
        if (o) save_shader('P', o->id, bc, len);
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CreateVertexShader(ID3D11Device *dv, const void *bc, SIZE_T len, ID3D11ClassLinkage *cl, ID3D11VertexShader **out)
{
    HRESULT hr = o_CreateVertexShader(dv, bc, len, cl, out);
    if (SUCCEEDED(hr) && out && *out) {
        char res[600]; dxbc_resources(bc, len, res, sizeof res);
        Obj *o = obj_add(*out, 'V', "vs %zu bytes %016llx [%s]", (size_t)len, fnv64(bc, len), res);
        logf_("CreateVertexShader V%d %s", o ? o->id : -1, o ? o->desc : "");
        if (o) save_shader('V', o->id, bc, len);
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CreateInputLayout(ID3D11Device *dv, const D3D11_INPUT_ELEMENT_DESC *e, UINT n, const void *bc, SIZE_T bclen, ID3D11InputLayout **out)
{
    HRESULT hr = o_CreateInputLayout(dv, e, n, bc, bclen, out);
    if (SUCCEEDED(hr) && out && *out) {
        char s[1500]; size_t u = 0; s[0] = 0;
        for (UINT i = 0; i < n && u < sizeof s; i++)
            u += snprintf(s + u, sizeof s - u, "%s%s%u f%d slot%u off%d %s", i ? "; " : "", e[i].SemanticName, e[i].SemanticIndex,
                          e[i].Format, e[i].InputSlot, (int)e[i].AlignedByteOffset, e[i].InputSlotClass ? "inst" : "vtx");
        Obj *o = obj_add(*out, 'L', "layout %u", n);
        logf_("CreateInputLayout L%d: %s", o ? o->id : -1, s);
    }
    return hr;
}

/* ------------------------------------------------------ context wrapper */
extern void *g_ctx_thunks[NTHUNK];
typedef struct { void **vtbl; ID3D11DeviceContext *real; } CtxWrap;
static void *g_ctx_vtbl[NTHUNK];
static CtxWrap g_wrap;
#define REAL(c) (((CtxWrap *)(c))->real)

static const IID *g_ctx_iids[] = {
    &IID_IUnknown, &IID_ID3D11DeviceChild, &IID_ID3D11DeviceContext, &IID_ID3D11DeviceContext1,
    &IID_ID3D11DeviceContext2, &IID_ID3D11DeviceContext3, &IID_ID3D11DeviceContext4,
};
static HRESULT STDMETHODCALLTYPE w_QueryInterface(ID3D11DeviceContext *c, REFIID iid, void **out)
{
    HRESULT hr = REAL(c)->lpVtbl->QueryInterface(REAL(c), iid, out);
    if (SUCCEEDED(hr) && out && *out == (void *)REAL(c))
        for (size_t i = 0; i < sizeof g_ctx_iids / sizeof *g_ctx_iids; i++)
            if (IsEqualIID(iid, g_ctx_iids[i])) { *out = c; break; }
    return hr;
}
static ULONG STDMETHODCALLTYPE w_AddRef(ID3D11DeviceContext *c) { return REAL(c)->lpVtbl->AddRef(REAL(c)); }
static ULONG STDMETHODCALLTYPE w_Release(ID3D11DeviceContext *c) { return REAL(c)->lpVtbl->Release(REAL(c)); }

static void *g_ps, *g_vs;
static void *g_ps_srv[16];

static void count_write(void *res)
{
    if (!g_trace_enabled) return;
    Obj *o = obj_find(res);
    if (o) { o->writes++; o->writes_total++; }
}

static void STDMETHODCALLTYPE w_PSSetShader(ID3D11DeviceContext *c, ID3D11PixelShader *ps, ID3D11ClassInstance *const *ci, UINT n)
{
    g_ps = ps;
    if (g_trace) { char b[64]; TRACE("  PSSetShader %s", obj_name(ps, b, sizeof b)); }
    if (ps && ps == g_scene_ps) {
        rep_tick(REAL(c));
        if (rep_bind(REAL(c))) return;
    }
    g_rep_bound = 0;
    ID3D11DeviceContext_PSSetShader(REAL(c), ps, ci, n);
}
static void STDMETHODCALLTYPE w_VSSetShader(ID3D11DeviceContext *c, ID3D11VertexShader *vs, ID3D11ClassInstance *const *ci, UINT n)
{
    g_vs = vs;
    if (g_trace) { char b[64]; TRACE("  VSSetShader %s", obj_name(vs, b, sizeof b)); }
    ID3D11DeviceContext_VSSetShader(REAL(c), vs, ci, n);
}
static void STDMETHODCALLTYPE w_PSSetShaderResources(ID3D11DeviceContext *c, UINT start, UINT n, ID3D11ShaderResourceView *const *v)
{
    for (UINT i = 0; i < n && start + i < 16; i++) g_ps_srv[start + i] = v ? v[i] : NULL;
    if (g_trace) for (UINT i = 0; i < n; i++) { char b[300]; TRACE("  PS t%u = %s", start + i, obj_name(v ? v[i] : NULL, b, sizeof b)); }
    ID3D11DeviceContext_PSSetShaderResources(REAL(c), start, n, v);
    if (start == 0 && n > 0 && v && v[0]) {             /* which texture sheet the 3D will read */
        int si = sheet_of_view(v[0]);
        if (si >= 0) { g_bound_sheet = si; rep_bind_slotmap(REAL(c)); }
    }
}
static void STDMETHODCALLTYPE w_VSSetShaderResources(ID3D11DeviceContext *c, UINT start, UINT n, ID3D11ShaderResourceView *const *v)
{
    if (g_trace) for (UINT i = 0; i < n; i++) { char b[300]; TRACE("  VS t%u = %s", start + i, obj_name(v ? v[i] : NULL, b, sizeof b)); }
    ID3D11DeviceContext_VSSetShaderResources(REAL(c), start, n, v);
}
static void STDMETHODCALLTYPE w_IASetVertexBuffers(ID3D11DeviceContext *c, UINT slot, UINT n, ID3D11Buffer *const *vb, const UINT *st, const UINT *off)
{
    if (slot == 0 && n > 0) { g_vb0 = vb ? vb[0] : NULL; g_vb0_off = off ? off[0] : 0; }
    if (g_trace_enabled) {                     /* debug: each distinct buffer/stride once */
        static void *seen_b[64]; static UINT seen_s[64]; static int nseen;
        for (UINT i = 0; i < n && vb; i++) {
            int k = 0;
            while (k < nseen && !(seen_b[k] == vb[i] && seen_s[k] == (st ? st[i] : 0))) k++;
            if (k == nseen && nseen < 64) {
                seen_b[nseen] = vb[i]; seen_s[nseen++] = st ? st[i] : 0;
                char b[64]; logf_("IASetVertexBuffers slot %u = %s stride %u offset %u", slot + i, obj_name(vb[i], b, sizeof b), st ? st[i] : 0, off ? off[i] : 0);
            }
        }
    }
    ID3D11DeviceContext_IASetVertexBuffers(REAL(c), slot, n, vb, st, off);
}
static void STDMETHODCALLTYPE w_OMSetRenderTargets(ID3D11DeviceContext *c, UINT n, ID3D11RenderTargetView *const *rt, ID3D11DepthStencilView *ds)
{
    if (g_trace) { char b[300]; TRACE("  OMSetRenderTargets n%u rt0=%s ds=%p", n, obj_name(n && rt ? rt[0] : NULL, b, sizeof b), (void *)ds); }
    ID3D11DeviceContext_OMSetRenderTargets(REAL(c), n, rt, ds);
}
static void STDMETHODCALLTYPE w_UpdateSubresource(ID3D11DeviceContext *c, ID3D11Resource *dst, UINT sub, const D3D11_BOX *box, const void *src, UINT rp, UINT dp)
{
    if ((g_cap.port_textures || g_trace_enabled) && box && dst) {   /* 3D data: which port textures are used */
        D3D11_RESOURCE_DIMENSION dim; ID3D11Resource_GetType(dst, &dim);
        if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) capture_vertices(box, src);
    }
    if (dst && dst == (ID3D11Resource *)g_vbm_buf && sub == 0) vbm_update(box, src);
    int si = sheet_index(dst);
    if (si >= 0 && sub == 0) {
        sheet_update(si, box, src, rp);
        static int logged; if (logged++ < 8) logf_("sheet %d upload: %s", si, box ? "part" : "whole");
    }
    count_write(dst);
    if (g_trace) {
        char b[64];
        if (box) TRACE("  UpdateSubresource %s sub%u box %u,%u-%u,%u rp%u", obj_name(dst, b, sizeof b), sub, box->left, box->top, box->right, box->bottom, rp);
        else TRACE("  UpdateSubresource %s sub%u whole rp%u", obj_name(dst, b, sizeof b), sub, rp);
    }
    src = hud_layer_upload(REAL(c), dst, sub, box, src, &rp);     /* HUD art: replaced squares cleared */
    ID3D11DeviceContext_UpdateSubresource(REAL(c), dst, sub, box, src, rp, dp);
}
static void STDMETHODCALLTYPE w_UpdateSubresource1(ID3D11DeviceContext1 *c, ID3D11Resource *dst, UINT sub, const D3D11_BOX *box, const void *src, UINT rp, UINT dp, UINT flags)
{
    int si = sheet_index(dst);
    if (si >= 0 && sub == 0) sheet_update(si, box, src, rp);
    count_write(dst);
    if (g_trace) { char b[64]; TRACE("  UpdateSubresource1 %s sub%u %s", obj_name(dst, b, sizeof b), sub, box ? "box" : "whole"); }
    ID3D11DeviceContext1_UpdateSubresource1((ID3D11DeviceContext1 *)REAL(c), dst, sub, box, src, rp, dp, flags);
}
static HRESULT STDMETHODCALLTYPE w_Map(ID3D11DeviceContext *c, ID3D11Resource *r, UINT sub, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE *m)
{
    if (type != D3D11_MAP_READ) count_write(r);
    if (g_trace) { char b[64]; TRACE("  Map %s sub%u type%d", obj_name(r, b, sizeof b), sub, type); }
    return ID3D11DeviceContext_Map(REAL(c), r, sub, type, flags, m);
}
static void STDMETHODCALLTYPE w_CopySubresourceRegion(ID3D11DeviceContext *c, ID3D11Resource *dst, UINT ds, UINT x, UINT y, UINT z, ID3D11Resource *src, UINT ss, const D3D11_BOX *box)
{
    int si = sheet_index(dst);
    if (si >= 0) InterlockedExchange(&g_sheet_readback[si], 1);
    count_write(dst);
    if (g_trace) { char a[64], b[64]; TRACE("  CopySubresourceRegion %s sub%u at %u,%u <- %s sub%u", obj_name(dst, a, sizeof a), ds, x, y, obj_name(src, b, sizeof b), ss); }
    ID3D11DeviceContext_CopySubresourceRegion(REAL(c), dst, ds, x, y, z, src, ss, box);
}
static void STDMETHODCALLTYPE w_CopyResource(ID3D11DeviceContext *c, ID3D11Resource *dst, ID3D11Resource *src)
{
    int si = sheet_index(dst);
    if (si >= 0) InterlockedExchange(&g_sheet_readback[si], 1);
    count_write(dst);
    if (g_trace) { char a[64], b[64]; TRACE("  CopyResource %s <- %s", obj_name(dst, a, sizeof a), obj_name(src, b, sizeof b)); }
    ID3D11DeviceContext_CopyResource(REAL(c), dst, src);
}
static void trace_draw(const char *what, UINT a, UINT b2, UINT c2)
{
    if (!g_trace) return;
    char p[64], v[64], t[4][300];
    for (int i = 0; i < 4; i++) obj_name(g_ps_srv[i], t[i], sizeof t[i]);
    TRACE("  %s %u %u %u  ps=%s vs=%s  t0=%s t1=%s t2=%s t3=%s", what, a, b2, c2, obj_name(g_ps, p, sizeof p),
          obj_name(g_vs, v, sizeof v), t[0], t[1], t[2], t[3]);
}
static void STDMETHODCALLTYPE w_Draw(ID3D11DeviceContext *c, UINT n, UINT start)
{
    trace_draw("Draw", n, start, 0);
    if (g_ps && g_ps == g_scene_ps) capture_draw(n, start);
    ID3D11DeviceContext_Draw(REAL(c), n, start);
    if (g_nlayers && g_ps != g_scene_ps) {
        /* 2D filter on: the layer (or its upscaled copy) is t0 of a shader with COLOR0;
           2D filter off: the layer is t1 of the plain copy shader (SV_Position, TEXCOORD0) */
        if (g_ps == g_layer_ps) { if (g_ps_srv[1]) hud_after_draw(REAL(c), (ID3D11ShaderResourceView *)g_ps_srv[1], 0, n, start); }
        else if (g_ps_srv[0]) hud_after_draw(REAL(c), (ID3D11ShaderResourceView *)g_ps_srv[0], 1, n, start);
    }
}
static void STDMETHODCALLTYPE w_DrawIndexed(ID3D11DeviceContext *c, UINT n, UINT start, INT base)
{ trace_draw("DrawIndexed", n, start, (UINT)base); ID3D11DeviceContext_DrawIndexed(REAL(c), n, start, base); }
static void STDMETHODCALLTYPE w_DrawInstanced(ID3D11DeviceContext *c, UINT n, UINT inst, UINT start, UINT sinst)
{ trace_draw("DrawInstanced", n, inst, start); if (g_ps && g_ps == g_scene_ps) capture_draw(n, start); ID3D11DeviceContext_DrawInstanced(REAL(c), n, inst, start, sinst); }
static void STDMETHODCALLTYPE w_DrawIndexedInstanced(ID3D11DeviceContext *c, UINT n, UINT inst, UINT start, INT base, UINT sinst)
{ trace_draw("DrawIndexedInstanced", n, inst, start); ID3D11DeviceContext_DrawIndexedInstanced(REAL(c), n, inst, start, base, sinst); }
static void STDMETHODCALLTYPE w_DrawInstancedIndirect(ID3D11DeviceContext *c, ID3D11Buffer *b, UINT off)
{ trace_draw("DrawInstancedIndirect", off, 0, 0); ID3D11DeviceContext_DrawInstancedIndirect(REAL(c), b, off); }
static void STDMETHODCALLTYPE w_DrawIndexedInstancedIndirect(ID3D11DeviceContext *c, ID3D11Buffer *b, UINT off)
{ trace_draw("DrawIndexedInstancedIndirect", off, 0, 0); ID3D11DeviceContext_DrawIndexedInstancedIndirect(REAL(c), b, off); }
static void STDMETHODCALLTYPE w_DrawAuto(ID3D11DeviceContext *c)
{ trace_draw("DrawAuto", 0, 0, 0); ID3D11DeviceContext_DrawAuto(REAL(c)); }

static void init_wrapper(ID3D11DeviceContext *real)
{
    memcpy(g_ctx_vtbl, g_ctx_thunks, sizeof g_ctx_vtbl);
#define OVR(m, f) g_ctx_vtbl[VIDX(ID3D11DeviceContext, m)] = (void *)(f)
    OVR(QueryInterface, w_QueryInterface);
    OVR(AddRef, w_AddRef);
    OVR(Release, w_Release);
    OVR(PSSetShader, w_PSSetShader);
    OVR(VSSetShader, w_VSSetShader);
    OVR(PSSetShaderResources, w_PSSetShaderResources);
    OVR(VSSetShaderResources, w_VSSetShaderResources);
    OVR(OMSetRenderTargets, w_OMSetRenderTargets);
    OVR(IASetVertexBuffers, w_IASetVertexBuffers);
    OVR(Draw, w_Draw);
    OVR(DrawIndexed, w_DrawIndexed);
    OVR(DrawInstanced, w_DrawInstanced);
    OVR(DrawIndexedInstanced, w_DrawIndexedInstanced);
    OVR(DrawInstancedIndirect, w_DrawInstancedIndirect);
    OVR(DrawIndexedInstancedIndirect, w_DrawIndexedInstancedIndirect);
    OVR(DrawAuto, w_DrawAuto);
    OVR(UpdateSubresource, w_UpdateSubresource);
    OVR(Map, w_Map);
    OVR(CopySubresourceRegion, w_CopySubresourceRegion);
    OVR(CopyResource, w_CopyResource);
    g_ctx_vtbl[(int)(offsetof(ID3D11DeviceContext1Vtbl, UpdateSubresource1) / sizeof(void *))] = (void *)w_UpdateSubresource1;
#undef OVR
    g_wrap.vtbl = g_ctx_vtbl;
    g_wrap.real = real;
}
static void wrap_out(void **pp)
{
    if (pp && *pp && g_wrap.real && *pp == (void *)g_wrap.real) *pp = &g_wrap;
}

/* ------------------------------------------- device: hand out the wrapper */
static void (STDMETHODCALLTYPE *o_GetImmediateContext)(ID3D11Device *, ID3D11DeviceContext **);
static void (STDMETHODCALLTYPE *o_GetImmediateContext1)(ID3D11Device1 *, ID3D11DeviceContext1 **);
static void (STDMETHODCALLTYPE *o_GetImmediateContext2)(ID3D11Device2 *, ID3D11DeviceContext2 **);
static void (STDMETHODCALLTYPE *o_GetImmediateContext3)(ID3D11Device3 *, ID3D11DeviceContext3 **);
static void STDMETHODCALLTYPE h_GetImmediateContext(ID3D11Device *d, ID3D11DeviceContext **out)
{ o_GetImmediateContext(d, out); wrap_out((void **)out); }
static void STDMETHODCALLTYPE h_GetImmediateContext1(ID3D11Device1 *d, ID3D11DeviceContext1 **out)
{ o_GetImmediateContext1(d, out); wrap_out((void **)out); }
static void STDMETHODCALLTYPE h_GetImmediateContext2(ID3D11Device2 *d, ID3D11DeviceContext2 **out)
{ o_GetImmediateContext2(d, out); wrap_out((void **)out); }
static void STDMETHODCALLTYPE h_GetImmediateContext3(ID3D11Device3 *d, ID3D11DeviceContext3 **out)
{ o_GetImmediateContext3(d, out); wrap_out((void **)out); }

/* ------------------------------------------------------------ frames */
static void stats(void)
{
    ULONGLONG now = GetTickCount64();
    if (now - g_last_stats < 10000) return;
    g_last_stats = now;
    char line[4000]; size_t u = 0; line[0] = 0;
    for (int i = 0; i < g_nobj && u < sizeof line - 80; i++)
        if (g_obj[i].writes_total && (g_obj[i].kind == 'T' || g_obj[i].kind == 'B'))
            u += snprintf(line + u, sizeof line - u, " %c%d:%ld", g_obj[i].kind, g_obj[i].id, g_obj[i].writes_total);
    logf_("stats: frame %ld; uploads so far per resource:%s", g_frame, line);
}

static void do_dumps(ID3D11DeviceContext *ctx)
{
    if (g_dumps >= 40) return;
    g_dumps++;
    wchar_t base[MAX_PATH];
    CreateDirectoryW(g_out, NULL);
    /* the picture */
    ID3D11Texture2D *bb = NULL;
    if (g_sc && SUCCEEDED(IDXGISwapChain_GetBuffer(g_sc, 0, &IID_ID3D11Texture2D, (void **)&bb)) && bb) {
        swprintf_s(base, MAX_PATH, L"%sd%02d_screen", g_out, g_dumps);
        dump_texture(ctx, bb, base);
        ID3D11Texture2D_Release(bb);
    }
    /* textures that are new or were written since the last dump (inputs only, not render targets) */
    int n = 0;
    for (int i = 0; i < g_nobj; i++) {
        Obj *o = &g_obj[i];
        if (o->kind != 'T' || (o->td.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL))) continue;
        if (!(o->td.BindFlags & D3D11_BIND_SHADER_RESOURCE)) continue;
        if (o->dumped && !o->writes) continue;
        if ((size_t)o->td.Width * o->td.Height > 4096u * 4096u) continue;
        swprintf_s(base, MAX_PATH, L"%sd%02d_T%d_%ux%u_f%d", g_out, g_dumps, o->id, o->td.Width, o->td.Height, o->td.Format);
        dump_texture(ctx, (ID3D11Texture2D *)o->p, base);
        o->dumped = 1; o->writes = 0; n++;
    }
    logf_("dump %d: picture + %d textures", g_dumps, n);
}

/* debug: [debug] trace_ms = time between traced frames (default 15000);
   shots_ms = also save just the screen this often (sNNN_screen.png, up to 300) */
static int g_trace_ms = 15000, g_shot_ms, g_shots;
static ULONGLONG g_next_shot;

static HRESULT (STDMETHODCALLTYPE *o_Present)(IDXGISwapChain *, UINT, UINT);
static HRESULT STDMETHODCALLTYPE h_Present(IDXGISwapChain *sc, UINT sync, UINT flags)
{
    g_frame++;
    ULONGLONG now = GetTickCount64();
    if (g_shot_ms && now >= g_next_shot && g_shots < 300) {
        g_next_shot = now + g_shot_ms;
        ID3D11Texture2D *bb = NULL;
        if (SUCCEEDED(IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D11Texture2D, (void **)&bb)) && bb) {
            wchar_t base[MAX_PATH];
            CreateDirectoryW(g_out, NULL);
            swprintf_s(base, MAX_PATH, L"%ss%03d_screen", g_out, ++g_shots);
            dump_texture(g_wrap.real, bb, base);
            ID3D11Texture2D_Release(bb);
        }
    }
    if (g_trace) {
        do_dumps(g_wrap.real);
        logf_("==== end of traced frame %ld (%d lines)", g_frame, g_trace_lines);
        InterlockedExchange(&g_trace, 0);
        g_next_trace = now + g_trace_ms;
    } else if (g_next_trace && now >= g_next_trace) {
        g_trace_lines = 0;
        logf_("==== traced frame %ld begins", g_frame + 1);
        InterlockedExchange(&g_trace, 1);
    }
    stats();
    return o_Present(sc, sync, flags);
}

/* --------------------------------------------------------- installing */
static void hook_device(ID3D11Device *dev)
{
    g_dev = dev;
    { static int hud_started; if (!hud_started++) hud_start(); }
    ID3D11DeviceContext *ctx = NULL;
    ID3D11Device_GetImmediateContext(dev, &ctx);
    if (ctx) { init_wrapper(ctx); ID3D11DeviceContext_Release(ctx); }
    void **v = *(void ***)dev;
    patch(v, VIDX(ID3D11Device, CreateTexture2D), (void *)h_CreateTexture2D, (void **)&o_CreateTexture2D);
    patch(v, VIDX(ID3D11Device, CreateBuffer), (void *)h_CreateBuffer, (void **)&o_CreateBuffer);
    patch(v, VIDX(ID3D11Device, CreateShaderResourceView), (void *)h_CreateSRV, (void **)&o_CreateSRV);
    patch(v, VIDX(ID3D11Device, CreateRenderTargetView), (void *)h_CreateRTV, (void **)&o_CreateRTV);
    patch(v, VIDX(ID3D11Device, CreatePixelShader), (void *)h_CreatePixelShader, (void **)&o_CreatePixelShader);
    patch(v, VIDX(ID3D11Device, CreateVertexShader), (void *)h_CreateVertexShader, (void **)&o_CreateVertexShader);
    patch(v, VIDX(ID3D11Device, CreateInputLayout), (void *)h_CreateInputLayout, (void **)&o_CreateInputLayout);
    patch(v, VIDX(ID3D11Device, GetImmediateContext), (void *)h_GetImmediateContext, (void **)&o_GetImmediateContext);
    ID3D11Device1 *d1 = NULL; ID3D11Device2 *d2 = NULL; ID3D11Device3 *d3 = NULL;
    if (SUCCEEDED(ID3D11Device_QueryInterface(dev, &IID_ID3D11Device1, (void **)&d1)) && d1) {
        void **v1 = *(void ***)d1;
        if (v1 != v) patch(v1, VIDX(ID3D11Device, GetImmediateContext), (void *)h_GetImmediateContext, (void **)&o_GetImmediateContext);
        patch(v1, VIDX(ID3D11Device1, GetImmediateContext1), (void *)h_GetImmediateContext1, (void **)&o_GetImmediateContext1);
        ID3D11Device1_Release(d1);
    }
    if (SUCCEEDED(ID3D11Device_QueryInterface(dev, &IID_ID3D11Device2, (void **)&d2)) && d2) {
        patch(*(void ***)d2, VIDX(ID3D11Device2, GetImmediateContext2), (void *)h_GetImmediateContext2, (void **)&o_GetImmediateContext2);
        ID3D11Device2_Release(d2);
    }
    if (SUCCEEDED(ID3D11Device_QueryInterface(dev, &IID_ID3D11Device3, (void **)&d3)) && d3) {
        patch(*(void ***)d3, VIDX(ID3D11Device3, GetImmediateContext3), (void *)h_GetImmediateContext3, (void **)&o_GetImmediateContext3);
        ID3D11Device3_Release(d3);
    }
    logf_("wrapped immediate context %p", (void *)g_wrap.real);
    rep_start();
}

/* debug: [debug] autoplay=1 - press Enter through the menus, then hold accelerate (Up) with
   some steering, so a race (and its HUD) is on screen without anyone playing. Keys go to the
   game's window as ordinary key messages. */
static HWND g_game_wnd;
static BOOL CALLBACK find_wnd(HWND h, LPARAM lp)
{
    DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(h)) { *(HWND *)lp = h; return FALSE; }
    return TRUE;
}
static void send_key(UINT vk, int down)
{
    if (!g_game_wnd) EnumWindows(find_wnd, (LPARAM)&g_game_wnd);
    if (!g_game_wnd) return;
    UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    int ext = vk == VK_UP || vk == VK_DOWN || vk == VK_LEFT || vk == VK_RIGHT;
    LPARAM lp = 1 | ((LPARAM)sc << 16) | (ext ? (1 << 24) : 0) | (down ? 0 : (3u << 30));
    PostMessageW(g_game_wnd, down ? WM_KEYDOWN : WM_KEYUP, vk, lp);
}
static unsigned __stdcall autoplay_thread(void *arg)
{
    (void)arg;
    Sleep(12000);
    logf_("autoplay: pressing Enter through the menus");
    for (int i = 0; i < 16; i++) { send_key(VK_RETURN, 1); Sleep(120); send_key(VK_RETURN, 0); Sleep(1400); }
    logf_("autoplay: driving");
    send_key(VK_UP, 1);
    for (int t = 0;; t++) {
        UINT k = (t % 6) < 3 ? VK_LEFT : VK_RIGHT;
        send_key(k, 1); Sleep(700); send_key(k, 0); Sleep(900);
        if (t % 40 == 39) { send_key(VK_UP, 0); for (int i = 0; i < 6; i++) { send_key(VK_RETURN, 1); Sleep(120); send_key(VK_RETURN, 0); Sleep(900); } send_key(VK_UP, 1); }
    }
    return 0;
}

static void hook_swapchain(IDXGISwapChain *sc)
{
    {
        wchar_t ini[MAX_PATH]; swprintf_s(ini, MAX_PATH, L"%sd3d11proxy.ini", g_dir);
        if (GetPrivateProfileIntW(L"debug", L"autoplay", 0, ini)) {
            HANDLE th = (HANDLE)_beginthreadex(NULL, 0, autoplay_thread, NULL, 0, NULL);
            if (th) CloseHandle(th);
        }
    }
    g_sc = sc;
    DXGI_SWAP_CHAIN_DESC d; IDXGISwapChain_GetDesc(sc, &d);
    logf_("swap chain %ux%u fmt%d buffers%u swapeffect%d windowed%d ms%u", d.BufferDesc.Width, d.BufferDesc.Height,
          d.BufferDesc.Format, d.BufferCount, d.SwapEffect, d.Windowed, d.SampleDesc.Count);
    if (!g_trace_enabled) return;
    patch(*(void ***)sc, 8, (void *)h_Present, (void **)&o_Present);     /* IDXGISwapChain::Present */
    wchar_t ini[MAX_PATH]; swprintf_s(ini, MAX_PATH, L"%sd3d11proxy.ini", g_dir);
    g_trace_ms = GetPrivateProfileIntW(L"debug", L"trace_ms", 15000, ini);
    g_shot_ms = GetPrivateProfileIntW(L"debug", L"shots_ms", 0, ini);
    g_next_trace = GetTickCount64() + (g_trace_ms < 8000 ? g_trace_ms : 8000);
    g_next_shot = GetTickCount64() + 1000;
}

static int g_devices_hooked;

HRESULT WINAPI Hook_D3D11CreateDevice(IDXGIAdapter *ad, D3D_DRIVER_TYPE dt, HMODULE sw, UINT flags,
    const D3D_FEATURE_LEVEL *fl, UINT nfl, UINT sdk, ID3D11Device **dev, D3D_FEATURE_LEVEL *ofl, ID3D11DeviceContext **ctx)
{
    HRESULT hr = real_CreateDevice(ad, dt, sw, flags, fl, nfl, sdk, dev, ofl, ctx);
    logf_("D3D11CreateDevice driver=%d flags=0x%x -> 0x%08lx", dt, flags, hr);
    if (SUCCEEDED(hr) && dev && *dev && !g_devices_hooked) { g_devices_hooked = 1; hook_device(*dev); wrap_out((void **)ctx); }
    return hr;
}
HRESULT WINAPI Hook_D3D11CreateDeviceAndSwapChain(IDXGIAdapter *ad, D3D_DRIVER_TYPE dt, HMODULE sw, UINT flags,
    const D3D_FEATURE_LEVEL *fl, UINT nfl, UINT sdk, const DXGI_SWAP_CHAIN_DESC *scd, IDXGISwapChain **sc,
    ID3D11Device **dev, D3D_FEATURE_LEVEL *ofl, ID3D11DeviceContext **ctx)
{
    HRESULT hr = real_CreateDeviceAndSwapChain(ad, dt, sw, flags, fl, nfl, sdk, scd, sc, dev, ofl, ctx);
    logf_("D3D11CreateDeviceAndSwapChain driver=%d flags=0x%x -> 0x%08lx", dt, flags, hr);
    if (SUCCEEDED(hr) && dev && *dev && !g_devices_hooked) {
        g_devices_hooked = 1; hook_device(*dev); wrap_out((void **)ctx);
        if (sc && *sc) hook_swapchain(*sc);
    }
    return hr;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID res)
{
    (void)res;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        InitializeCriticalSection(&g_cs);
        GetModuleFileNameW(inst, g_dir, MAX_PATH);
        wchar_t *slash = wcsrchr(g_dir, L'\\');
        if (slash) slash[1] = 0;
        swprintf_s(g_out, MAX_PATH, L"%ssrallypc_diag\\", g_dir);
        wchar_t path[MAX_PATH];
        swprintf_s(path, MAX_PATH, L"%sd3d11proxy.log", g_dir);
        g_log = _wfsopen(path, L"w", _SH_DENYNO);
        logf_("d3d11 add-on for srally_pc.exe: Sega Rally 4K texture pack (built " __DATE__ " " __TIME__ ")");
        load_config();
        load_real();
        logf_("real d3d11: %p", (void *)g_real_mod);
    }
    return TRUE;
}

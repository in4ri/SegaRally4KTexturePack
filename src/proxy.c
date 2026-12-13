/*
 * d3d11.dll proxy for the native Sega Rally (MAME 0.150 Model 2 fork) port.
 *
 * Stage 2: texture capture.
 *   - Logs device/resource creation (d3d11proxy.log next to the exe).
 *   - Watches draws made with the Model 2 3D pixel shader (the one that binds
 *     "s_texsheet"). During a capture it reads back the vertex data of those
 *     draws, collects every texture rectangle used, reads back the texture
 *     sheet and writes each texture as a PNG into texdump\.
 *   - Home = capture now (also dumps the whole sheets + palette).
 *   - Auto capture every 10 s while 3D is being drawn (only new textures are
 *     written), so simply playing through the stages collects everything.
 *
 * Texture identity used later for replacement: width, height and CRC32 of the
 * 4-bit texel values (one byte per texel, row-major).
 */
#define CINTERFACE
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_4.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <math.h>
#include <share.h>
#include <d3dcompiler.h>
#include "stubs_names.h"

extern void *g_real[REAL_COUNT];

/* ------------------------------------------------------------------ log */
static FILE *g_log;
static CRITICAL_SECTION g_cs;
static wchar_t g_dir[MAX_PATH];        /* folder of the proxy dll (game folder), with trailing '\' */

static void logf_(const char *fmt, ...)
{
    if (!g_log) return;
    va_list ap; va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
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

/* ---------------------------------------------------------------- crc32 */
static unsigned int g_crctab[256];
static void crc_init(void)
{
    for (unsigned int i = 0; i < 256; i++) {
        unsigned int c = i;
        for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        g_crctab[i] = c;
    }
}
static unsigned int crc32_(unsigned int crc, const unsigned char *p, size_t n)
{
    crc = ~crc;
    while (n--) crc = g_crctab[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

/* ------------------------------------------------------------ png write */
static unsigned int adler32_(const unsigned char *p, size_t n)
{
    unsigned int a = 1, b = 0;
    while (n--) { a = (a + *p++) % 65521; b = (b + a) % 65521; }
    return (b << 16) | a;
}
static void be32(unsigned char *p, unsigned int v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void png_chunk(FILE *f, const char *type, const unsigned char *data, unsigned int len)
{
    unsigned char hdr[8]; be32(hdr, len); memcpy(hdr + 4, type, 4);
    fwrite(hdr, 1, 8, f);
    if (len) fwrite(data, 1, len, f);
    unsigned int c = crc32_(0, (const unsigned char *)type, 4);
    if (len) c = crc32_(c, data, len);
    unsigned char t[4]; be32(t, c); fwrite(t, 1, 4, f);
}
/* Uncompressed (stored-deflate) PNG; channels = 1 (gray) or 4 (RGBA). */
static int write_png(const wchar_t *path, int w, int h, int ch, const unsigned char *px)
{
    FILE *f = NULL;
    if (_wfopen_s(&f, path, L"wb") || !f) return 0;
    size_t stride = (size_t)w * ch, rawlen = (stride + 1) * h;
    unsigned char *raw = (unsigned char *)malloc(rawlen);
    for (int y = 0; y < h; y++) { raw[y * (stride + 1)] = 0; memcpy(raw + y * (stride + 1) + 1, px + y * stride, stride); }
    size_t nblk = (rawlen + 65534) / 65535;
    size_t zlen = 2 + rawlen + nblk * 5 + 4;
    unsigned char *z = (unsigned char *)malloc(zlen), *q = z;
    *q++ = 0x78; *q++ = 0x01;
    for (size_t off = 0; off < rawlen || off == 0; ) {
        size_t n = rawlen - off; if (n > 65535) n = 65535;
        *q++ = (off + n >= rawlen) ? 1 : 0;
        *q++ = n & 0xFF; *q++ = n >> 8; *q++ = ~n & 0xFF; *q++ = (~n >> 8) & 0xFF;
        memcpy(q, raw + off, n); q += n; off += n;
        if (rawlen == 0) break;
    }
    be32(q, adler32_(raw, rawlen)); q += 4;
    static const unsigned char sig[8] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10 };
    fwrite(sig, 1, 8, f);
    unsigned char ihdr[13]; be32(ihdr, w); be32(ihdr + 4, h);
    ihdr[8] = 8; ihdr[9] = ch == 1 ? 0 : 6; ihdr[10] = ihdr[11] = ihdr[12] = 0;
    png_chunk(f, "IHDR", ihdr, 13);
    png_chunk(f, "IDAT", z, (unsigned int)(q - z));
    png_chunk(f, "IEND", NULL, 0);
    fclose(f); free(raw); free(z);
    return 1;
}

/* ---------------------------------------------------- resource tracking */
typedef struct { void *p; D3D11_INPUT_ELEMENT_DESC e[16]; char sem[16][16]; UINT n; } Layout;
#define MAX_LAYOUTS 64
static Layout g_layouts[MAX_LAYOUTS];
static int g_nlayouts;
static Layout *find_layout(void *p)
{
    for (int i = 0; i < g_nlayouts; i++) if (g_layouts[i].p == p) return &g_layouts[i];
    return NULL;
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

static int bytes_contain(const void *data, SIZE_T n, const char *s)
{
    size_t l = strlen(s);
    const char *d = (const char *)data;
    for (SIZE_T i = 0; i + l <= n; i++) if (!memcmp(d + i, s, l)) return 1;
    return 0;
}

/* ------------------------------------------------------- global state */
static ID3D11Device *g_dev;
static ID3D11PixelShader *g_main_ps;   /* Model 2 3D shader (binds s_texsheet) */
static ID3D11PixelShader *g_cur_ps;
static ID3D11InputLayout *g_cur_layout;
static ID3D11Buffer *g_vb; static UINT g_vb_stride, g_vb_off;
static ID3D11Buffer *g_ib; static DXGI_FORMAT g_ib_fmt; static UINT g_ib_off;
static long g_main_draws;

/* --------------------------------------------------------- the capture */
typedef struct {
    int bank, x, y, w, h;
    float pal, trans, mirx, miry;
} TexUse;

#define MAX_USES 8192
static TexUse g_uses[MAX_USES];
static int g_nuses;

static int g_capturing;              /* collecting texture uses this window */
static int g_capture_full;           /* also dump sheets + palette */
static ULONGLONG g_capture_end, g_next_auto, g_last_key_poll;
static int g_vertex_logged;
static int g_auto_capture = 1;          /* [capture] auto_capture in d3d11proxy.ini */
static int g_home_capture = 0;          /* [capture] home_key: 1 = Home saves a capture */
static ID3D11Resource *g_sheet_res, *g_pal_res;

/* 2D tile layers: 496x384 BGRA textures the port draws on the CPU (dumped on Home) */
#define MAX_LAYERS 4
static ID3D11Texture2D *g_layer_tex[MAX_LAYERS];
static int g_layer_usage[MAX_LAYERS], g_nlayers, g_layer_dumps;
/* pixel shader sizes, to name shaders in the draw trace */
typedef struct { void *ps; SIZE_T len; } PsInfo;
static PsInfo g_psinfo[64]; static int g_npsinfo;
static int g_trace_budget;

/* Save a BGRA8 2D texture as an RGBA PNG (via a staging copy). */
static void dump_bgra_png(ID3D11DeviceContext *ctx, ID3D11Texture2D *tex, const wchar_t *path)
{
    D3D11_TEXTURE2D_DESC d; ID3D11Texture2D_GetDesc(tex, &d);
    D3D11_TEXTURE2D_DESC s = d;
    s.Usage = D3D11_USAGE_STAGING; s.BindFlags = 0; s.CPUAccessFlags = D3D11_CPU_ACCESS_READ; s.MiscFlags = 0;
    s.MipLevels = 1; s.ArraySize = 1;
    ID3D11Texture2D *st = NULL;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &s, NULL, &st))) return;
    ID3D11DeviceContext_CopySubresourceRegion(ctx, (ID3D11Resource *)st, 0, 0, 0, 0, (ID3D11Resource *)tex, 0, NULL);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m))) {
        unsigned char *px = (unsigned char *)malloc((size_t)d.Width * d.Height * 4);
        for (UINT y = 0; y < d.Height; y++) {
            const unsigned char *r = (const unsigned char *)m.pData + (size_t)y * m.RowPitch;
            unsigned char *o = px + (size_t)y * d.Width * 4;
            for (UINT x = 0; x < d.Width; x++) {
                o[x * 4 + 0] = r[x * 4 + 2]; o[x * 4 + 1] = r[x * 4 + 1];
                o[x * 4 + 2] = r[x * 4 + 0]; o[x * 4 + 3] = r[x * 4 + 3];
            }
        }
        write_png(path, d.Width, d.Height, 4, px);
        free(px);
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)st, 0);
    }
    ID3D11Texture2D_Release(st);
}

/* set of texture identities already written (w,h,crc) */
typedef struct { int w, h; unsigned int crc; } Seen;
static Seen *g_seen; static int g_nseen, g_capseen;

static int seen_has(int w, int h, unsigned int crc)
{
    for (int i = 0; i < g_nseen; i++) if (g_seen[i].crc == crc && g_seen[i].w == w && g_seen[i].h == h) return 1;
    return 0;
}
static void seen_add(int w, int h, unsigned int crc)
{
    if (g_nseen == g_capseen) { g_capseen = g_capseen ? g_capseen * 2 : 1024; g_seen = (Seen *)realloc(g_seen, g_capseen * sizeof(Seen)); }
    g_seen[g_nseen].w = w; g_seen[g_nseen].h = h; g_seen[g_nseen].crc = crc; g_nseen++;
}

static void add_use(const TexUse *u)
{
    for (int i = 0; i < g_nuses; i++) {
        TexUse *o = &g_uses[i];
        if (o->bank == u->bank && o->x == u->x && o->y == u->y && o->w == u->w && o->h == u->h) return;
    }
    if (g_nuses < MAX_USES) g_uses[g_nuses++] = *u;
}

/* Read back a buffer region via a staging copy. Returns malloc'd bytes. */
static unsigned char *read_buffer(ID3D11DeviceContext *ctx, ID3D11Buffer *buf, UINT *outlen)
{
    D3D11_BUFFER_DESC d; ID3D11Buffer_GetDesc(buf, &d);
    D3D11_BUFFER_DESC s = { 0 };
    s.ByteWidth = d.ByteWidth; s.Usage = D3D11_USAGE_STAGING; s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Buffer *st = NULL;
    if (FAILED(ID3D11Device_CreateBuffer(g_dev, &s, NULL, &st))) return NULL;
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)st, (ID3D11Resource *)buf);
    D3D11_MAPPED_SUBRESOURCE m;
    unsigned char *out = NULL;
    if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m))) {
        out = (unsigned char *)malloc(d.ByteWidth);
        memcpy(out, m.pData, d.ByteWidth);
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)st, 0);
        *outlen = d.ByteWidth;
    }
    ID3D11Buffer_Release(st);
    return out;
}

static float half_to_float(unsigned short h)
{
    unsigned int s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v;
    if (e == 0) v = ldexpf((float)m, -24);
    else if (e == 31) v = 65504.0f;
    else v = ldexpf((float)(m | 1024), (int)e - 25);
    return s ? -v : v;
}

/* channel 0 of a texel as float 0..1 */
static float texel_f(const unsigned char *p, DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_A8_UNORM:
    case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM:
        return p[0] / 255.0f;
    case DXGI_FORMAT_B8G8R8A8_UNORM:          /* shader reads .x = red, stored as byte 2 */
        return p[2] / 255.0f;
    case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16B16A16_UNORM:
        return (*(const unsigned short *)p) / 65535.0f;
    case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return half_to_float(*(const unsigned short *)p);
    case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32B32A32_FLOAT:
        return *(const float *)p;
    default: return p[0] / 255.0f;
    }
}
static int fmt_bytes(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_A8_UNORM: return 1;
    case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_FLOAT: return 2;
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R32_FLOAT: return 4;
    case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R32G32_FLOAT: return 8;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return 16;
    default: return 0;
    }
}

/* Texture sheet read back as 4-bit values, one byte per texel, per slice. */
typedef struct { int w, h, slices; unsigned char *n; } Sheet;

static int read_sheet(ID3D11DeviceContext *ctx, ID3D11Resource *res, Sheet *out)
{
    ID3D11Texture2D *tex = (ID3D11Texture2D *)res;
    D3D11_TEXTURE2D_DESC d; ID3D11Texture2D_GetDesc(tex, &d);
    int bpt = fmt_bytes(d.Format);
    logf_("sheet: %ux%u mips=%u slices=%u fmt=%d (%d bytes/texel)", d.Width, d.Height, d.MipLevels, d.ArraySize, d.Format, bpt);
    if (!bpt) { logf_("sheet: unsupported format"); return 0; }
    D3D11_TEXTURE2D_DESC s = d;
    s.Usage = D3D11_USAGE_STAGING; s.BindFlags = 0; s.CPUAccessFlags = D3D11_CPU_ACCESS_READ; s.MiscFlags = 0;
    ID3D11Texture2D *st = NULL;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &s, NULL, &st))) { logf_("sheet: staging create failed"); return 0; }
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)st, res);
    out->w = d.Width; out->h = d.Height; out->slices = d.ArraySize;
    out->n = (unsigned char *)malloc((size_t)d.Width * d.Height * d.ArraySize);
    for (UINT sl = 0; sl < d.ArraySize; sl++) {
        UINT sub = sl * d.MipLevels;
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)st, sub, D3D11_MAP_READ, 0, &m))) continue;
        for (UINT y = 0; y < d.Height; y++) {
            const unsigned char *row = (const unsigned char *)m.pData + (size_t)y * m.RowPitch;
            unsigned char *dst = out->n + ((size_t)sl * d.Height + y) * d.Width;
            for (UINT x = 0; x < d.Width; x++) {
                float v = texel_f(row + (size_t)x * bpt, d.Format) * 15.0f + 0.5f;
                int n = (int)floorf(v); dst[x] = (unsigned char)(n < 0 ? 0 : n > 15 ? 15 : n);
            }
        }
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)st, sub);
    }
    ID3D11Texture2D_Release(st);
    return 1;
}

static void dump_palette(ID3D11DeviceContext *ctx, ID3D11Resource *res, const wchar_t *path)
{
    ID3D11Texture2D *tex = (ID3D11Texture2D *)res;
    D3D11_TEXTURE2D_DESC d; ID3D11Texture2D_GetDesc(tex, &d);
    logf_("palette: %ux%u fmt=%d", d.Width, d.Height, d.Format);
    D3D11_TEXTURE2D_DESC s = d;
    s.Usage = D3D11_USAGE_STAGING; s.BindFlags = 0; s.CPUAccessFlags = D3D11_CPU_ACCESS_READ; s.MiscFlags = 0;
    s.MipLevels = 1; s.ArraySize = 1;
    if (d.MipLevels != 1 || d.ArraySize != 1) return;
    ID3D11Texture2D *st = NULL;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &s, NULL, &st))) return;
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)st, res);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m))) {
        int bpt = fmt_bytes(d.Format);
        unsigned char *px = (unsigned char *)malloc((size_t)d.Width * d.Height * 4);
        for (UINT y = 0; y < d.Height; y++) for (UINT x = 0; x < d.Width; x++) {
            const unsigned char *p = (const unsigned char *)m.pData + (size_t)y * m.RowPitch + (size_t)x * bpt;
            unsigned char *o = px + ((size_t)y * d.Width + x) * 4;
            if (d.Format == DXGI_FORMAT_R8G8B8A8_UNORM) { memcpy(o, p, 4); }
            else if (d.Format == DXGI_FORMAT_B8G8R8A8_UNORM) { o[0] = p[2]; o[1] = p[1]; o[2] = p[0]; o[3] = p[3]; }
            else for (int c = 0; c < 4; c++) {
                float v = 0;
                if (bpt == 8) v = half_to_float(((const unsigned short *)p)[c]);
                else if (bpt == 16) v = ((const float *)p)[c];
                v = v < 0 ? 0 : v > 1 ? 1 : v; o[c] = (unsigned char)(v * 255 + 0.5f);
            }
        }
        write_png(path, d.Width, d.Height, 4, px);
        free(px);
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)st, 0);
    }
    ID3D11Texture2D_Release(st);
}

/* Collect texture uses from the current main-3D draw. */
static void collect_draw(ID3D11DeviceContext *ctx, UINT count, UINT start, INT base, int indexed)
{
    Layout *L = find_layout(g_cur_layout);
    if (!L || !g_vb) return;
    int o1 = -1, o2 = -1, o3 = -1;
    for (UINT i = 0; i < L->n; i++) {
        if (L->e[i].InputSlot != 0) continue;
        if (!strcmp(L->sem[i], "TEXCOORD") && L->e[i].SemanticIndex == 1) o1 = L->e[i].AlignedByteOffset;
        if (!strcmp(L->sem[i], "TEXCOORD") && L->e[i].SemanticIndex == 2) o2 = L->e[i].AlignedByteOffset;
        if (!strcmp(L->sem[i], "TEXCOORD") && L->e[i].SemanticIndex == 3) o3 = L->e[i].AlignedByteOffset;
    }
    if (o1 < 0 || o2 < 0 || o3 < 0) { logf_("collect: layout lacks TEXCOORD1..3"); return; }

    /* the sheet / palette bound to the main shader */
    ID3D11ShaderResourceView *srv[2] = { 0 };
    ID3D11DeviceContext_PSGetShaderResources(ctx, 0, 2, srv);
    for (int i = 0; i < 2; i++) if (srv[i]) {
        ID3D11Resource *r = NULL; ID3D11ShaderResourceView_GetResource(srv[i], &r);
        if (i == 0) g_sheet_res = r; else g_pal_res = r;
        if (r) ID3D11Resource_Release(r);   /* keep a weak pointer; the game owns it */
        ID3D11ShaderResourceView_Release(srv[i]);
    }

    UINT vblen = 0, iblen = 0;
    unsigned char *vb = read_buffer(ctx, g_vb, &vblen);
    unsigned char *ib = NULL;
    if (indexed && g_ib) ib = read_buffer(ctx, g_ib, &iblen);
    if (!vb) { free(ib); return; }

    for (UINT k = 0; k < count; k++) {
        INT vi;
        if (indexed) {
            if (!ib) break;
            size_t ioff = g_ib_off + (size_t)(start + k) * (g_ib_fmt == DXGI_FORMAT_R16_UINT ? 2 : 4);
            if (ioff + 4 > iblen) break;
            vi = (g_ib_fmt == DXGI_FORMAT_R16_UINT ? *(unsigned short *)(ib + ioff) : *(int *)(ib + ioff)) + base;
        } else vi = (INT)(start + k);
        size_t voff = g_vb_off + (size_t)vi * g_vb_stride;
        if (vi < 0 || voff + g_vb_stride > vblen) continue;
        const float *a = (const float *)(vb + voff + o1);   /* v2: x, y, w, h */
        const float *b = (const float *)(vb + voff + o2);   /* v3: textured, trans, mesh, palette row */
        const float *c = (const float *)(vb + voff + o3);   /* v4: mirror x, mirror y, bank, mip bias */
        if (g_vertex_logged < 12) {
            g_vertex_logged++;
            logf_("vtx: t1=(%g %g %g %g) t2=(%g %g %g %g) t3=(%g %g %g %g)", a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3], c[0], c[1], c[2], c[3]);
        }
        if (b[0] < 0.5f) continue;
        TexUse u;
        u.x = ((int)lrintf(a[0]) - 2048) & 2047;
        u.y = ((int)lrintf(a[1]) - 1024) & 1023;
        u.w = (int)lrintf(a[2]); if (u.w < 1) u.w = 1;
        u.h = (int)lrintf(a[3]); if (u.h < 1) u.h = 1;
        u.bank = (int)lrintf(c[2]);
        u.pal = b[3]; u.trans = b[1]; u.mirx = c[0]; u.miry = c[1];
        add_use(&u);
    }
    free(vb); free(ib);
}

static Sheet g_sheet_start;           /* sheet snapshot taken when a capture starts */

static void finish_capture(ID3D11DeviceContext *ctx)
{
    wchar_t dir[MAX_PATH], path[MAX_PATH];
    swprintf_s(dir, MAX_PATH, L"%stexdump", g_dir);
    CreateDirectoryW(dir, NULL);
    logf_("capture: %d texture uses, sheet=%p palette=%p", g_nuses, (void *)g_sheet_res, (void *)g_pal_res);
    if (!g_sheet_res) { g_nuses = 0; return; }

    Sheet sh = { 0 };
    if (!read_sheet(ctx, g_sheet_res, &sh)) { g_nuses = 0; free(g_sheet_start.n); g_sheet_start.n = NULL; return; }
    /* Textures are only saved if their texels are the same at the start and end of
     * the capture; a stage load during the capture otherwise produces hybrids. */
    int stable_check = g_sheet_start.n && g_sheet_start.w == sh.w && g_sheet_start.h == sh.h && g_sheet_start.slices == sh.slices;
    int unstable = 0;

    if (g_capture_full) {
        unsigned char *px = (unsigned char *)malloc((size_t)sh.w * sh.h);
        for (int sl = 0; sl < sh.slices; sl++) {
            const unsigned char *src = sh.n + (size_t)sl * sh.w * sh.h;
            for (size_t i = 0; i < (size_t)sh.w * sh.h; i++) px[i] = src[i] * 17;
            swprintf_s(path, MAX_PATH, L"%s\\sheet_%d.png", dir, sl);
            write_png(path, sh.w, sh.h, 1, px);
        }
        free(px);
        if (g_pal_res) { swprintf_s(path, MAX_PATH, L"%s\\palette.png", dir); dump_palette(ctx, g_pal_res, path); }
        /* the 2D tile layers, as they are right now */
        if (g_nlayers) {
            wchar_t ldir[MAX_PATH];
            swprintf_s(ldir, MAX_PATH, L"%s\\layers", dir);
            CreateDirectoryW(ldir, NULL);
            g_layer_dumps++;
            for (int i = 0; i < g_nlayers; i++) {
                swprintf_s(path, MAX_PATH, L"%s\\cap%03d_layer%d_%s.png", ldir, g_layer_dumps, i,
                           g_layer_usage[i] == D3D11_USAGE_DYNAMIC ? L"dynamic" : L"default");
                dump_bgra_png(ctx, g_layer_tex[i], path);
            }
            logf_("capture: saved %d layer images (cap%03d)", g_nlayers, g_layer_dumps);
        }
    }

    swprintf_s(path, MAX_PATH, L"%s\\textures.csv", dir);
    FILE *csv = NULL;
    int newcsv = GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES;
    _wfopen_s(&csv, path, L"a");
    if (csv && newcsv) fprintf(csv, "file,bank,x,y,w,h,crc,palette_row,trans,mirror_x,mirror_y\n");

    int written = 0;
    for (int i = 0; i < g_nuses; i++) {
        TexUse *u = &g_uses[i];
        if (u->bank < 0 || u->bank >= sh.slices || u->x + u->w > sh.w || u->y + u->h > sh.h) {
            logf_("capture: use out of range bank=%d %d,%d %dx%d", u->bank, u->x, u->y, u->w, u->h);
            continue;
        }
        if (stable_check) {
            int same = 1;
            for (int y = 0; y < u->h && same; y++) {
                size_t o = ((size_t)u->bank * sh.h + u->y + y) * sh.w + u->x;
                same = !memcmp(sh.n + o, g_sheet_start.n + o, u->w);
            }
            if (!same) { unstable++; continue; }
        }
        unsigned char *t = (unsigned char *)malloc((size_t)u->w * u->h);
        for (int y = 0; y < u->h; y++)
            memcpy(t + (size_t)y * u->w, sh.n + ((size_t)u->bank * sh.h + u->y + y) * sh.w + u->x, u->w);
        unsigned int crc = crc32_(0, t, (size_t)u->w * u->h);
        if (!seen_has(u->w, u->h, crc)) {
            seen_add(u->w, u->h, crc);
            for (size_t k = 0; k < (size_t)u->w * u->h; k++) t[k] *= 16;   /* same scale as the old emulator dumps */
            wchar_t name[128];
            swprintf_s(name, 128, L"b%d_x%04d_y%04d_%dx%d_%08X.png", u->bank, u->x, u->y, u->w, u->h, crc);
            swprintf_s(path, MAX_PATH, L"%s\\%s", dir, name);
            write_png(path, u->w, u->h, 1, t);
            if (csv) fprintf(csv, "%ls,%d,%d,%d,%d,%d,%08X,%g,%g,%g,%g\n", name, u->bank, u->x, u->y, u->w, u->h, crc,
                             u->pal, u->trans, u->mirx, u->miry);
            written++;
        }
        free(t);
    }
    if (csv) fclose(csv);
    logf_("capture: wrote %d new textures (%d known in total)%s", written, g_nseen,
          stable_check ? "" : " [no start snapshot, stability not checked]");
    if (unstable) logf_("capture: skipped %d textures that changed during the capture (stage loading)", unstable);
    free(sh.n);
    free(g_sheet_start.n); g_sheet_start.n = NULL;
    g_nuses = 0;
}

static void poll_capture(ID3D11DeviceContext *ctx)
{
    ULONGLONG now = GetTickCount64();
    if (g_capturing && now >= g_capture_end) {
        g_capturing = 0;
        finish_capture(ctx);
        g_capture_full = 0;
        g_next_auto = g_auto_capture ? now + 10000 : 0;
    }
    if (!g_capturing && now - g_last_key_poll >= 50) {
        g_last_key_poll = now;
        /* Home key: F-keys are all taken by MAME 0.150 (F10 = throttle toggle). */
        int f10 = (GetAsyncKeyState(VK_HOME) & 1) != 0 && g_home_capture;
        if (f10 || (g_next_auto && now >= g_next_auto)) {
            g_capturing = 1; g_capture_full = f10 || g_nseen == 0;
            g_capture_end = now + 300;        /* collect over ~18 frames */
            if (g_capture_full) g_trace_budget = 250;    /* log a short draw trace */
            free(g_sheet_start.n); memset(&g_sheet_start, 0, sizeof g_sheet_start);
            if (g_sheet_res) read_sheet(ctx, g_sheet_res, &g_sheet_start);
            logf_("capture: start (%s)", f10 ? "Home" : "auto");
        }
    }
}

/* ------------------------------------------------- texture replacement */
#include "replace.inc"
#include "cheats.inc"
#include "hud.inc"

/* ------------------------------------------------------- device hooks */
static HRESULT (STDMETHODCALLTYPE *o_CreateTexture2D)(ID3D11Device *, const D3D11_TEXTURE2D_DESC *, const D3D11_SUBRESOURCE_DATA *, ID3D11Texture2D **);
static HRESULT (STDMETHODCALLTYPE *o_CreateInputLayout)(ID3D11Device *, const D3D11_INPUT_ELEMENT_DESC *, UINT, const void *, SIZE_T, ID3D11InputLayout **);

static HRESULT STDMETHODCALLTYPE h_CreateTexture2D(ID3D11Device *d, const D3D11_TEXTURE2D_DESC *desc, const D3D11_SUBRESOURCE_DATA *init, ID3D11Texture2D **out)
{
    HRESULT hr = o_CreateTexture2D(d, desc, init, out);
    if (SUCCEEDED(hr) && desc->Usage != D3D11_USAGE_STAGING)
    {
        logf_("CreateTexture2D %ux%u mips=%u arr=%u fmt=%d usage=%d bind=0x%x", desc->Width, desc->Height,
              desc->MipLevels, desc->ArraySize, desc->Format, desc->Usage, desc->BindFlags);
        /* the Model 2 texture sheet: 2048x2048 x2 BGRA8 */
        if (out && *out && desc->Width == 2048 && desc->Height == 2048 && desc->ArraySize == 2 &&
            desc->Format == DXGI_FORMAT_B8G8R8A8_UNORM && desc->MipLevels == 1) {
            g_sheet_tex = *out;
            g_sheet_res = (ID3D11Resource *)*out;     /* capture uses it too */
            InterlockedExchange(&g_full_readback, 1);
            logf_("  ^ texture sheet");
        }
        /* the colour ramps: 16x8192 BGRA8, dynamic */
        if (out && *out && desc->Width == 16 && desc->Height == PAL_ROWS && desc->ArraySize == 1 &&
            desc->Format == DXGI_FORMAT_B8G8R8A8_UNORM && desc->Usage == D3D11_USAGE_DYNAMIC) {
            g_pal_tex = *out;
            logf_("  ^ palette");
        }
        if (out && *out && desc->Width == 496 && desc->Height == 384 && desc->Format == DXGI_FORMAT_B8G8R8A8_UNORM &&
            g_nlayers < MAX_LAYERS) {
            g_layer_usage[g_nlayers] = desc->Usage;
            g_layer_tex[g_nlayers++] = *out;
            logf_("  ^ 2D layer %d", g_nlayers - 1);
        }
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE h_CreateInputLayout(ID3D11Device *d, const D3D11_INPUT_ELEMENT_DESC *e, UINT n, const void *bc, SIZE_T bclen, ID3D11InputLayout **out)
{
    HRESULT hr = o_CreateInputLayout(d, e, n, bc, bclen, out);
    if (SUCCEEDED(hr) && out && *out) {
        EnterCriticalSection(&g_cs);
        logf_("CreateInputLayout %p (%u elements)", (void *)*out, n);
        Layout *L = g_nlayouts < MAX_LAYOUTS ? &g_layouts[g_nlayouts++] : NULL;
        if (L) { L->p = *out; L->n = n > 16 ? 16 : n; }
        UINT off = 0;
        for (UINT i = 0; i < n; i++) {
            logf_("   %s%u fmt=%d slot=%u off=%d", e[i].SemanticName, e[i].SemanticIndex, e[i].Format, e[i].InputSlot, (int)e[i].AlignedByteOffset);
            if (L && i < 16) {
                L->e[i] = e[i];
                strncpy_s(L->sem[i], 16, e[i].SemanticName, _TRUNCATE);
                L->e[i].SemanticName = L->sem[i];
                if (L->e[i].AlignedByteOffset == D3D11_APPEND_ALIGNED_ELEMENT) L->e[i].AlignedByteOffset = off;
                off = L->e[i].AlignedByteOffset + (e[i].Format == DXGI_FORMAT_R32G32B32A32_FLOAT ? 16 :
                      e[i].Format == DXGI_FORMAT_R32G32B32_FLOAT ? 12 : e[i].Format == DXGI_FORMAT_R32G32_FLOAT ? 8 : 4);
            }
        }
        LeaveCriticalSection(&g_cs);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE h_CreatePixelShader(ID3D11Device *d, const void *bc, SIZE_T len, ID3D11ClassLinkage *cl, ID3D11PixelShader **out)
{
    HRESULT hr = o_CreatePixelShader(d, bc, len, cl, out);
    if (SUCCEEDED(hr) && out && *out) {
        int main3d = bytes_contain(bc, len, "s_texsheet");
        if (main3d) g_main_ps = *out;
        if (g_npsinfo < 64) { g_psinfo[g_npsinfo].ps = *out; g_psinfo[g_npsinfo++].len = len; }
        logf_("CreatePixelShader %p len=%zu%s", (void *)*out, (size_t)len, main3d ? "  <== MAIN 3D (s_texsheet)" : "");
    }
    return hr;
}

/* ------------------------------------------------------ context wrapper */
/*
 * The D3D11 runtime keeps the immediate context's vtable inside the object and
 * rewrites entries at run time, so patching it does not stick. Instead the game
 * gets a wrapper { vtbl, real }: every slot is an asm thunk forwarding to the
 * real context (see gen_stubs.py), except the few methods overridden below.
 */
extern void *g_ctx_thunks[NTHUNK];
typedef struct { void **vtbl; ID3D11DeviceContext *real; } CtxWrap;
static void *g_ctx_vtbl[NTHUNK];
static CtxWrap g_wrap;

#define REAL(c) (((CtxWrap *)(c))->real)

/* call counters, logged every 10 s so missing hooks show up in the log */
static long g_n_pss, g_n_pss_main, g_n_draw, g_n_drawi, g_n_drawinst, g_n_drawiinst;
static ULONGLONG g_last_stats;
static void stats(void)
{
    ULONGLONG now = GetTickCount64();
    if (now - g_last_stats < 10000) return;
    g_last_stats = now;
    logf_("stats: PSSetShader=%ld (main=%ld) Draw=%ld DrawIndexed=%ld DrawInstanced=%ld DrawIndexedInstanced=%ld main3d_draws=%ld",
          g_n_pss, g_n_pss_main, g_n_draw, g_n_drawi, g_n_drawinst, g_n_drawiinst, g_main_draws);
}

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

static void STDMETHODCALLTYPE w_PSSetShader(ID3D11DeviceContext *c, ID3D11PixelShader *ps, ID3D11ClassInstance *const *ci, UINT n)
{
    g_n_pss++; if (ps && ps == g_main_ps) g_n_pss_main++;
    g_cur_ps = ps;
    if (ps && ps == g_main_ps && rep_bind(REAL(c))) return;
    ID3D11DeviceContext_PSSetShader(REAL(c), ps, ci, n);
}

/* Palette uploads: hand the game a CPU copy to write, then copy it to the real
 * mapping on Unmap, so the per-row fade can be computed without reading GPU memory. */
static HRESULT STDMETHODCALLTYPE w_Map(ID3D11DeviceContext *c, ID3D11Resource *r, UINT sub, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE *m)
{
    HRESULT hr = ID3D11DeviceContext_Map(REAL(c), r, sub, type, flags, m);
    if (SUCCEEDED(hr) && m && r && r == (ID3D11Resource *)g_pal_tex && sub == 0 && g_pal_shadow &&
        g_cfg.enabled && g_cfg.follow_fades && type != D3D11_MAP_READ) {
        g_pal_real_ptr = m->pData; g_pal_real_pitch = m->RowPitch; g_pal_mapped = 1;
        m->pData = g_pal_shadow; m->RowPitch = 64; m->DepthPitch = 64 * PAL_ROWS;
    }
    /* 2D tile layers: same trick, for auto capture and HUD tile replacement */
    if (SUCCEEDED(hr) && m && r && sub == 0 && type != D3D11_MAP_READ && (g_capture_layers || g_hud_enabled)) {
        int li = layer_index(r);
        if (li >= 0 && g_layer_usage[li] == D3D11_USAGE_DYNAMIC && g_ls[li].shadow) {
            g_ls[li].real = m->pData; g_ls[li].real_pitch = m->RowPitch; g_ls[li].mapped = 1;
            m->pData = g_ls[li].shadow; m->RowPitch = LW * 4; m->DepthPitch = LW * 4 * LH;
        }
    }
    return hr;
}
static void STDMETHODCALLTYPE w_Unmap(ID3D11DeviceContext *c, ID3D11Resource *r, UINT sub)
{
    if (g_pal_mapped && r == (ID3D11Resource *)g_pal_tex && sub == 0) {
        g_pal_mapped = 0;
        for (int y = 0; y < PAL_ROWS; y++)
            memcpy((unsigned char *)g_pal_real_ptr + (size_t)y * g_pal_real_pitch, g_pal_shadow + (size_t)y * 64, 64);
        ID3D11DeviceContext_Unmap(REAL(c), r, sub);
        palette_changed();
        return;
    }
    int li = r && sub == 0 ? layer_index(r) : -1;
    if (li >= 0 && g_ls[li].mapped) {
        g_ls[li].mapped = 0;
        for (int y = 0; y < LH; y++)
            memcpy((unsigned char *)g_ls[li].real + (size_t)y * g_ls[li].real_pitch, g_ls[li].shadow + (size_t)y * LW * 4, LW * 4);
        ID3D11DeviceContext_Unmap(REAL(c), r, sub);
        layer_written(li);
        return;
    }
    ID3D11DeviceContext_Unmap(REAL(c), r, sub);
}

/* Texture uploads: mirror sheet updates into the CPU shadow used for detection. */
static void STDMETHODCALLTYPE w_UpdateSubresource(ID3D11DeviceContext *c, ID3D11Resource *dst, UINT sub, const D3D11_BOX *box, const void *src, UINT rp, UINT dp)
{
    if (dst && dst == (ID3D11Resource *)g_sheet_tex) shadow_update(sub, box, src, rp);
    ID3D11DeviceContext_UpdateSubresource(REAL(c), dst, sub, box, src, rp, dp);
}
static void STDMETHODCALLTYPE w_UpdateSubresource1(ID3D11DeviceContext1 *c, ID3D11Resource *dst, UINT sub, const D3D11_BOX *box, const void *src, UINT rp, UINT dp, UINT flags)
{
    if (dst && dst == (ID3D11Resource *)g_sheet_tex) shadow_update(sub, box, src, rp);
    ID3D11DeviceContext1_UpdateSubresource1((ID3D11DeviceContext1 *)REAL(c), dst, sub, box, src, rp, dp, flags);
}
static void STDMETHODCALLTYPE w_CopySubresourceRegion(ID3D11DeviceContext *c, ID3D11Resource *dst, UINT ds, UINT x, UINT y, UINT z, ID3D11Resource *src, UINT ss, const D3D11_BOX *box)
{
    if (dst && dst == (ID3D11Resource *)g_sheet_tex) {
        static int logged; if (!logged++) logf_("sheet written by CopySubresourceRegion: using full readbacks");
        InterlockedExchange(&g_full_readback, 1);
    }
    ID3D11DeviceContext_CopySubresourceRegion(REAL(c), dst, ds, x, y, z, src, ss, box);
}
static void STDMETHODCALLTYPE w_CopyResource(ID3D11DeviceContext *c, ID3D11Resource *dst, ID3D11Resource *src)
{
    if (dst && dst == (ID3D11Resource *)g_sheet_tex) {
        static int logged; if (!logged++) logf_("sheet written by CopyResource: using full readbacks");
        InterlockedExchange(&g_full_readback, 1);
    }
    ID3D11DeviceContext_CopyResource(REAL(c), dst, src);
}
static void STDMETHODCALLTYPE w_IASetInputLayout(ID3D11DeviceContext *c, ID3D11InputLayout *l)
{
    g_cur_layout = l;
    ID3D11DeviceContext_IASetInputLayout(REAL(c), l);
}
static void STDMETHODCALLTYPE w_IASetVertexBuffers(ID3D11DeviceContext *c, UINT slot, UINT n, ID3D11Buffer *const *vb, const UINT *st, const UINT *off)
{
    if (slot == 0 && n > 0) { g_vb = vb ? vb[0] : NULL; g_vb_stride = st ? st[0] : 0; g_vb_off = off ? off[0] : 0; }
    ID3D11DeviceContext_IASetVertexBuffers(REAL(c), slot, n, vb, st, off);
}
static void STDMETHODCALLTYPE w_IASetIndexBuffer(ID3D11DeviceContext *c, ID3D11Buffer *ib, DXGI_FORMAT f, UINT off)
{
    g_ib = ib; g_ib_fmt = f; g_ib_off = off;
    ID3D11DeviceContext_IASetIndexBuffer(REAL(c), ib, f, off);
}
/* One line per draw for the first draws of a Home capture: which shader, what is
 * bound at t0 and how it blends. Shows how the 2D layers are composited. */
static void trace_draw(ID3D11DeviceContext *real, UINT n)
{
    if (g_trace_budget <= 0) return;
    g_trace_budget--;
    char ps[48] = "none", t0[64] = "none";
    if (g_cur_ps == g_main_ps && g_cur_ps) strcpy_s(ps, sizeof ps, "MAIN3D");
    else if (g_cur_ps) {
        snprintf(ps, sizeof ps, "ps?%p", (void *)g_cur_ps);
        for (int i = 0; i < g_npsinfo; i++)
            if (g_psinfo[i].ps == g_cur_ps) { snprintf(ps, sizeof ps, "ps(len %zu)", (size_t)g_psinfo[i].len); break; }
    }
    ID3D11ShaderResourceView *srv = NULL;
    ID3D11DeviceContext_PSGetShaderResources(real, 0, 1, &srv);
    if (srv) {
        ID3D11Resource *r = NULL;
        ID3D11ShaderResourceView_GetResource(srv, &r);
        if (r == (ID3D11Resource *)g_sheet_tex) strcpy_s(t0, sizeof t0, "sheet");
        else if (r == (ID3D11Resource *)g_pal_tex) strcpy_s(t0, sizeof t0, "palette");
        else {
            int li = -1;
            for (int i = 0; i < g_nlayers; i++) if (r == (ID3D11Resource *)g_layer_tex[i]) li = i;
            if (li >= 0) snprintf(t0, sizeof t0, "LAYER%d", li);
            else if (r) {
                D3D11_RESOURCE_DIMENSION dim; ID3D11Resource_GetType(r, &dim);
                if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
                    D3D11_TEXTURE2D_DESC d; ID3D11Texture2D_GetDesc((ID3D11Texture2D *)r, &d);
                    snprintf(t0, sizeof t0, "%ux%u fmt%d", d.Width, d.Height, d.Format);
                } else snprintf(t0, sizeof t0, "dim%d", dim);
            }
        }
        if (r) ID3D11Resource_Release(r);
        ID3D11ShaderResourceView_Release(srv);
    }
    ID3D11BlendState *bs = NULL; FLOAT bf[4]; UINT mask = 0;
    ID3D11DeviceContext_OMGetBlendState(real, &bs, bf, &mask);
    int be = 0, sb = 0, db = 0;
    if (bs) {
        D3D11_BLEND_DESC bd; ID3D11BlendState_GetDesc(bs, &bd);
        be = bd.RenderTarget[0].BlendEnable; sb = bd.RenderTarget[0].SrcBlend; db = bd.RenderTarget[0].DestBlend;
        ID3D11BlendState_Release(bs);
    }
    D3D11_VIEWPORT vp; UINT nvp = 1;
    ID3D11DeviceContext_RSGetViewports(real, &nvp, &vp);
    logf_("trace: ps=%s t0=%s verts=%u blend=%d(%d,%d) viewport=%.0fx%.0f", ps, t0, n, be, sb, db,
          nvp ? vp.Width : 0.0f, nvp ? vp.Height : 0.0f);
}

static void on_draw(ID3D11DeviceContext *real, UINT n, UINT start, INT base, int indexed)
{
    stats();
    if (g_capturing) trace_draw(real, n);
    /* Home also works on screens with no 3D (menus): poll from every draw */
    if (!g_cur_ps || g_cur_ps != g_main_ps) { poll_capture(real); return; }
    if (g_main_draws++ == 0) {
        logf_("first main-3D draw: indexed=%d count=%u stride=%u", indexed, n, g_vb_stride);
        if (g_auto_capture) g_next_auto = GetTickCount64() + 3000;
    }
    rep_tick(real);
    poll_capture(real);
    if (g_capturing) collect_draw(real, n, start, base, indexed);
}
static void STDMETHODCALLTYPE w_Draw(ID3D11DeviceContext *c, UINT n, UINT start)
{
    g_n_draw++;
    on_draw(REAL(c), n, start, 0, 0);
    HudSave hs;
    hud_pre_draw(REAL(c), &hs);
    ID3D11DeviceContext_Draw(REAL(c), n, start);
    hud_post_draw(REAL(c), &hs);
}
static void STDMETHODCALLTYPE w_DrawIndexed(ID3D11DeviceContext *c, UINT n, UINT start, INT base)
{
    g_n_drawi++;
    on_draw(REAL(c), n, start, base, 1);
    ID3D11DeviceContext_DrawIndexed(REAL(c), n, start, base);
}
/* Instanced draws: this renderer has no per-instance buffers, so treat as instance 0. */
static void STDMETHODCALLTYPE w_DrawInstanced(ID3D11DeviceContext *c, UINT n, UINT inst, UINT start, UINT sinst)
{
    g_n_drawinst++;
    on_draw(REAL(c), n, start, 0, 0);
    ID3D11DeviceContext_DrawInstanced(REAL(c), n, inst, start, sinst);
}
static void STDMETHODCALLTYPE w_DrawIndexedInstanced(ID3D11DeviceContext *c, UINT n, UINT inst, UINT start, INT base, UINT sinst)
{
    g_n_drawiinst++;
    on_draw(REAL(c), n, start, base, 1);
    ID3D11DeviceContext_DrawIndexedInstanced(REAL(c), n, inst, start, base, sinst);
}

static void init_wrapper(ID3D11DeviceContext *real)
{
    memcpy(g_ctx_vtbl, g_ctx_thunks, sizeof g_ctx_vtbl);
#define OVR(m, f) g_ctx_vtbl[VIDX(ID3D11DeviceContext, m)] = (void *)(f)
    OVR(QueryInterface, w_QueryInterface);
    OVR(AddRef, w_AddRef);
    OVR(Release, w_Release);
    OVR(PSSetShader, w_PSSetShader);
    OVR(IASetInputLayout, w_IASetInputLayout);
    OVR(IASetVertexBuffers, w_IASetVertexBuffers);
    OVR(IASetIndexBuffer, w_IASetIndexBuffer);
    OVR(Draw, w_Draw);
    OVR(DrawIndexed, w_DrawIndexed);
    OVR(DrawInstanced, w_DrawInstanced);
    OVR(DrawIndexedInstanced, w_DrawIndexedInstanced);
    OVR(UpdateSubresource, w_UpdateSubresource);
    OVR(Map, w_Map);
    OVR(Unmap, w_Unmap);
    OVR(CopySubresourceRegion, w_CopySubresourceRegion);
    OVR(CopyResource, w_CopyResource);
    g_ctx_vtbl[(int)(offsetof(ID3D11DeviceContext1Vtbl, UpdateSubresource1) / sizeof(void *))] = (void *)w_UpdateSubresource1;
#undef OVR
    g_wrap.vtbl = g_ctx_vtbl;
    g_wrap.real = real;            /* weak: lifetime follows the real refcount */
}

/* Swap a real immediate-context pointer for the wrapper (refcount unchanged). */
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

/* --------------------------------------------------------- installing */
static void hook_device(ID3D11Device *dev)
{
    g_dev = dev;
    ID3D11DeviceContext *ctx = NULL;
    ID3D11Device_GetImmediateContext(dev, &ctx);     /* real one: hooks not installed yet */
    if (ctx) { init_wrapper(ctx); ID3D11DeviceContext_Release(ctx); }

    void **v = *(void ***)dev;
    patch(v, VIDX(ID3D11Device, CreateTexture2D), (void *)h_CreateTexture2D, (void **)&o_CreateTexture2D);
    patch(v, VIDX(ID3D11Device, CreateInputLayout), (void *)h_CreateInputLayout, (void **)&o_CreateInputLayout);
    patch(v, VIDX(ID3D11Device, CreatePixelShader), (void *)h_CreatePixelShader, (void **)&o_CreatePixelShader);
    patch(v, VIDX(ID3D11Device, GetImmediateContext), (void *)h_GetImmediateContext, (void **)&o_GetImmediateContext);

    /* Device1..3 may live on different vtables; patch each one's GetImmediateContextN. */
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
    cheats_start();
    hud_start();
}

static int g_devices_hooked;

HRESULT WINAPI Hook_D3D11CreateDevice(IDXGIAdapter *ad, D3D_DRIVER_TYPE dt, HMODULE sw, UINT flags,
    const D3D_FEATURE_LEVEL *fl, UINT nfl, UINT sdk, ID3D11Device **dev, D3D_FEATURE_LEVEL *ofl, ID3D11DeviceContext **ctx)
{
    HRESULT hr = real_CreateDevice(ad, dt, sw, flags, fl, nfl, sdk, dev, ofl, ctx);
    logf_("D3D11CreateDevice driver=%d flags=0x%x -> hr=0x%08lx dev=%p", dt, flags, hr, dev ? (void *)*dev : NULL);
    /* Hook only the first (game) device; later ones are e.g. Media Foundation video. */
    if (SUCCEEDED(hr) && dev && *dev && !g_devices_hooked) {
        g_devices_hooked = 1; hook_device(*dev);
        wrap_out((void **)ctx);
    }
    return hr;
}

HRESULT WINAPI Hook_D3D11CreateDeviceAndSwapChain(IDXGIAdapter *ad, D3D_DRIVER_TYPE dt, HMODULE sw, UINT flags,
    const D3D_FEATURE_LEVEL *fl, UINT nfl, UINT sdk, const DXGI_SWAP_CHAIN_DESC *scd, IDXGISwapChain **sc,
    ID3D11Device **dev, D3D_FEATURE_LEVEL *ofl, ID3D11DeviceContext **ctx)
{
    HRESULT hr = real_CreateDeviceAndSwapChain(ad, dt, sw, flags, fl, nfl, sdk, scd, sc, dev, ofl, ctx);
    logf_("D3D11CreateDeviceAndSwapChain -> hr=0x%08lx", hr);
    if (SUCCEEDED(hr) && dev && *dev && !g_devices_hooked) {
        g_devices_hooked = 1; hook_device(*dev);
        wrap_out((void **)ctx);
    }
    return hr;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID res)
{
    (void)res;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        InitializeCriticalSection(&g_cs);
        crc_init();
        GetModuleFileNameW(inst, g_dir, MAX_PATH);
        wchar_t *slash = wcsrchr(g_dir, L'\\');
        if (slash) slash[1] = 0;
        wchar_t path[MAX_PATH];
        swprintf_s(path, MAX_PATH, L"%sd3d11proxy.log", g_dir);
        g_log = _wfsopen(path, L"w", _SH_DENYNO);   /* readable while the game runs */
        logf_("d3d11 proxy loaded (Sega Rally texture + HUD replacement, built " __DATE__ ")");
        load_config();
        load_real();
        logf_("real d3d11: %p", (void *)g_real_mod);
    }
    return TRUE;
}

/*
 * Texture replacement for srally_pc.exe (included by proxy.c).
 *
 * Reads the texture pack the same way as the add-on for Wanszai's earlier port:
 * <pack_dir>\scripts\srallyc.pat ("ID1 ID2 mode file.png") and srallyc.fp (one
 * fingerprint per original texture: size + FNV-1a 64 of its 4-bit texels).
 *
 *  - The game keeps its Model 2 texture RAM in a 2048x2048 R8_UINT texture (one texel per
 *    byte, sheet 0 in rows 0-1023, sheet 1 in rows 1024-2047). Its uploads are mirrored
 *    into a CPU copy; when an area changes, every pack entry there is checked against
 *    its fingerprint (ID1 gives the sheet, x, y, w, h).
 *  - Images are decoded by worker threads (WIC), grouped by size into texture arrays,
 *    mipmapped on the GPU and uploaded a few per frame, textures on screen first.
 *  - The game's 3D pixel shader is swapped for a copy of itself with a look-up of the
 *    replaced textures: the add-on reads the shader's text from srally_pc.exe and adds
 *    scene_inserts.hlsl at fixed anchors (known_scene.hlsl is used when the text can't be
 *    found but the game's shader is exactly that version). Greyscale images are coloured
 *    by the game's own palette/luma/light tables, colour images go through its colour
 *    table at the polygon's light, like the port's own full-colour textures.
 *
 * Port-only textures: the port draws the Sega Rally 2 Stratos and its Lakeside course-select
 * card from its own full-colour atlas (a 1024-wide R16_UINT texture, RGB555 + alpha bit,
 * made once from asset.bin), not from the Model 2 sheet. The pack names them with
 * IDs of its own: ID1 = F0xxxyyy (x, y = the texture's place in the atlas, hex),
 * ID2 = FNV-1a 32 of its original texels; its size comes from srallyc.fp. With
 * [capture] port_textures=1 every such texture the game draws is saved once as
 * <rips_dir>\ID1_ID2.png, for making texture replacements.
 */
#include <process.h>
#include <d3dcompiler.h>
#include "scene_inserts_hlsl.h"
#include "known_scene_hlsl.h"

/* FNV-1a 64 of the bytecode of the scene shader that known_scene.hlsl is the text of
   (srally_pc.exe of 2026-12-12) */
#define KNOWN_SCENE_PS_HASH 0xaafa2ce2d1667eb4ULL
static unsigned long long g_scene_ps_hash;

typedef struct {
    unsigned id1, id2;
    int bank, x, y, w, h, mode, img;
    unsigned long long fp;               /* fingerprint of the original texels */
    int matched[4];                      /* per sheet */
    int atlas;                           /* 1 = a port-only texture in the atlas (ID1 F0xxxyyy) */
    int atlas_matched;
} Entry;

#define IS_ATLAS_ID(id1) (((id1) >> 24) == 0xF0u)

static unsigned long long fp_hash_rect(const unsigned char *src, int stride, int w, int h)
{
    unsigned long long v = 1469598103934665603ULL;      /* the value make_fingerprints.py uses */
    for (int y = 0; y < h; y++) {
        const unsigned char *s = src + (size_t)y * stride;
        for (int x = 0; x < w; x++) { v ^= s[x]; v *= 1099511628211ULL; }
    }
    return v;
}

typedef struct {
    wchar_t path[MAX_PATH];
    int w, h, k, bw, bh, bucket, layer;
    volatile LONG state;         /* 0 queued, 1 decoding, 2 decoded, 3 uploaded, -1 failed */
    volatile LONG want;
    unsigned char *rgba;
} Image;

typedef struct { int w, h, count, mips; ID3D11Texture2D *tex; ID3D11ShaderResourceView *srv; } Bucket;

#define MAX_BUCKETS 100                  /* t10..t109 */
#define MAX_SHEETS 4
static Entry  *g_ent;   static int g_nent;
static Image  *g_img;   static int g_nimg;
static Bucket  g_bk[MAX_BUCKETS]; static int g_nbk;

static struct {
    int enabled, max_size, threads;
    float brightness;
    wchar_t pack[MAX_PATH], pat[MAX_PATH], images[MAX_PATH], fingerprints[MAX_PATH];
} g_cfg;

static volatile LONG g_catalog_ready;    /* 1 = entries/images/buckets known, -1 = failed */
static int g_gpu_ready, g_gpu_failed;
static ID3D11PixelShader *g_scene_ps;    /* the game's 3D shader */
static ID3D11PixelShader *g_layer_ps;    /* the plain 2D layer copy (srally.ini filter2d=off) */
static ID3D11PixelShader *g_rep_ps;      /* ours */
static ID3D11Buffer *g_slotinfo_buf;   static ID3D11ShaderResourceView *g_slotinfo_srv;
static ID3D11SamplerState *g_aniso;
static ID3D11ShaderResourceView *g_rep_srvs[1 + MAX_BUCKETS];   /* t9 slotinfo, t10.. buckets */
static unsigned int *g_slotinfo;          /* 4 uints per entry */
static int g_slotinfo_dirty;
static ULONGLONG g_last_upload;
static int g_uploaded;

/* the game's texture sheets (one per view) and their CPU copies */
typedef struct {
    ID3D11Texture2D *tex;
    unsigned char *shadow;               /* 2048 x 2048 texels */
    unsigned char dirty[64][64];         /* 32x32 blocks */
    int any_dirty;
    unsigned int slotmap[64 * 64];
    int slotmap_dirty;
    ID3D11Texture2D *sm_tex; ID3D11ShaderResourceView *sm_srv;
} Sheet;
static Sheet g_sheet[MAX_SHEETS];
static int g_nsheets;
#define SW 2048
#define SH 2048

static int sheet_index(const void *res)
{
    for (int i = 0; i < g_nsheets; i++) if (res && res == (void *)g_sheet[i].tex) return i;
    return -1;
}

/* the port's own full-colour atlas (Stratos, Lakeside card): a CPU copy of its texels */
static ID3D11Texture2D *g_atlas_tex;
static unsigned short *g_atlas;
static int g_atlas_w, g_atlas_h;
static volatile LONG g_atlas_dirty;
static unsigned int g_atlasmap[64 * 64];
static int g_atlasmap_dirty;
static ID3D11Texture2D *g_am_tex; static ID3D11ShaderResourceView *g_am_srv;
static ID3D11SamplerState *g_clampa;

/* [capture] */
static struct { int port_textures, unknown; wchar_t rips[MAX_PATH]; } g_cap;

/* ------------------------------------------------------------- config */
static int is_abs_path(const wchar_t *p) { return p[0] && (p[1] == L':' || p[0] == L'\\' || p[0] == L'/'); }
static void cfg_path(wchar_t *out, const wchar_t *rel)
{
    if (is_abs_path(rel)) wcscpy_s(out, MAX_PATH, rel);
    else swprintf_s(out, MAX_PATH, L"%s\\%s", g_cfg.pack, rel);
}

static void load_config(void)
{
    wchar_t ini[MAX_PATH], buf[MAX_PATH];
    swprintf_s(ini, MAX_PATH, L"%sd3d11proxy.ini", g_dir);
    if (GetFileAttributesW(ini) == INVALID_FILE_ATTRIBUTES) {
        FILE *f = NULL;
        if (!_wfopen_s(&f, ini, L"w") && f) {
            fputs("; d3d11 add-on for srally_pc.exe: Sega Rally 4K texture pack\n"
                  "[texture_pack]\n"
                  "; 0 = leave the 3D textures as the game draws them\n"
                  "enabled=1\n"
                  "; pack folder: relative to the game folder, or a full path\n"
                  "pack_dir=SegaRally4KTexturePack\n"
                  "; these are relative to pack_dir (or full paths)\n"
                  "pat=scripts\\srallyc.pat\n"
                  "images=scripts\n"
                  "fingerprints=scripts\\srallyc.fp\n"
                  "; largest replacement side in pixels (bigger images are downscaled); 1024 saves GPU memory\n"
                  "max_size=2048\n"
                  "; multiplier for colour-mode (1-15) replacements\n"
                  "brightness=1.0\n"
                  "decode_threads=3\n"
                  "\n[capture]\n"
                  "; 1 = save each texture of the port's own (the Sega Rally 2 Stratos, the Lakeside\n"
                  ";     course-select card) once as a PNG named ID1_ID2.png, for making replacements\n"
                  "port_textures=0\n"
                  "; where: relative to the game folder, or a full path\n"
                  "rips_dir=srallypc_rips\n"
                  "; 1 = also check every Sega Rally 1 texture the game draws against the rips in rips_dir and\n"
                  ";     save the ones that aren't there to srallypc_unknown\\ (with list.csv)\n"
                  "unknown_textures=0\n"
                  "\n[debug]\n"
                  "; 1 = log one whole frame every 15 s and save pictures/textures to srallypc_diag\\ (for development)\n"
                  "trace=0\n", f);
            fclose(f);
        }
    }
    g_cap.port_textures = GetPrivateProfileIntW(L"capture", L"port_textures", 0, ini);
    g_cap.unknown = GetPrivateProfileIntW(L"capture", L"unknown_textures", 0, ini);
    GetPrivateProfileStringW(L"capture", L"rips_dir", L"srallypc_rips", buf, MAX_PATH, ini);
    if (is_abs_path(buf)) wcscpy_s(g_cap.rips, MAX_PATH, buf);
    else swprintf_s(g_cap.rips, MAX_PATH, L"%s%s", g_dir, buf);
    { size_t L = wcslen(g_cap.rips); while (L && (g_cap.rips[L - 1] == L'\\' || g_cap.rips[L - 1] == L'/')) g_cap.rips[--L] = 0; }
    logf_("capture: port textures %s%ls; Sega Rally 1 textures not in it: %s", g_cap.port_textures ? "on -> " : "off",
          g_cap.port_textures ? g_cap.rips : L"", g_cap.unknown ? "on -> srallypc_unknown" : "off");
    g_cfg.enabled = GetPrivateProfileIntW(L"texture_pack", L"enabled", 1, ini);
    g_cfg.max_size = GetPrivateProfileIntW(L"texture_pack", L"max_size", 2048, ini);
    g_cfg.threads = GetPrivateProfileIntW(L"texture_pack", L"decode_threads", 3, ini);
    GetPrivateProfileStringW(L"texture_pack", L"brightness", L"1.0", buf, MAX_PATH, ini);
    g_cfg.brightness = (float)_wtof(buf);
    if (g_cfg.brightness <= 0) g_cfg.brightness = 1.0f;
    if (g_cfg.max_size < 64) g_cfg.max_size = 64;
    if (g_cfg.threads < 1) g_cfg.threads = 1;
    if (g_cfg.threads > 8) g_cfg.threads = 8;
    GetPrivateProfileStringW(L"texture_pack", L"pack_dir", L"SegaRally4KTexturePack", buf, MAX_PATH, ini);
    if (is_abs_path(buf)) wcscpy_s(g_cfg.pack, MAX_PATH, buf);
    else swprintf_s(g_cfg.pack, MAX_PATH, L"%s%s", g_dir, buf);
    { size_t L = wcslen(g_cfg.pack); while (L && (g_cfg.pack[L - 1] == L'\\' || g_cfg.pack[L - 1] == L'/')) g_cfg.pack[--L] = 0; }
    GetPrivateProfileStringW(L"texture_pack", L"pat", L"scripts\\srallyc.pat", buf, MAX_PATH, ini);   cfg_path(g_cfg.pat, buf);
    GetPrivateProfileStringW(L"texture_pack", L"images", L"scripts", buf, MAX_PATH, ini);             cfg_path(g_cfg.images, buf);
    GetPrivateProfileStringW(L"texture_pack", L"fingerprints", L"scripts\\srallyc.fp", buf, MAX_PATH, ini); cfg_path(g_cfg.fingerprints, buf);
    g_trace_enabled = GetPrivateProfileIntW(L"debug", L"trace", 0, ini);
    logf_("config: enabled=%d max_size=%d brightness=%g threads=%d pack=%ls trace=%d",
          g_cfg.enabled, g_cfg.max_size, g_cfg.brightness, g_cfg.threads, g_cfg.pack, g_trace_enabled);
}

/* ---------------------------------------------------------------- WIC */
static unsigned char *wic_load_rgba(IWICImagingFactory *fac, const wchar_t *path, int *w, int *h)
{
    IWICBitmapDecoder *dec = NULL; IWICBitmapFrameDecode *fr = NULL; IWICFormatConverter *cv = NULL;
    unsigned char *px = NULL;
    UINT W = 0, H = 0;
    if (FAILED(IWICImagingFactory_CreateDecoderFromFilename(fac, path, NULL, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec))) goto done;
    if (FAILED(IWICBitmapDecoder_GetFrame(dec, 0, &fr))) goto done;
    if (FAILED(IWICImagingFactory_CreateFormatConverter(fac, &cv))) goto done;
    if (FAILED(IWICFormatConverter_Initialize(cv, (IWICBitmapSource *)fr, &GUID_WICPixelFormat32bppRGBA,
                                              WICBitmapDitherTypeNone, NULL, 0.0, WICBitmapPaletteTypeCustom))) goto done;
    IWICBitmapFrameDecode_GetSize(fr, &W, &H);
    px = (unsigned char *)malloc((size_t)W * H * 4);
    if (px && FAILED(IWICFormatConverter_CopyPixels(cv, NULL, W * 4, W * H * 4, px))) { free(px); px = NULL; }
done:
    if (cv) IWICFormatConverter_Release(cv);
    if (fr) IWICBitmapFrameDecode_Release(fr);
    if (dec) IWICBitmapDecoder_Release(dec);
    *w = (int)W; *h = (int)H;
    return px;
}

static IWICImagingFactory *wic_factory(void)
{
    IWICImagingFactory *fac = NULL;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory, (void **)&fac);
    return fac;
}

static int png_dims(const wchar_t *path, int *w, int *h)
{
    unsigned char b[24]; FILE *f = NULL;
    if (_wfopen_s(&f, path, L"rb") || !f) return 0;
    size_t n = fread(b, 1, 24, f); fclose(f);
    if (n < 24 || memcmp(b + 1, "PNG", 3)) return 0;
    *w = (b[16] << 24) | (b[17] << 16) | (b[18] << 8) | b[19];
    *h = (b[20] << 24) | (b[21] << 16) | (b[22] << 8) | b[23];
    return 1;
}

/* ------------------------------------------------------------ catalog */
static int ilog2(int v) { int r = 0; while (v > 1) { v >>= 1; r++; } return r; }

static unsigned __stdcall decode_worker(void *arg)
{
    (void)arg;
    IWICImagingFactory *fac = wic_factory();
    if (!fac) return 0;
    for (;;) {
        int waiting = 0, pick = -1;
        for (int i = 0; i < g_nimg; i++) if (g_img[i].state == 2) waiting++;
        if (waiting >= 6) { Sleep(5); continue; }
        for (int pass = 0; pass < 2 && pick < 0; pass++)
            for (int i = 0; i < g_nimg; i++)
                if (g_img[i].state == 0 && (pass == 1 || g_img[i].want) &&
                    InterlockedCompareExchange(&g_img[i].state, 1, 0) == 0) { pick = i; break; }
        if (pick < 0) break;
        Image *im = &g_img[pick];
        int w, h;
        unsigned char *px = wic_load_rgba(fac, im->path, &w, &h);
        if (!px || w != im->w || h != im->h) {
            logf_("replace: failed to decode %ls", im->path);
            free(px); InterlockedExchange(&im->state, -1); continue;
        }
        im->rgba = px;
        InterlockedExchange(&im->state, 2);
    }
    IWICImagingFactory_Release(fac);
    CoUninitialize();
    return 0;
}

static int cmp_img_dims(const void *a, const void *b)
{
    const Image *x = *(const Image * const *)a, *y = *(const Image * const *)b;
    if (x->bw != y->bw) return x->bw - y->bw;
    return x->bh - y->bh;
}

static unsigned __stdcall catalog_thread(void *arg)
{
    (void)arg;
    ULONGLONG t0 = GetTickCount64();
    FILE *f = NULL;
    if (_wfopen_s(&f, g_cfg.pat, L"r") || !f) {
        logf_("replace: cannot open %ls - no texture pack", g_cfg.pat);
        InterlockedExchange(&g_catalog_ready, -1);
        return 0;
    }
    /* fingerprints: "ID1 ID2 W H OPAQUE HASH" (hex), from make_fingerprints.py */
    typedef struct { unsigned id1, id2; int w, h, opaque; unsigned long long fp; } Fp;
    Fp *fps = NULL; int nfp = 0, fpcap = 0;
    {
        FILE *ff = NULL;
        if (!_wfopen_s(&ff, g_cfg.fingerprints, L"r") && ff) {
            char fl[256];
            while (fgets(fl, sizeof fl, ff)) {
                Fp v; unsigned long long hv;
                if (sscanf_s(fl, "%x %x %x %x %x %llx", &v.id1, &v.id2, &v.w, &v.h, &v.opaque, &hv) != 6) continue;
                v.fp = hv;
                if (nfp == fpcap) { fpcap = fpcap ? fpcap * 2 : 512; fps = (Fp *)realloc(fps, fpcap * sizeof(Fp)); }
                fps[nfp++] = v;
            }
            fclose(ff);
            logf_("replace: %d texture fingerprints in %ls", nfp, g_cfg.fingerprints);
        } else logf_("replace: no fingerprint file %ls", g_cfg.fingerprints);
    }
    int cap = 2048;
    g_ent = (Entry *)calloc(cap, sizeof(Entry));
    g_img = (Image *)calloc(cap, sizeof(Image));
    char line[1024];
    int skipped = 0;
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (p[0] == '/' && p[1] == '/') continue;
        unsigned id1, id2; int mode; char file[512];
        int n = 0;
        if (sscanf_s(p, "%x %x %d %n", &id1, &id2, &mode, &n) != 3) { if (*p > ' ') skipped++; continue; }
        strncpy_s(file, sizeof file, p + n, _TRUNCATE);
        for (size_t L = strlen(file); L && (file[L - 1] == '\n' || file[L - 1] == '\r' || file[L - 1] == ' '); ) file[--L] = 0;
        if (!file[0] || g_nent >= cap) continue;

        Entry *e = &g_ent[g_nent];
        memset(e, 0, sizeof *e);
        unsigned hi = id1 >> 16, lo = id1 & 0xFFFF;
        e->id1 = id1; e->id2 = id2; e->mode = mode;
        const Fp *fpe = NULL;
        for (int i = 0; i < nfp; i++) if (fps[i].id1 == id1 && fps[i].id2 == id2) { fpe = &fps[i]; break; }
        if (IS_ATLAS_ID(id1)) {
            /* a port-only texture: place from ID1, size from its fingerprint line, ID2 = its texels' hash */
            e->atlas = 1;
            e->x = (int)((id1 >> 12) & 0xFFF); e->y = (int)(id1 & 0xFFF);
            if (!fpe || fpe->w < 1 || fpe->h < 1 || (e->x & 31) || (e->y & 31)) {
                logf_("replace: no usable size for port texture %X_%X (pat line for %s skipped)", id1, id2, file);
                skipped++; continue;
            }
            e->w = fpe->w; e->h = fpe->h;
        } else {
            if ((id1 >> 24) == 0xE0u) {
                /* a Sega Rally 1 texture first seen in srally_pc (capture unknown_textures): bank << 17 |
                   y/32 << 12 | x/32 << 6 | h code << 3 | w code; recognised by its fingerprint like the rest */
                e->bank = (int)((id1 >> 17) & 1); e->y = (int)((id1 >> 12) & 31) * 32; e->x = (int)((id1 >> 6) & 63) * 32;
                e->w = 32 << (id1 & 7); e->h = 32 << ((id1 >> 3) & 7);
            } else {
                e->w = 32 << (lo & 7); e->h = 32 << ((lo >> 3) & 7);
                e->x = (hi & 0x3F) * 32; e->y = ((hi >> 6) & 0x1F) * 32;
                e->bank = (hi >> 12) & 1;
            }
            if (!fpe || fpe->w != e->w || fpe->h != e->h || fpe->opaque < 1) {
                logf_("replace: no usable fingerprint for %X_%X (pat line for %s skipped)", id1, id2, file);
                skipped++; continue;
            }
            e->fp = fpe->fp;
        }

        wchar_t ip[MAX_PATH], wf[512];
        MultiByteToWideChar(CP_ACP, 0, file, -1, wf, 512);
        swprintf_s(ip, MAX_PATH, L"%s\\%s", g_cfg.images, wf);
        int found = -1;
        for (int i = 0; i < g_nimg; i++) if (!_wcsicmp(g_img[i].path, ip)) { found = i; break; }
        if (found < 0) {
            Image *im = &g_img[g_nimg];
            wcscpy_s(im->path, MAX_PATH, ip);
            if (!png_dims(ip, &im->w, &im->h) || im->w <= 0 || im->h <= 0) {
                logf_("replace: cannot read %ls", ip); skipped++; continue;
            }
            int k = 0;
            while ((im->w >> k) > g_cfg.max_size || (im->h >> k) > g_cfg.max_size) k++;
            im->k = k; im->bw = im->w >> k; im->bh = im->h >> k;
            if (im->bw < 1) im->bw = 1;
            if (im->bh < 1) im->bh = 1;
            found = g_nimg++;
        }
        e->img = found;
        g_nent++;
    }
    fclose(f);
    free(fps);

    Image **order = (Image **)malloc((g_nimg ? g_nimg : 1) * sizeof(Image *));
    for (int i = 0; i < g_nimg; i++) order[i] = &g_img[i];
    qsort(order, g_nimg, sizeof(Image *), cmp_img_dims);
    for (int i = 0; i < g_nimg; i++) {
        Image *im = order[i];
        if (!g_nbk || g_bk[g_nbk - 1].w != im->bw || g_bk[g_nbk - 1].h != im->bh) {
            if (g_nbk == MAX_BUCKETS) { im->state = -1; logf_("replace: too many image sizes, %ls left out", im->path); continue; }
            Bucket *b = &g_bk[g_nbk++];
            b->w = im->bw; b->h = im->bh; b->count = 0;
            b->mips = ilog2(im->bw > im->bh ? im->bw : im->bh) + 1;
        }
        im->bucket = g_nbk - 1;
        im->layer = g_bk[g_nbk - 1].count++;
    }
    free(order);
    double mb = 0;
    for (int i = 0; i < g_nbk; i++) mb += (double)g_bk[i].w * g_bk[i].h * 4 * g_bk[i].count * 4.0 / 3.0 / 1048576.0;
    logf_("replace: %d pat entries (%d skipped), %d images in %d size buckets, ~%.0f MB GPU, catalog took %llu ms",
          g_nent, skipped, g_nimg, g_nbk, mb, GetTickCount64() - t0);
    InterlockedExchange(&g_catalog_ready, 1);
    for (int t = 0; t < g_cfg.threads; t++) {
        HANDLE th = (HANDLE)_beginthreadex(NULL, 0, decode_worker, NULL, 0, NULL);
        if (th) CloseHandle(th);
    }
    return 0;
}

static unsigned __stdcall known_thread(void *arg);

static void rep_start(void)
{
    if (g_cap.unknown) {
        HANDLE th = (HANDLE)_beginthreadex(NULL, 0, known_thread, NULL, 0, NULL);
        if (th) CloseHandle(th);
    }
    if (!g_cfg.enabled) return;
    HANDLE th = (HANDLE)_beginthreadex(NULL, 0, catalog_thread, NULL, 0, NULL);
    if (th) CloseHandle(th);
}

/* -------------------------------------------------------- sheet copies */
static void sheet_changed_for_capture(void);

static void mark_dirty(Sheet *s, int x0, int y0, int x1, int y1)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > SW) x1 = SW;
    if (y1 > SH) y1 = SH;
    for (int by = y0 >> 5; by <= (y1 - 1) >> 5 && by < 64; by++)
        for (int bx = x0 >> 5; bx <= (x1 - 1) >> 5 && bx < 64; bx++)
            s->dirty[by][bx] = 1;
    s->any_dirty = 1;
}

/* A new 2048x2048 R8_UINT shader-resource texture: one of the game's texture sheets. */
static void sheet_created(ID3D11Texture2D *tex, const D3D11_TEXTURE2D_DESC *d, const D3D11_SUBRESOURCE_DATA *init)
{
    if (!(g_cfg.enabled || g_cap.unknown) || d->Width != SW || d->Height != SH || d->Format != DXGI_FORMAT_R8_UINT ||
        !(d->BindFlags & D3D11_BIND_SHADER_RESOURCE) || d->ArraySize != 1 || g_nsheets >= MAX_SHEETS) return;
    Sheet *s = &g_sheet[g_nsheets];
    memset(s, 0, sizeof *s);
    s->shadow = (unsigned char *)calloc((size_t)SW * SH, 1);
    if (!s->shadow) return;
    s->tex = tex;
    if (init && init->pSysMem)
        for (int y = 0; y < SH; y++) memcpy(s->shadow + (size_t)y * SW, (const unsigned char *)init->pSysMem + (size_t)y * init->SysMemPitch, SW);
    mark_dirty(s, 0, 0, SW, SH);
    g_nsheets++;
    logf_("replace: texture sheet %d found", g_nsheets - 1);
}

static void sheet_update(int si, const D3D11_BOX *box, const void *src, UINT rowpitch)
{
    Sheet *s = &g_sheet[si];
    if (!s->shadow || !src) return;
    int x0 = box ? (int)box->left : 0, y0 = box ? (int)box->top : 0;
    int x1 = box ? (int)box->right : SW, y1 = box ? (int)box->bottom : SH;
    if (x1 > SW) x1 = SW;
    if (y1 > SH) y1 = SH;
    if (x0 >= x1 || y0 >= y1) return;
    for (int y = y0; y < y1; y++)
        memcpy(s->shadow + (size_t)y * SW + x0, (const unsigned char *)src + (size_t)(y - y0) * rowpitch, (size_t)(x1 - x0));
    mark_dirty(s, x0, y0, x1, y1);
    if (si == 0) sheet_changed_for_capture();
}

/* Written some other way (a copy on the GPU): read it back when next needed. */
static volatile LONG g_sheet_readback[MAX_SHEETS];

static void sheet_readback(ID3D11DeviceContext *ctx, int si)
{
    Sheet *s = &g_sheet[si];
    D3D11_TEXTURE2D_DESC d; ID3D11Texture2D_GetDesc(s->tex, &d);
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
    ID3D11Texture2D *st = NULL;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &d, NULL, &st))) return;
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)st, (ID3D11Resource *)s->tex);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m))) {
        for (int y = 0; y < SH; y++) memcpy(s->shadow + (size_t)y * SW, (const unsigned char *)m.pData + (size_t)y * m.RowPitch, SW);
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)st, 0);
        mark_dirty(s, 0, 0, SW, SH);
    }
    ID3D11Texture2D_Release(st);
}

/* ------------------------------------------- the port's own atlas + capture */
/* FNV-1a 32 over the texels (16-bit, little-endian bytes, row by row): ID2 of a port texture */
static unsigned atlas_hash(int x, int y, int w, int h)
{
    unsigned v = 2166136261u;
    for (int yy = y; yy < y + h; yy++)
        for (int xx = x; xx < x + w; xx++) {
            unsigned short t = g_atlas[(size_t)yy * g_atlas_w + xx];
            v ^= t & 0xFF; v *= 16777619u;
            v ^= t >> 8;   v *= 16777619u;
        }
    return v;
}

/* textures seen in the game's 3D data, for the capture */
typedef struct { unsigned short x, y, w, h; int saved; } SeenRect;
#define MAX_SEEN_RECTS 1024
static SeenRect g_seen_rect[MAX_SEEN_RECTS];
static int g_nseen_rect;

/* Save one port texture as <rips>\ID1_ID2.png (RGBA: RGB555 widened, alpha = bit 15). */
static void save_port_rip(SeenRect *r)
{
    if (r->saved || !g_atlas || r->x + r->w > g_atlas_w || r->y + r->h > g_atlas_h) return;
    r->saved = 1;
    unsigned id1 = 0xF0000000u | ((unsigned)r->x << 12) | r->y, id2 = atlas_hash(r->x, r->y, r->w, r->h);
    wchar_t path[MAX_PATH];
    CreateDirectoryW(g_cap.rips, NULL);
    swprintf_s(path, MAX_PATH, L"%s\\%08X_%08X.png", g_cap.rips, id1, id2);
    if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) return;
    unsigned char *px = (unsigned char *)malloc((size_t)r->w * r->h * 4);
    if (!px) return;
    for (int y = 0; y < r->h; y++)
        for (int x = 0; x < r->w; x++) {
            unsigned short t = g_atlas[(size_t)(r->y + y) * g_atlas_w + r->x + x];
            unsigned c[3] = { t & 31u, (t >> 5) & 31u, (t >> 10) & 31u };
            unsigned char *o = px + ((size_t)y * r->w + x) * 4;          /* BGRA */
            o[2] = (unsigned char)((c[0] << 3) | (c[0] >> 2));
            o[1] = (unsigned char)((c[1] << 3) | (c[1] >> 2));
            o[0] = (unsigned char)((c[2] << 3) | (c[2] >> 2));
            o[3] = (t >> 15) ? 255 : 0;
        }
    int ok = save_png(path, r->w, r->h, px, 0);
    free(px);
    logf_("capture: %s %08X_%08X.png (atlas %u,%u %ux%u)", ok ? "saved" : "COULD NOT SAVE", id1, id2, r->x, r->y, r->w, r->h);
}

/* ---- [capture] unknown_textures: Sega Rally 1 textures the game draws that no rip in rips_dir has ---- */
/* fingerprints (FNV-1a 64 of the texels, as srallyc.fp) of every rip in rips_dir: an open-addressing set */
static unsigned long long *g_kfp; static size_t g_kfp_cap, g_kfp_n;
static volatile LONG g_known_ready;

static int kfp_has(unsigned long long h)
{
    if (!h) h = 1;
    if (!g_kfp_cap) return 0;
    for (size_t i = (size_t)(h * 0x9E3779B97F4A7C15ULL >> 40) & (g_kfp_cap - 1);; i = (i + 1) & (g_kfp_cap - 1)) {
        if (!g_kfp[i]) return 0;
        if (g_kfp[i] == h) return 1;
    }
}
static void kfp_add(unsigned long long h)
{
    if (!h) h = 1;
    if (g_kfp_n * 2 >= g_kfp_cap) {
        size_t nc = g_kfp_cap ? g_kfp_cap * 2 : 4096;
        unsigned long long *nt = (unsigned long long *)calloc(nc, sizeof *nt), *old = g_kfp;
        if (!nt) return;
        for (size_t k = 0; k < g_kfp_cap; k++) if (old[k])
            for (size_t i = (size_t)(old[k] * 0x9E3779B97F4A7C15ULL >> 40) & (nc - 1);; i = (i + 1) & (nc - 1))
                if (!nt[i]) { nt[i] = old[k]; break; }
        free(old); g_kfp = nt; g_kfp_cap = nc;
    }
    for (size_t i = (size_t)(h * 0x9E3779B97F4A7C15ULL >> 40) & (g_kfp_cap - 1);; i = (i + 1) & (g_kfp_cap - 1)) {
        if (g_kfp[i] == h) return;
        if (!g_kfp[i]) { g_kfp[i] = h; g_kfp_n++; return; }
    }
}

/* Read every rip in rips_dir (ID1_ID2.png, not the port's own F0 ones): its texels are grey >> 4,
   see-through pixels 15 (as make_fingerprints.py) - the textures you already have. */
static unsigned __stdcall known_thread(void *arg)
{
    (void)arg;
    IWICImagingFactory *fac = wic_factory();
    wchar_t pat[MAX_PATH], path[MAX_PATH];
    swprintf_s(pat, MAX_PATH, L"%s\\*.png", g_cap.rips);
    WIN32_FIND_DATAW fd;
    HANDLE h = fac ? FindFirstFileW(pat, &fd) : INVALID_HANDLE_VALUE;
    int n = 0;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            wchar_t *e1 = NULL, *e2 = NULL;
            unsigned long id1 = wcstoul(fd.cFileName, &e1, 16);
            if (!e1 || *e1 != L'_') continue;
            wcstoul(e1 + 1, &e2, 16);
            if (!e2 || _wcsicmp(e2, L".png") || IS_ATLAS_ID(id1)) continue;
            swprintf_s(path, MAX_PATH, L"%s\\%s", g_cap.rips, fd.cFileName);
            int w, hh;
            unsigned char *px = wic_load_rgba(fac, path, &w, &hh);
            if (!px) continue;
            unsigned long long v = 1469598103934665603ULL;
            for (int i = 0; i < w * hh; i++) {
                unsigned t = px[i * 4] >> 4;
                if (!px[i * 4 + 3]) t = 15;
                v ^= t; v *= 1099511628211ULL;
            }
            free(px);
            EnterCriticalSection(&g_cs); kfp_add(v); LeaveCriticalSection(&g_cs);
            n++;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (fac) IWICImagingFactory_Release(fac);
    CoUninitialize();
    logf_("capture: %d textures you already have (rips in %ls)", n, g_cap.rips);
    InterlockedExchange(&g_known_ready, 1);
    return 0;
}

/* The game's 3D vertex data (one big vertex buffer: written only from its start data and
   UpdateSubresource), mirrored on the CPU while unknown_textures is on, so the texture rectangles
   of what is actually drawn can be read. */
static ID3D11Buffer *g_vbm_buf;
static unsigned char *g_vbm;
static UINT g_vbm_size;
static void *g_vb0; static UINT g_vb0_off;           /* what is bound at vertex-buffer slot 0 */

static void vbm_created(ID3D11Buffer *buf, const D3D11_BUFFER_DESC *d, const D3D11_SUBRESOURCE_DATA *init)
{
    if (!g_cap.unknown || g_vbm || !(d->BindFlags & D3D11_BIND_VERTEX_BUFFER) || d->ByteWidth < (16u << 20) || (d->ByteWidth % 112)) return;
    g_vbm = (unsigned char *)(init && init->pSysMem ? malloc(d->ByteWidth) : calloc(d->ByteWidth, 1));
    if (!g_vbm) return;
    if (init && init->pSysMem) memcpy(g_vbm, init->pSysMem, d->ByteWidth);
    g_vbm_size = d->ByteWidth; g_vbm_buf = buf;
    logf_("capture: following the game's 3D data (%u MB)", d->ByteWidth >> 20);
}
static void vbm_update(const D3D11_BOX *box, const void *src)
{
    if (!g_vbm || !src) return;
    UINT a = box ? box->left : 0, b = box ? box->right : g_vbm_size;
    if (b > g_vbm_size) b = g_vbm_size;
    if (a < b) memcpy(g_vbm + a, src, b - a);
}

/* Per sheet load ("epoch"): which draw ranges and texture rectangles have been looked at. */
static volatile LONG g_epoch;
static ULONGLONG g_epoch_at;
static int g_set_epoch = -1;
#define CSET 32768
static unsigned long long g_rng_set[CSET], g_chk_set[CSET];
static int g_rng_n, g_chk_n;

static int set_add(unsigned long long *set, int *n, unsigned long long key)   /* 1 = was there already */
{
    if (!key) key = 1;
    if (*n * 2 >= CSET) return 1;                     /* full: treat as seen */
    for (size_t i = (size_t)(key * 0x9E3779B97F4A7C15ULL >> 49) & (CSET - 1);; i = (i + 1) & (CSET - 1)) {
        if (set[i] == key) return 1;
        if (!set[i]) { set[i] = key; (*n)++; return 0; }
    }
}

static void sheet_changed_for_capture(void)
{
    if (!g_cap.unknown) return;
    InterlockedIncrement(&g_epoch);
    g_epoch_at = GetTickCount64();
}

static int ilog2u(unsigned v) { int r = 0; while (v > 1) { v >>= 1; r++; } return r; }

/* Save a Sega Rally 1 texture none of your rips has, into rips_dir as E0xxxxxx_ID2.png - a
   texture named like the port's own F0 textures (srally_pc only): ID1 = E0 + its place in
   the sheet (bank << 17 | y/32 << 12 | x/32 << 6 | h code << 3 | w code), ID2 = FNV-1a 32 of its
   texels. Grey = texel x 16 like the emulator's dumps; see-through = texel 15 on transparent
   textures. srallypc_new_textures.csv beside the game lists each one with the ID1 the Model 2
   Emulator would give it. */
static void save_new_sr1(int x, int y, int w, int h, int transp, unsigned long long fp)
{
    const Sheet *s = &g_sheet[0];
    unsigned bank = (unsigned)y >> 10, yy = (unsigned)y & 1023;
    unsigned hc = (unsigned)ilog2u((unsigned)h >> 5), wc = (unsigned)ilog2u((unsigned)w >> 5);
    unsigned m2 = ((0x0800u | (bank << 12) | ((yy >> 5) << 6) | ((unsigned)x >> 5)) << 16) | 0x4000u | (transp ? 0x2000u : 0) | (hc << 3) | wc;
    unsigned id1 = 0xE0000000u | (bank << 17) | ((yy >> 5) << 12) | (((unsigned)x >> 5) << 6) | (hc << 3) | wc;
    unsigned id2 = 2166136261u;
    for (int r = 0; r < h; r++)
        for (int c = 0; c < w; c++) { id2 ^= s->shadow[(size_t)(y + r) * SW + x + c]; id2 *= 16777619u; }
    wchar_t path[MAX_PATH];
    CreateDirectoryW(g_cap.rips, NULL);
    swprintf_s(path, MAX_PATH, L"%s\\%08X_%08X.png", g_cap.rips, id1, id2);
    int ok = 1;
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
        unsigned char *px = (unsigned char *)malloc((size_t)w * h * 4);
        if (!px) return;
        for (int r = 0; r < h; r++)
            for (int c = 0; c < w; c++) {
                unsigned t = s->shadow[(size_t)(y + r) * SW + x + c];
                unsigned char *o = px + ((size_t)r * w + c) * 4;
                o[0] = o[1] = o[2] = (unsigned char)(t * 16);
                o[3] = (transp && t == 15) ? 0 : 255;
            }
        ok = save_png(path, w, h, px, 0);
        free(px);
    }
    swprintf_s(path, MAX_PATH, L"%ssrallypc_new_textures.csv", g_dir);
    int fresh = GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES;
    FILE *f = NULL;
    if (!_wfopen_s(&f, path, L"a") && f) {
        SYSTEMTIME st; GetLocalTime(&st);
        if (fresh) fputs("rip,model2_emulator_id1,sheet,x,y,width,height,transparent,first_seen\n", f);
        fprintf(f, "%08X_%08X.png,%08X,%u,%d,%u,%d,%d,%s,%04u-%02u-%02u %02u:%02u:%02u\n", id1, id2, m2, bank, x, yy, w, h,
                transp ? "yes" : "no", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        fclose(f);
    }
    logf_("capture: %s %08X_%08X.png - a Sega Rally 1 texture not in your rips (Model 2 Emulator ID1 %08X: sheet %u x %d y %u, %dx%d)",
          ok ? "saved" : "COULD NOT SAVE", id1, id2, m2, bank, x, yy, w, h);
}

/* A 3D draw (vertices start..start+count of the bound buffer): once per sheet load and range,
   check the Sega Rally 1 textures it uses against your rips (only after the stage has loaded). */
static void capture_draw(UINT count, UINT start)
{
    if (!g_cap.unknown || g_known_ready != 1 || !g_vbm || g_vb0 != (void *)g_vbm_buf || !g_nsheets) return;
    if (GetTickCount64() < g_epoch_at + 1500) return;              /* the stage may still be loading */
    UINT first = start + g_vb0_off / 112;
    if ((size_t)(first + count) * 112 > g_vbm_size) return;
    EnterCriticalSection(&g_cs);
    if (g_set_epoch != g_epoch) {
        memset(g_rng_set, 0, sizeof g_rng_set); memset(g_chk_set, 0, sizeof g_chk_set);
        g_rng_n = g_chk_n = 0; g_set_epoch = g_epoch;
    }
    if (!set_add(g_rng_set, &g_rng_n, ((unsigned long long)count << 32) | first)) {
        const Sheet *s = &g_sheet[0];
        for (UINT v = first; v < first + count; v++) {
            const unsigned char *p = g_vbm + (size_t)v * 112;
            unsigned attr = *(const unsigned *)(p + 100);
            if ((attr & 0x1000001u) != 1u) continue;                  /* textured from the Model 2 sheet */
            const unsigned short *t = (const unsigned short *)(p + 92);
            if (!t[2] || !t[3] || (t[0] & 31) || (t[1] & 31) || t[0] + t[2] > SW || t[1] + t[3] > SH) continue;
            unsigned long long key = (unsigned long long)t[0] | ((unsigned long long)t[1] << 16) |
                                     ((unsigned long long)t[2] << 32) | ((unsigned long long)t[3] << 48);
            if (set_add(g_chk_set, &g_chk_n, key)) continue;          /* this rectangle done for this load */
            const unsigned char *src = s->shadow + (size_t)t[1] * SW + t[0];
            unsigned long long fp = fp_hash_rect(src, SW, t[2], t[3]);
            if (kfp_has(fp)) continue;
            kfp_add(fp);                                              /* report each texture once */
            int uniform = 1;                                          /* a blank area: nothing to see */
            for (int y = 0; y < t[3] && uniform; y++)
                for (int x = 0; x < t[2]; x++) if (src[(size_t)y * SW + x] != src[0]) { uniform = 0; break; }
            if (!uniform) save_new_sr1(t[0], t[1], t[2], t[3], (attr & 2) != 0, fp);
        }
    }
    LeaveCriticalSection(&g_cs);
}

/* 3D vertex data the game uploads (stride 112: tex x,y,w,h as u16 at +92, attr at +100):
   note every atlas texture it uses. */
static void capture_vertices(const D3D11_BOX *box, const void *src)
{
    if (!box || !src || box->right <= box->left || (box->left % 112) || ((box->right - box->left) % 112)) return;
    const unsigned char *p = (const unsigned char *)src;
    for (UINT o = 0; o + 112 <= box->right - box->left; o += 112) {
        unsigned attr = *(const unsigned *)(p + o + 100);
        if (!(attr & 1)) continue;                                   /* untextured */
        const unsigned short *t = (const unsigned short *)(p + o + 92);
        if (!(attr & 0x1000000u)) continue;                          /* from the Model 2 sheet: see capture_draw */
        if (!t[2] || !t[3] || (t[0] & 31) || (t[1] & 31)) continue;
        int k = 0;
        while (k < g_nseen_rect && !(g_seen_rect[k].x == t[0] && g_seen_rect[k].y == t[1] &&
                                     g_seen_rect[k].w == t[2] && g_seen_rect[k].h == t[3])) k++;
        if (k < g_nseen_rect || g_nseen_rect >= MAX_SEEN_RECTS) continue;
        SeenRect r = { t[0], t[1], t[2], t[3], 0 };
        g_seen_rect[g_nseen_rect++] = r;
        if (g_trace_enabled) logf_("atlas texture %d: x %u y %u  %u x %u  attr %08x", g_nseen_rect, t[0], t[1], t[2], t[3], attr);
        if (g_cap.port_textures) save_port_rip(&g_seen_rect[g_nseen_rect - 1]);
    }
}

/* A new 1024-wide R16_UINT texture with its texels given: the port's atlas. */
static void atlas_created(ID3D11Texture2D *tex, const D3D11_TEXTURE2D_DESC *d, const D3D11_SUBRESOURCE_DATA *init)
{
    if (d->Format != DXGI_FORMAT_R16_UINT || d->Width != 1024 || d->Height < 64 || d->Height > 4096 ||
        !(d->BindFlags & D3D11_BIND_SHADER_RESOURCE) || !init || !init->pSysMem) return;
    unsigned short *c = (unsigned short *)malloc((size_t)d->Width * d->Height * 2);
    if (!c) return;
    for (UINT y = 0; y < d->Height; y++)
        memcpy(c + (size_t)y * d->Width, (const unsigned char *)init->pSysMem + (size_t)y * init->SysMemPitch, (size_t)d->Width * 2);
    EnterCriticalSection(&g_cs);
    free(g_atlas);
    g_atlas = c; g_atlas_w = d->Width; g_atlas_h = d->Height; g_atlas_tex = tex;
    if (g_cap.port_textures)                                        /* textures seen before it existed */
        for (int k = 0; k < g_nseen_rect; k++) save_port_rip(&g_seen_rect[k]);
    LeaveCriticalSection(&g_cs);
    InterlockedExchange(&g_atlas_dirty, 1);
    logf_("replace: the port's own texture atlas found (%ux%u)", d->Width, d->Height);
}

/* Which pack entries for port textures match the atlas as it is: their slot map (t7). */
static void process_atlas(void)
{
    if (!g_atlas_dirty || g_catalog_ready != 1) return;
    InterlockedExchange(&g_atlas_dirty, 0);
    memset(g_atlasmap, 0, sizeof g_atlasmap);
    int active = 0, wrong = 0;
    for (int i = 0; i < g_nent; i++) {
        Entry *e = &g_ent[i];
        if (!e->atlas) continue;
        e->atlas_matched = g_atlas && e->x + e->w <= g_atlas_w && e->y + e->h <= g_atlas_h &&
                           atlas_hash(e->x, e->y, e->w, e->h) == e->id2;
        if (!e->atlas_matched) { wrong++; continue; }
        unsigned int *cell = &g_atlasmap[(e->y >> 5) * 64 + (e->x >> 5)];
        if (!*cell) { *cell = i + 1; active++; }
        if (g_img[e->img].state >= 0) InterlockedExchange(&g_img[e->img].want, 1);
    }
    g_atlasmap_dirty = 1;
    logf_("replace: %d port textures (Stratos / Lakeside card) with a replacement%s", active,
          wrong ? "; some pack entries don't match this version's atlas and are left alone" : "");
}

/* ------------------------------------------------------------ matching */
static int entry_matches(const Sheet *s, const Entry *e)
{
    int row = e->bank * 1024 + e->y;
    if (e->x + e->w > SW || row + e->h > SH) return 0;
    return fp_hash_rect(s->shadow + (size_t)row * SW + e->x, SW, e->w, e->h) == e->fp;
}

static void process_dirty(int si)
{
    Sheet *s = &g_sheet[si];
    if (!s->any_dirty || g_catalog_ready != 1) return;
    int changed = 0;
    for (int i = 0; i < g_nent; i++) {
        Entry *e = &g_ent[i];
        if (e->atlas) continue;
        int row = e->bank * 1024 + e->y, hit = 0;
        for (int by = row >> 5; by < (row + e->h + 31) >> 5 && by < 64 && !hit; by++)
            for (int bx = e->x >> 5; bx < (e->x + e->w + 31) >> 5 && bx < 64; bx++)
                if (s->dirty[by][bx]) { hit = 1; break; }
        if (!hit) continue;
        int m = entry_matches(s, e);
        if (m != e->matched[si]) { e->matched[si] = m; changed = 1; }
        if (m && g_img[e->img].state >= 0) InterlockedExchange(&g_img[e->img].want, 1);
    }
    memset(s->dirty, 0, sizeof s->dirty);
    s->any_dirty = 0;
    if (!changed) return;
    memset(s->slotmap, 0, sizeof s->slotmap);
    int active = 0;
    for (int i = 0; i < g_nent; i++) {
        Entry *e = &g_ent[i];
        if (e->atlas || !e->matched[si]) continue;
        unsigned int *cell = &s->slotmap[((e->bank * 1024 + e->y) >> 5) * 64 + (e->x >> 5)];
        if (!*cell) { *cell = i + 1; active++; }
    }
    s->slotmap_dirty = 1;
    logf_("replace: sheet %d holds %d textures with a replacement", si, active);
}

/* ---------------------------------------------------------- GPU setup */
typedef HRESULT (WINAPI *PFN_D3DCompile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *,
                                          LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);
static HRESULT (STDMETHODCALLTYPE *o_CreatePixelShader)(ID3D11Device *, const void *, SIZE_T, ID3D11ClassLinkage *, ID3D11PixelShader **);

/* The part of scene_inserts.hlsl between "//@@NAME" and the next "//@@" line. */
static int insert_part(const char *name, const char **b, size_t *n)
{
    char tag[64];
    snprintf(tag, sizeof tag, "//@@%s", name);
    const char *p = strstr(SCENE_INSERTS, tag);
    if (!p || !(p = strchr(p, '\n'))) return 0;
    p++;
    const char *e = strstr(p, "//@@");
    if (!e) return 0;
    *b = p; *n = (size_t)(e - p);
    return 1;
}

/* The scene shader's text inside srally_pc.exe (its read-only data), or NULL. */
static char *exe_scene_source(void)
{
    static const char START[] = "cbuffer S : register(b0) { float4 vps[64]; float4 org; };";
    HMODULE m = GetModuleHandleW(NULL);
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)((char *)m + ((IMAGE_DOS_HEADER *)m)->e_lfanew);
    IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        if (memcmp(sec[i].Name, ".rdata", 6)) continue;
        const char *base = (const char *)m + sec[i].VirtualAddress;
        size_t len = sec[i].Misc.VirtualSize;
        for (size_t o = 0; o + sizeof START <= len; o++) {
            if (base[o] != 'c' || memcmp(base + o, START, sizeof START - 1)) continue;
            size_t e = o;
            while (e < len && base[e] && e - o < 262144) e++;
            char *s = (char *)malloc(e - o + 1);
            if (!s) return NULL;
            memcpy(s, base + o, e - o); s[e - o] = 0;
            if (strstr(s, "float4 psms(")) return s;
            free(s);
        }
    }
    return NULL;
}

/* Put n bytes of t into the malloc'd string s at pos. */
static char *str_insert(char *s, size_t pos, const char *t, size_t n)
{
    size_t L = strlen(s);
    char *r = (char *)realloc(s, L + n + 1);
    if (!r) { free(s); return NULL; }
    memmove(r + pos + n, r + pos, L - pos + 1);
    memcpy(r + pos, t, n);
    return r;
}

/* The game's scene shader text with the pack look-up added, or NULL (then the textures are
   left alone). */
static char *build_scene_source(void)
{
    char *src = exe_scene_source();
    if (src) logf_("replace: using the 3D shader text from srally_pc.exe (%zu bytes, %s the version this add-on was made with)",
                   strlen(src), strcmp(src, KNOWN_SCENE) ? "NOT" : "same as");
    else if (g_scene_ps_hash == KNOWN_SCENE_PS_HASH) {
        src = _strdup(KNOWN_SCENE);
        logf_("replace: the 3D shader text isn't in srally_pc.exe; the game's shader is the known version, using the add-on's copy");
    } else {
        logf_("replace: the 3D shader text isn't in srally_pc.exe and its shader is a version this add-on doesn't know (%016llx) - textures left alone", g_scene_ps_hash);
        return NULL;
    }
    static const struct { const char *part, *anchor; int after_line; } A[] = {
        { "DECLS", "struct PO {", 1 },
        { "PACK_COLOUR", "float4 psms(", 0 },
        { "GRAD", "float2 dx = ddx(i.uv), dy = ddy(i.uv);", 1 },
        { "BLOCK", "uint3 c5 = uint3(pc & 31, (pc >> 5) & 31, (pc >> 10) & 31);", 1 },
    };
    for (size_t k = 0; k < sizeof A / sizeof *A && src; k++) {
        const char *b; size_t n;
        char *p = strstr(src, A[k].anchor);
        if (p && A[k].after_line) { p = strchr(p, '\n'); if (p) p++; }
        if (!p || !insert_part(A[k].part, &b, &n)) {
            logf_("replace: the game's 3D shader has changed (no \"%s\") - textures left alone until the add-on is updated", A[k].anchor);
            free(src); return NULL;
        }
        src = str_insert(src, (size_t)(p - src), b, n);
    }
    return src;
}

static int compile_rep_ps(void)
{
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    PFN_D3DCompile compile = dc ? (PFN_D3DCompile)GetProcAddress(dc, "D3DCompile") : NULL;
    if (!compile) { logf_("replace: d3dcompiler_47.dll not available"); return 0; }
    char *scene = build_scene_source();
    if (!scene) return 0;
    size_t cap = 4096 + (size_t)g_nbk * 200 + strlen(scene) + 1;
    char *src = (char *)malloc(cap), *p = src;
    p += sprintf_s(p, cap - (p - src), "#define NBUCKETS %d\n#define BRIGHT %.4f\n", g_nbk, g_cfg.brightness);
    for (int i = 0; i < g_nbk; i++) p += sprintf_s(p, cap - (p - src), "Texture2DArray R%d : register(t%d);\n", i, 10 + i);
    p += sprintf_s(p, cap - (p - src), "#define BUCKET_SWITCH(SMP) [forcecase] switch (b) {");
    for (int i = 0; i < g_nbk; i++) p += sprintf_s(p, cap - (p - src), " case %d: return R%d.SampleGrad(SMP, uvw, gx, gy);", i, i);
    p += sprintf_s(p, cap - (p - src), " }\n");
    size_t sl = strlen(scene);
    memcpy(p, scene, sl + 1);
    p += sl;
    free(scene);
    ULONGLONG t0 = GetTickCount64();
    ID3DBlob *code = NULL, *err = NULL;
    HRESULT hr = compile(src, p - src, "srally_pc scene + pack", NULL, NULL, "psms", "ps_5_0",
                         D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    free(src);
    if (err) { logf_("replace: shader compiler says:\n%s", (const char *)ID3D10Blob_GetBufferPointer(err)); ID3D10Blob_Release(err); }
    if (FAILED(hr) || !code) { logf_("replace: shader compile failed 0x%08lx", hr); return 0; }
    hr = o_CreatePixelShader(g_dev, ID3D10Blob_GetBufferPointer(code), ID3D10Blob_GetBufferSize(code), NULL, &g_rep_ps);
    logf_("replace: scene shader compiled (%zu bytes, %llu ms)", (size_t)ID3D10Blob_GetBufferSize(code), GetTickCount64() - t0);
    ID3D10Blob_Release(code);
    return SUCCEEDED(hr);
}

static int sheet_gpu_init(Sheet *s)
{
    if (s->sm_srv) return 1;
    D3D11_TEXTURE2D_DESC sd = { 0 };
    sd.Width = 64; sd.Height = 64; sd.MipLevels = 1; sd.ArraySize = 1; sd.Format = DXGI_FORMAT_R32_UINT;
    sd.SampleDesc.Count = 1; sd.Usage = D3D11_USAGE_DEFAULT; sd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &sd, NULL, &s->sm_tex)) ||
        FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)s->sm_tex, NULL, &s->sm_srv))) return 0;
    s->slotmap_dirty = 1;
    return 1;
}

static int rep_gpu_init(void)
{
    for (int i = 0; i < g_nbk; i++) {
        Bucket *b = &g_bk[i];
        D3D11_TEXTURE2D_DESC d = { 0 };
        d.Width = b->w; d.Height = b->h; d.MipLevels = b->mips; d.ArraySize = b->count;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &d, NULL, &b->tex)) ||
            FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)b->tex, NULL, &b->srv))) {
            logf_("replace: failed to create %dx%d x%d array (out of GPU memory? lower max_size)", b->w, b->h, b->count);
            return 0;
        }
        g_rep_srvs[1 + i] = b->srv;
    }
    g_slotinfo = (unsigned int *)calloc((size_t)(g_nent ? g_nent : 1) * 4, sizeof(unsigned int));
    for (int i = 0; i < g_nent; i++) {
        Entry *e = &g_ent[i]; Image *im = &g_img[e->img];
        g_slotinfo[i * 4 + 0] = (unsigned)e->w | ((unsigned)e->h << 16);
        g_slotinfo[i * 4 + 1] = (unsigned)im->bucket;
        g_slotinfo[i * 4 + 2] = (unsigned)im->layer;
        g_slotinfo[i * 4 + 3] = (unsigned)(e->mode & 0xFF);
    }
    D3D11_BUFFER_DESC bd = { 0 };
    bd.ByteWidth = (g_nent ? g_nent : 1) * 16; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init = { g_slotinfo, 0, 0 };
    if (FAILED(ID3D11Device_CreateBuffer(g_dev, &bd, &init, &g_slotinfo_buf))) return 0;
    D3D11_SHADER_RESOURCE_VIEW_DESC vd = { 0 };
    vd.Format = DXGI_FORMAT_R32G32B32A32_UINT; vd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    vd.Buffer.FirstElement = 0; vd.Buffer.NumElements = g_nent ? g_nent : 1;
    if (FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)g_slotinfo_buf, &vd, &g_slotinfo_srv))) return 0;
    g_rep_srvs[0] = g_slotinfo_srv;
    D3D11_SAMPLER_DESC smp = { 0 };
    smp.Filter = D3D11_FILTER_ANISOTROPIC; smp.MaxAnisotropy = 8;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    smp.ComparisonFunc = D3D11_COMPARISON_NEVER; smp.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(ID3D11Device_CreateSamplerState(g_dev, &smp, &g_aniso))) return 0;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;  /* port textures that don't repeat */
    if (FAILED(ID3D11Device_CreateSamplerState(g_dev, &smp, &g_clampa))) return 0;
    D3D11_TEXTURE2D_DESC ad = { 0 };
    ad.Width = 64; ad.Height = 64; ad.MipLevels = 1; ad.ArraySize = 1; ad.Format = DXGI_FORMAT_R32_UINT;
    ad.SampleDesc.Count = 1; ad.Usage = D3D11_USAGE_DEFAULT; ad.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &ad, NULL, &g_am_tex)) ||
        FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)g_am_tex, NULL, &g_am_srv))) return 0;
    g_atlasmap_dirty = 1;
    if (!compile_rep_ps()) return 0;
    logf_("replace: GPU ready (%d buckets)", g_nbk);
    return 1;
}

/* One decoded image: full-size temp texture -> GenerateMips -> copy levels k.. into its array slice. */
static void upload_one(ID3D11DeviceContext *ctx, Image *im)
{
    Bucket *b = &g_bk[im->bucket];
    D3D11_TEXTURE2D_DESC d = { 0 };
    d.Width = im->w; d.Height = im->h; d.MipLevels = 0; d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET; d.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    ID3D11Texture2D *tmp = NULL; ID3D11ShaderResourceView *srv = NULL;
    if (SUCCEEDED(ID3D11Device_CreateTexture2D(g_dev, &d, NULL, &tmp)) &&
        SUCCEEDED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)tmp, NULL, &srv))) {
        D3D11_TEXTURE2D_DESC td; ID3D11Texture2D_GetDesc(tmp, &td);
        ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)tmp, 0, NULL, im->rgba, im->w * 4, 0);
        ID3D11DeviceContext_GenerateMips(ctx, srv);
        for (int j = 0; j < b->mips && im->k + j < (int)td.MipLevels; j++)
            ID3D11DeviceContext_CopySubresourceRegion(ctx, (ID3D11Resource *)b->tex, j + im->layer * b->mips, 0, 0, 0,
                                                      (ID3D11Resource *)tmp, im->k + j, NULL);
        im->state = 3;
    } else {
        logf_("replace: upload failed for %ls", im->path);
        im->state = -1;
    }
    if (srv) ID3D11ShaderResourceView_Release(srv);
    if (tmp) ID3D11Texture2D_Release(tmp);
    free(im->rgba); im->rgba = NULL;
    if (im->state == 3) {
        g_uploaded++;
        for (int i = 0; i < g_nent; i++)
            if (g_ent[i].img == (int)(im - g_img)) { g_slotinfo[i * 4 + 3] |= 0x100; g_slotinfo_dirty = 1; }
    }
}

/* Once per frame, before the 3D (render thread). */
static void rep_tick(ID3D11DeviceContext *ctx)
{
    if (!g_cfg.enabled || g_gpu_failed || g_catalog_ready != 1) return;
    if (!g_gpu_ready) {
        if (!rep_gpu_init()) { g_gpu_failed = 1; logf_("replace: disabled (GPU setup failed)"); return; }
        g_gpu_ready = 1;
    }
    for (int si = 0; si < g_nsheets; si++) {
        if (g_sheet_readback[si]) { InterlockedExchange(&g_sheet_readback[si], 0); sheet_readback(ctx, si); }
        process_dirty(si);
        Sheet *s = &g_sheet[si];
        if (s->slotmap_dirty && sheet_gpu_init(s)) {
            ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)s->sm_tex, 0, NULL, s->slotmap, 64 * 4, 0);
            s->slotmap_dirty = 0;
        }
    }
    process_atlas();
    if (g_atlasmap_dirty && g_am_tex) {
        ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)g_am_tex, 0, NULL, g_atlasmap, 64 * 4, 0);
        g_atlasmap_dirty = 0;
    }
    ULONGLONG now = GetTickCount64();
    for (int n = 0; n < 4 && now - g_last_upload >= 4; n++) {      /* a few images a frame */
        int pick = -1;
        for (int i = 0; i < g_nimg; i++)
            if (g_img[i].state == 2) { if (pick < 0 || (g_img[i].want && !g_img[pick].want)) pick = i; }
        if (pick < 0) break;
        upload_one(ctx, &g_img[pick]);
        if (g_uploaded == g_nimg || g_uploaded % 50 == 0) logf_("replace: %d/%d images uploaded", g_uploaded, g_nimg);
        if (!g_img[pick].want) break;                               /* off-screen ones: one a frame */
    }
    g_last_upload = now;
    if (g_slotinfo_dirty) {
        ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)g_slotinfo_buf, 0, NULL, g_slotinfo, 0, 0);
        g_slotinfo_dirty = 0;
    }
}

/* The sheet bound at t0 decides which slot map goes to t8. */
static int g_bound_sheet = -1, g_rep_bound;

static void rep_bind_slotmap(ID3D11DeviceContext *real)
{
    if (!g_rep_bound || g_bound_sheet < 0) return;
    ID3D11ShaderResourceView *sm = g_sheet[g_bound_sheet].sm_srv;
    ID3D11DeviceContext_PSSetShaderResources(real, 8, 1, &sm);
}

/* The game binds its 3D shader: use ours instead (with its resources). */
static int rep_bind(ID3D11DeviceContext *real)
{
    if (!g_gpu_ready || !g_rep_ps) return 0;
    ID3D11DeviceContext_PSSetShader(real, g_rep_ps, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(real, 7, 1, &g_am_srv);
    ID3D11DeviceContext_PSSetShaderResources(real, 9, 1 + g_nbk, g_rep_srvs);
    ID3D11DeviceContext_PSSetSamplers(real, 14, 1, &g_clampa);
    ID3D11DeviceContext_PSSetSamplers(real, 15, 1, &g_aniso);
    g_rep_bound = 1;
    rep_bind_slotmap(real);
    return 1;
}

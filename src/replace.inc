/*
 * Texture replacement (included by proxy.c).
 *
 * Reads the texture pack exactly as the old Model 2 emulator did (srallyc.pat:
 * "ID1 ID2 mode file.png"), and the original dumps (TextureRips\ID1_ID2.png).
 *
 *  - Detection: ID1 gives each texture's sheet/x/y/w/h. A CPU shadow of the game's
 *    texture sheet is kept from its UpdateSubresource calls; when an area changes,
 *    every pat entry there is compared with its original dump. Texels that are
 *    transparent (15) in the native sheet are ignored, because the old emulator
 *    filled those with smeared neighbours in its dumps.
 *  - Images: decoded by worker threads (WIC), grouped by size into texture arrays
 *    (largest side capped by max_size), mipmapped on the GPU, uploaded a few per
 *    frame, textures currently on screen first.
 *  - Drawing: the game's 3D pixel shader is swapped for m2replace.hlsl, which looks
 *    up (sheet, x, y) in a slot map and samples the replacement when w/h match.
 */
#include <wincodec.h>
#include <process.h>
#include "m2replace_hlsl.h"

typedef struct {
    unsigned id1, id2;
    int bank, x, y, w, h, mode, img;
    unsigned char *rip;          /* original texels (4-bit), w*h - only without a fingerprint */
    unsigned long long fp;       /* fingerprint: FNV-1a 64 of the w*h texels as the game holds them */
    int matched;
} Entry;

/* FNV-1a 64 over 4-bit texels (one byte each) - the fingerprint written by make_fingerprints.py */
static unsigned long long fp_hash_rect(const unsigned char *src, int stride, int w, int h)
{
    unsigned long long v = 1469598103934665603ULL;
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

#define MAX_BUCKETS 96
static Entry  *g_ent;   static int g_nent;
static Image  *g_img;   static int g_nimg;
static Bucket  g_bk[MAX_BUCKETS]; static int g_nbk;

static struct {
    int enabled, max_size, auto_capture, threads, follow_fades;
    float brightness, default_light;
    wchar_t pack[MAX_PATH], pat[MAX_PATH], images[MAX_PATH], originals[MAX_PATH], fingerprints[MAX_PATH], hud[MAX_PATH];
} g_cfg;

static volatile LONG g_catalog_ready;    /* 1 = entries/images/buckets known, -1 = failed */
static int g_gpu_ready, g_gpu_failed;
static ID3D11PixelShader *g_rep_ps;
static ID3D11Texture2D *g_slotmap_tex; static ID3D11ShaderResourceView *g_slotmap_srv;
static ID3D11Buffer *g_slotinfo_buf;   static ID3D11ShaderResourceView *g_slotinfo_srv;
static ID3D11SamplerState *g_aniso;
static ID3D11ShaderResourceView *g_rep_srvs[3 + MAX_BUCKETS];   /* t2 slotmap, t3 slotinfo, t4 fade, t5.. buckets */
static unsigned int g_slotmap[128 * 64];
static unsigned int *g_slotinfo;          /* 4 uints per entry */
static int g_slotmap_dirty, g_slotinfo_dirty;
static ULONGLONG g_last_upload;
static int g_uploaded;

/*
 * Palette tracking for fades. The game fades scenes by rewriting its colour ramps
 * (16 x 8192 dynamic texture, mapped every frame). Colour-mode replacements don't
 * go through the ramp, so per row we derive: t = how far the ramp has been lifted
 * toward white versus its recent normal, k = how much its range has shrunk
 * (darkening). The shader blends/darkens replacements by these.
 */
#define PAL_ROWS 8192
static ID3D11Texture2D *g_pal_tex;
static unsigned char *g_pal_shadow;          /* 16 x 8192 BGRA, pitch 64 */
static void *g_pal_real_ptr; static UINT g_pal_real_pitch; static int g_pal_mapped;
static float g_base0[PAL_ROWS], g_baseS[PAL_ROWS];
static float g_fade[PAL_ROWS * 2];           /* (t, k) per row */
static int g_fade_init, g_fade_dirty;
static ULONGLONG g_pal_last;
static ID3D11Texture2D *g_fade_tex; static ID3D11ShaderResourceView *g_fade_srv;

static void palette_changed(void)
{
    ULONGLONG now = GetTickCount64();
    float dt = g_pal_last ? (now - g_pal_last) / 1000.0f : 0.0f;
    if (dt > 0.1f) dt = 0.1f;
    g_pal_last = now;
    const float rate = 0.2f;                 /* baseline adapts by 0.2 per second */
    for (int r = 0; r < PAL_ROWS; r++) {
        const unsigned char *e0 = g_pal_shadow + (size_t)r * 64, *e15 = e0 + 15 * 4;   /* BGRA */
        int mn = e0[0] < e0[1] ? e0[0] : e0[1]; if (e0[2] < mn) mn = e0[2];
        float lo = mn / 255.0f;
        int s = 0;
        for (int c = 0; c < 3; c++) { int d = e15[c] - e0[c]; if (d > s) s = d; }
        float S = s / 255.0f;
        if (!g_fade_init) { g_base0[r] = 0.0f; g_baseS[r] = S; }
        float b0 = g_base0[r] + rate * dt;    /* decaying minimum of the ramp's bottom */
        g_base0[r] = lo < b0 ? lo : b0;
        float bS = g_baseS[r] - rate * dt;    /* decaying maximum of the ramp's range */
        g_baseS[r] = S > bS ? S : bS;
        float t = g_base0[r] < 0.999f ? (lo - g_base0[r]) / (1.0f - g_base0[r]) : 0.0f;
        if (t < 0) t = 0;
        if (t > 1) t = 1;
        float den = (1.0f - t) * g_baseS[r];
        float k = g_baseS[r] > 0.01f ? (den > 0.001f ? S / den : 1.0f) : 1.0f;
        if (k > 1) k = 1;
        if (k < 0) k = 0;
        g_fade[r * 2] = t; g_fade[r * 2 + 1] = k;
    }
    g_fade_init = 1;
    g_fade_dirty = 1;
}

/* sheet shadow: 4-bit texels, [bank][y][x] */
static ID3D11Texture2D *g_sheet_tex;
static unsigned char *g_shadow;
static int g_sheet_w = 2048, g_sheet_h = 2048;
static volatile LONG g_full_readback = 1;
static unsigned char g_dirty[2][64][64];   /* 32x32 blocks */
static int g_any_dirty;

/* ------------------------------------------------------------- config */
static int is_abs_path(const wchar_t *p) { return p[0] && (p[1] == L':' || p[0] == L'\\' || p[0] == L'/'); }

/* path relative to pack_dir (or absolute) */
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
            fputs("; d3d11 texture-replacement proxy for the native Sega Rally port\n"
                  "[texture_pack]\n"
                  "; 0 = leave the 3D textures as the game draws them\n"
                  "enabled=1\n"
                  "; pack folder: relative to the game folder, or a full path\n"
                  "pack_dir=SegaRally4K\n"
                  "; these are relative to pack_dir (or full paths)\n"
                  "pat=scripts\\srallyc.pat\n"
                  "images=scripts\n"
                  "; how the proxy recognises each original texture (size + 64-bit hash per texture)\n"
                  "fingerprints=scripts\\srallyc.fp\n"
                  "; only used for textures that have no fingerprint\n"
                  "originals=TextureRips\n"
                  "; largest replacement side in pixels (bigger images are downscaled); 1024 saves GPU memory\n"
                  "max_size=2048\n"
                  "; multiplier for colour-mode (1-15) replacements\n"
                  "brightness=1.0\n"
                  "; lighting for colour-mode polygons whose colour ramp is tinted (e.g. spectators)\n"
                  "default_light=0.91\n"
                  "; 1 = colour-mode replacements follow the game's fades (experimental)\n"
                  "follow_fades=0\n"
                  "decode_threads=3\n"
                  "\n[hud]\n"
                  "; 0 = leave the HUD / 2D graphics as the game draws them\n"
                  "enabled=1\n"
                  "; HUD folder: relative to the game folder, or a full path; empty = <pack_dir>\\HUD\n"
                  "dir=\n"
                  "\n[capture]\n"
                  "; all off: nothing is saved while you play (these are tools for making the pack)\n"
                  "home_key=0\n"
                  "auto_capture=0\n"
                  "layers=0\n", f);
            fclose(f);
        }
    }
    g_cfg.enabled = GetPrivateProfileIntW(L"texture_pack", L"enabled", 1, ini);
    g_cfg.max_size = GetPrivateProfileIntW(L"texture_pack", L"max_size", 2048, ini);
    g_cfg.threads = GetPrivateProfileIntW(L"texture_pack", L"decode_threads", 3, ini);
    g_cfg.follow_fades = GetPrivateProfileIntW(L"texture_pack", L"follow_fades", 0, ini);
    g_cfg.auto_capture = GetPrivateProfileIntW(L"capture", L"auto_capture", 0, ini);
    GetPrivateProfileStringW(L"texture_pack", L"brightness", L"1.0", buf, MAX_PATH, ini);
    g_cfg.brightness = (float)_wtof(buf);
    if (g_cfg.brightness <= 0) g_cfg.brightness = 1.0f;
    GetPrivateProfileStringW(L"texture_pack", L"default_light", L"0.91", buf, MAX_PATH, ini);
    g_cfg.default_light = (float)_wtof(buf);
    if (g_cfg.default_light <= 0) g_cfg.default_light = 0.91f;
    g_auto_capture = g_cfg.auto_capture;
    g_home_capture = GetPrivateProfileIntW(L"capture", L"home_key", 0, ini);
    if (g_cfg.max_size < 64) g_cfg.max_size = 64;
    if (g_cfg.threads < 1) g_cfg.threads = 1;
    if (g_cfg.threads > 8) g_cfg.threads = 8;
    GetPrivateProfileStringW(L"texture_pack", L"pack_dir", L"SegaRally4K", buf, MAX_PATH, ini);
    if (is_abs_path(buf)) wcscpy_s(g_cfg.pack, MAX_PATH, buf);
    else swprintf_s(g_cfg.pack, MAX_PATH, L"%s%s", g_dir, buf);          /* relative to the game folder */
    { size_t L = wcslen(g_cfg.pack); while (L && (g_cfg.pack[L - 1] == L'\\' || g_cfg.pack[L - 1] == L'/')) g_cfg.pack[--L] = 0; }
    GetPrivateProfileStringW(L"texture_pack", L"pat", L"scripts\\srallyc.pat", buf, MAX_PATH, ini);   cfg_path(g_cfg.pat, buf);
    GetPrivateProfileStringW(L"texture_pack", L"images", L"scripts", buf, MAX_PATH, ini);             cfg_path(g_cfg.images, buf);
    GetPrivateProfileStringW(L"texture_pack", L"originals", L"TextureRips", buf, MAX_PATH, ini);      cfg_path(g_cfg.originals, buf);
    GetPrivateProfileStringW(L"texture_pack", L"fingerprints", L"scripts\\srallyc.fp", buf, MAX_PATH, ini); cfg_path(g_cfg.fingerprints, buf);
    GetPrivateProfileStringW(L"hud", L"dir", L"", buf, MAX_PATH, ini);
    if (!buf[0]) swprintf_s(g_cfg.hud, MAX_PATH, L"%s\\HUD", g_cfg.pack);
    else if (is_abs_path(buf)) wcscpy_s(g_cfg.hud, MAX_PATH, buf);
    else swprintf_s(g_cfg.hud, MAX_PATH, L"%s%s", g_dir, buf);
    logf_("config: enabled=%d max_size=%d brightness=%g threads=%d auto_capture=%d pack=%ls hud=%ls",
          g_cfg.enabled, g_cfg.max_size, g_cfg.brightness, g_cfg.threads, g_cfg.auto_capture, g_cfg.pack, g_cfg.hud);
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
        /* keep at most a few decoded images waiting for upload */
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
    IWICImagingFactory *fac = wic_factory();
    FILE *f = NULL;
    if (!fac || _wfopen_s(&f, g_cfg.pat, L"r") || !f) {
        logf_("replace: cannot open %ls", g_cfg.pat);
        InterlockedExchange(&g_catalog_ready, -1);
        return 0;
    }
    /* fingerprints: "ID1 ID2 W H OPAQUE HASH" (hex), from make_fingerprints.py */
    typedef struct { unsigned id1, id2; int w, h, opaque; unsigned long long fp; } Fp;
    Fp *fps = NULL; int nfp = 0, fpcap = 0, by_fp = 0, by_rip = 0;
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
        } else {
            logf_("replace: no fingerprint file %ls - using the original dumps in %ls", g_cfg.fingerprints, g_cfg.originals);
        }
    }
    int cap = 1024;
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
        unsigned hi = id1 >> 16, lo = id1 & 0xFFFF;
        e->id1 = id1; e->id2 = id2; e->mode = mode;
        e->w = 32 << (lo & 7); e->h = 32 << ((lo >> 3) & 7);
        e->x = (hi & 0x3F) * 32; e->y = ((hi >> 6) & 0x1F) * 32;
        e->bank = (hi >> 12) & 1;            /* page 1 -> sheet 0, page 3 -> sheet 1 */

        /* how to recognise the original: its fingerprint, or else its original dump */
        const Fp *fpe = NULL;
        for (int i = 0; i < nfp; i++) if (fps[i].id1 == id1 && fps[i].id2 == id2) { fpe = &fps[i]; break; }
        if (fpe) {
            /* a fingerprint is an exact match, so any texture with a visible texel can be
               recognised (the similarity check below needs a minimum of visible texels) */
            if (fpe->w != e->w || fpe->h != e->h || fpe->opaque < 1) {
                logf_("replace: fingerprint for %X_%X unusable (pat line for %s skipped)", id1, id2, file);
                skipped++; continue;
            }
            e->fp = fpe->fp; e->rip = NULL; by_fp++;
        } else {
            wchar_t rp[MAX_PATH]; int rw, rh;
            swprintf_s(rp, MAX_PATH, L"%s\\%X_%X.png", g_cfg.originals, id1, id2);
            unsigned char *rgba = wic_load_rgba(fac, rp, &rw, &rh);
            if (!rgba || rw != e->w || rh != e->h) {
                logf_("replace: no fingerprint or original for %X_%X (pat line for %s skipped)", id1, id2, file);
                free(rgba); skipped++; continue;
            }
            e->rip = (unsigned char *)malloc((size_t)rw * rh);
            for (int i = 0; i < rw * rh; i++) e->rip[i] = rgba[i * 4] >> 4;
            free(rgba); by_rip++;
        }

        /* replacement image (shared between entries naming the same file) */
        wchar_t ip[MAX_PATH], wf[512];
        MultiByteToWideChar(CP_ACP, 0, file, -1, wf, 512);
        swprintf_s(ip, MAX_PATH, L"%s\\%s", g_cfg.images, wf);
        int found = -1;
        for (int i = 0; i < g_nimg; i++) if (!_wcsicmp(g_img[i].path, ip)) { found = i; break; }
        if (found < 0) {
            Image *im = &g_img[g_nimg];
            wcscpy_s(im->path, MAX_PATH, ip);
            if (!png_dims(ip, &im->w, &im->h) || im->w <= 0 || im->h <= 0) {
                logf_("replace: cannot read %ls", ip); free(e->rip); skipped++; continue;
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
    logf_("replace: textures recognised by fingerprint: %d, by original dump: %d", by_fp, by_rip);

    /* buckets by size */
    Image **order = (Image **)malloc(g_nimg * sizeof(Image *));
    for (int i = 0; i < g_nimg; i++) order[i] = &g_img[i];
    qsort(order, g_nimg, sizeof(Image *), cmp_img_dims);
    for (int i = 0; i < g_nimg; i++) {
        Image *im = order[i];
        if (!g_nbk || g_bk[g_nbk - 1].w != im->bw || g_bk[g_nbk - 1].h != im->bh) {
            if (g_nbk == MAX_BUCKETS) { im->state = -1; continue; }
            Bucket *b = &g_bk[g_nbk++];
            b->w = im->bw; b->h = im->bh; b->count = 0;
            b->mips = ilog2(im->bw > im->bh ? im->bw : im->bh) + 1;
        }
        im->bucket = g_nbk - 1;
        im->layer = g_bk[g_nbk - 1].count++;
    }
    free(order);
    IWICImagingFactory_Release(fac);
    CoUninitialize();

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

static void rep_start(void)
{
    if (!g_cfg.enabled) return;
    g_shadow = (unsigned char *)calloc((size_t)2 * g_sheet_w * g_sheet_h, 1);
    g_pal_shadow = (unsigned char *)calloc((size_t)PAL_ROWS * 64, 1);
    HANDLE th = (HANDLE)_beginthreadex(NULL, 0, catalog_thread, NULL, 0, NULL);
    if (th) CloseHandle(th);
}

/* -------------------------------------------------------- sheet shadow */
static void mark_dirty(int bank, int x0, int y0, int x1, int y1)
{
    if (bank < 0 || bank > 1) return;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > 2048) x1 = 2048;
    if (y1 > 2048) y1 = 2048;
    for (int by = y0 >> 5; by <= (y1 - 1) >> 5 && by < 64; by++)
        for (int bx = x0 >> 5; bx <= (x1 - 1) >> 5 && bx < 64; bx++)
            g_dirty[bank][by][bx] = 1;
    g_any_dirty = 1;
}

/* Called for UpdateSubresource on the sheet (BGRA8, texel in red = byte 2). */
static void shadow_update(UINT sub, const D3D11_BOX *box, const void *src, UINT rowpitch)
{
    if (!g_shadow || !src) return;
    int bank = (int)sub;           /* MipLevels = 1 */
    if (bank < 0 || bank > 1) return;
    int x0 = box ? (int)box->left : 0, y0 = box ? (int)box->top : 0;
    int x1 = box ? (int)box->right : g_sheet_w, y1 = box ? (int)box->bottom : g_sheet_h;
    if (x1 > g_sheet_w) x1 = g_sheet_w;
    if (y1 > g_sheet_h) y1 = g_sheet_h;
    for (int y = y0; y < y1; y++) {
        const unsigned char *s = (const unsigned char *)src + (size_t)(y - y0) * rowpitch;
        unsigned char *d = g_shadow + ((size_t)bank * g_sheet_h + y) * g_sheet_w;
        for (int x = x0; x < x1; x++) {
            int n = (s[(x - x0) * 4 + 2] * 15 + 127) / 255;
            d[x] = (unsigned char)n;
        }
    }
    mark_dirty(bank, x0, y0, x1, y1);
}

static void shadow_full_readback(ID3D11DeviceContext *ctx)
{
    Sheet sh = { 0 };
    if (!g_sheet_tex || !read_sheet(ctx, (ID3D11Resource *)g_sheet_tex, &sh)) return;
    if (sh.w == g_sheet_w && sh.h == g_sheet_h && sh.slices >= 2)
        memcpy(g_shadow, sh.n, (size_t)2 * g_sheet_w * g_sheet_h);
    free(sh.n);
    mark_dirty(0, 0, 0, 2048, 2048);
    mark_dirty(1, 0, 0, 2048, 2048);
}

/* ------------------------------------------------------------ matching */
static int entry_matches(const Entry *e)
{
    if (e->x + e->w > g_sheet_w || e->y + e->h > g_sheet_h) return 0;
    if (!e->rip)                                  /* fingerprint: the texels must be exactly the original */
        return fp_hash_rect(g_shadow + ((size_t)e->bank * g_sheet_h + e->y) * g_sheet_w + e->x, g_sheet_w, e->w, e->h) == e->fp;
    int opaque = 0, agree = 0;
    for (int y = 0; y < e->h; y++) {
        const unsigned char *s = g_shadow + ((size_t)e->bank * g_sheet_h + e->y + y) * g_sheet_w + e->x;
        const unsigned char *r = e->rip + (size_t)y * e->w;
        for (int x = 0; x < e->w; x++) {
            if (s[x] == 15) continue;
            opaque++;
            agree += s[x] == r[x];
        }
    }
    int need = e->w * e->h / 64;
    if (need < 8) need = 8;
    return opaque >= need && agree * 100 >= opaque * 99;
}

static void process_dirty(void)
{
    if (!g_any_dirty || g_catalog_ready != 1) return;
    int changed = 0;
    for (int i = 0; i < g_nent; i++) {
        Entry *e = &g_ent[i];
        int hit = 0;
        for (int by = e->y >> 5; by < (e->y + e->h) >> 5 && !hit; by++)
            for (int bx = e->x >> 5; bx < (e->x + e->w) >> 5; bx++)
                if (g_dirty[e->bank][by][bx]) { hit = 1; break; }
        if (!hit) continue;
        int m = entry_matches(e);
        if (m != e->matched) { e->matched = m; changed = 1; }
        if (m && g_img[e->img].state >= 0) InterlockedExchange(&g_img[e->img].want, 1);
    }
    memset(g_dirty, 0, sizeof g_dirty);
    g_any_dirty = 0;
    if (!changed) return;
    memset(g_slotmap, 0, sizeof g_slotmap);
    int active = 0;
    for (int i = 0; i < g_nent; i++) {
        Entry *e = &g_ent[i];
        if (!e->matched) continue;
        unsigned int *cell = &g_slotmap[(e->bank * 64 + (e->y >> 5)) * 64 + (e->x >> 5)];
        if (!*cell) { *cell = i + 1; active++; }
    }
    g_slotmap_dirty = 1;
    logf_("replace: %d textures with a replacement are in the sheet", active);
}

/* ---------------------------------------------------------- GPU setup */
typedef HRESULT (WINAPI *PFN_D3DCompile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *,
                                          LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);

static HRESULT (STDMETHODCALLTYPE *o_CreatePixelShader)(ID3D11Device *, const void *, SIZE_T, ID3D11ClassLinkage *, ID3D11PixelShader **);

static int compile_rep_ps(void)
{
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    PFN_D3DCompile compile = dc ? (PFN_D3DCompile)GetProcAddress(dc, "D3DCompile") : NULL;
    if (!compile) { logf_("replace: d3dcompiler_47.dll not available"); return 0; }

    size_t cap = 4096 + (size_t)g_nbk * 160 + sizeof(M2REPLACE_HLSL);
    char *src = (char *)malloc(cap), *p = src;
    p += sprintf_s(p, cap - (p - src), "#define NBUCKETS %d\n#define BRIGHT %.4f\n#define DEFAULT_LIGHT %.4f\n#define FOLLOW_FADES %d\n",
                   g_nbk, g_cfg.brightness, g_cfg.default_light, g_cfg.follow_fades ? 1 : 0);
    for (int i = 0; i < g_nbk; i++) p += sprintf_s(p, cap - (p - src), "Texture2DArray R%d : register(t%d);\n", i, 5 + i);
    p += sprintf_s(p, cap - (p - src), "#define BUCKET_SWITCH [forcecase] switch (b) {");
    for (int i = 0; i < g_nbk; i++) p += sprintf_s(p, cap - (p - src), " case %d: return R%d.SampleGrad(s_aniso, uvw, gx, gy);", i, i);
    p += sprintf_s(p, cap - (p - src), " }\n");
    memcpy(p, M2REPLACE_HLSL, sizeof(M2REPLACE_HLSL));
    p += sizeof(M2REPLACE_HLSL) - 1;

    ID3DBlob *code = NULL, *err = NULL;
    HRESULT hr = compile(src, p - src, "m2replace.hlsl", NULL, NULL, "PSMain", "ps_5_0",
                         D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    free(src);
    if (err) { logf_("replace: shader compiler says:\n%s", (const char *)ID3D10Blob_GetBufferPointer(err)); ID3D10Blob_Release(err); }
    if (FAILED(hr) || !code) { logf_("replace: shader compile failed 0x%08lx", hr); return 0; }
    hr = o_CreatePixelShader(g_dev, ID3D10Blob_GetBufferPointer(code), ID3D10Blob_GetBufferSize(code), NULL, &g_rep_ps);
    ID3D10Blob_Release(code);
    return SUCCEEDED(hr);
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
        g_rep_srvs[3 + i] = b->srv;
    }
    D3D11_TEXTURE2D_DESC sd = { 0 };
    sd.Width = 64; sd.Height = 128; sd.MipLevels = 1; sd.ArraySize = 1; sd.Format = DXGI_FORMAT_R32_UINT;
    sd.SampleDesc.Count = 1; sd.Usage = D3D11_USAGE_DEFAULT; sd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &sd, NULL, &g_slotmap_tex)) ||
        FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)g_slotmap_tex, NULL, &g_slotmap_srv))) return 0;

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
    g_rep_srvs[0] = g_slotmap_srv;
    g_rep_srvs[1] = g_slotinfo_srv;

    /* per-palette-row fade (t, k); starts as "no fade" */
    for (int r = 0; r < PAL_ROWS; r++) if (!g_fade_init) { g_fade[r * 2] = 0.0f; g_fade[r * 2 + 1] = 1.0f; }
    D3D11_TEXTURE2D_DESC fd = { 0 };
    fd.Width = 1; fd.Height = PAL_ROWS; fd.MipLevels = 1; fd.ArraySize = 1; fd.Format = DXGI_FORMAT_R32G32_FLOAT;
    fd.SampleDesc.Count = 1; fd.Usage = D3D11_USAGE_DEFAULT; fd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA fi = { g_fade, 8, 0 };
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &fd, &fi, &g_fade_tex)) ||
        FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)g_fade_tex, NULL, &g_fade_srv))) return 0;
    g_rep_srvs[2] = g_fade_srv;

    D3D11_SAMPLER_DESC smp = { 0 };
    smp.Filter = D3D11_FILTER_ANISOTROPIC; smp.MaxAnisotropy = 8;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    smp.ComparisonFunc = D3D11_COMPARISON_NEVER; smp.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(ID3D11Device_CreateSamplerState(g_dev, &smp, &g_aniso))) return 0;

    if (!compile_rep_ps()) return 0;
    g_slotmap_dirty = 1;
    logf_("replace: GPU ready (%d buckets)", g_nbk);
    return 1;
}

/* Upload one decoded image: full-size temp texture -> GenerateMips -> copy levels k.. into its array slice. */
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

/* Called on main-3D draws (render thread). */
static void rep_tick(ID3D11DeviceContext *ctx)
{
    if (!g_cfg.enabled || g_gpu_failed || g_catalog_ready != 1) return;
    if (!g_gpu_ready) {
        if (!rep_gpu_init()) { g_gpu_failed = 1; logf_("replace: disabled (GPU setup failed)"); return; }
        g_gpu_ready = 1;
    }
    if (g_full_readback) { InterlockedExchange(&g_full_readback, 0); shadow_full_readback(ctx); }
    process_dirty();

    ULONGLONG now = GetTickCount64();
    if (now - g_last_upload >= 8) {
        int pick = -1;
        for (int i = 0; i < g_nimg; i++)
            if (g_img[i].state == 2) { if (pick < 0 || (g_img[i].want && !g_img[pick].want)) pick = i; }
        if (pick >= 0) {
            upload_one(ctx, &g_img[pick]);
            g_last_upload = now;
            if (g_uploaded == g_nimg || g_uploaded % 50 == 0) logf_("replace: %d/%d images uploaded", g_uploaded, g_nimg);
        }
    }
    if (g_slotmap_dirty) {
        ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)g_slotmap_tex, 0, NULL, g_slotmap, 64 * 4, 0);
        g_slotmap_dirty = 0;
    }
    if (g_fade_dirty && g_fade_tex) {
        ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)g_fade_tex, 0, NULL, g_fade, 8, 0);
        g_fade_dirty = 0;
    }
    if (g_slotinfo_dirty) {
        ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)g_slotinfo_buf, 0, NULL, g_slotinfo, 0, 0);
        g_slotinfo_dirty = 0;
    }
}

/* Swap in the replacement shader + its resources when the game binds its 3D shader. */
static int rep_bind(ID3D11DeviceContext *real)
{
    if (!g_gpu_ready || !g_rep_ps) return 0;
    ID3D11DeviceContext_PSSetShader(real, g_rep_ps, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(real, 2, 3 + g_nbk, g_rep_srvs);
    ID3D11DeviceContext_PSSetSamplers(real, 1, 1, &g_aniso);
    return 1;
}

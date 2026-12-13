/*
 * 2D tile layers (HUD / menu text / background pictures), included by proxy.c
 * after replace.inc.
 *
 * The port draws the Model 2 tile layers into 496x384 BGRA dynamic textures and
 * maps them every frame. The proxy hands the game a CPU copy to write into
 * (copied to the real mapping on Unmap), then per frame:
 *
 *  - Auto capture ([capture] layers=1): if the layer contains an 8x8 tile (on the
 *    0,0 grid) not seen before, the whole layer is saved to texdump\layers\
 *    auto_NNNN_layerI.png (numbering continues across sessions). Frames with see-
 *    through areas are saved at once; fully opaque pictures once they hold still.
 *  - Replacement ([hud] enabled=1): HD tiles from tools\hud_tiles.py split
 *    (HUD\tiles.txt + HUD\tiles\*.png, version 2). Cells are matched by *shape*
 *    (which pixels share a colour), so one HD painting covers every colour variant
 *    of a graphic; the shader recolours it to the colours the game is using now.
 *    If the layer is scrolled, the grid offset is searched for and followed.
 */

#define LW 496
#define LH 384
#define LCOLS (LW / 8)
#define LROWS (LH / 8)
#define CMW (LCOLS + 2)          /* cell map with a border, so scrolled grids fit */
#define CMH (LROWS + 2)
#define MAXC 16                  /* colours per tile (4bpp) */
#define ATLAS_COLS 64            /* HD tiles per row of the tile atlas */
#define MAXTILES 16384           /* atlas / colour table height limit */

typedef struct {
    unsigned char *shadow;               /* LW*LH BGRA, pitch LW*4 */
    void *real; UINT real_pitch; int mapped;
    unsigned int cellmap[CMW * CMH];     /* slot+1 | ncol<<20 | identity<<31; texel (CMW-1,CMH-1) = offset */
    unsigned char cellpal[CMW * CMH * MAXC * 4];   /* RGBA colours of each cell, by shape number */
    int cm_dirty, nrep, ox, oy, pic;     /* pic: whole picture on screen (index+1) */
    unsigned long long prev_frame, last_search_frame;
    ULONGLONG last_dump;
    ID3D11Texture2D *cm_tex, *cp_tex; ID3D11ShaderResourceView *cm_srv, *cp_srv;
} LayerState;
static LayerState g_ls[MAX_LAYERS];

/* ---- hashing ---- */
static unsigned long long fnv64(const unsigned char *p, size_t n)
{
    unsigned long long h = 1469598103934665603ULL;
    while (n--) { h ^= *p++; h *= 1099511628211ULL; }
    return h;
}

/* ---- seen-tile set (auto capture) ---- */
static unsigned long long *g_seen_tiles; static size_t g_seen_cap, g_seen_n;
static int seen_tile_has(unsigned long long h)
{
    if (!g_seen_cap) return 0;
    for (size_t i = h & (g_seen_cap - 1);; i = (i + 1) & (g_seen_cap - 1)) {
        if (!g_seen_tiles[i]) return 0;
        if (g_seen_tiles[i] == h) return 1;
    }
}
static void seen_tile_add(unsigned long long h)
{
    if (!h) h = 1;
    if (g_seen_n * 2 >= g_seen_cap) {
        size_t nc = g_seen_cap ? g_seen_cap * 2 : 16384;
        unsigned long long *nt = (unsigned long long *)calloc(nc, sizeof *nt), *old = g_seen_tiles;
        for (size_t i = 0; i < g_seen_cap; i++) if (old[i])
            for (size_t j = old[i] & (nc - 1);; j = (j + 1) & (nc - 1)) if (!nt[j]) { nt[j] = old[i]; break; }
        free(old); g_seen_tiles = nt; g_seen_cap = nc;
    }
    for (size_t i = h & (g_seen_cap - 1);; i = (i + 1) & (g_seen_cap - 1)) {
        if (g_seen_tiles[i] == h) return;
        if (!g_seen_tiles[i]) { g_seen_tiles[i] = h; g_seen_n++; return; }
    }
}

/* ---- cell shape ---- */
/* Partition of an 8x8 BGRA cell: 0 = transparent, colours 1..n in order of first
 * appearance. Returns n (0 = empty, -1 = more than MAXC colours). cols gets BGRA. */
static int cell_shape(const unsigned char *shadow, int cx, int cy, unsigned char part[64], unsigned int cols[MAXC])
{
    int n = 0;
    for (int y = 0; y < 8; y++) {
        const unsigned int *row = (const unsigned int *)(shadow + ((size_t)(cy + y) * LW + cx) * 4);
        for (int x = 0; x < 8; x++) {
            unsigned int p = row[x];
            if (!(p >> 24)) { part[y * 8 + x] = 0; continue; }
            int k = 0;
            while (k < n && cols[k] != p) k++;
            if (k == n) { if (n == MAXC) return -1; cols[n++] = p; }
            part[y * 8 + x] = (unsigned char)(k + 1);
        }
    }
    return n;
}

/* ---- HD tile dictionary (by shape) ---- */
/* Original squares: the full files (your HUD folder) give each original 8x8 square's pixel
 * layout; the shared pack gives only fingerprints (shape hash, outline key). A fingerprinted
 * square is "learned" - its layout copied from the screen - the first time it is seen exactly,
 * which the fade, overlay and recolouring features need. */
typedef struct {
    unsigned char part[64]; int ncol; unsigned int ref[MAXC];   /* ref colours, RGBA bytes in memory order */
    int size; unsigned char *rgba; unsigned long long h, mk; char id[24];
    int learned;                                                /* part[] holds the original */
} HudTile;
static HudTile *g_ht; static int g_nht;
static int *g_ht_table; static int g_ht_cap;
static volatile LONG g_hud_loaded;
static int g_hud_gpu, g_hud_failed, g_hud_T;
static ID3D11Texture2D *g_hud_arr, *g_hud_ref, *g_hud_orig; static ID3D11ShaderResourceView *g_hud_srv, *g_hud_ref_srv, *g_hud_orig_srv;
static ID3D11PixelShader *g_hud_ps; static ID3D11SamplerState *g_hud_lin;
static int g_capture_layers = 1, g_hud_enabled = 1;
static int g_auto_layer_dumps;

static unsigned long long shape_hash(const unsigned char part[64], int n)
{
    return fnv64(part, 64) ^ ((unsigned long long)n * 0x9E3779B97F4A7C15ULL);
}

/* Tiles bucketed by outline (which pixels are transparent), for faded variants. */
typedef struct { unsigned long long mask; int first; } MaskBucket;
static MaskBucket *g_mb; static int g_mb_cap;
static int *g_mb_next;                                  /* chain within a bucket */

static unsigned long long part_mask(const unsigned char part[64])
{
    unsigned long long m = 0;
    for (int i = 0; i < 64; i++) if (part[i]) m |= 1ULL << i;
    return m;
}

/* outline key: FNV-1a 64 of the 64-bit outline mask (little-endian bytes) */
static unsigned long long mask_key(unsigned long long m)
{
    unsigned char b[8];
    for (int i = 0; i < 8; i++) b[i] = (unsigned char)(m >> (i * 8));
    return fnv64(b, 8);
}
#define MK_FULL (mask_key(~0ULL))
#define MK_EMPTY (mask_key(0ULL))

/* parse "#<shape hash>[:<outline key>[:<plain>]]" (fingerprinted square) */
static int parse_fp(const char *s, unsigned long long *h, unsigned long long *mk, int *plain)
{
    unsigned long long a = 0, b = 0; int p = 0;
    if (s[0] != '#') return 0;
    int got = sscanf_s(s + 1, "%llx:%llx:%d", &a, &b, &p);
    if (got < 1) return 0;
    *h = a; if (mk) *mk = b; if (plain) *plain = p;
    return got;
}

/* original-pixels atlas slots learned since the last upload */
static unsigned char *g_orig_dirty; static int g_orig_dirty_cap, g_orig_any;
static void learn_tile(int k, const unsigned char part[64])
{
    HudTile *t = &g_ht[k];
    if (t->learned) return;
    memcpy(t->part, part, 64); t->learned = 1;
    if (k < g_orig_dirty_cap) { g_orig_dirty[k] = 1; g_orig_any = 1; }
}

/* `cell` is tile `t` with some colour regions merged (fading text does this). */
static int coarsening_of(const unsigned char *t, const unsigned char *cell)
{
    unsigned char map[MAXC + 1] = { 0 };
    for (int i = 0; i < 64; i++) {
        unsigned char a = t[i], b = cell[i];
        if ((a == 0) != (b == 0)) return 0;
        if (!a) continue;
        if (!map[a]) map[a] = b;
        else if (map[a] != b) return 0;
    }
    return 1;
}

/* Other colourings of edited tiles (tiles.txt "= ..." lines): the same graphic in
 * another colour (target = tile) or an unrelated graphic sharing the outline (-1). */
typedef struct { unsigned char part[64]; int ncol; unsigned char rgba[MAXC][4]; int target; unsigned long long h; int hashed; } HudVar;
static HudVar *g_hv; static int g_nhv;

/* Patterns (HUD\patterns.txt): font characters, graphics and instruments you painted. Each is
 * recognised anywhere on its layer from its anchor cells and drawn cell by cell from your
 * painting (plain cells included); cells that differ on screen (a moving needle, another
 * digit in the gear box) show the game's changed pixels over the painting. */
typedef struct {
    int layer, need, n, cap, nanch, detail;      /* detail: cells that are not one plain colour */
    int *c, *r, *slot, *ncol;
    unsigned char (*part)[64];
    unsigned char (*cols)[MAXC][4];
    unsigned long long *h, *mk;                  /* shape hash, outline key of each original square */
    unsigned char *plain, *learned;              /* one plain colour; part[] known */
} HudPat;
static HudPat *g_pat; static int g_npat;
typedef struct { unsigned long long h; int p, j; } PatAnchor;
static PatAnchor *g_pa, *g_pm; static int g_npa, g_npm;       /* by exact shape / by outline */
static int *g_hv_table; static int g_hv_cap;

/* colour distance between a cell's colours (shadow BGRA as uint) and RGBA bytes */
static int col_dist(const unsigned int *cols, const unsigned char (*rgba)[4], int n)
{
    int d = 0;
    for (int j = 0; j < n; j++) {
        unsigned int p = cols[j];
        d += abs((int)((p >> 16) & 255) - rgba[j][0]) + abs((int)((p >> 8) & 255) - rgba[j][1])
           + abs((int)(p & 255) - rgba[j][2]) + abs((int)(p >> 24) - rgba[j][3]);
    }
    return d;
}

static int hud_lookup(const unsigned char part[64], int n, const unsigned int *cols)
{
    if ((!g_ht_cap && !g_hv_cap) || n <= 0) return -1;
    unsigned long long h = shape_hash(part, n);
    /* exact shape: the edited tile or listed colouring whose colours are closest */
    int best = -2, bestd = 0x7fffffff;
    if (g_ht_cap)
        for (int i = (int)(h & (g_ht_cap - 1));; i = (i + 1) & (g_ht_cap - 1)) {
            int v = g_ht_table[i];
            if (!v) break;
            HudTile *t = &g_ht[v - 1];
            if (t->h == h && t->ncol == n && (!t->learned || !memcmp(t->part, part, 64))) {
                int d = col_dist(cols, (const unsigned char (*)[4])t->ref, n);
                if (d < bestd) { bestd = d; best = v - 1; }
            }
        }
    if (g_hv_cap)
        for (int i = (int)(h & (g_hv_cap - 1));; i = (i + 1) & (g_hv_cap - 1)) {
            int v = g_hv_table[i];
            if (!v) break;
            HudVar *t = &g_hv[v - 1];
            if (t->h == h && t->ncol == n && (t->hashed || !memcmp(t->part, part, 64))) {
                /* drawing a variant needs the target's layout: learned, or the same shape */
                if (t->target >= 0 && !g_ht[t->target].learned && g_ht[t->target].h != h) continue;
                int d = col_dist(cols, (const unsigned char (*)[4])t->rgba, n);
                if (d < bestd) { bestd = d; best = t->target; }
            }
        }
    if (best >= 0 && g_ht[best].h == h && g_ht[best].ncol == n) learn_tile(best, part);
    if (best != -2) return best;
    /* not an exact shape: a faded variant of a tile with the same outline? */
    unsigned long long m = part_mask(part);
    if (!g_mb_cap || m == ~0ULL) return -1;             /* opaque pictures: exact only */
    unsigned long long key = mask_key(m);
    for (int i = (int)((key >> 32) & (g_mb_cap - 1));; i = (i + 1) & (g_mb_cap - 1)) {
        if (!g_mb[i].first) return -1;
        if (g_mb[i].mask != key) continue;
        for (int k = g_mb[i].first - 1; k >= 0; k = g_mb_next[k] - 1)
            if (g_ht[k].learned && g_ht[k].ncol > n && coarsening_of(g_ht[k].part, part)) return k;
        return -1;
    }
}

static void build_mask_buckets(void)
{
    g_mb_cap = 1; while (g_mb_cap < g_nht * 2 + 2) g_mb_cap *= 2;
    g_mb = (MaskBucket *)calloc(g_mb_cap, sizeof *g_mb);
    g_mb_next = (int *)calloc(g_nht ? g_nht : 1, sizeof(int));
    for (int k = g_nht - 1; k >= 0; k--) {
        unsigned long long key = g_ht[k].mk;
        if (key == MK_FULL) continue;
        for (int i = (int)((key >> 32) & (g_mb_cap - 1));; i = (i + 1) & (g_mb_cap - 1)) {
            if (!g_mb[i].first) { g_mb[i].mask = key; g_mb[i].first = k + 1; break; }
            if (g_mb[i].mask == key) { g_mb_next[k] = g_mb[i].first; g_mb[i].first = k + 1; break; }
        }
    }
}

static int hexval(int c) { return c <= '9' ? c - '0' : (c | 32) - 'a' + 10; }

/* Whole background pictures (HUD\pictures.txt): recognised by anchor cells. */
#define MAXANCH 24
typedef struct {
    int nanch, ac[MAXANCH], ar[MAXANCH], an[MAXANCH];
    unsigned char ap[MAXANCH][64];
    unsigned long long ah[MAXANCH]; int ahashed[MAXANCH];   /* fingerprinted anchor: shape hash */
    unsigned char acol[MAXANCH][MAXC][4];
    unsigned char *rgba; int w, h;
    ID3D11Texture2D *tex; ID3D11ShaderResourceView *srv;
} HudPic;
static HudPic *g_pics; static int g_npic;

static void pictures_load(IWICImagingFactory *fac, const wchar_t *dir)
{
    wchar_t path[MAX_PATH];
    swprintf_s(path, MAX_PATH, L"%s\\pictures.txt", dir);
    FILE *f = NULL;
    if (_wfopen_s(&f, path, L"r") || !f) return;
    static char line[8192];
    g_pics = (HudPic *)calloc(64, sizeof(HudPic));
    while (g_npic < 64 && fgets(line, sizeof line, f)) {
        char *ctx = NULL, *tok = strtok_s(line, " \r\n", &ctx);
        if (!tok) continue;
        HudPic *p = &g_pics[g_npic];
        memset(p, 0, sizeof *p);
        wchar_t wn[200];
        MultiByteToWideChar(CP_ACP, 0, tok, -1, wn, 200);
        while ((tok = strtok_s(NULL, " \r\n", &ctx)) && p->nanch < MAXANCH) {
            int c, r; char hex[300];
            if (sscanf_s(tok, "%d,%d,%299s", &c, &r, hex, (unsigned)sizeof hex) != 3) continue;
            int a = p->nanch, at;                                       /* at: where the colours start */
            p->ac[a] = c; p->ar[a] = r; p->an[a] = 0; p->ahashed[a] = 0;
            if (hex[0] == '#') {                                        /* fingerprint "#<shape hash>" */
                if (!parse_fp(hex, &p->ah[a], NULL, NULL)) continue;
                p->ahashed[a] = 1;
                const char *cm = strchr(hex, ',');
                at = cm ? (int)(cm - hex) : (int)strlen(hex);
            } else {
                if (strlen(hex) < 128) continue;
                for (int i = 0; i < 64; i++) p->ap[a][i] = (unsigned char)(hexval(hex[i * 2]) * 16 + hexval(hex[i * 2 + 1]));
                at = 128;
            }
            if (hex[at] == ',') {                                       /* colours, for picking by colour */
                int nc = (int)(strlen(hex) - at - 1) / 8;
                if (nc > MAXC) nc = MAXC;
                for (int k = 0; k < nc; k++)
                    for (int q = 0; q < 4; q++) p->acol[a][k][q] = (unsigned char)(hexval(hex[at + 1 + k * 8 + q * 2]) * 16 + hexval(hex[at + 1 + k * 8 + q * 2 + 1]));
                p->an[a] = nc;
            }
            p->nanch++;
        }
        swprintf_s(path, MAX_PATH, L"%s\\elements\\%s.png", dir, wn);
        p->rgba = wic_load_rgba(fac, path, &p->w, &p->h);
        if (p->rgba && p->nanch >= 8) g_npic++;
        else free(p->rgba);
    }
    fclose(f);
    logf_("hud: %d whole background pictures loaded", g_npic);
}

/* Which edited picture (if any) the layer currently shows, from its anchor cells. */
static int find_picture(const unsigned char *shadow)
{
    unsigned char part[64]; unsigned int cols[MAXC];
    int best = 0, bestd = 0x7fffffff;
    for (int i = 0; i < g_npic; i++) {               /* same outline (blue / dark menu backdrop): */
        HudPic *p = &g_pics[i];                       /* the one whose colours are closest */
        int ok = 1, d = 0;
        for (int a = 0; a < p->nanch && ok; a++) {
            if (p->ac[a] * 8 + 8 > LW || p->ar[a] * 8 + 8 > LH) { ok = 0; break; }
            int n = cell_shape(shadow, p->ac[a] * 8, p->ar[a] * 8, part, cols);
            ok = n > 0 && (p->ahashed[a] ? shape_hash(part, n) == p->ah[a] : !memcmp(part, p->ap[a], 64));
            if (ok && p->an[a] == n) d += col_dist(cols, (const unsigned char (*)[4])p->acol[a], n);
        }
        if (ok && d < bestd) { bestd = d; best = i + 1; }
    }
    return best;
}

static void known_load(const wchar_t *dir);

static int anchor_cmp(const void *a, const void *b)
{
    unsigned long long x = ((const PatAnchor *)a)->h, y = ((const PatAnchor *)b)->h;
    return x < y ? -1 : x > y;
}

/* HUD\patterns.txt: "pattern <name> <layer> <need %> <n> <anchors>" then n lines
 * "<c> <r> <slice id|-> <ncol> <shape> <colours>" (anchor cells first). Slices are appended
 * to g_ht after the shared-tile lookup tables are built, so only patterns use them. */
static void patterns_load(IWICImagingFactory *fac, const wchar_t *dir, int *cap)
{
    wchar_t path[MAX_PATH];
    swprintf_s(path, MAX_PATH, L"%s\\patterns.txt", dir);
    FILE *f = NULL;
    if (_wfopen_s(&f, path, L"r") || !f) return;
    int pcap = 0, acap = 0, mcap = 0, full = 0;
    char line[1024];
    HudPat *s = NULL;
    while (fgets(line, sizeof line, f)) {
        char a[64], phex[160], chex[160]; int layer, need, n, na, c, r, nc;
        if (!strncmp(line, "pattern ", 8)) {
            s = NULL;
            if (sscanf_s(line + 8, "%63s %d %d %d %d", a, (unsigned)sizeof a, &layer, &need, &n, &na) != 5 || n < 1 || n > 4096) continue;
            if (g_npat == pcap) { pcap = pcap ? pcap * 2 : 64; g_pat = (HudPat *)realloc(g_pat, pcap * sizeof *g_pat); }
            s = &g_pat[g_npat++];
            memset(s, 0, sizeof *s);
            s->layer = layer; s->need = need; s->cap = n; s->nanch = na;
            s->c = (int *)calloc(n, sizeof(int)); s->r = (int *)calloc(n, sizeof(int));
            s->slot = (int *)calloc(n, sizeof(int)); s->ncol = (int *)calloc(n, sizeof(int));
            s->part = (unsigned char (*)[64])calloc(n, 64);
            s->cols = (unsigned char (*)[MAXC][4])calloc(n, MAXC * 4);
            s->h = (unsigned long long *)calloc(n, sizeof(unsigned long long));
            s->mk = (unsigned long long *)calloc(n, sizeof(unsigned long long));
            s->plain = (unsigned char *)calloc(n, 1); s->learned = (unsigned char *)calloc(n, 1);
            continue;
        }
        if (!s || s->n >= s->cap) continue;
        if (sscanf_s(line, "%d %d %63s %d %159s %159s", &c, &r, a, (unsigned)sizeof a, &nc, phex, (unsigned)sizeof phex,
                     chex, (unsigned)sizeof chex) != 6 || (phex[0] != '#' && strlen(phex) != 128) || nc < 0 || nc > MAXC
            || (nc == 0 ? strcmp(chex, "-") != 0 : (int)strlen(chex) != nc * 8))
            continue;                                   /* nc 0: a square empty in the original */
        int j = s->n;
        s->c[j] = c; s->r[j] = r; s->ncol[j] = nc;
        if (phex[0] == '#') {                           /* fingerprint "#<shape hash>:<outline key>:<plain>" */
            int pl = 0;
            if (parse_fp(phex, &s->h[j], &s->mk[j], &pl) != 3) continue;
            s->plain[j] = (unsigned char)pl; s->learned[j] = 0;
        } else {
            for (int i = 0; i < 64; i++) s->part[j][i] = (unsigned char)(hexval(phex[i * 2]) * 16 + hexval(phex[i * 2 + 1]));
            s->h[j] = shape_hash(s->part[j], nc);
            s->mk[j] = mask_key(part_mask(s->part[j]));
            s->plain[j] = nc == 1 && part_mask(s->part[j]) == ~0ULL;
            s->learned[j] = 1;
        }
        for (int k = 0; k < nc; k++)
            for (int q = 0; q < 4; q++) s->cols[j][k][q] = (unsigned char)(hexval(chex[k * 8 + q * 2]) * 16 + hexval(chex[k * 8 + q * 2 + 1]));
        int slot = -1;
        if (strcmp(a, "-")) {
            for (int k = g_nht - 1; k >= 0; k--) if (!strcmp(g_ht[k].id, a)) { slot = k; break; }
            if (slot < 0 && g_nht >= MAXTILES) full++;
            if (slot < 0 && g_nht < MAXTILES) {                          /* this pattern's own slice */
                if (g_nht == *cap) { *cap *= 2; g_ht = (HudTile *)realloc(g_ht, *cap * sizeof(HudTile)); }
                HudTile *t = &g_ht[g_nht];
                memset(t, 0, sizeof *t);
                memcpy(t->part, s->part[j], 64);
                memcpy(t->ref, s->cols[j], sizeof t->ref);
                t->ncol = nc; t->h = s->h[j]; t->mk = s->mk[j]; t->learned = s->learned[j];
                wchar_t wt[64]; int w, h;
                MultiByteToWideChar(CP_ACP, 0, a, -1, wt, 64);
                swprintf_s(path, MAX_PATH, L"%s\\tiles\\%s.png", dir, wt);
                t->rgba = wic_load_rgba(fac, path, &w, &h);
                if (t->rgba && w == h) {
                    t->size = w; strcpy_s(t->id, sizeof t->id, a);
                    if (w > g_hud_T) g_hud_T = w;
                    slot = g_nht++;
                } else free(t->rgba);
            }
        }
        s->slot[j] = slot;
        if (nc > 0 && !s->plain[j]) s->detail++;
        if (j < s->nanch) {                                           /* anchor: index it */
            if (g_npa == acap) { acap = acap ? acap * 2 : 256; g_pa = (PatAnchor *)realloc(g_pa, acap * sizeof *g_pa); }
            g_pa[g_npa++] = (PatAnchor){ s->h[j], g_npat - 1, j };
            if (s->mk[j] != MK_EMPTY && s->mk[j] != MK_FULL) {        /* by outline too (faded anchors) */
                if (g_npm == mcap) { mcap = mcap ? mcap * 2 : 256; g_pm = (PatAnchor *)realloc(g_pm, mcap * sizeof *g_pm); }
                g_pm[g_npm++] = (PatAnchor){ s->mk[j], g_npat - 1, j };
            }
        }
        s->n++;
    }
    fclose(f);
    if (g_npa) qsort(g_pa, g_npa, sizeof *g_pa, anchor_cmp);
    if (g_npm) qsort(g_pm, g_npm, sizeof *g_pm, anchor_cmp);
    if (full) logf_("hud: more than %d HD tiles - %d painted cells of patterns ignored", MAXTILES, full);
}

/* Load HUD\tiles.txt (v2) + tiles\*.png, on a COM-initialised worker thread. */
static void hud_load(IWICImagingFactory *fac)
{
    wchar_t dir[MAX_PATH], path[MAX_PATH];
    wcscpy_s(dir, MAX_PATH, g_cfg.hud);                   /* [hud] dir, default <pack_dir>\HUD */
    swprintf_s(path, MAX_PATH, L"%s\\tiles.txt", dir);
    pictures_load(fac, dir);
    known_load(dir);
    FILE *f = NULL;
    if (_wfopen_s(&f, path, L"r") || !f) {
        logf_("hud: no %ls (no tile edits yet)", path);
        if (g_npic) InterlockedExchange(&g_hud_loaded, 1);
        return;
    }
    int cap = 256, skipped = 0, overflow = 0;
    g_ht = (HudTile *)calloc(cap, sizeof(HudTile));
    char line[1024];
    int vcap = 256;
    g_hv = (HudVar *)calloc(vcap, sizeof(HudVar));
    char (*vtid)[64] = (char (*)[64])calloc(vcap, 64);
    while (fgets(line, sizeof line, f)) {
        char tid[64], phex[160], chex[160]; int size, n;
        if (line[0] == '=') {
            if (sscanf_s(line + 1, "%63s %d %159s %159s", tid, (unsigned)sizeof tid, &n, phex, (unsigned)sizeof phex,
                         chex, (unsigned)sizeof chex) != 4 || (phex[0] != '#' && strlen(phex) != 128) || n < 1 || n > MAXC || (int)strlen(chex) != n * 8) {
                skipped++; continue;
            }
            if (g_nhv == vcap) {
                vcap *= 2;
                g_hv = (HudVar *)realloc(g_hv, vcap * sizeof(HudVar));
                vtid = (char (*)[64])realloc(vtid, (size_t)vcap * 64);
            }
            HudVar *v = &g_hv[g_nhv];
            memset(v, 0, sizeof *v);
            if (phex[0] == '#') {                         /* fingerprint "#<shape hash>" */
                if (!parse_fp(phex, &v->h, NULL, NULL)) { skipped++; continue; }
                v->hashed = 1;
            } else {
                for (int i = 0; i < 64; i++) v->part[i] = (unsigned char)(hexval(phex[i * 2]) * 16 + hexval(phex[i * 2 + 1]));
                v->h = shape_hash(v->part, n);
            }
            for (int k = 0; k < n; k++)
                for (int c = 0; c < 4; c++) v->rgba[k][c] = (unsigned char)(hexval(chex[k * 8 + c * 2]) * 16 + hexval(chex[k * 8 + c * 2 + 1]));
            v->ncol = n; v->target = -1;
            strcpy_s(vtid[g_nhv], 64, tid);
            g_nhv++;
            continue;
        }
        if (sscanf_s(line, "%63s %d %d %159s %159s", tid, (unsigned)sizeof tid, &size, &n, phex, (unsigned)sizeof phex,
                     chex, (unsigned)sizeof chex) != 5 || (phex[0] != '#' && strlen(phex) != 128) || n < 1 || n > MAXC || (int)strlen(chex) != n * 8) {
            skipped++; continue;
        }
        if (g_nht >= MAXTILES) { overflow++; continue; }  /* atlas limit */
        if (g_nht == cap) { cap *= 2; g_ht = (HudTile *)realloc(g_ht, cap * sizeof(HudTile)); }
        HudTile *t = &g_ht[g_nht];
        memset(t, 0, sizeof *t);
        unsigned long long fh = 0, fmk = 0;
        if (phex[0] == '#') {                             /* fingerprint "#<shape hash>:<outline key>" */
            if (parse_fp(phex, &fh, &fmk, NULL) < 2) { skipped++; continue; }
        } else {
            for (int i = 0; i < 64; i++) t->part[i] = (unsigned char)(hexval(phex[i * 2]) * 16 + hexval(phex[i * 2 + 1]));
        }
        for (int k = 0; k < n; k++) {
            unsigned char b[4];
            for (int c = 0; c < 4; c++) b[c] = (unsigned char)(hexval(chex[k * 8 + c * 2]) * 16 + hexval(chex[k * 8 + c * 2 + 1]));
            memcpy(&t->ref[k], b, 4);                     /* RGBA as stored */
        }
        t->ncol = n;
        wchar_t wt[64]; int w, h;
        MultiByteToWideChar(CP_ACP, 0, tid, -1, wt, 64);
        swprintf_s(path, MAX_PATH, L"%s\\tiles\\%s.png", dir, wt);
        t->rgba = wic_load_rgba(fac, path, &w, &h);
        if (!t->rgba || w != h) { free(t->rgba); skipped++; continue; }
        t->size = w;
        if (phex[0] == '#') { t->h = fh; t->mk = fmk; t->learned = 0; }
        else { t->h = shape_hash(t->part, n); t->mk = mask_key(part_mask(t->part)); t->learned = 1; }
        strcpy_s(t->id, sizeof t->id, tid);
        if (w > g_hud_T) g_hud_T = w;
        g_nht++;
    }
    fclose(f);
    if (overflow) logf_("hud: more than %d HD tiles - %d ignored", MAXTILES, overflow);
    if (skipped) logf_("hud: %d lines in tiles.txt skipped (old format? re-run hud_tiles.py split)", skipped);
    g_ht_cap = 1; while (g_ht_cap < g_nht * 2 + 2) g_ht_cap *= 2;
    g_ht_table = (int *)calloc(g_ht_cap, sizeof(int));
    for (int k = 0; k < g_nht; k++)
        for (int i = (int)(g_ht[k].h & (g_ht_cap - 1));; i = (i + 1) & (g_ht_cap - 1))
            if (!g_ht_table[i]) { g_ht_table[i] = k + 1; break; }
    build_mask_buckets();
    /* resolve variant targets by tile id, then index the variants by shape */
    int nsame = 0;
    for (int k = 0; k < g_nhv; k++)
        if (strcmp(vtid[k], "-"))
            for (int j = 0; j < g_nht; j++)
                if (!strcmp(g_ht[j].id, vtid[k])) { g_hv[k].target = j; nsame++; break; }
    free(vtid);
    if (g_nhv) {
        g_hv_cap = 1; while (g_hv_cap < g_nhv * 2 + 2) g_hv_cap *= 2;
        g_hv_table = (int *)calloc(g_hv_cap, sizeof(int));
        for (int k = 0; k < g_nhv; k++)
            for (int i = (int)(g_hv[k].h & (g_hv_cap - 1));; i = (i + 1) & (g_hv_cap - 1))
                if (!g_hv_table[i]) { g_hv_table[i] = k + 1; break; }
    }
    int nshared = g_nht;
    patterns_load(fac, dir, &cap);
    g_orig_dirty_cap = g_nht;
    g_orig_dirty = (unsigned char *)calloc(g_nht ? g_nht : 1, 1);
    {   /* fingerprint functions self-check (hud_fingerprint.py prints the same three values) */
        unsigned char z[64] = { 0 }, s[64]; for (int i = 0; i < 64; i++) s[i] = (unsigned char)(i % 3);
        logf_("hud: fingerprint check %016llX %016llX %016llX", mask_key(~0ULL), shape_hash(z, 0), shape_hash(s, 2));
    }
    logf_("hud: %d HD tiles loaded (max %d px), %d colour variants (%d same graphic, %d left alone), "
          "%d painted patterns (%d own slices)", nshared, g_hud_T, g_nhv, nsame, g_nhv - nsame, g_npat, g_nht - nshared);
    InterlockedExchange(&g_hud_loaded, 1);
}

static unsigned __stdcall hud_load_thread(void *arg)
{
    (void)arg;
    IWICImagingFactory *fac = wic_factory();
    if (fac) { hud_load(fac); IWICImagingFactory_Release(fac); }
    CoUninitialize();
    return 0;
}

static const char HUD_PS[] =
"Texture2D tex : register(t0); SamplerState smp : register(s0);\n"
"Texture2D<uint> cellmap : register(t1); Texture2D tiles : register(t2);\n"
"Texture2D refpal : register(t3); Texture2D cellpal : register(t4); Texture2D pic : register(t5);\n"
"Texture2D origs : register(t6);\n"
"SamplerState lin : register(s1);\n"
"struct PSIn { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 col : COLOR0; };\n"
"float4 main(PSIn i) : SV_Target {\n"

"  uint offs = cellmap.Load(int3(63, 49, 0));\n"
"  float2 p = i.uv * float2(496.0, 384.0) - float2(offs & 255u, (offs >> 8) & 255u);\n"
"  int2 c = clamp((int2)floor(p / 8.0) + 1, int2(0, 0), int2(62, 48));\n"
"  uint s = cellmap.Load(int3(c, 0));\n"
"  float4 t = cellmap.Load(int3(62, 49, 0)) != 0u ? pic.Sample(lin, i.uv) : tex.Sample(smp, i.uv);   /* whole picture as the base */\n"
"  [branch] if (s != 0u) {\n"
"    uint slot = (s & 0xFFFFFu) - 1u, n = (s >> 20) & 31u;\n"
"    uint tw, th; tiles.GetDimensions(tw, th); float T = tw / 64.0;\n"
"    float2 f = clamp(frac(p / 8.0), 0.5 / T, 1.0 - 0.5 / T);   /* stay inside this tile of the atlas */\n"
"    float4 hd = tiles.SampleLevel(lin, (float2(slot % 64u, slot / 64u) + f) * T / float2(tw, th), 0);\n"
"    [branch] if ((s >> 31) == 0u) {\n"
"      float best = 1e9; uint bk = 0u;\n"
"      [loop] for (uint k = 0u; k < n; k++) {\n"
"        float3 d = hd.rgb - refpal.Load(int3(k, slot, 0)).rgb; float dd = dot(d, d);\n"
"        if (dd < best) { best = dd; bk = k; }\n"
"      }\n"
"      hd.rgb = saturate(cellpal.Load(int3(c.x * 16 + bk, c.y, 0)).rgb + hd.rgb - refpal.Load(int3(bk, slot, 0)).rgb);\n"
"    }\n"
"    [branch] if ((s >> 30) & 1u) {   /* placed graphic, changed cell: the game's changed pixels over the HD art */\n"
"      float4 o = origs.Load(int3(int2(slot % 64u, slot / 64u) * 8 + (int2)floor(frac(p / 8.0) * 8.0), 0));\n"
"      float4 g = tex.Load(int3((int2)floor(i.uv * float2(496.0, 384.0)), 0));\n"
"      if (any(abs(g - o) > 0.02)) hd = g;\n"
"    }\n"
"    t = hd;\n"
"  }\n"
"  return t * i.col;\n"
"}\n";

static int hud_gpu_init(ID3D11DeviceContext *ctx)
{
    int T = g_hud_T ? g_hud_T : 8, nt = g_nht ? g_nht : 1;    /* a dummy tile if only pictures are edited */
    int arows = (nt + ATLAS_COLS - 1) / ATLAS_COLS;
    while (arows * T > 16384 && T > 8) T /= 2;                 /* keep the atlas within D3D11 limits */
    D3D11_TEXTURE2D_DESC d = { 0 };
    d.Width = ATLAS_COLS * T; d.Height = arows * T; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    unsigned char *atlas = (unsigned char *)calloc((size_t)d.Width * d.Height, 4);
    if (!atlas) return 0;
    for (int k = 0; k < g_nht; k++) {                         /* nearest-resize each tile to T */
        HudTile *t = &g_ht[k];
        int ax = (k % ATLAS_COLS) * T, ay = (k / ATLAS_COLS) * T;
        for (int y = 0; y < T; y++) for (int x = 0; x < T; x++)
            memcpy(atlas + ((size_t)(ay + y) * d.Width + ax + x) * 4, t->rgba + ((size_t)(y * t->size / T) * t->size + x * t->size / T) * 4, 4);
    }
    D3D11_SUBRESOURCE_DATA ai = { atlas, d.Width * 4, 0 };
    HRESULT hr = ID3D11Device_CreateTexture2D(g_dev, &d, &ai, &g_hud_arr);
    free(atlas);
    if (FAILED(hr) || FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)g_hud_arr, NULL, &g_hud_srv))) return 0;

    /* reference colours: one row of 16 per HD tile */
    unsigned int *ref = (unsigned int *)calloc((size_t)nt * MAXC, 4);
    for (int k = 0; k < g_nht; k++) memcpy(ref + (size_t)k * MAXC, g_ht[k].ref, sizeof g_ht[k].ref);
    D3D11_TEXTURE2D_DESC rd = { 0 };
    rd.Width = MAXC; rd.Height = nt; rd.MipLevels = 1; rd.ArraySize = 1; rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rd.SampleDesc.Count = 1; rd.Usage = D3D11_USAGE_DEFAULT; rd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA ri = { ref, MAXC * 4, 0 };
    hr = ID3D11Device_CreateTexture2D(g_dev, &rd, &ri, &g_hud_ref);
    free(ref);
    if (FAILED(hr) || FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)g_hud_ref, NULL, &g_hud_ref_srv))) return 0;

    D3D11_SAMPLER_DESC smp = { 0 };
    smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    smp.ComparisonFunc = D3D11_COMPARISON_NEVER; smp.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(ID3D11Device_CreateSamplerState(g_dev, &smp, &g_hud_lin))) return 0;

    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    PFN_D3DCompile compile = dc ? (PFN_D3DCompile)GetProcAddress(dc, "D3DCompile") : NULL;
    if (!compile) return 0;
    ID3DBlob *code = NULL, *err = NULL;
    hr = compile(HUD_PS, sizeof HUD_PS - 1, "hud_ps", NULL, NULL, "main", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    if (err) { logf_("hud: shader compiler says:\n%s", (const char *)ID3D10Blob_GetBufferPointer(err)); ID3D10Blob_Release(err); }
    if (FAILED(hr) || !code) return 0;
    hr = o_CreatePixelShader(g_dev, ID3D10Blob_GetBufferPointer(code), ID3D10Blob_GetBufferSize(code), NULL, &g_hud_ps);
    ID3D10Blob_Release(code);
    if (FAILED(hr)) return 0;
    for (int i = 0; i < g_npic; i++) {                         /* whole pictures, with mipmaps */
        HudPic *p = &g_pics[i];
        D3D11_TEXTURE2D_DESC pd = { 0 };
        pd.Width = p->w; pd.Height = p->h; pd.MipLevels = 0; pd.ArraySize = 1; pd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        pd.SampleDesc.Count = 1; pd.Usage = D3D11_USAGE_DEFAULT;
        pd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET; pd.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
        if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &pd, NULL, &p->tex)) ||
            FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)p->tex, NULL, &p->srv))) { p->srv = NULL; continue; }
        ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)p->tex, 0, NULL, p->rgba, p->w * 4, 0);
        ID3D11DeviceContext_GenerateMips(ctx, p->srv);
    }
    {   /* each slot's original 8x8 pixels (atlas), for patterns drawn over changed cells */
        int no = g_nht ? g_nht : 1, orows = (no + ATLAS_COLS - 1) / ATLAS_COLS;
        D3D11_TEXTURE2D_DESC od = { 0 };
        od.Width = ATLAS_COLS * 8; od.Height = orows * 8; od.MipLevels = 1; od.ArraySize = 1; od.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        od.SampleDesc.Count = 1; od.Usage = D3D11_USAGE_DEFAULT; od.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        unsigned int *ob = (unsigned int *)calloc((size_t)od.Width * od.Height, 4);
        for (int k = 0; k < g_nht; k++) {
            int ax = (k % ATLAS_COLS) * 8, ay = (k / ATLAS_COLS) * 8;
            for (int q = 0; q < 64; q++)
                ob[(size_t)(ay + q / 8) * od.Width + ax + q % 8] = g_ht[k].part[q] ? g_ht[k].ref[g_ht[k].part[q] - 1] : 0;
        }
        D3D11_SUBRESOURCE_DATA oi = { ob, od.Width * 4, 0 };
        HRESULT ohr = ID3D11Device_CreateTexture2D(g_dev, &od, &oi, &g_hud_orig);
        free(ob);
        if (FAILED(ohr) || FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)g_hud_orig, NULL, &g_hud_orig_srv))) return 0;
    }
    logf_("hud: GPU ready (%d tiles at %d px, %d pictures)", g_nht, g_hud_T, g_npic);
    return 1;
}

/* Per-layer cell map + cell colours, created when that layer first needs them. */
static int ensure_cellmap(int li)
{
    LayerState *L = &g_ls[li];
    if (L->cm_srv && L->cp_srv) return 1;
    D3D11_TEXTURE2D_DESC cd = { 0 };
    cd.Width = CMW; cd.Height = CMH; cd.MipLevels = 1; cd.ArraySize = 1; cd.Format = DXGI_FORMAT_R32_UINT;
    cd.SampleDesc.Count = 1; cd.Usage = D3D11_USAGE_DEFAULT; cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &cd, NULL, &L->cm_tex)) ||
        FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)L->cm_tex, NULL, &L->cm_srv))) return 0;
    cd.Width = CMW * MAXC; cd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &cd, NULL, &L->cp_tex)) ||
        FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)L->cp_tex, NULL, &L->cp_srv))) return 0;
    L->cm_dirty = 1;
    return 1;
}

static int layer_index(ID3D11Resource *r)
{
    for (int i = 0; i < g_nlayers; i++) if (r == (ID3D11Resource *)g_layer_tex[i]) return i;
    return -1;
}

/* Save the layer as RGBA PNG (auto capture). */
static void save_layer(int li)
{
    wchar_t path[MAX_PATH];
    swprintf_s(path, MAX_PATH, L"%stexdump", g_dir);           CreateDirectoryW(path, NULL);
    swprintf_s(path, MAX_PATH, L"%stexdump\\layers", g_dir);   CreateDirectoryW(path, NULL);
    swprintf_s(path, MAX_PATH, L"%stexdump\\layers\\auto_%04d_layer%d.png", g_dir, ++g_auto_layer_dumps, li);
    unsigned char *px = (unsigned char *)malloc((size_t)LW * LH * 4);
    const unsigned char *s = g_ls[li].shadow;
    for (int i = 0; i < LW * LH; i++) { px[i*4] = s[i*4+2]; px[i*4+1] = s[i*4+1]; px[i*4+2] = s[i*4]; px[i*4+3] = s[i*4+3]; }
    write_png(path, LW, LH, 4, px);
    free(px);
}

/* Cell (c,r) of the grid shows HD tile k: store the slot and the cell's current colour
 * for each colour region of the tile's original (the shader recolours with them). */
static void fill_cell(LayerState *L, int c, int r, int k, const unsigned char part[64], const unsigned int *cols)
{
    int idx = (r + 1) * CMW + (c + 1);
    int identity = 1, rn = g_ht[k].ncol;
    unsigned char *cp = L->cellpal + ((size_t)(r + 1) * CMW * MAXC + (size_t)(c + 1) * MAXC) * 4;
    /* the original's layout; a fingerprinted square not learned yet only ever matches exactly,
       so the screen's own layout is the same */
    const unsigned char *op = g_ht[k].learned ? g_ht[k].part : part;
    for (int j = 0; j < rn; j++) {
        int at = 0;
        while (at < 64 && op[at] != j + 1) at++;
        unsigned char b[4];
        memcpy(b, &cols[(at < 64 ? part[at] : 1) - 1], 4);   /* BGRA -> RGBA */
        cp[j * 4 + 0] = b[2]; cp[j * 4 + 1] = b[1]; cp[j * 4 + 2] = b[0]; cp[j * 4 + 3] = b[3];
        if (memcmp(cp + j * 4, &g_ht[k].ref[j], 4)) identity = 0;
    }
    L->cellmap[idx] = (unsigned int)(k + 1) | ((unsigned int)rn << 20) | (identity ? 0x80000000u : 0);
}

/* Patterns: find every painted pattern on the layer (anchor cells -> candidate spots ->
 * check the other cells), biggest first, then closest colours; draw them cell by cell. */
typedef struct { int p, x0, y0, matched, present, dist; } PatCand;

static int anchor_range(const PatAnchor *arr, int n, unsigned long long h, int *lo)
{
    int a = 0, b = n;
    while (a < b) { int m = (a + b) / 2; if (arr[m].h < h) a = m + 1; else b = m; }
    *lo = a;
    while (b < n && arr[b].h == h) b++;
    return b;
}

/* Does screen cell (sp, sn colours, shape hash sh) show pattern P's square j - exactly, or with
 * colours merged (fading)? A fingerprinted square is learned from its first exact sighting. */
static int cell_matches(HudPat *P, int j, const unsigned char *sp, int sn, unsigned long long sh)
{
    if (sn <= 0) return 0;
    int pn = P->ncol[j];
    if (sn == pn) {
        if (P->learned[j]) return !memcmp(P->part[j], sp, 64);
        if (sh != P->h[j]) return 0;
        memcpy(P->part[j], sp, 64); P->learned[j] = 1;
        if (P->slot[j] >= 0 && g_ht[P->slot[j]].h == P->h[j]) learn_tile(P->slot[j], sp);
        return 1;
    }
    return P->learned[j] && coarsening_of(P->part[j], sp);
}

static int apply_patterns(LayerState *L, int li)
{
    if (!g_npat) return 0;
    static unsigned char sp[LROWS][LCOLS][64];
    static unsigned int scol[LROWS][LCOLS][MAXC];
    static signed char sn[LROWS][LCOLS];
    static unsigned long long sh[LROWS][LCOLS];
    static PatCand cand[2048];
    static unsigned char claimed[LROWS][LCOLS];
    int ncand = 0, drawn = 0;
    for (int r = 0; r < LROWS; r++)
        for (int c = 0; c < LCOLS; c++) {
            sn[r][c] = (signed char)(L->ox + c * 8 + 8 <= LW && L->oy + r * 8 + 8 <= LH
                       ? cell_shape(L->shadow, L->ox + c * 8, L->oy + r * 8, sp[r][c], scol[r][c]) : 0);
            sh[r][c] = sn[r][c] > 0 ? shape_hash(sp[r][c], sn[r][c]) : 0;
        }
    for (int r = 0; r < LROWS; r++)
        for (int c = 0; c < LCOLS; c++) {
            int n = sn[r][c];
            if (n <= 0) continue;
            for (int pass = 0; pass < 2; pass++) {
                const PatAnchor *arr = pass ? g_pm : g_pa; int na = pass ? g_npm : g_npa;
                if (!na) continue;
                unsigned long long h = pass ? mask_key(part_mask(sp[r][c])) : sh[r][c];
                int lo, hi = anchor_range(arr, na, h, &lo);
                for (int i = lo; i < hi; i++) {
                    HudPat *P = &g_pat[arr[i].p]; int j = arr[i].j;
                    if (P->layer != li || !cell_matches(P, j, sp[r][c], n, sh[r][c])) continue;
                    int x0 = c - P->c[j], y0 = r - P->r[j], dup = 0;
                    for (int k = 0; k < ncand && !dup; k++)
                        dup = cand[k].p == arr[i].p && cand[k].x0 == x0 && cand[k].y0 == y0;
                    if (dup || ncand == 2048) continue;
                    PatCand *C = &cand[ncand];
                    C->p = arr[i].p; C->x0 = x0; C->y0 = y0; C->matched = C->present = C->dist = 0;
                    for (int q = 0; q < P->n; q++) {
                        int cc = x0 + P->c[q], rr = y0 + P->r[q];
                        if (cc < 0 || rr < 0 || cc >= LCOLS || rr >= LROWS) continue;
                        if (P->ncol[q] == 0 || P->plain[q]) continue;   /* empty / plain: not evidence */
                        C->present++;
                        if (cell_matches(P, q, sp[rr][cc], sn[rr][cc], sh[rr][cc])) {
                            C->matched++;
                            int m = sn[rr][cc] < P->ncol[q] ? sn[rr][cc] : P->ncol[q];
                            C->dist += col_dist(scol[rr][cc], (const unsigned char (*)[4])P->cols[q], m);
                        }
                    }
                    if (C->present * 2 >= P->detail && C->matched * 100 >= P->need * C->present
                        && (P->need < 100 || C->present == P->detail))
                        ncand++;
                }
            }
        }
    /* biggest first, then the best match, then the closest colours (gold vs bright digits) */
    for (int i = 1; i < ncand; i++)
        for (int j = i; j > 0; j--) {
            PatCand *a = &cand[j - 1], *b = &cand[j];
            int na = g_pat[a->p].n, nb = g_pat[b->p].n;
            long long ra = (long long)a->matched * b->present, rb = (long long)b->matched * a->present;   /* share matched */
            if (nb > na || (nb == na && (rb > ra || (rb == ra && (b->matched > a->matched || (b->matched == a->matched && b->dist < a->dist)))))) {
                PatCand t = *a; *a = *b; *b = t;
            } else break;
        }
    memset(claimed, 0, sizeof claimed);
    for (int i = 0; i < ncand; i++) {
        PatCand *C = &cand[i]; HudPat *P = &g_pat[C->p];
        int taken = 0;
        for (int q = 0; q < P->n; q++) {
            int cc = C->x0 + P->c[q], rr = C->y0 + P->r[q];
            if (cc >= 0 && rr >= 0 && cc < LCOLS && rr < LROWS && claimed[rr][cc]) taken++;
        }
        if (taken * 2 > P->n) continue;
        for (int q = 0; q < P->n; q++) {
            int cc = C->x0 + P->c[q], rr = C->y0 + P->r[q];
            if (cc < 0 || rr < 0 || cc >= LCOLS || rr >= LROWS || claimed[rr][cc]) continue;
            claimed[rr][cc] = 1;
            if (P->slot[q] < 0) continue;
            if (P->ncol[q] == 0) {                 /* painted past the original outline */
                if (sn[rr][cc] == 0) { fill_cell(L, cc, rr, P->slot[q], sp[rr][cc], scol[rr][cc]); drawn++; }
                continue;
            }
            if (cell_matches(P, q, sp[rr][cc], sn[rr][cc], sh[rr][cc]))
                fill_cell(L, cc, rr, P->slot[q], sp[rr][cc], scol[rr][cc]);
            else                                   /* changed cell (needle, other digit): overlay */
                L->cellmap[(rr + 1) * CMW + (cc + 1)] = (unsigned int)(P->slot[q] + 1) | 0xC0000000u;
            drawn++;
        }
    }
    return drawn;
}

/* Matches on the grid at (ox,oy): fills the cell map if fill, returns matched cells,
 * *nonempty gets the number of non-empty whole cells. */
static int match_grid(int li, int ox, int oy, int fill, int *nonempty)
{
    LayerState *L = &g_ls[li];
    unsigned char part[64]; unsigned int cols[MAXC];
    int hits = 0, ne = 0;
    if (fill) memset(L->cellmap, 0, sizeof L->cellmap);
    for (int r = 0; oy + r * 8 + 8 <= LH; r++)
        for (int c = 0; ox + c * 8 + 8 <= LW; c++) {
            int n = cell_shape(L->shadow, ox + c * 8, oy + r * 8, part, cols);
            if (n == 0) continue;
            ne++;
            int k = n > 0 ? hud_lookup(part, n, cols) : -1;
            if (k < 0) continue;
            hits++;
            if (!fill) continue;
            fill_cell(L, c, r, k, part, cols);
        }
    if (fill) L->cellmap[CMW * CMH - 1] = (unsigned int)ox | ((unsigned int)oy << 8);
    *nonempty = ne;
    return hits;
}

/* Every tile the game has shown (HUD\known.bin from split: FNV-1a 64 of shape + RGBA
 * colours). Real content only lines up with these on the true grid, so they tell the
 * scroll offset reliably (edited tiles alone are too few and small fonts match anywhere). */
static unsigned long long *g_known; static size_t g_known_cap;

static unsigned long long cell_key(const unsigned char part[64], int n, const unsigned int *cols)
{
    unsigned long long h = 1469598103934665603ULL;
    for (int i = 0; i < 64; i++) { h ^= part[i]; h *= 1099511628211ULL; }
    for (int j = 0; j < n; j++) {
        unsigned int p = cols[j];
        unsigned char b[4] = { (unsigned char)(p >> 16), (unsigned char)(p >> 8), (unsigned char)p, (unsigned char)(p >> 24) };
        for (int q = 0; q < 4; q++) { h ^= b[q]; h *= 1099511628211ULL; }
    }
    return h ? h : 1;
}
static int known_has(unsigned long long h)
{
    for (size_t i = (size_t)(h * 0x9E3779B97F4A7C15ULL >> 20) & (g_known_cap - 1);; i = (i + 1) & (g_known_cap - 1)) {
        if (!g_known[i]) return 0;
        if (g_known[i] == h) return 1;
    }
}
static void known_load(const wchar_t *dir)
{
    wchar_t path[MAX_PATH];
    swprintf_s(path, MAX_PATH, L"%s\\known.bin", dir);
    FILE *f = NULL;
    if (_wfopen_s(&f, path, L"rb") || !f) return;
    fseek(f, 0, SEEK_END); long len = ftell(f); fseek(f, 0, SEEK_SET);
    size_t n = (size_t)len / 8;
    unsigned long long *v = (unsigned long long *)malloc(n * 8 + 8);
    n = fread(v, 8, n, f); fclose(f);
    g_known_cap = 1; while (g_known_cap < n * 2 + 2) g_known_cap *= 2;
    g_known = (unsigned long long *)calloc(g_known_cap, 8);
    for (size_t k = 0; k < n; k++) {
        unsigned long long h = v[k] ? v[k] : 1;
        for (size_t i = (size_t)(h * 0x9E3779B97F4A7C15ULL >> 20) & (g_known_cap - 1);; i = (i + 1) & (g_known_cap - 1)) {
            if (g_known[i] == h) break;
            if (!g_known[i]) { g_known[i] = h; break; }
        }
    }
    free(v);
    logf_("hud: %d known tiles for scroll detection", (int)n);
}

/* Cells on the grid (ox,oy) (every other row/column) that are known tiles (or, without
 * known.bin, edited tiles); *ne = non-empty cells sampled. */
static int grid_hits(LayerState *L, int ox, int oy, int *ne)
{
    unsigned char part[64]; unsigned int cols[MAXC];
    int hits = 0; *ne = 0;
    for (int r = 0; oy + r * 8 + 8 <= LH; r += 2)
        for (int c = 0; ox + c * 8 + 8 <= LW; c += 2) {
            int n = cell_shape(L->shadow, ox + c * 8, oy + r * 8, part, cols);
            if (n == 0) continue;
            (*ne)++;
            if (n > 0 && (g_known ? known_has(cell_key(part, n, cols)) : hud_lookup(part, n, cols) >= 0)) hits++;
        }
    return hits;
}

/* Grid offset with the most known cells (scrolled layers). */
static void search_offset(int li)
{
    LayerState *L = &g_ls[li];
    int ne, cur = grid_hits(L, L->ox, L->oy, &ne);
    int best = cur, bx = L->ox, by = L->oy;
    for (int oy = 0; oy < 8; oy++)
        for (int ox = 0; ox < 8; ox++) {
            int hits = grid_hits(L, ox, oy, &ne);
            if (hits > best) { best = hits; bx = ox; by = oy; }
        }
    if (best < cur + 4 + cur / 2) return;                      /* not clearly better: stay */
    if (bx != L->ox || by != L->oy) logf_("hud: layer %d scroll offset now (%d,%d)", li, bx, by);
    L->ox = bx; L->oy = by;
}

/* Called after the game has written a layer (render thread). */
static void layer_written(int li)
{
    LayerState *L = &g_ls[li];
    int do_rep = g_hud_enabled && g_hud_loaded == 1 && (g_nht > 0 || g_npic > 0);
    int do_cap = g_capture_layers;
    if (!do_rep && !do_cap) return;
    unsigned long long fh = fnv64(L->shadow, (size_t)LW * LH * 4);
    int still = fh == L->prev_frame;
    L->prev_frame = fh;

    if (do_rep && !still) {
        int ne = 0;
        if (g_nht > 0) {
            int hits = g_known ? grid_hits(L, L->ox, L->oy, &ne) : match_grid(li, L->ox, L->oy, 0, &ne);
            /* most cells not lining up on the current grid: the layer may have scrolled */
            if (ne >= 8 && hits * 2 < ne && fh != L->last_search_frame) {
                L->last_search_frame = fh;
                search_offset(li);
            }
            L->nrep = match_grid(li, L->ox, L->oy, 1, &ne);
            L->nrep += apply_patterns(L, li);
        } else {
            L->nrep = 0;
            memset(L->cellmap, 0, sizeof L->cellmap);
        }
        /* an edited whole picture on screen replaces the entire layer */
        L->pic = g_npic ? find_picture(L->shadow) : 0;
        L->cellmap[CMW * CMH - 2] = L->pic ? 1u : 0u;
        L->cm_dirty = 1;
    }

    if (!do_cap) return;
    /* auto capture: new tiles on the 0,0 grid (exact pixels) */
    unsigned char blk[256];
    static unsigned long long newh[LROWS * LCOLS];
    int nnew = 0, transparent = 0;
    for (int r = 0; r < LROWS; r++)
        for (int c = 0; c < LCOLS; c++) {
            int any = 0;
            for (int y = 0; y < 8; y++) {
                const unsigned char *row = L->shadow + ((size_t)(r * 8 + y) * LW + c * 8) * 4;
                memcpy(blk + y * 32, row, 32);
                for (int x = 0; x < 8; x++) { if (row[x * 4 + 3]) any = 1; else transparent = 1; }
            }
            /* new = this square's picture never seen at this spot (a sign or digit made of
             * squares already seen elsewhere is still captured) */
            if (any) {
                unsigned long long h = fnv64(blk, 256) ^ ((unsigned long long)(li * LROWS * LCOLS + r * LCOLS + c + 1) * 0x9E3779B97F4A7C15ULL);
                if (!seen_tile_has(h)) newh[nnew++] = h;
            }
        }
    ULONGLONG now = GetTickCount64();
    if (nnew && (transparent || still) && now - L->last_dump >= 150) {
        L->last_dump = now;
        save_layer(li);
        for (int i = 0; i < nnew; i++) seen_tile_add(newh[i]);
        logf_("hud: auto-saved layer %d (%d new tiles%s)", li, nnew, transparent ? "" : ", full-screen picture");
    }
}

/* Around a draw: if it draws a layer that has HD tiles in view, use the HUD shader. */
typedef struct { int active; ID3D11ShaderResourceView *srv[6]; ID3D11SamplerState *smp; } HudSave;

static void hud_pre_draw(ID3D11DeviceContext *real, HudSave *sv)
{
    sv->active = 0;
    if (!g_hud_enabled || g_hud_failed || g_hud_loaded != 1 || !g_nlayers || (!g_nht && !g_npic)) return;
    if (!g_hud_gpu) {
        if (!hud_gpu_init(real)) { g_hud_failed = 1; logf_("hud: disabled (GPU setup failed)"); return; }
        g_hud_gpu = 1;
    }
    if (g_orig_any && g_hud_orig) {                    /* original squares learned from the screen */
        g_orig_any = 0;
        for (int k = 0; k < g_orig_dirty_cap; k++) {
            if (!g_orig_dirty[k]) continue;
            g_orig_dirty[k] = 0;
            unsigned int px[64];
            for (int q = 0; q < 64; q++) px[q] = g_ht[k].part[q] ? g_ht[k].ref[g_ht[k].part[q] - 1] : 0;
            D3D11_BOX b = { (UINT)(k % ATLAS_COLS) * 8, (UINT)(k / ATLAS_COLS) * 8, 0,
                            (UINT)(k % ATLAS_COLS) * 8 + 8, (UINT)(k / ATLAS_COLS) * 8 + 8, 1 };
            ID3D11DeviceContext_UpdateSubresource(real, (ID3D11Resource *)g_hud_orig, 0, &b, px, 32, 0);
        }
    }
    ID3D11ShaderResourceView *t0 = NULL;
    ID3D11DeviceContext_PSGetShaderResources(real, 0, 1, &t0);
    if (!t0) return;
    ID3D11Resource *r = NULL;
    ID3D11ShaderResourceView_GetResource(t0, &r);
    int li = layer_index(r);
    if (r) ID3D11Resource_Release(r);
    ID3D11ShaderResourceView_Release(t0);
    if (li < 0 || (!g_ls[li].nrep && !g_ls[li].pic)) return;
    if (!ensure_cellmap(li)) return;
    if (g_ls[li].cm_dirty) {
        ID3D11DeviceContext_UpdateSubresource(real, (ID3D11Resource *)g_ls[li].cm_tex, 0, NULL, g_ls[li].cellmap, CMW * 4, 0);
        ID3D11DeviceContext_UpdateSubresource(real, (ID3D11Resource *)g_ls[li].cp_tex, 0, NULL, g_ls[li].cellpal, CMW * MAXC * 4, 0);
        g_ls[li].cm_dirty = 0;
    }
    ID3D11DeviceContext_PSGetShaderResources(real, 1, 6, sv->srv);
    ID3D11DeviceContext_PSGetSamplers(real, 1, 1, &sv->smp);
    ID3D11ShaderResourceView *mine[6] = { g_ls[li].cm_srv, g_hud_srv, g_hud_ref_srv, g_ls[li].cp_srv,
                                        g_ls[li].pic ? g_pics[g_ls[li].pic - 1].srv : NULL, g_hud_orig_srv };
    ID3D11DeviceContext_PSSetShader(real, g_hud_ps, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(real, 1, 6, mine);
    ID3D11DeviceContext_PSSetSamplers(real, 1, 1, &g_hud_lin);
    sv->active = 1;
}

static void hud_post_draw(ID3D11DeviceContext *real, HudSave *sv)
{
    if (!sv->active) return;
    ID3D11DeviceContext_PSSetShader(real, (g_cur_ps == g_main_ps && g_rep_ps && g_gpu_ready) ? g_rep_ps : g_cur_ps, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(real, 1, 6, sv->srv);
    ID3D11DeviceContext_PSSetSamplers(real, 1, 1, &sv->smp);
    for (int i = 0; i < 6; i++) if (sv->srv[i]) ID3D11ShaderResourceView_Release(sv->srv[i]);
    if (sv->smp) ID3D11SamplerState_Release(sv->smp);
}

/* Highest NNNN used by files matching prefix + NNNN in texdump\layers, so numbering
 * continues across game sessions instead of overwriting earlier captures. */
static int max_layer_number(const wchar_t *prefix)
{
    wchar_t pat[MAX_PATH];
    swprintf_s(pat, MAX_PATH, L"%stexdump\\layers\\%s*.png", g_dir, prefix);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    int best = 0;
    size_t pl = wcslen(prefix);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        int n = _wtoi(fd.cFileName + pl);
        if (n > best) best = n;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return best;
}

static void hud_start(void)
{
    g_auto_layer_dumps = max_layer_number(L"auto_");
    g_layer_dumps = max_layer_number(L"cap");
    logf_("hud: capture numbering continues from auto_%04d / cap%03d", g_auto_layer_dumps + 1, g_layer_dumps + 1);
    wchar_t ini[MAX_PATH];
    swprintf_s(ini, MAX_PATH, L"%sd3d11proxy.ini", g_dir);
    g_capture_layers = GetPrivateProfileIntW(L"capture", L"layers", 0, ini);
    g_hud_enabled = GetPrivateProfileIntW(L"hud", L"enabled", 1, ini);
    logf_("hud: enabled=%d auto layer capture=%d", g_hud_enabled, g_capture_layers);
    for (int i = 0; i < MAX_LAYERS; i++) g_ls[i].shadow = (unsigned char *)calloc((size_t)LW * LH * 4, 1);
    if (g_hud_enabled) {
        HANDLE th = (HANDLE)_beginthreadex(NULL, 0, hud_load_thread, NULL, 0, NULL);
        if (th) CloseHandle(th);
    }
}

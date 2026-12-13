/*
 * 2D tile layers (HUD / menu text / background pictures) for srally_pc.exe, included by
 * proxy.c after replace.inc. Adapted from src\hud.inc (segarally.exe add-on); the matching
 * (8x8 squares by shape, painted patterns, whole pictures, HUD folder files) is the same.
 *
 * How this port draws its 2D: each tile layer is a 684x384 BGRA texture (496x384 without
 * widescreen) the game fills on the CPU and sends whole with UpdateSubresource when it
 * changes. It is upscaled (MMPX) into a 2x texture and that is drawn over the screen.
 * The widescreen HUD moves groups of graphics sideways (left +0, centre +94, right +188),
 * so squares can sit on up to three 8-pixel grids; each is found and matched separately.
 *
 * Replacement: at upload, squares/patterns/pictures with HD art are recognised in the
 * game's pixels and cleared from the copy the game gets (so its upscaler never draws
 * them); right after the game draws the layer onto the screen, a second pass with the
 * same quad draws the HD art (recoloured to the game's current colours) in their place.
 *
 * ini: [hud] enabled=1, dir= (empty: <pack_dir>\HUD; relative paths: from the game folder);
 * [capture] layers=1 saves layers showing new squares to srallypc_layers\ (for painting new art).
 */

#define LWMAX 684
#define LH 384
#define LCOLS (LWMAX / 8)
#define LROWS (LH / 8)
#define CMW (LCOLS + 2)          /* cell map with a border, so shifted grids fit */
#define CMH (LROWS + 2)
#define NGRID 3                  /* grids per layer (widescreen HUD groups) */
#define MAXC 16                  /* colours per tile (4bpp) */
#define ATLAS_COLS 64            /* HD tiles per row of the tile atlas */
#define MAXTILES 16384           /* atlas / colour table height limit */
#define MAX_LAYERS 4
#define PICW 496                 /* whole pictures are drawn for the 4:3 screen */

static int LW = LWMAX;
/* patterns.txt numbers layers as the segarally.exe port did: 1 = back, 2 = front (HUD);
   this port's layers are back, front (and back, front again for split screen) */
#define OLD_LAYER(li) ((li) % 2 + 1)           /* layer width (684 widescreen, 496 4:3) */

typedef struct {
    ID3D11Resource *tex;                 /* the game's layer texture */
    unsigned char *shadow;               /* LW*LH BGRA, as the game sent it */
    unsigned char *erased;               /* what the game gets: replaced squares cleared */
    unsigned char *covered;              /* LW*LH: pixel already taken by an earlier grid */
    unsigned int *cellmap;               /* the grid being matched (points into cm) */
    unsigned char *cellpal;
    unsigned int cm[NGRID][CMW * CMH];   /* slot+1 | ncol<<20 | identity<<31; texel (CMW-1,CMH-1) = ox | oy<<8 | 1<<16 */
    unsigned char cp[NGRID][CMW * CMH * MAXC * 4];   /* RGBA colours of each cell, by shape number */
    int ngrid, gx[NGRID], gy[NGRID];
    int cm_dirty, nrep, ox, oy, pic, pic_x, uploads, last_search_upload;
    unsigned long long prev_frame, last_search_frame;
    ULONGLONG last_dump;
    ID3D11Texture2D *cm_tex, *cp_tex, *nat_tex; ID3D11ShaderResourceView *cm_srv, *cp_srv, *nat_srv;
} LayerState;
static LayerState g_ls[MAX_LAYERS];
static int g_nlayers;
static wchar_t g_hud_dir[MAX_PATH];

/* textures drawn from a layer (its 2x upscale), so the composite of that copy is recognised */
typedef struct { ID3D11Resource *res; int li; } Derived;
static Derived g_derived[16]; static int g_nderived;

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
    wcscpy_s(dir, MAX_PATH, g_hud_dir);                   /* [hud] dir, default <pack_dir>\HUD */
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

/* ------------------------------------------------------------------ cells */

/* Is the 8x8 cell at pixel (x,y) free of pixels taken by an earlier grid? */
static int cell_free(LayerState *L, int x, int y)
{
    if (x < 0 || y < 0 || x + 8 > LW || y + 8 > LH) return 0;
    for (int r = 0; r < 8; r++)
        if (*(const unsigned long long *)(L->covered + (size_t)(y + r) * LW + x)) return 0;
    return 1;
}

/* Cell (c,r) of the grid shows HD tile k: store the slot and the cell's current colour
 * for each colour region of the tile's original (the shader recolours with them). */
static void fill_cell(LayerState *L, int c, int r, int k, const unsigned char part[64], const unsigned int *cols)
{
    if (!cell_free(L, L->ox + c * 8, L->oy + r * 8)) return;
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
                    if (P->layer != OLD_LAYER(li) || !cell_matches(P, j, sp[r][c], n, sh[r][c])) continue;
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
            else if (cell_free(L, L->ox + cc * 8, L->oy + rr * 8))   /* changed cell (needle, other digit): overlay */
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
    if (fill) memset(L->cellmap, 0, CMW * CMH * sizeof(unsigned int));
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

/* ------------------------------------------------------------------ matching per grid */

/* Which edited picture (if any) the layer shows with its 496-wide picture at (ox,0). */
static int find_picture(const unsigned char *shadow, int ox)
{
    unsigned char part[64]; unsigned int cols[MAXC];
    int best = 0, bestd = 0x7fffffff;
    for (int i = 0; i < g_npic; i++) {               /* same outline (blue / dark menu backdrop): */
        HudPic *p = &g_pics[i];                       /* the one whose colours are closest */
        int ok = 1, d = 0;
        for (int a = 0; a < p->nanch && ok; a++) {
            if (ox + p->ac[a] * 8 + 8 > LW || p->ar[a] * 8 + 8 > LH) { ok = 0; break; }
            int n = cell_shape(shadow, ox + p->ac[a] * 8, p->ar[a] * 8, part, cols);
            ok = n > 0 && (p->ahashed[a] ? shape_hash(part, n) == p->ah[a] : !memcmp(part, p->ap[a], 64));
            if (ok && p->an[a] == n) d += col_dist(cols, (const unsigned char (*)[4])p->acol[a], n);
        }
        if (ok && d < bestd) { bestd = d; best = i + 1; }
    }
    return best;
}

/* Known squares on the grid (ox,oy), every other row/column, not on pixels already taken
 * (used = NULL: all). */
static int grid_hits_free(LayerState *L, int ox, int oy, const unsigned char *used)
{
    unsigned char part[64]; unsigned int cols[MAXC];
    int hits = 0;
    for (int r = 0; oy + r * 8 + 8 <= LH; r += 2)
        for (int c = 0; ox + c * 8 + 8 <= LW; c += 2) {
            int x = ox + c * 8, y = oy + r * 8;
            if (used && (used[(size_t)y * LW + x] || used[(size_t)(y + 7) * LW + x + 7])) continue;
            int n = cell_shape(L->shadow, x, y, part, cols);
            if (n <= 0) continue;
            if (g_known ? known_has(cell_key(part, n, cols)) : hud_lookup(part, n, cols) >= 0) hits++;
        }
    return hits;
}

/* Pick up to NGRID grid offsets: the one with the most known squares, then the best ones
 * among the squares left over. */
static int choose_grids(LayerState *L, int *gx, int *gy)
{
    static unsigned char used[LWMAX * LH];
    unsigned char part[64]; unsigned int cols[MAXC];
    memset(used, 0, sizeof used);
    int ng = 0, total = 0;
    for (int g = 0; g < NGRID; g++) {
        int bh = 0, bx = 0, by = 0;
        for (int oy = 0; oy < 8; oy++)
            for (int ox = 0; ox < 8; ox++) {
                int dup = 0;
                for (int k = 0; k < ng; k++) dup |= gx[k] == ox && gy[k] == oy;
                if (dup) continue;
                int h = grid_hits_free(L, ox, oy, g ? used : NULL);
                if (h > bh) { bh = h; bx = ox; by = oy; }
            }
        if (bh < (g ? 3 : 1)) break;
        gx[ng] = bx; gy[ng] = by; ng++; total += bh;
        for (int y = by; y + 8 <= LH; y += 8)                 /* its known squares are taken */
            for (int x = bx; x + 8 <= LW; x += 8) {
                int n = cell_shape(L->shadow, x, y, part, cols);
                if (n <= 0 || !(g_known ? known_has(cell_key(part, n, cols)) : hud_lookup(part, n, cols) >= 0)) continue;
                for (int r = 0; r < 8; r++) memset(used + (size_t)(y + r) * LW + x, 1, 8);
            }
    }
    if (!ng) { gx[0] = gy[0] = 0; ng = 1; }
    return ng * 0x10000 + total;
}

static void mark_covered(LayerState *L)
{
    for (int r = 0; r < LROWS + 1; r++)
        for (int c = 0; c < LCOLS + 1; c++) {
            if (!L->cellmap[(r + 1) * CMW + (c + 1)]) continue;
            int x = L->ox + c * 8, y = L->oy + r * 8;
            if (x + 8 > LW || y + 8 > LH) continue;
            for (int q = 0; q < 8; q++) memset(L->covered + (size_t)(y + q) * LW + x, 1, 8);
        }
}

/* Called when the game sends a layer (render thread): match, then build the copy the
 * game gets with the replaced squares cleared. Returns that copy (or the shadow). */
static const unsigned char *layer_written(int li)
{
    LayerState *L = &g_ls[li];
    int do_rep = g_hud_enabled && g_hud_loaded == 1 && (g_nht > 0 || g_npic > 0);
    int do_cap = g_capture_layers;
    L->uploads++;
    unsigned long long fh = fnv64(L->shadow, (size_t)LW * LH * 4);
    int still = fh == L->prev_frame;
    L->prev_frame = fh;

    if (do_rep && !still) {
        if (g_nht > 0) {
            /* grids: re-chosen when the current ones explain less than half of what is shown */
            int cur = 0, ne = 0;
            memset(L->covered, 0, (size_t)LW * LH);
            for (int g = 0; g < L->ngrid; g++) cur += grid_hits_free(L, L->gx[g], L->gy[g], NULL);
            for (int y = 0; y + 8 <= LH; y += 16)
                for (int x = 0; x + 8 <= LW; x += 16) {
                    unsigned char part[64]; unsigned int cols[MAXC];
                    if (cell_shape(L->shadow, x, y, part, cols)) ne++;
                }
            if (!L->ngrid || (ne >= 4 && cur * 2 < ne && fh != L->last_search_frame && L->uploads - L->last_search_upload >= 8)) {
                int gx[NGRID], gy[NGRID];
                L->last_search_frame = fh; L->last_search_upload = L->uploads;
                int res = choose_grids(L, gx, gy), ng = res >> 16;
                if ((res & 0xFFFF) > cur || !L->ngrid) {
                    char s[64]; int u = 0;
                    int changed = ng != L->ngrid || memcmp(L->gx, gx, ng * sizeof(int)) || memcmp(L->gy, gy, ng * sizeof(int));
                    for (int g = 0; g < ng; g++) { L->gx[g] = gx[g]; L->gy[g] = gy[g]; u += sprintf_s(s + u, sizeof s - u, " (%d,%d)", gx[g], gy[g]); }
                    if (changed) logf_("hud: layer %d grids%s", li, s);
                    L->ngrid = ng;
                }
            }
            L->nrep = 0;
            for (int g = 0; g < NGRID; g++) {
                L->cellmap = L->cm[g]; L->cellpal = L->cp[g];
                memset(L->cellmap, 0, sizeof L->cm[g]);
                if (g >= L->ngrid) continue;
                L->ox = L->gx[g]; L->oy = L->gy[g];
                int dummy;
                L->nrep += match_grid(li, L->ox, L->oy, 1, &dummy);
                L->nrep += apply_patterns(L, li);
                L->cellmap[CMW * CMH - 1] = (unsigned int)L->ox | ((unsigned int)L->oy << 8) | 0x10000u;
                mark_covered(L);
            }
        } else {
            L->nrep = 0;
            memset(L->cm, 0, sizeof L->cm);
        }
        /* an edited whole picture on screen (centred, left or right) */
        L->pic = 0;
        if (g_npic) {
            int xs[3] = { (LW - PICW) / 2, 0, LW - PICW };
            for (int k = 0; k < 3 && !L->pic; k++) if (xs[k] >= 0 && (L->pic = find_picture(L->shadow, xs[k]))) L->pic_x = xs[k];
        }
        { static int last_pic[MAX_LAYERS]; if (L->pic != last_pic[li]) { last_pic[li] = L->pic; logf_("hud: layer %d picture now %d (at x %d)", li, L->pic, L->pic_x); } }
        L->cm[0][CMW * CMH - 2] = L->pic ? 1u | ((unsigned int)L->pic_x << 8) : 0u;
        L->cm_dirty = 1;

        /* the copy for the game: replaced squares cleared (an edited whole picture is opaque and
           simply drawn over the game's; clearing it would leave a seam at its edges) */
        memcpy(L->erased, L->shadow, (size_t)LW * LH * 4);
        for (int g = 0; g < L->ngrid; g++)
            for (int r = 0; r < LROWS + 1; r++)
                for (int c = 0; c < LCOLS + 1; c++) {
                    if (!L->cm[g][(r + 1) * CMW + (c + 1)]) continue;
                    int x = L->gx[g] + c * 8, y = L->gy[g] + r * 8;
                    if (x + 8 > LW || y + 8 > LH) continue;
                    for (int q = 0; q < 8; q++) memset(L->erased + ((size_t)(y + q) * LW + x) * 4, 0, 32);
                }
    }

    if (g_trace_enabled && do_rep && (L->uploads % 60) == 1) {   /* debug: how well each grid matches */
        char s[300]; int u = 0;
        for (int g = 0; g < L->ngrid; g++) {
            int ne = 0, kh = 0, lh = 0, big = 0, nz = 0;
            unsigned char part[64]; unsigned int cols[MAXC];
            for (int y = L->gy[g]; y + 8 <= LH; y += 8)
                for (int x = L->gx[g]; x + 8 <= LW; x += 8) {
                    int n = cell_shape(L->shadow, x, y, part, cols);
                    if (!n) continue;
                    ne++;
                    if (n < 0) { big++; continue; }
                    if (g_known && known_has(cell_key(part, n, cols))) kh++;
                    if (hud_lookup(part, n, cols) >= 0) lh++;
                }
            for (int i = 0; i < CMW * CMH - 2; i++) nz += L->cm[g][i] != 0;
            u += sprintf_s(s + u, sizeof s - u, " [grid %d,%d: %d squares, %d known, %d HD, %d many-colour, %d in map]", L->gx[g], L->gy[g], ne, kh, lh, big, nz);
        }
        logf_("hud: layer %d upload %d%s: %d replaced, picture %d%s", li, L->uploads, still ? " (same)" : "", L->nrep, L->pic, s);
    }

    if (do_cap) {   /* capture: layers showing squares (0,0 grid) never seen at that spot */
        unsigned char blk[256];
        static unsigned long long newh[LROWS * LCOLS];
        int nnew = 0, transparent = 0;
        for (int r = 0; r < LROWS; r++)
            for (int c = 0; c * 8 + 8 <= LW; c++) {
                int any = 0;
                for (int y = 0; y < 8; y++) {
                    const unsigned char *row = L->shadow + ((size_t)(r * 8 + y) * LW + c * 8) * 4;
                    memcpy(blk + y * 32, row, 32);
                    for (int x = 0; x < 8; x++) { if (row[x * 4 + 3]) any = 1; else transparent = 1; }
                }
                if (any) {
                    unsigned long long h = fnv64(blk, 256) ^ ((unsigned long long)(li * LROWS * LCOLS + r * LCOLS + c + 1) * 0x9E3779B97F4A7C15ULL);
                    if (!seen_tile_has(h)) newh[nnew++] = h;
                }
            }
        ULONGLONG now = GetTickCount64();
        if (nnew && (transparent || still) && now - L->last_dump >= 150) {
            wchar_t path[MAX_PATH];
            L->last_dump = now;
            swprintf_s(path, MAX_PATH, L"%ssrallypc_layers", g_dir); CreateDirectoryW(path, NULL);
            swprintf_s(path, MAX_PATH, L"%ssrallypc_layers\\auto_%04d_layer%d.png", g_dir, ++g_auto_layer_dumps, li);
            save_png(path, LW, LH, L->shadow, 0);
            for (int i = 0; i < nnew; i++) seen_tile_add(newh[i]);
            logf_("hud: saved layer %d (%d new squares)", li, nnew);
        }
    }
    return (do_rep && L->nrep) ? L->erased : L->shadow;
}

/* ------------------------------------------------------------------ GPU */

static const char HUD_PS[] =
"Texture2D<uint> cellmap : register(t1); Texture2D tiles : register(t2);\n"
"Texture2D refpal : register(t3); Texture2D cellpal : register(t4); Texture2D pic : register(t5);\n"
"Texture2D origs : register(t6); Texture2D nat : register(t7);\n"
"SamplerState lin : register(s1);\n"
"#if HAS_COL\n"
"struct PSIn { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 col : COLOR0; };\n"
"#define COL i.col\n"
"#else\n"
"struct PSIn { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
"#define COL 1.0\n"
"#endif\n"
"float4 main(PSIn i) : SV_Target {\n"
"  float2 P = i.uv * float2(LW, LH);\n"
"  uint s = 0u, g = 0u; int2 c = int2(0, 0); float2 p = P;\n"
"  [loop] for (uint k = 0u; k < NGRID; k++) {\n"
"    uint offs = cellmap.Load(int3(CMW - 1, k * CMH + CMH - 1, 0));\n"
"    if ((offs >> 16) == 0u) break;\n"
"    float2 q = P - float2(offs & 255u, (offs >> 8) & 255u);\n"
"    int2 cc = clamp((int2)floor(q / 8.0) + 1, int2(0, 0), int2(CMW - 1, CMH - 2));\n"
"    uint v = cellmap.Load(int3(cc.x, k * CMH + cc.y, 0));\n"
"    if (v != 0u) { s = v; g = k; c = cc; p = q; break; }\n"
"  }\n"
"  if (s == 0u) {\n"
"    uint pk = cellmap.Load(int3(CMW - 2, CMH - 1, 0));\n"
"    if (pk != 0u) {\n"
"      float2 u = (P - float2(pk >> 8, 0.0)) / float2(PICW, LH);\n"
"      if (all(u >= 0.0) && all(u <= 1.0)) return pic.Sample(lin, u) * COL;\n"
"    }\n"
"    discard;\n"
"  }\n"
"  uint slot = (s & 0xFFFFFu) - 1u, n = (s >> 20) & 31u;\n"
"  uint tw, th; tiles.GetDimensions(tw, th); float T = tw / 64.0;\n"
"  float2 f = clamp(frac(p / 8.0), 0.5 / T, 1.0 - 0.5 / T);\n"
"  float4 hd = tiles.SampleLevel(lin, (float2(slot % 64u, slot / 64u) + f) * T / float2(tw, th), 0);\n"
"  [branch] if ((s >> 31) == 0u) {\n"
"    float best = 1e9; uint bk = 0u;\n"
"    [loop] for (uint k = 0u; k < n; k++) {\n"
"      float3 d = hd.rgb - refpal.Load(int3(k, slot, 0)).rgb; float dd = dot(d, d);\n"
"      if (dd < best) { best = dd; bk = k; }\n"
"    }\n"
"    hd.rgb = saturate(cellpal.Load(int3(c.x * 16 + bk, g * CMH + c.y, 0)).rgb + hd.rgb - refpal.Load(int3(bk, slot, 0)).rgb);\n"
"  }\n"
"  [branch] if ((s >> 30) & 1u) {   /* placed graphic, changed cell: the game's changed pixels over the HD art */\n"
"    float4 o = origs.Load(int3(int2(slot % 64u, slot / 64u) * 8 + (int2)floor(frac(p / 8.0) * 8.0), 0));\n"
"    float4 gp = nat.Load(int3((int2)floor(P), 0));\n"
"    if (any(abs(gp - o) > 0.02)) hd = gp;\n"
"  }\n"
"  return hd * COL;\n"
"}\n";

static ID3D11PixelShader *g_hud_ps2, *g_hud_ps_nocol;   /* game shaders with COLOR0 / without (2D filter off) */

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
    HRESULT hr = o_CreateTexture2D(g_dev, &d, &ai, &g_hud_arr);
    free(atlas);
    if (FAILED(hr) || FAILED(o_CreateSRV(g_dev, (ID3D11Resource *)g_hud_arr, NULL, &g_hud_srv))) return 0;

    unsigned int *ref = (unsigned int *)calloc((size_t)nt * MAXC, 4);   /* reference colours: 16 per HD tile */
    for (int k = 0; k < g_nht; k++) memcpy(ref + (size_t)k * MAXC, g_ht[k].ref, sizeof g_ht[k].ref);
    D3D11_TEXTURE2D_DESC rd = { 0 };
    rd.Width = MAXC; rd.Height = nt; rd.MipLevels = 1; rd.ArraySize = 1; rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rd.SampleDesc.Count = 1; rd.Usage = D3D11_USAGE_DEFAULT; rd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA ri = { ref, MAXC * 4, 0 };
    hr = o_CreateTexture2D(g_dev, &rd, &ri, &g_hud_ref);
    free(ref);
    if (FAILED(hr) || FAILED(o_CreateSRV(g_dev, (ID3D11Resource *)g_hud_ref, NULL, &g_hud_ref_srv))) return 0;

    D3D11_SAMPLER_DESC smp = { 0 };
    smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    smp.ComparisonFunc = D3D11_COMPARISON_NEVER; smp.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(ID3D11Device_CreateSamplerState(g_dev, &smp, &g_hud_lin))) return 0;

    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    PFN_D3DCompile compile = dc ? (PFN_D3DCompile)GetProcAddress(dc, "D3DCompile") : NULL;
    if (!compile) return 0;
    char defs[7][16];
    sprintf_s(defs[0], 16, "%d", LW); sprintf_s(defs[1], 16, "%d", LH); sprintf_s(defs[2], 16, "%d", NGRID);
    sprintf_s(defs[3], 16, "%d", CMW); sprintf_s(defs[4], 16, "%d", CMH); sprintf_s(defs[5], 16, "%d", PICW);
    strcpy_s(defs[6], 16, "1");
    D3D_SHADER_MACRO mac[] = { { "LW", defs[0] }, { "LH", defs[1] }, { "NGRID", defs[2] }, { "CMW", defs[3] },
                               { "CMH", defs[4] }, { "PICW", defs[5] }, { "HAS_COL", defs[6] }, { NULL, NULL } };
    for (int v = 0; v < 2; v++) {          /* with COLOR0 (2D filter on), without (2D filter off) */
        ID3DBlob *code = NULL, *err = NULL;
        strcpy_s(defs[6], 16, v ? "0" : "1");
        hr = compile(HUD_PS, sizeof HUD_PS - 1, "hud_ps", mac, NULL, "main", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
        if (err) { logf_("hud: shader compiler says:\n%s", (const char *)ID3D10Blob_GetBufferPointer(err)); ID3D10Blob_Release(err); }
        if (FAILED(hr) || !code) return 0;
        hr = o_CreatePixelShader(g_dev, ID3D10Blob_GetBufferPointer(code), ID3D10Blob_GetBufferSize(code), NULL, v ? &g_hud_ps_nocol : &g_hud_ps2);
        ID3D10Blob_Release(code);
        if (FAILED(hr)) return 0;
    }
    for (int i = 0; i < g_npic; i++) {                         /* whole pictures, with mipmaps */
        HudPic *p = &g_pics[i];
        D3D11_TEXTURE2D_DESC pd = { 0 };
        pd.Width = p->w; pd.Height = p->h; pd.MipLevels = 0; pd.ArraySize = 1; pd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        pd.SampleDesc.Count = 1; pd.Usage = D3D11_USAGE_DEFAULT;
        pd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET; pd.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
        if (FAILED(o_CreateTexture2D(g_dev, &pd, NULL, &p->tex)) ||
            FAILED(o_CreateSRV(g_dev, (ID3D11Resource *)p->tex, NULL, &p->srv))) { p->srv = NULL; continue; }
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
        HRESULT ohr = o_CreateTexture2D(g_dev, &od, &oi, &g_hud_orig);
        free(ob);
        if (FAILED(ohr) || FAILED(o_CreateSRV(g_dev, (ID3D11Resource *)g_hud_orig, NULL, &g_hud_orig_srv))) return 0;
    }
    logf_("hud: GPU ready (%d tiles at %d px, %d pictures, layer %dx%d)", g_nht, g_hud_T, g_npic, LW, LH);
    return 1;
}

/* Per-layer cell maps (all grids stacked), cell colours and the game's own pixels. */
static int ensure_cellmap(int li)
{
    LayerState *L = &g_ls[li];
    if (L->cm_srv && L->cp_srv && L->nat_srv) return 1;
    D3D11_TEXTURE2D_DESC cd = { 0 };
    cd.Width = CMW; cd.Height = CMH * NGRID; cd.MipLevels = 1; cd.ArraySize = 1; cd.Format = DXGI_FORMAT_R32_UINT;
    cd.SampleDesc.Count = 1; cd.Usage = D3D11_USAGE_DEFAULT; cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(o_CreateTexture2D(g_dev, &cd, NULL, &L->cm_tex)) ||
        FAILED(o_CreateSRV(g_dev, (ID3D11Resource *)L->cm_tex, NULL, &L->cm_srv))) return 0;
    cd.Width = CMW * MAXC; cd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    if (FAILED(o_CreateTexture2D(g_dev, &cd, NULL, &L->cp_tex)) ||
        FAILED(o_CreateSRV(g_dev, (ID3D11Resource *)L->cp_tex, NULL, &L->cp_srv))) return 0;
    cd.Width = LW; cd.Height = LH; cd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    if (FAILED(o_CreateTexture2D(g_dev, &cd, NULL, &L->nat_tex)) ||
        FAILED(o_CreateSRV(g_dev, (ID3D11Resource *)L->nat_tex, NULL, &L->nat_srv))) return 0;
    L->cm_dirty = 1;
    return 1;
}

static int hud_ready(ID3D11DeviceContext *real)
{
    if (!g_hud_enabled || g_hud_failed || g_hud_loaded != 1 || (!g_nht && !g_npic)) return 0;
    if (!g_hud_gpu) {
        if (!hud_gpu_init(real)) { g_hud_failed = 1; logf_("hud: disabled (GPU setup failed)"); return 0; }
        g_hud_gpu = 1;
    }
    return 1;
}

/* ------------------------------------------------------------------ hooks */

static int layer_index(const void *r)
{
    for (int i = 0; i < g_nlayers; i++) if (r && r == (const void *)g_ls[i].tex) return i;
    return -1;
}

/* CreateTexture2D: the game's tile layers (684x384 or 496x384 BGRA, CPU-filled) */
static void hud_texture_created(ID3D11Texture2D *t, const D3D11_TEXTURE2D_DESC *d)
{
    if (d->Height != LH || (d->Width != 684 && d->Width != 496) || d->Format != DXGI_FORMAT_B8G8R8A8_UNORM ||
        d->Usage != D3D11_USAGE_DEFAULT || d->BindFlags != D3D11_BIND_SHADER_RESOURCE || g_nlayers >= MAX_LAYERS) return;
    if (g_nlayers && (int)d->Width != LW) return;
    LW = (int)d->Width;
    LayerState *L = &g_ls[g_nlayers++];
    L->tex = (ID3D11Resource *)t;
    L->shadow = (unsigned char *)calloc((size_t)LW * LH, 4);
    L->erased = (unsigned char *)calloc((size_t)LW * LH, 4);
    L->covered = (unsigned char *)calloc((size_t)LW * LH, 1);
    L->cellmap = L->cm[0]; L->cellpal = L->cp[0];
    logf_("hud: tile layer %d is %ux%u", g_nlayers - 1, d->Width, d->Height);
}

/* UpdateSubresource of a layer: returns the pixels to send instead (or src). */
static const void *hud_layer_upload(ID3D11DeviceContext *real, ID3D11Resource *dst, UINT sub, const D3D11_BOX *box,
                                    const void *src, UINT *rp)
{
    int li = layer_index(dst);
    if (li < 0 || sub || box || !src || *rp < (UINT)LW * 4 || (!g_hud_enabled && !g_capture_layers)) return src;
    LayerState *L = &g_ls[li];
    for (int y = 0; y < LH; y++) memcpy(L->shadow + (size_t)y * LW * 4, (const unsigned char *)src + (size_t)y * *rp, (size_t)LW * 4);
    LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0);
    const unsigned char *out = layer_written(li);
    if (g_trace_enabled) {   /* debug: time spent recognising the layer */
        static double worst, total; static int count;
        QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&fq);
        double ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)fq.QuadPart;
        if (ms > worst) worst = ms;
        total += ms;
        if (++count == 300) { logf_("hud: layer uploads took %.2f ms on average, %.2f ms at most", total / count, worst); worst = total = 0; count = 0; }
    }
    if (out == L->shadow) return src;
    if (hud_ready(real) && ensure_cellmap(li))
        ID3D11DeviceContext_UpdateSubresource(real, (ID3D11Resource *)L->nat_tex, 0, NULL, L->shadow, LW * 4, 0);
    else return src;
    *rp = LW * 4;
    return out;
}

static int res_size(ID3D11Resource *r, UINT *w, UINT *h)
{
    D3D11_RESOURCE_DIMENSION dim; ID3D11Resource_GetType(r, &dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return 0;
    D3D11_TEXTURE2D_DESC d; ID3D11Texture2D_GetDesc((ID3D11Texture2D *)r, &d);
    *w = d.Width; *h = d.Height;
    return 1;
}

/* After a draw: if it put a layer (or its upscaled copy) on the screen and that layer has
 * HD art in view, draw the HD art over it with the same quad. */
static void hud_after_draw(ID3D11DeviceContext *real, ID3D11ShaderResourceView *t0, int has_col, UINT n, UINT start)
{
    if (!t0 || !g_nlayers || (!g_hud_enabled)) return;
    ID3D11Resource *r = NULL;
    ID3D11ShaderResourceView_GetResource(t0, &r);
    if (!r) return;
    int li = layer_index(r), direct = li >= 0;
    if (!direct)
        for (int i = 0; i < g_nderived; i++) if (g_derived[i].res == r) { li = g_derived[i].li; break; }
    ID3D11Resource_Release(r);
    if (li < 0) return;
    if (direct) {   /* drawing from the layer itself: into its upscaled copy, or onto the screen */
        ID3D11RenderTargetView *rtv = NULL;
        ID3D11DeviceContext_OMGetRenderTargets(real, 1, &rtv, NULL);
        if (rtv) {
            ID3D11Resource *rr = NULL; UINT w = 0, h = 0;
            ID3D11View_GetResource((ID3D11View *)rtv, &rr);
            ID3D11RenderTargetView_Release(rtv);
            int upscale = rr && res_size(rr, &w, &h) && w % LW == 0 && h % LH == 0 && w / LW == h / LH;
            if (upscale) {
                int known = 0;
                for (int i = 0; i < g_nderived; i++) if (g_derived[i].res == rr) { g_derived[i].li = li; known = 1; }
                if (!known && g_nderived < 16) {
                    g_derived[g_nderived].res = rr; g_derived[g_nderived++].li = li;
                    logf_("hud: layer %d is upscaled to %ux%u", li, w, h);
                }
            }
            if (rr) ID3D11Resource_Release(rr);
            if (upscale) return;
        }
    }
    LayerState *L = &g_ls[li];
    if ((!L->nrep && !L->pic) || !hud_ready(real) || !ensure_cellmap(li)) return;
    if (L->cm_dirty) {
        ID3D11DeviceContext_UpdateSubresource(real, (ID3D11Resource *)L->cm_tex, 0, NULL, L->cm, CMW * 4, 0);
        ID3D11DeviceContext_UpdateSubresource(real, (ID3D11Resource *)L->cp_tex, 0, NULL, L->cp, CMW * MAXC * 4, 0);
        L->cm_dirty = 0;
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
    ID3D11PixelShader *ps = NULL; ID3D11ShaderResourceView *sv[7] = { 0 }; ID3D11SamplerState *smp = NULL;
    ID3D11DeviceContext_PSGetShader(real, &ps, NULL, NULL);
    ID3D11DeviceContext_PSGetShaderResources(real, 1, 7, sv);
    ID3D11DeviceContext_PSGetSamplers(real, 1, 1, &smp);
    ID3D11ShaderResourceView *mine[7] = { L->cm_srv, g_hud_srv, g_hud_ref_srv, L->cp_srv,
                                        L->pic ? g_pics[L->pic - 1].srv : NULL, g_hud_orig_srv, L->nat_srv };
    ID3D11DeviceContext_PSSetShader(real, has_col ? g_hud_ps2 : g_hud_ps_nocol, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(real, 1, 7, mine);
    ID3D11DeviceContext_PSSetSamplers(real, 1, 1, &g_hud_lin);
    ID3D11DeviceContext_Draw(real, n, start);
    { static int npass; if (g_trace_enabled && (npass++ % 600) == 0) logf_("hud: HD pass %d (layer %d, %d squares)", npass, li, L->nrep); }
    ID3D11DeviceContext_PSSetShader(real, ps, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(real, 1, 7, sv);
    ID3D11DeviceContext_PSSetSamplers(real, 1, 1, &smp);
    if (ps) ID3D11PixelShader_Release(ps);
    for (int i = 0; i < 7; i++) if (sv[i]) ID3D11ShaderResourceView_Release(sv[i]);
    if (smp) ID3D11SamplerState_Release(smp);
}

static void hud_start(void)
{
    wchar_t ini[MAX_PATH], buf[MAX_PATH];
    swprintf_s(ini, MAX_PATH, L"%sd3d11proxy.ini", g_dir);
    g_capture_layers = GetPrivateProfileIntW(L"capture", L"layers", 0, ini);
    g_hud_enabled = GetPrivateProfileIntW(L"hud", L"enabled", 1, ini);
    GetPrivateProfileStringW(L"hud", L"dir", L"", buf, MAX_PATH, ini);   /* empty: <pack_dir>\HUD */
    if (!buf[0]) swprintf_s(g_hud_dir, MAX_PATH, L"%s\\HUD", g_cfg.pack);
    else if (is_abs_path(buf)) wcscpy_s(g_hud_dir, MAX_PATH, buf);
    else swprintf_s(g_hud_dir, MAX_PATH, L"%s%s", g_dir, buf);          /* relative to the game folder */
    { size_t n = wcslen(g_hud_dir); while (n && (g_hud_dir[n - 1] == L'\\' || g_hud_dir[n - 1] == L'/')) g_hud_dir[--n] = 0; }
    if (g_capture_layers) {   /* numbering continues across sessions */
        wchar_t pat[MAX_PATH]; WIN32_FIND_DATAW fd;
        swprintf_s(pat, MAX_PATH, L"%ssrallypc_layers\\auto_*.png", g_dir);
        HANDLE h = FindFirstFileW(pat, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do { int k = _wtoi(fd.cFileName + 5); if (k > g_auto_layer_dumps) g_auto_layer_dumps = k; } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    logf_("hud: enabled=%d dir=%ls layer capture=%d", g_hud_enabled, g_hud_dir, g_capture_layers);
    if (g_hud_enabled) {
        HANDLE th = (HANDLE)_beginthreadex(NULL, 0, hud_load_thread, NULL, 0, NULL);
        if (th) CloseHandle(th);
    }
}

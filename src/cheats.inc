/*
 * Cheats for the native port (included by proxy.c).
 *
 * Same three cheats as the Sandbox emulator's srallyc.lua, using the same Model 2
 * (i960) addresses. The native port is MAME's Model 2 driver, so the game RAM at
 * 0x200000 lives somewhere in this process as a plain little-endian block; it is
 * found by looking for the race timer: the "seconds left" byte (0x20AEB8) with the
 * "frames left" word 0x1F8 bytes after it (0x20B0B0), both counting down together.
 *
 * Settings ([cheats] in d3d11proxy.ini) are re-read every 2 s, so they can be
 * toggled while the game runs:
 *   timer=1        timer never runs out (topped up to 55 s when below 50 s)
 *   always_first=1 always 1st place
 *   start_stage=N  0 off, 1 Forest, 2 Mountain, 3 Lakeside
 */

#define RAM1_BASE   0x00200000u
#define RAM1_SIZE   0x00040000u
#define A_TIME_SECS 0x0020AEB8u
#define A_TIME_FRM  0x0020B0B0u
#define A_POSITION  0x0020AB40u
#define A_POSITION0 0x002020C8u
static const unsigned A_STAGE1[] = { 0x00214354u, 0x00217254u };   /* the copies in RAM at 0x200000 */

static struct { int timer, first, stage; } g_cheat;
static unsigned char *g_ram1;            /* host address of Model 2 address 0x200000 */

typedef struct { unsigned char *p; int secs, frames; } Cand;
static Cand *g_cand; static int g_ncand, g_capcand;

static int any_cheat(void) { return g_cheat.timer || g_cheat.first || g_cheat.stage; }

static void cheat_read_ini(void)
{
    wchar_t ini[MAX_PATH];
    swprintf_s(ini, MAX_PATH, L"%sd3d11proxy.ini", g_dir);
    if (!GetPrivateProfileIntW(L"cheats", L"present", 0, ini)) {
        /* add the section once, all off */
        WritePrivateProfileStringW(L"cheats", L"present", L"1", ini);
        WritePrivateProfileStringW(L"cheats", L"timer", L"0", ini);
        WritePrivateProfileStringW(L"cheats", L"always_first", L"0", ini);
        WritePrivateProfileStringW(L"cheats", L"start_stage", L"0", ini);
    }
    int t = GetPrivateProfileIntW(L"cheats", L"timer", 0, ini);
    int f = GetPrivateProfileIntW(L"cheats", L"always_first", 0, ini);
    int s = GetPrivateProfileIntW(L"cheats", L"start_stage", 0, ini);
    if (s < 0) s = 0;
    if (s > 3) s = 3;
    if (t != g_cheat.timer || f != g_cheat.first || s != g_cheat.stage)
        logf_("cheats: timer=%d always_first=%d start_stage=%d", t, f, s);
    g_cheat.timer = t; g_cheat.first = f; g_cheat.stage = s;
}

static int safe_read(const void *p, void *out, size_t n)
{
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), p, out, n, &got) && got == n;
}

static int plausible(int secs, int frames)
{
    return secs >= 3 && secs <= 99 && frames >= secs * 60 - 60 && frames <= secs * 60 + 60;
}

/* Full scan of committed private read/write memory for timer-looking pairs. */
static void ram_scan(void)
{
    g_ncand = 0;
    unsigned char *addr = NULL;
    MEMORY_BASIC_INFORMATION mbi;
    const size_t CH = 1 << 20;
    unsigned char *buf = (unsigned char *)malloc(CH + 0x200);
    while (VirtualQuery(addr, &mbi, sizeof mbi) == sizeof mbi) {
        unsigned char *base = (unsigned char *)mbi.BaseAddress;
        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && (mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) &&
            !(mbi.Protect & PAGE_GUARD) && mbi.RegionSize >= RAM1_SIZE) {
            for (size_t off = 0; off + 0x1FA <= mbi.RegionSize; off += CH) {
                size_t n = mbi.RegionSize - off;
                if (n > CH + 0x1FA) n = CH + 0x1FA;
                if (!safe_read(base + off, buf, n)) break;
                size_t lim = n - 0x1FA;
                if (lim > CH) lim = CH;
                for (size_t i = 0; i < lim; i += 8) {          /* 0x20AEB8 is 8-aligned */
                    int secs = buf[i];
                    if (secs < 3 || secs > 99) continue;
                    int frames = buf[i + 0x1F8] | (buf[i + 0x1F9] << 8);
                    if (!plausible(secs, frames)) continue;
                    /* the block must be able to hold the whole 256 KB RAM */
                    if (off + i < (A_TIME_SECS - RAM1_BASE) || off + i - (A_TIME_SECS - RAM1_BASE) + RAM1_SIZE > mbi.RegionSize) continue;
                    if (g_ncand == g_capcand) {
                        g_capcand = g_capcand ? g_capcand * 2 : 4096;
                        g_cand = (Cand *)realloc(g_cand, g_capcand * sizeof(Cand));
                    }
                    g_cand[g_ncand].p = base + off + i; g_cand[g_ncand].secs = secs; g_cand[g_ncand].frames = frames;
                    g_ncand++;
                }
            }
        }
        addr = base + mbi.RegionSize;
        if ((ULONG_PTR)addr < (ULONG_PTR)base) break;
    }
    free(buf);
}

/* Keep candidates whose timer has counted down consistently since the last look. */
static int ram_filter(int *confirmed)
{
    int keep = 0;
    *confirmed = 0;
    for (int i = 0; i < g_ncand; i++) {
        unsigned char v[0x1FA];
        if (!safe_read(g_cand[i].p, v, sizeof v)) continue;
        int secs = v[0], frames = v[0x1F8] | (v[0x1F9] << 8);
        int dF = g_cand[i].frames - frames, dS = g_cand[i].secs - secs;
        if (!plausible(secs, frames) || dF < 30 || dF > 400 || dS < 0 || dS > 7) continue;
        /* position byte must look like a race place */
        unsigned char pos;
        if (!safe_read(g_cand[i].p - (A_TIME_SECS - A_POSITION), &pos, 1) || pos < 1 || pos > 16) continue;
        g_cand[keep] = g_cand[i];
        g_cand[keep].secs = secs; g_cand[keep].frames = frames;
        keep++;
    }
    g_ncand = keep;
    return keep;
}

#define RAM(a) (g_ram1 + ((a) - RAM1_BASE))

static unsigned __stdcall cheat_thread(void *arg)
{
    (void)arg;
    ULONGLONG last_ini = 0, last_search = 0;
    int rounds = 0;
    for (;;) {
        ULONGLONG now = GetTickCount64();
        if (now - last_ini >= 2000) { last_ini = now; cheat_read_ini(); }
        if (!any_cheat()) { Sleep(100); continue; }

        if (!g_ram1) {
            /* look for the race timer: scan, then confirm it counts down over two checks */
            if (now - last_search >= 1500) {
                last_search = now;
                if (g_ncand == 0) { ram_scan(); rounds = 0; logf_("cheats: searching for game RAM (%d timer candidates)", g_ncand); }
                else {
                    int c, left = ram_filter(&c);
                    rounds++;
                    if (left == 1 && rounds >= 2) {
                        g_ram1 = g_cand[0].p - (A_TIME_SECS - RAM1_BASE);
                        logf_("cheats: game RAM found at %p", (void *)g_ram1);
                    } else if (left == 0 || rounds > 6) g_ncand = 0;   /* start again (e.g. not racing yet) */
                }
            }
            Sleep(50);
            continue;
        }

        __try {
            if (g_cheat.timer) {
                unsigned short *frm = (unsigned short *)RAM(A_TIME_FRM);
                if (*frm < 50 * 60) { *frm = 55 * 60; *RAM(A_TIME_SECS) = 55; }
            }
            if (g_cheat.first) { *RAM(A_POSITION) = 1; *RAM(A_POSITION0) = 0; }
            if (g_cheat.stage)
                for (int i = 0; i < (int)(sizeof A_STAGE1 / sizeof *A_STAGE1); i++)
                    if (*RAM(A_STAGE1[i]) < g_cheat.stage) *RAM(A_STAGE1[i]) = (unsigned char)g_cheat.stage;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            logf_("cheats: game RAM no longer valid, searching again");
            g_ram1 = NULL; g_ncand = 0;
        }
        Sleep(16);
    }
    return 0;
}

static void cheats_start(void)
{
    HANDLE th = (HANDLE)_beginthreadex(NULL, 0, cheat_thread, NULL, 0, NULL);
    if (th) CloseHandle(th);
}

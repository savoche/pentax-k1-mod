/* pentax-k1-mod: lens profiles and Av exposure for lenses without an A position (K-1 Mark I 2.51).
 * Relocatable module, loaded from the SD card by k1load (script mode, nothing is flashed).
 * Shell commands: k1lens FILE (lens profiles + saved state), k1poll (called by the script loop). */
#include "fw.h"
#ifndef K1MOD_VERSION
#define K1MOD_VERSION "?"
#endif
#define fw_dly_tsk   ((int (*)(int))0x403B0578)   /* uITRON dly_tsk (ms) */
#define L1          ((volatile u32 *)0x01000000)
static u32 rq_tv2;
typedef short s16;
typedef signed char s8;
static volatile u8 pz_moved;   /* arrows used in playback zoom since the last zoom start */
static u8 fz_off;
static u8 wh_map[10];   /* setting dial: what it does at each function dial position (wh_pname), 0 = as stock; saved as "H<10 digits>" */
#define WH_FN 13        /* functions of the wheel (wh_it) */
static u8 fc_on;        /* viewfinder: the focus point goes to a face; saved as "F1" */
static u8 et_last;      /* ETTR: the last choice that wasn't off (1 LV, 2 viewfinder, 3 both, 0 = not known: both); saved as "G3" */
static void usb_set(u32 v);
static u32 usb_get(void);
static u32 usb_name(char *t);
static u8 iso_min;      /* lowest ISO: 0 = 100 (stock), 1 = 80 (real sensor floor), 2 = 50 (80 + pull); saved as "I<n>" */
static u8 iso_cur;      /* index the two ISO-floor sites hold now (5 = stock) */
static u8 pk_steady;   /* focus peaking: 0 = blink (default), 1 = steady as stock; saved as "P1" */   /* focuszoom switched off in the menu (saved as "Z0") */
static void tv_to_exif(u32 c, u32 *num, u32 *den, u32 *mn);
static u16 mf_closes, mf_redo, sa_held;   /* test counters (patches row) */
static u8 inst_step;
static const char *inst_err;              /* install stopped at inst_step with this error */
/* Live View ETTR state (see the ETTR section near the end) */
static s16 et_b, et_cap, et_ceil;         /* shift (1/256 EV, + = brighter), upper limit, learned grid ceiling */
__attribute__((used)) static u16 et_mx, et_c;                   /* last grid: max, cells within 8 of it */
__attribute__((used)) static u32 et_na, et_nb, et_nsat;         /* calls at HETA, HETB; clipping steps */

static void say(const char *line, const char *text, const char *colour)
{
    const char *av[6] = { "script_osd", line, "2", text, colour, 0 };
    fw_osd(colour ? 5 : 4, av);
}
static void put_table(u32 idx, u32 v)
{
    L1[idx] = v;
    fw_dclean((u32)&L1[idx], 4);
    fw_l2range((u32)&L1[idx], 4);           /* table VA = PA */
}

static u8 hooks_on;
static u32 udiv(u32 n, u32 d)          /* no divide instruction on the Cortex-A9 */
{
    u32 q = 0, b;
    if (!d) return 0;
    for (b = 32; b-- > 0;) if ((n >> b) >= d) { n -= d << b; q |= 1u << b; }
    return q;
}
static u32 num(u32 n, char *o)   /* decimal, returns length (any size; constant divisions need no libcall) */
{
    char d[10];
    u32 i = 0, k = 0;
    do { d[k++] = (char)('0' + n % 10); n /= 10; } while (n);
    while (k) o[i++] = d[--k];
    o[i] = 0;
    return i;
}

/* ---- runtime code patching ----
 * The firmware code (0x40200000-0x411FFFFF) is mapped read-only. To change an instruction we map a
 * read/write alias of its 1 MB section at VA (sec - 0x40) MB (inside the no-access hole
 * 0x3C000000-0x3EFFFFFF), write through it, clean the data caches, remove the alias, and then
 * invalidate the TLB, I-cache and branch predictor. User code can't do the last part, so we hook
 * svc 14 (unused by the firmware; stock = barriers only) in the SVC table in on-chip RAM. */
#define SVC_TABLE14   ((volatile u32 *)0x01007230)
#define SVC14_STOCK   0x010074ACu

__attribute__((naked)) static void svc14_stub(void)
{
    __asm__ volatile(
        "mov r0, #0\n"
        "mcr p15, 0, r0, c8, c3, 0\n"      /* TLBIALLIS: both cores (inner shareable) */
        "mcr p15, 0, r0, c7, c1, 0\n"      /* ICIALLUIS */
        "mcr p15, 0, r0, c7, c1, 6\n"      /* BPIALLIS  */
        "dsb\n"
        "isb\n"
        "pop {r0, r1}\n"                    /* pushed by the firmware's SVC dispatcher */
        "movs pc, lr\n");
}

static void sync_all(void) { __asm__ volatile("svc #14" ::: "memory"); }

static int svc_ready(void)
{
    u32 cur = *SVC_TABLE14, mine = (u32)&svc14_stub;
    if (cur == mine) return 1;
    if (cur != SVC14_STOCK) return 0;
    *SVC_TABLE14 = mine;
    fw_dclean((u32)SVC_TABLE14, 4);
    fw_l2range((u32)SVC_TABLE14, 4);
    return *SVC_TABLE14 == mine;
}

/* 0 = ok; the old word must match */
/* firmware svc 7 = IRQs off (returns the old state), svc 6 = restore (as 0x40385364 does) */
static u32 irq_off(void)
{
    register u32 r0 __asm__("r0");
    __asm__ volatile("svc #7" : "=r"(r0) : : "r1", "memory");
    return r0;
}
static void irq_restore(u32 st)
{
    register u32 r0 __asm__("r0") = st;
    __asm__ volatile("svc #6" : "+r"(r0) : : "r1", "memory");
}
/* With interrupts on, the task could be switched (and moved to the other core) between the write
 * and the by-address L1 clean (svc 12, this core only): random crashes when patching a running
 * camera. So the TLB sync, the write and the L1 clean run with IRQs off. The page-table changes and
 * the PL310 (L2) clean stay outside that window: the PL310 routine takes a lock shared with the
 * other core and could keep IRQs off for long (suspected of camera power-offs). */
static const char *patch_word(u32 addr, u32 old, u32 neu)
{
    u32 ist;
    u32 sec = addr >> 20, al = sec - 0x40, fw = L1[sec], save = L1[al];
    volatile u32 *p = (volatile u32 *)((al << 20) | (addr & 0xFFFFFu));
    const char *err = 0;
    if (sec < 0x402 || sec > 0x411 || (addr & 3)) return "PATCH_BAD_ADDRESS";
    if (*(volatile u32 *)addr == neu) return 0;      /* nothing to do: no cache/TLB work at all */
    if (!svc_ready()) return "SVC_TABLE_UNEXPECTED";
    if ((fw & 0xFFF00003u) != ((sec << 20) | 2) || ((fw >> 10) & 3) != 2 || !(fw & 0x8000u) ||
        (save & 0x8C03u) != 0x0002u) return "PATCH_MAP_UNEXPECTED";
    if (*(volatile u32 *)addr == neu) return 0;
    put_table(al, (fw & ~0x8C00u) | 0x0C00u | 0x10u);   /* in memory (L1 + L2 cleaned) for both cores */
    ist = irq_off();
    sync_all();
    if (*p != old) err = "PATCH_OLD_MISMATCH";
    else {
        *p = neu;
        fw_dclean((u32)p, 4);              /* L1 -> L2 on THIS core; I-fetch of both cores goes via L2 */
    }
    irq_restore(ist);
    if (!err) fw_l2range(addr, 4);         /* and on to memory (PA = the real address) */
    put_table(al, save);
    sync_all();
    if (!err && *(volatile u32 *)addr != neu) err = "PATCH_WRITE_FAILED";
    return err;
}

/* ---- lens profiles : C:\\K1\\LENSES.TXT, one lens per line "name, max aperture, type"
 * type A = lens with contacts (name only), S = K-mount auto aperture without contacts,
 * M = manual stop-down (M42 etc.). */
#define fw_readfile  ((int (*)(const char *, void *, u32))0x4065AAD0)  /* reads <= size-0x30, zero-terminates */
#define MAXLENS 250
#define MAXGRP 30
struct lens { char name[33]; u8 type; u16 fmax; u16 focal, zmin; u8 grp; };   /* fmax = F x 10; zoom: zmin-focal mm; grp: 0 none, 1.. */
static struct lens lenses[MAXLENS];
static u32 nlens;
static char grp_name[MAXGRP][25];    /* "[Wide primes]" lines: the lenses after one belong to it */
static u8 ngrp, grp_last[MAXGRP];    /* groups; the lens last chosen in each (index + 1) */
static u8 cur_grp;                   /* group chosen in the menu, 0 = all; saved as "K<n>" */
#ifndef INSTALL_POLLS
#define INSTALL_POLLS 80                 /* ~9 s after loading (patches row uses it too) */
#endif
static u32 last_gui;                 /* GUI mode at the last install poll (patches row) */
static int lens_sel;            /* 0 = none, else index + 1 */
#define cur_lens (lens_sel - 1)
static u16 cur_f;               /* F x 10 chosen in the menu */

/* 1/3-stop series (F x 10); the lens's own max aperture is always the first step */
static const u16 fstops[] = { 10, 11, 12, 14, 16, 18, 20, 22, 25, 28, 32, 35, 40, 45, 50, 56, 63, 71, 80,
                              90, 100, 110, 130, 140, 160, 180, 200, 220, 250, 290, 320, 360, 400, 450 };
#define NSTOPS (sizeof(fstops) / sizeof(fstops[0]))
/* 1/2-stop series as the camera shows it */
static const u16 hstops[] = { 10, 12, 14, 17, 20, 24, 28, 35, 40, 45, 56, 67, 80, 95, 110, 130, 160, 190,
                              220, 270, 320, 380, 450 };
#define NHSTOPS (sizeof(hstops) / sizeof(hstops[0]))
/* C1 "EV Steps": setting 0x173 via 0x40623680(helper); emulator: 1/3 -> 1, 1/2 -> 0 */
static int half_steps(void) { return ((u32 (*)(void *))0x40623680)((void *)0x4124FBAC) == 0; }

static int is_digit(char c) { return c >= '0' && c <= '9'; }

static u32 parse_f10(const char *p, const char *e)   /* "1.7" "2" "5.6" -> 17 20 56 */
{
    u32 v = 0, frac = 0, seen_dot = 0;
    for (; p < e; p++) {
        if (is_digit(*p)) { if (!seen_dot) v = v * 10 + (u32)(*p - '0'); else if (!frac) frac = (u32)(*p - '0') + 1; }
        else if (*p == '.') seen_dot = 1;
        else if (*p != ' ' && *p != '\t') break;
    }
    return v * 10 + (frac ? frac - 1 : 0);
}

static u16 zoom_min;   /* set by focal_from_name: wide end of "10-20mm", 0 = prime */
static u16 focal_from_name(const char *n)   /* number directly before "mm", else before " f/" */
{
    const char *p;
    u32 v;
    for (p = n; *p; p++)
        if (p[0] == 'm' && p[1] == 'm' && p > n && is_digit(p[-1])) {
            const char *q = p; v = 0;
            while (q > n && is_digit(q[-1])) q--;
            zoom_min = 0;
            if (q - n >= 2 && q[-1] == '-' && is_digit(q[-2])) {      /* "10-20mm": a zoom */
                const char *r = q - 1; u32 w = 0;
                while (r > n && is_digit(r[-1])) r--;
                while (r < q - 1) w = w * 10 + (u32)(*r++ - '0');
                zoom_min = (u16)w;
            }
            while (q < p) v = v * 10 + (u32)(*q++ - '0');
            return (u16)v;
        }
    for (p = n; *p; p++)
        if (p[0] == ' ' && p[1] == 'f' && p[2] == '/' && p > n && is_digit(p[-1])) {
            const char *q = p; v = 0;
            while (q > n && is_digit(q[-1])) q--;
            while (q < p) v = v * 10 + (u32)(*q++ - '0');
            return (u16)v;
        }
    return 0;
}

static int streq(const char *a, const char *b);
/* does the lens show in the menu? In "all" a lens listed in several groups shows once */
static int lens_shown(int n)
{
    int i;
    if (cur_grp) return lenses[n].grp == cur_grp;
    for (i = 0; i < n; i++) if (streq(lenses[i].name, lenses[n].name)) return 0;
    return 1;
}
static void load_lenses(char *buf)
{
    char *line = buf;
    u32 grp = 0;
    nlens = 0; ngrp = 0; cur_grp = 0;
    while (*line && nlens < MAXLENS) {
        char *end = line, *c1 = 0, *c2 = 0, *p;
        while (*end && *end != '\n' && *end != '\r') end++;
        for (p = line; p < end && (*p == ' ' || *p == '\t' || (u8)*p == 0xEF || (u8)*p == 0xBB || (u8)*p == 0xBF); p++) ;
        if (p < end && *p == '[') {                  /* a group; the same name again goes on with it */
            char n[25]; u32 i = 0, k;
            for (p++; p < end && *p == ' '; p++) ;
            for (; p < end && *p != ']' && i < 24; p++) n[i++] = *p;
            while (i && n[i - 1] == ' ') i--;
            n[i] = 0; grp = 0;
            if (i) {
                for (k = 0; k < ngrp && !streq(grp_name[k], n); k++) ;
                if (k == ngrp && ngrp < MAXGRP) { for (i = 0; i < 25; i++) grp_name[k][i] = n[i]; grp_last[ngrp++] = 0; }
                if (k < ngrp) grp = k + 1;
            }
        } else {
        for (p = line; p < end; p++) if (*p == ',') { c1 = c2; c2 = p; }
        if (c1 && c2) {
            struct lens *l = &lenses[nlens];
            char *ne = c1, *t = c2 + 1;
            u32 i = 0;
            while (ne > line && (ne[-1] == ' ' || ne[-1] == '\t')) ne--;
            while (line < ne && (*line == ' ' || *line == '\t' || (u8)*line == 0xEF || (u8)*line == 0xBB || (u8)*line == 0xBF)) line++;
            for (p = line; p < ne && i < 32; p++) l->name[i++] = *p;
            l->name[i] = 0;
            l->fmax = (u16)parse_f10(c1 + 1, c2);
            while (t < end && *t == ' ') t++;
            l->type = (u8)((*t >= 'a' && *t <= 'z') ? *t - 32 : *t);
            zoom_min = 0;
            l->focal = focal_from_name(l->name);
            l->zmin = zoom_min < l->focal ? zoom_min : 0;
            l->grp = (u8)grp;
            if (i && l->fmax >= 5 && l->fmax <= 450 && (l->type == 'A' || l->type == 'S' || l->type == 'M')) nlens++;
        }
        }
        line = end;
        while (*line == '\n' || *line == '\r') line++;
    }
}

static const char *exif_hook_install(void);
static void load_state(void);
static int cfg_mem(void);
static char *cfg_buf;                /* 0x6030: fw_readfile must never get a buffer smaller than the file (froze) */
static void prog(void);
#define ZP_FILE "C:\\K1\\AFZOOM.TXT"
static void zp_load(char *t);
int k1lens(int argc, char **argv)
{
    int n = 0;
    if (cfg_mem()) n = fw_readfile(argc > 1 ? argv[1] : "C:\\K1\\LENSES.TXT", cfg_buf, 0x6030);
    if (n > 0) load_lenses(cfg_buf);     /* without it the patches install anyway */
    load_state();
    if (cfg_buf && fw_readfile(ZP_FILE, cfg_buf, 0x6030) > 0) zp_load(cfg_buf);
    prog();
    return 0;
}

static int streq(const char *a, const char *b);

/* ---- saved state: C:\\K1\\STATE.TXT = "<F x 10> A<Av exposure 0/1> Z<focus zoom 0/1> <lens name>" (one line) ----
 * Written with the firmware shell's own file commands (MED_fopen "w" / MED_fputs / MED_fclose;
 * they share one file handle at 0x41202D40), read back at start-up by k1lens. */
#define fw_med_fopen   ((int (*)(int, const char **))0x4099E6F4)
#define fw_med_fputs   ((int (*)(int, const char **))0x409A0D10)
#define fw_med_fclose  ((int (*)(int, const char **))0x4099E990)
#define STATE_FILE     "C:\\K1\\STATE.TXT"
static u16 cur_fl;    /* focal length in use (zoom profiles: the chosen step) */
static u8 av_mode;    /* Av exposure: 0 off, 1 on (lens stops down at release, longer shutter time) */
static u8 et_on;      /* Live View ETTR: 0 off, 1 on; saved as "E1" */
static u8 vf_set;     /* viewfinder ETTR: 0 off, 1 on; saved as "V1" */
static u8 et_isel;    /* viewfinder ETTR, highlights to ignore: 1 off, 2..5 = 0.2, 0.5, 1, 2 % of the metering cells (0 = not set: 1 %); saved as "S4" */
static int et_ign(void) { return et_isel >= 1 && et_isel <= 5 ? et_isel - 1 : 3; }
static u8 et_psel;    /* ETTR protects: 1 brightness, 2 all colours, 3 red, 4 green, 5 blue (0 = not set: all colours); saved as "C2" */
static int et_prot(void) { return et_psel >= 1 && et_psel <= 5 ? et_psel - 1 : 1; }
static u8 et_xsel;    /* ETTR brightening limit in EV, 1..5 (0 = not set: 2); saved as "X2" */
static int et_bmax(void) { return 256 * (et_xsel >= 1 && et_xsel <= 5 ? et_xsel : 2); }
static u8 et_dsel;    /* ETTR darkening limit in EV, 1..6 (0 = not set: 4); saved as "D4" */
static u8 et_msel;    /* ETTR safety margin below raw clipping in 0.1 EV, 1..10 (0 = not set: 5); saved as "M5" */
static int et_bmin(void) { return -256 * (et_dsel >= 1 && et_dsel <= 6 ? et_dsel : 4); }
static u8 et_tsel;    /* ETTR text in LV: 1 off, 2 = 2 s, 3 = 5 s, 4 always (0 = not set: 2 s); saved as "T2" */
static int et_tmode(void) { return et_tsel >= 1 && et_tsel <= 4 ? et_tsel - 1 : 1; }
static int et_mtenth(void) { return et_msel >= 1 && et_msel <= 10 ? et_msel : 5; }
static int et_target(void) { return 3425 - (et_mtenth() * 256 + 5) / 10; }   /* raw clip ~ grid 3425 (body H29) */
static u8 state_dirty;
static u16 dirty_at;

static void save_state(void)
{
    char line[96];
    const char *op[4] = { "MED_fopen", STATE_FILE, "w", 0 };
    const char *pu[3] = { "MED_fputs", line, 0 };
    const char *cl[2] = { "MED_fclose", 0 };
    u32 i = 0, k;
    const char *n = cur_lens >= 0 ? lenses[cur_lens].name : "";
    i += num(cur_lens >= 0 ? cur_f : 0, line + i); line[i++] = ' ';
    line[i++] = 'A'; line[i++] = (char)('0' + av_mode); line[i++] = ' ';
    line[i++] = 'Z'; line[i++] = fz_off ? '0' : '1'; line[i++] = ' ';
    line[i++] = 'P'; line[i++] = pk_steady ? '1' : '0'; line[i++] = ' ';
    line[i++] = 'I'; line[i++] = (char)('0' + iso_min); line[i++] = ' ';
    line[i++] = 'L'; i += num(cur_fl % 10000, line + i); line[i++] = ' ';
    for (k = 0; n[k] && i < 54; k++) line[i++] = n[k];
    line[i++] = '\n'; line[i++] = 'E'; line[i++] = (char)('0' + et_on);   /* second line: 0.8.6 ignores it */
    line[i++] = ' '; line[i++] = 'X'; line[i++] = (char)('0' + et_bmax() / 256);
    line[i++] = ' '; line[i++] = 'D'; line[i++] = (char)('0' - et_bmin() / 256);
    line[i++] = ' '; line[i++] = 'M'; i += num((u32)et_mtenth(), line + i);
    line[i++] = ' '; line[i++] = 'T'; line[i++] = (char)('1' + et_tmode());
    line[i++] = 'V'; line[i++] = (char)('0' + vf_set);       /* 0.9 ignores these two */
    line[i++] = 'S'; line[i++] = (char)('1' + et_ign());
    line[i++] = 'C'; line[i++] = (char)('1' + et_prot());
    line[i++] = 'G'; line[i++] = (char)('0' + et_last);
    line[i++] = 'F'; line[i++] = (char)('0' + fc_on);
    line[i++] = 'K'; i += num(cur_grp, line + i);
    line[i++] = 'H'; for (k = 0; k < 10; k++) line[i++] = (char)('0' + wh_map[k]);
    while (i < 94) line[i++] = ' ';   /* "w" doesn't truncate: overwrite what an older, longer line left */
    line[i] = 0;
    if (fw_med_fopen(3, op) != 0) return;
    fw_med_fputs(2, pu);
    fw_med_fclose(1, cl);
    state_dirty = 0;
}
static void mark_dirty(u16 now) { state_dirty = 1; dirty_at = now; }

static void load_state(void)   /* after load_lenses */
{
    char b[0x60 + 0x30];                           /* 0.8.6 reads 0x40: the first line only */
    u32 f = 0, i, fl = 0;
    char *p = b, *nm, *q;
    if (fw_readfile(STATE_FILE, b, sizeof(b)) <= 0) return;
    while (is_digit(*p)) f = f * 10 + (u32)(*p++ - '0');
    while (*p == ' ') p++;
    while (is_digit(*p)) p++;                       /* older files: a zebra value */
    while (*p == ' ') p++;
    if (p[0] == 'A' && p[1] >= '0' && p[1] <= '2' && p[2] == ' ') { av_mode = p[1] != '0'; p += 3; }
    if (p[0] == 'Z' && (p[1] == '0' || p[1] == '1') && p[2] == ' ') { fz_off = p[1] == '0'; p += 3; }
    if (p[0] == 'P' && (p[1] == '0' || p[1] == '1') && p[2] == ' ') { pk_steady = p[1] == '1'; p += 3; }
    if (p[0] == 'I' && p[1] >= '0' && p[1] <= '2' && p[2] == ' ') { iso_min = (u8)(p[1] - '0'); p += 3; }
    if (p[0] == 'E' && (p[1] == '0' || p[1] == '1') && p[2] == ' ') { et_on = p[1] == '1'; p += 3; }
    if (p[0] == 'L' && is_digit(p[1])) { u32 v = 0; p++; while (is_digit(*p)) v = v * 10 + (u32)(*p++ - '0'); if (*p == ' ') p++; fl = v; }
    nm = p;
    while (*p && *p != '\r' && *p != '\n') p++;
    q = p;                                          /* second line: E<on> X<max EV> */
    while (*q == '\r' || *q == '\n') q++;
    if (q[0] == 'E' && (q[1] == '0' || q[1] == '1')) { et_on = q[1] == '1'; q += 2; while (*q == ' ') q++; }
    if (q[0] == 'X' && q[1] >= '1' && q[1] <= '5') { et_xsel = (u8)(q[1] - '0'); q += 2; while (*q == ' ') q++; }
    if (q[0] == 'D' && q[1] >= '1' && q[1] <= '6') { et_dsel = (u8)(q[1] - '0'); q += 2; while (*q == ' ') q++; }
    if (q[0] == 'M' && is_digit(q[1])) { u32 v = (u32)(q[1] - '0'); if (is_digit(q[2])) v = v * 10 + (u32)(q[2] - '0'); if (v >= 1 && v <= 10) et_msel = (u8)v; while (is_digit(q[1])) q++; q++; while (*q == ' ') q++; }
    if (q[0] == 'T' && q[1] >= '1' && q[1] <= '4') { et_tsel = (u8)(q[1] - '0'); q += 2; while (*q == ' ') q++; }
    for (; *q && *q != '\n'; q++) {                /* the rest in any order */
        if (q[0] == 'W' && q[1] == '1') wh_map[0] = 4;          /* up to 0.13: USB mode at the empty position */
        if (q[0] == 'F' && (q[1] == '0' || q[1] == '1')) fc_on = q[1] == '1';
        if (q[0] == 'G' && q[1] >= '0' && q[1] <= '3') et_last = (u8)(q[1] - '0');
        if (q[0] == 'K' && is_digit(q[1])) { u32 v = (u32)(q[1] - '0'); if (is_digit(q[2])) v = v * 10 + (u32)(q[2] - '0'); if (v <= ngrp) cur_grp = (u8)v; }
        if (q[0] == 'H') for (i = 0; i < 10 && q[1] >= '0' && q[1] < '0' + WH_FN; i++) wh_map[i] = (u8)(*++q - '0');
        if (q[0] == 'V' && (q[1] == '0' || q[1] == '1')) vf_set = q[1] == '1';
        if (q[0] == 'S' && q[1] >= '1' && q[1] <= '5') et_isel = (u8)(q[1] - '0');
        if (q[0] == 'C' && q[1] >= '1' && q[1] <= '5') et_psel = (u8)(q[1] - '0');
    }
    *p = 0;
    while (p > nm && p[-1] == ' ') *--p = 0;
    for (i = 0; cur_grp && *nm && i < nlens; i++) if (lenses[i].grp == cur_grp && streq(lenses[i].name, nm)) break;
    if (!cur_grp || i == nlens) i = 0;            /* not (any more) in that group: the first one of this name, and its group */
    for (; *nm && i < nlens; i++)
        if (streq(lenses[i].name, nm)) {
            if (cur_grp) { cur_grp = lenses[i].grp; if (cur_grp) grp_last[cur_grp - 1] = (u8)(i + 1); }
            lens_sel = (int)i + 1;
            cur_f = (f >= lenses[i].fmax && f <= 450) ? (u16)f : lenses[i].fmax;
            cur_fl = lenses[i].zmin && fl >= lenses[i].zmin && fl <= lenses[i].focal ? (u16)fl : lenses[i].focal;
            break;
        }
}

static u16 fstep(u16 f, int d)   /* next/previous stop, never wider than the lens */
{
    u16 mx = cur_lens >= 0 ? lenses[cur_lens].fmax : 10;
    const u16 *t = fstops;
    u32 i, n = NSTOPS;
    if (half_steps()) { t = hstops; n = NHSTOPS; }
    if (d > 0) { for (i = 0; i < n; i++) if (t[i] > f) return t[i]; return f; }
    for (i = n; i-- > 0;) if (t[i] < f) return t[i] < mx ? mx : t[i];
    return mx;
}


/* ---- EXIF FNumber for lenses without contacts ----
 * The Exif IFD writer fills each entry through a virtual SetEntry(this, entry) = 0x40460F80
 * (vtable word 0x40D88F1C). For FNumber (0x829D) it calls 0x40460DC8, which writes 0/10 when the
 * camera doesn't know the aperture. We swap the vtable word for a wrapper that runs the original
 * and then, if the value came out 0 and a profile with type S or M is selected, writes the menu
 * aperture. Data change only (a pointer), no code change. */
#define EXIF_SETENTRY_VT   0x40D88F1Cu
#define fw_exif_setentry   ((int (*)(void *, u8 *))0x40460F80)
#define fw_entry_get       ((u32 (*)(u8 *, int))0x405B2260)
#define fw_entry_set       ((void (*)(u8 *, int, u32))0x405B2130)
#define fw_entry_str  ((void (*)(void *, const char *, u32))0x405B2144)

#define LM_COUNT 33     /* fixed size: 32 characters + NUL, so the name can change between shots */
static u8 shot_manual;  /* 1 = the camera didn't know the aperture for this file */
static const char *lensmodel_name(void);
#define fw_fnumber_fill ((void (*)(void *, u8 *))0x40460DC8)   /* the camera's own FNumber value */

/* the FNumber entry of each writer object (the IFDs are reused), so the LensModel entry can ask
 * the camera's FNumber logic itself, whichever of the two entries is filled first */
static void *fn_self[4];
static u8 *fn_entry[4];
static u8 *fnum_entry_of(void *self)
{
    u32 i;
    for (i = 0; i < 4; i++) if (fn_self[i] == self) return fn_entry[i];
    return 0;
}
static void remember_fnum(void *self, u8 *e)
{
    u32 i;
    for (i = 0; i < 4; i++) if (fn_self[i] == self || !fn_self[i]) { fn_self[i] = self; fn_entry[i] = e; return; }
    fn_self[3] = self; fn_entry[3] = e;
}
/* lens series of the file being written = MakerNote LensType byte 0 (0 M42, 1 K/M, 2 A, >= 3 ROM) */
static int last_series1;          /* lens series + 1, 0 = not known yet */
#define last_series (last_series1 - 1)
/* The MakerNote writer (SetEntry 0x404DB040, vtable word 0x40D911AC) fills LensType (0x3F) with
 * 0x40606C60(.., entry, w = [self+0x64]): byte 0 = get(1) on the store at w + 0x70. We remember
 * that store when the MakerNote writer runs and ask it ourselves. */
#define MN_SETENTRY_VT    0x40D911ACu
#define fw_mn_setentry    ((int (*)(void *, u8 *))0x404DB040)
#define fw_set16          ((void (*)(u8 *, int, u32))0x405B2118)   /* entry: u16 part i = v */
static u8 lw_ser1;           /* series of the mounted lens + 1, read live once a second, 0 = not known yet */
static int af_lens(void) { return lw_ser1 > 3; }        /* an AF lens: the profile is ignored */
static int mn_series1;      /* LensType byte 0 + 1 of the last MakerNote written, 0 = none yet */
static void fz_snap(u8 *entry);
static void fz_vfpoint(u32 v);
static int profile_mismatch(void);
static int mn_setentry_hook(void *self, u8 *entry)
{
    int r = fw_mn_setentry(self, entry);
    if (entry && *(volatile u16 *)(entry + 4) == 0x12 && rq_tv2) {   /* MakerNote ExposureTime, 1e-5 s */
        u32 n, d, m;
        tv_to_exif(rq_tv2, &n, &d, &m);
        fw_entry_set(entry, 0, m);
    }
    if (entry && *(volatile u16 *)(entry + 4) == 0x13) {     /* MakerNote FNumber (u16, F x 10) */
        u8 *d = *(u8 **)(entry + 0x10) ? *(u8 **)(entry + 0x10) : entry + 0xC;
        if (*(u16 *)d == 0 && cur_lens >= 0 && cur_f && !af_lens() && lenses[cur_lens].type != 'A')
            fw_set16(entry, 0, cur_f);
    }
    if (entry && *(volatile u16 *)(entry + 4) == 0x0224) fz_snap(entry);   /* AF info: focuszoom */
    if (entry && *(volatile u16 *)(entry + 4) == 0x000E) fz_vfpoint(fw_entry_get(entry, 0));
    if (entry && *(volatile u16 *)(entry + 4) == 0x3F) {     /* LensType: 2 bytes, part 0 = series */
        mn_series1 = (int)(fw_entry_get(entry, 0) & 0xFF) + 1;
    }
    return r;
}
static int lens_series(void) { return (lw_ser1 ? lw_ser1 : mn_series1) - 1; }   /* (the JPEG's MakerNote is filled after LensModel: would be the last file's) */

static void apply_fnumber(u8 *entry)   /* after the camera filled it: our aperture if it wrote 0 */
{
    shot_manual = fw_entry_get(entry, 0) == 0;
    if (shot_manual && cur_lens >= 0 && cur_f && !af_lens() && lenses[cur_lens].type != 'A') {
        fw_entry_set(entry, 0, cur_f);
        fw_entry_set(entry, 1, 10);
    }
}

static u32 fl_cam;                    /* focal length the camera gave this file, in 1/10 mm */
static int fl_profile(void) { return cur_lens >= 0 && cur_fl && lw_ser1 && lw_ser1 <= 3; }      /* no AF lens */
static int exif_setentry_hook(void *self, u8 *entry)
{
    int r;
    if (entry && *(volatile u16 *)(entry + 4) == 0xA434) {          /* ours */
        char b[LM_COUNT];
        u8 *fe = fnum_entry_of(self);
        if (fe) { fw_fnumber_fill(self, fe); apply_fnumber(fe); }   /* fresh for this file */
        else shot_manual = 0;
        last_series1 = lens_series() + 1;
        const char *n = lensmodel_name();
        u32 i = 0;
        while (i < LM_COUNT - 1 && n[i]) { b[i] = n[i]; i++; }
        while (i < LM_COUNT) b[i++] = 0;
        if (*(volatile u32 *)(entry + 8) == LM_COUNT) fw_entry_str(entry, b, LM_COUNT);
        return 1;
    }
    r = fw_exif_setentry(self, entry);
    if (entry && *(volatile u16 *)(entry + 4) == 0x829D) { remember_fnum(self, entry); apply_fnumber(entry); }
    if (entry && *(volatile u16 *)(entry + 4) == 0x920A) {             /* FocalLength: the profile's (the camera has only its list) */
        u32 n = fw_entry_get(entry, 0), d = fw_entry_get(entry, 1);
        fl_cam = d ? udiv(n * 10, d) : 0;
        if (fl_profile() && d && d <= 1000) fw_entry_set(entry, 0, cur_fl * d); else fl_cam = 0;
    }
    if (entry && *(volatile u16 *)(entry + 4) == 0xA405 && fl_cam && fl_profile()) {     /* the same in 35 mm terms (crop modes) */
        u32 v = fw_entry_get(entry, 0) & 0xFFFF;
        if (v && v < 5000) fw_set16(entry, 0, udiv(v * cur_fl * 10 + fl_cam / 2, fl_cam));
    }
    if (entry && *(volatile u16 *)(entry + 4) == 0x829A && rq_tv2) {   /* ExposureTime after our shift */
        u32 n, d, m;
        tv_to_exif(rq_tv2, &n, &d, &m);
        fw_entry_set(entry, 0, n);
        fw_entry_set(entry, 1, d);
    }
    return r;
}


/* ---- EXIF LensModel (0xA434) ----
 * The Mark I never writes LensModel. The Exif IFD builders add their entries one by one with
 * add(list, entry) = 0x405B7804; right after 0xA40C (the last entry before 0xA434 would go) we redirect that
 * one call (a tail branch) to our add_after_a40c(), which adds the camera's entry and then a new ASCII entry
 * 0xA434 holding the profile name. Builders (one per file type, each adds 0xA434 once):
 *   0x4046C8E4 PentaxRawMetaDataWriter (PEF, tail b), 0x40465404 DNGMetaDataWriter (tail b),
 *   0x404210FC ExifJpegMetaDataWriter (JPEG: a bl, 0xA500 Gamma follows, so the tags stay sorted).
 * TiffImageMetaDataWriter (0x40423850) is not used for the K-1's files and stays as it is. */
#define fw_list_add   ((void (*)(void *, void *))0x405B7804)
#define fw_new        ((void *(*)(u32))0x405B26E8)
#define fw_entry_ctor ((void *(*)(void *, int, int, u32, u32))0x405B2048)


static void add_after_a40c(void *list, void *entry)
{
    void *e;
    fw_list_add(list, entry);
    /* The IFD is built once and reused for later files, so the entry is always added (empty);
     * its text is filled per file in exif_setentry_hook(). */
    e = fw_new(0x18);
    if (!e) return;
    fw_entry_ctor(e, 0xA434, 2, LM_COUNT, 0);
    fw_entry_str(e, "", 1);
    fw_list_add(list, e);
}

/* Which name goes into LensModel for this file ("" = none): the profile's, unless an AF lens is mounted (then only
 * an A profile of a Sigma, Tamron, Tokina or Samyang lens: the camera's codes don't tell those apart). Not compared with
 * the profile's type: a worn mount, an M42 adapter or a taped black K mount can make the camera see another type, even
 * from picture to picture. Lens type = MakerNote LensType byte 0 (0 M42 or no lens, 1 K/M, 2 A, 3 and up AF). */
static const char *lensmodel_name(void)
{
    if (cur_lens < 0) return "";
    if (last_series > 2) {
        static const char *const maker[4] = { "sigma", "tamron", "tokina", "samyang" };
        u32 i, k;
        if (lenses[cur_lens].type == 'A') for (i = 0; i < 4; i++) {
            for (k = 0; maker[i][k] && (lenses[cur_lens].name[k] | 0x20) == maker[i][k]; k++) ;
            if (!maker[i][k]) return lenses[cur_lens].name;
        }
        return "";
    }
    if (last_series >= 0) return lenses[cur_lens].name;
    return shot_manual ? lenses[cur_lens].name : "";
}

#define NA40C 3
static const u32 a40c_site[NA40C] = { 0x4046C8E4, 0x40465404, 0x404210FC };
static const u8 a40c_link[NA40C] = { 0, 0, 1 };   /* JPEG: bl (not a tail call) */

/* PEF/DNG: tail calls "pop {...,lr}; b add" -> "b add_after_a40c"; JPEG: "bl add" -> "bl add_after_a40c" */
static u32 bl_to(u32 site, u32 target) { return 0xEB000000u | (((target - site - 8) >> 2) & 0x00FFFFFFu); }
static u32 b_to(u32 site, u32 target) { return 0xEA000000u | (((target - site - 8) >> 2) & 0x00FFFFFFu); }

/* ---- calls into our code from firmware sites ----
 * bl/b reach +-32 MB. Our heap block lands near 0x4226xxxx, so some sites are in range and some are
 * not, and where exactly depends on the heap (the body differs from the emulator). Every site goes
 * through call_patch(), which uses a veneer when needed: the factory test command MED_utest
 * (0x409A0544, 1064 bytes, only reachable by typing it in the serial shell) is overwritten with
 * "ldr pc,[pc,#-4]; .word target" pairs, one per distinct target. */
#define VENEER_BASE  0x409A0544u
#define NVENEER      40      /* of 133 that fit */
static u8 n_veneer;
static u32 ven_tgt[NVENEER];
static int in_range(u32 site, u32 target)
{
    int d = (int)(target - site - 8);
#ifdef TEST_ALL_VENEERS                    /* emulator test: every call into our code via a veneer */
    if (target >= 0x41000000u && target != VENEER_BASE && (target < VENEER_BASE || target >= VENEER_BASE + 8 * NVENEER)) return 0;
#endif
    return d < 0x2000000 && d >= -0x2000000;
}
static const char *call_patch(u32 site, u32 old, u32 target, int link)
{
    if (!in_range(site, target)) {
        u32 v, i;
        const char *e;
        for (i = 0; i < n_veneer && ven_tgt[i] != target; i++) ;
        v = VENEER_BASE + 8u * i;
        if (i == n_veneer) {
            if (n_veneer >= NVENEER) return "VENEER_FULL";
            if (n_veneer == 0 && *(volatile u32 *)VENEER_BASE != 0xE92D43F3u &&
                *(volatile u32 *)VENEER_BASE != 0xE51FF004u) return "VENEER_UNEXPECTED";
            e = patch_word(v + 4, *(volatile u32 *)(v + 4), target);
            if (!e) e = patch_word(v, *(volatile u32 *)v, 0xE51FF004u);   /* ldr pc, [pc, #-4] */
            if (e) return e;
            ven_tgt[n_veneer++] = target;
        }
        target = v;
        if (!in_range(site, target)) return "VENEER_OUT_OF_RANGE";
    }
    {
        u32 neu = link ? bl_to(site, target) : b_to(site, target);
        if ((old >> 28) != 0xEu) neu = (neu & 0x0FFFFFFFu) | (old & 0xF0000000u);  /* keep a condition (bleq, strdne ...) */
        return patch_word(site, old, neu);
    }
}
static const char *bl_patch(u32 site, u32 orig_target, u32 target)
{
    return call_patch(site, bl_to(site, orig_target), target, 1);
}

static const char *lensmodel_install(void)
{
    u32 i, mine = (u32)&add_after_a40c;
    for (i = 0; i < NA40C; i++) {
        u32 site = a40c_site[i], link = a40c_link[i];
        const char *e = call_patch(site, link ? bl_to(site, 0x405B7804u) : b_to(site, 0x405B7804u), mine, link);
        if (e) return e;
    }
    return 0;
}

/* JPEG: ExifJpegExifEntryDataSetter's SetEntry (0x404208C8, vtable word 0x40D8DC94) handles a few
 * tags itself and calls the base SetEntry 0x40460F80 directly (bl at 0x404208D8), not through the
 * vtable word we wrap; that bl goes to exif_setentry_hook too (FNumber, LensModel text, ExposureTime).
 * A non-zero return (our 0xA434) makes it return "handled", as for the base. */
#define JPEG_SETENTRY_BL 0x404208D8u
static const char *jpeg_setentry_install(void) { return bl_patch(JPEG_SETENTRY_BL, 0x40460F80u, (u32)&exif_setentry_hook); }
static const char *exif_hook_install(void)
{
    u32 cur = *(volatile u32 *)EXIF_SETENTRY_VT, mine = (u32)&exif_setentry_hook;
    const char *e = 0;
    if (cur != mine) e = patch_word(EXIF_SETENTRY_VT, 0x40460F80u, mine);
    if (!e && *(volatile u32 *)MN_SETENTRY_VT != (u32)&mn_setentry_hook)
        e = patch_word(MN_SETENTRY_VT, 0x404DB040u, (u32)&mn_setentry_hook);
    if (!e) e = jpeg_setentry_install();
    return e;
}

/* ---- k1poll: called every ~100 ms by the script loop; holding Lock ~1.5 s opens the menu ----
 * Key bitmap 0x41600020 (active low):
 *   b0: bit0 OK, bit1 left, bit2 right, bit3 up, bit4 down, bit5 INFO;  b1: bit6 Lock;  b5: bit6 MENU,
 *   bit7 = 1 main switch OFF;  b8 front dial, b9 rear dial: low nibble = signed detent count of
 *   the current report (~42 ms; each detent is carried by two reports in a row). */
#define K_OK     (!(KEYS[0] & 0x01))
#define K_LEFT   (!(KEYS[0] & 0x02))
#define K_RIGHT  (!(KEYS[0] & 0x04))
#define K_UP     (!(KEYS[0] & 0x08))
#define K_DOWN   (!(KEYS[0] & 0x10))
#define K_INFO   (!(KEYS[0] & 0x20))
#define K_LOCK   (!(KEYS[1] & 0x40))
#define K_MENU   (!(KEYS[5] & 0x40))
#define K_HALF   (!(KEYS[5] & 0x10))   /* shutter half-press */
#define K_AFB    (!(KEYS[5] & 0x01))   /* AF button (emulator: byte 5 bit 0) */
#define PWR_OFF  (KEYS[5] & 0x80)
#ifdef EMU_HOTKEY_INFO          /* emulator test build: the emulator has no Lock button */
#define K_HOT    K_INFO
#else
#define K_HOT    K_LOCK
#endif

#define fw_tskname   ((const char *(*)(int))0x4065C888)
#define fw_sus_tsk   ((int (*)(int))0x402E9458)
#define fw_rsm_tsk   ((int (*)(int))0x403B0660)

static const char *const pause_names[] = {
    "ReleaseDriveService", "ReleaseCheckService", "SwitchService", "Scheduler", "AppSwitcher",
    "CameraUiService", "GuiApp", "SchdlrGui", "SchedulerUi", "AESwitchDial" };
#define NPAUSE 10
static u8 paused[NPAUSE], paused_n, sel;
static const char *msg;

static int streq(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
static void pause_camera(void)
{
    u32 i; int id;
    paused_n = 0;
    for (i = 0; i < NPAUSE; i++)
        for (id = 1; id <= 0x96; id++) {
            const char *n = fw_tskname(id);
            if (n && streq(n, pause_names[i])) {
                if (fw_sus_tsk(id) == 0) paused[paused_n++] = (u8)id;
                break;
            }
        }
}
static void resume_camera(void) { while (paused_n) fw_rsm_tsk(paused[--paused_n]); }
static void clear_lines(void)
{
    const char *av[4] = { "script_osdclr", "0", "9", 0 };
    fw_osdclr(3, av);
}

#define NITEMS 5      /* LENS, FOCAL LENGTH, AV EXPOSURE, FOCUS ZOOM, CLOSE */
#define W 22          /* menu line width: every line is padded, so the black boxes behind the
                         text form one panel and shorter text overwrites longer */
static void sayp(const char *line, const char *text, int hi)
{
    char b[W + 1];
    u32 i = 0, k = 0;
    b[i++] = ' ';
    while (i < W - 1 && text[k]) b[i++] = text[k++];
    while (i < W) b[i++] = ' ';
    b[W] = 0;
    say(line, b, hi ? "1" : 0);
}
static void draw(void)
{
    const struct lens *l = cur_lens >= 0 ? &lenses[cur_lens] : 0;
    sayp("0", "", 0);
    sayp("1", "K-1 MOD " K1MOD_VERSION, 0);
    sayp("2", "", 0);
    sayp("3", l ? l->name : "NO LENS PROFILE", sel == 0);
    {
        char t[24] = "FOCAL LENGTH ";
        u32 i = 13;
        if (l && l->zmin) i = 6;               /* "FOCAL  135mm <>" fits the line */
        if (l && cur_fl) { i += num(cur_fl % 10000, t + i); t[i++] = 'm'; t[i++] = 'm'; if (l->zmin) { t[i++] = ' '; t[i++] = '<'; t[i++] = '>'; } }
        else { t[i++] = '-'; t[i++] = '-'; }
        t[i] = 0;
        sayp("4", t, sel == 1);
    }
    sayp("5", av_mode ? "AV EXPOSURE  ON" : "AV EXPOSURE  OFF", sel == 2);
    sayp("6", fz_off ? "FOCUS ZOOM   OFF" : "FOCUS ZOOM   ON", sel == 3);
    sayp("7", "CLOSE", sel == 4);
    sayp("8", msg ? msg : !profile_mismatch() ? "" :
              lenses[cur_lens].type == 'S' ? "LAST PIC: M42 LENS" : "LAST PIC: K/M LENS", msg || profile_mismatch());
}

static u16 polls;
static int log2q8(u32 x);
static const u32 pow2_8th[8];
/* ---- Shake Reduction focal length ("Input Focal Length") from the profile ----
 * Setting 0x7E = index into the camera's 38-entry list. The camera menu writes it at 0x408D91BC with
 * 0x4063C0A0(settings, 0x7E, index, slot), slot = item 0x5E of the store [helper+0x1C] (as
 * 0x408D6718 reads it), on the menu's own settings object. The value reads back unchanged for a
 * while (applied later), and the camera menu line only shows it later, but EXIF FocalLength uses it
 * (body, 2026-12-18). Shake Reduction gets it another way: see sr_poll(). */
static const u16 sr_fl[38] = { 8, 10, 12, 15, 18, 20, 24, 28, 30, 35, 40, 45, 50, 55, 65, 70, 75, 85, 100,
                               120, 135, 150, 180, 200, 250, 300, 350, 400, 450, 500, 550, 600, 700, 800,
                               1000, 1200, 1600, 2000 };
#define HELPER       ((u8 *)0x4124FBACu)
#define fw_set_get   ((u32 (*)(void *, u32, u32))0x4063DA90)
#define fw_set_put   ((void (*)(void *, u32, u32, u32))0x4063C0A0)
static u32 sr_slot(void)
{
    u8 buf[0x30];
    u32 v;
    ((void (*)(void *))0x4063215C)(buf);
    ((void (*)(void *, void *, u32))0x406322A8)(*(void **)(HELPER + 0x1C), buf, 0);
    v = ((u32 (*)(void *, u32))0x406324C0)(buf, 0x5E) & 0xFF;
    ((void (*)(void *))0x406324AC)(buf);
    return v < 7 ? v : 0xFF;
}
static u32 sr_index(u32 f)              /* nearest entry; ties go to the shorter */
{
    u32 i, best = 0;
    for (i = 1; i < 38; i++)
        if ((sr_fl[i] > f ? sr_fl[i] - f : f - sr_fl[i]) < (sr_fl[best] > f ? sr_fl[best] - f : f - sr_fl[best]))
            best = i;
    return best;
}
#define MS_NOW (*(volatile u32 *)0x41211C58u)
static u8 sr_want, sr_try; static u32 sr_t;     /* index + 1 to be sent, tries, time of the last change */
static void set_sr_focal(void)
{
    /* the settings object EXIF reads from (static object 0x4126F8C4: +4); the GUI has its own, see sr_menu() */
    void *st = *(void **)0x4126F8C8u;
    u32 slot, idx;
    if ((u32)st < 0x41200000u || (u32)st >= 0x48000000u || ((u32)st & 3)) return;
    if (cur_lens < 0 || !cur_fl || !st) return;
    idx = sr_index(cur_fl);
    slot = sr_slot();
    if (!af_lens() && (fw_set_get(st, 0x7E, slot) & 0xFF) != idx) fw_set_put(st, 0x7E, idx, slot);
    if (sr_want != idx + 1) { sr_want = (u8)(idx + 1); sr_try = 0; }
    sr_t = MS_NOW;
}
/* The processor that runs Shake Reduction gets the settings as one block (0xA7 bytes at [[helper+0x18]+0x88], byte 0x71 = this
 * focal length in the code lenses use, table 0x40CC4104). Writing the setting doesn't send it: the camera builds and sends the block
 * (0x405DE59C) at switch-on, when its menu closes, when the mode dial moves ... So have it done once the profile has settled. */
/* The camera menu's line "Input Focal Length" shows the first of its 9 recent values (0x408A4438), not the setting. Its own
 * routine writes both: 0x4063C128(the GUI's settings object, index). */
#define fw_fl_recent  ((u32 (*)(u32, u32))0x4063C098)
#define fw_fl_choose  ((void (*)(u32, u32))0x4063C128)
static u32 sr_gui(void) { u32 s = *(volatile u32 *)(HELPER + 0xC); return s >= 0x41200000u && s < 0x48000000u && !(s & 3) ? s : 0; }
static int af_lens(void);
static int sr_sent(void)                /* index of the focal length last sent, -1: not known */
{
    u32 c = *(volatile u32 *)(HELPER + 0x18), b, i;
    if (c < 0x41200000u || c >= 0x48000000u || (c & 3)) return -1;
    b = *(volatile u32 *)(c + 0x88);
    if (b < 0x41200000u || b >= 0xC0000000u) return -1;
    for (i = 0; i < 38; i++) if (((const u8 *)0x40CC4104u)[i] == *(volatile u8 *)(b + 0x71)) return (int)i;
    return -1;
}
/* zoom profiles: 3 steps for a zoom ratio <= 2, 4 for <= 3, 5 for <= 6, 6 above; log-spaced from end
 * to end, snapped to the camera's list, duplicates dropped (as on the K-3) */
static u32 zoom_steps(const struct lens *l, u16 *out)
{
    u32 a = l->zmin, b = l->focal, n, k, m = 0;
    int la, lb;
    if (!a || a >= b) { out[0] = b; return 1; }
    n = b <= 2 * a ? 3 : b <= 3 * a ? 4 : b <= 6 * a ? 5 : 6;
    la = log2q8(a); lb = log2q8(b);
    for (k = 0; k < n; k++) {
        /* geometric step a * (b/a)^(k/(n-1)), in log2 Q8, then snapped to the camera's list */
        int L = la + udiv((u32)(lb - la) * k * 2 + (n - 1), 2 * (n - 1)), e = (L + 16) >> 5;   /* eighths */
        u32 x = ((pow2_8th[e & 7] << (e >> 3)) + 0x8000u) >> 16;
        u16 v = k == 0 ? (u16)a : k == n - 1 ? (u16)b : sr_fl[sr_index(x)];
        if (!m || out[m - 1] != v) out[m++] = v;
    }
    return m;
}

static void cal_toggle(void);
static u8 ac_auto, ac_se, ac_used; static s16 ac_val;     /* the last calibration was automatic; its error, rounds used, value (1/10 step) */
static u32 ac_text(char *t);
static u8 ac_st, ac_hand;            /* automatic calibration: step, 0 = not running; ac_hand: the way by hand is chosen */
static void cal_target(void);
static void cal_choose(void);
static void ac_start(void);
static void cal_wr_press(void);
static u8 gfx_ok;
static u16 cal_mm, cal_ser, cal_id;  /* lens and focal length of the last calibration */
static void ll_open(void);
static void zl_open(void);
static void oth_step(int d);

/* Lowest ISO: the camera's ISO table index 1 = 50, 2 = 64, 3 = 70, 4 = 80, 5 = 100. Two "mov r0,#5" give the floor:
 * 0x40623B68 (menus, control panel) and 0x40623B60 (the range the ISO dial uses, recomputed constantly). */
static const u8 iso_idx[3] = { 5, 4, 1 };
static const char *iso_apply(void)
{
    u32 n = iso_idx[iso_min];
    const char *e;
    if (!iso_cur) iso_cur = 5;
    if (n == iso_cur) return 0;
    e = patch_word(0x40623B68, 0xE3A00000u | iso_cur, 0xE3A00000u | n);
    if (!e) e = patch_word(0x40623B60, 0xE3A00000u | iso_cur, 0xE3A00000u | n);
    if (!e) iso_cur = (u8)n;
    return e;
}

enum { IT_LENS, IT_FOCAL, IT_AV, IT_FZ, IT_PK, IT_CAL, IT_RES, IT_SET, IT_VER, IT_LP, IT_PATCH, IT_LL, IT_ISO, IT_ETTR, IT_ETD, IT_ETN, IT_ETX, IT_ETS, IT_ETDN, IT_ETMG, IT_SAVE, IT_REST, IT_UNDO, IT_AFSV, IT_AFRS, IT_AFUN, IT_BACK, IT_ETTX, IT_ZOOM, IT_OTH, IT_USB, IT_WH, IT_ETIG, IT_VFL, IT_ETPR, IT_WPOS, IT_WFUN, IT_GRP, IT_FOC, IT_FACE, IT_FNXT, IT_ABOUT, IT_SRF, IT_CNT, IT_NONE };
static void cfg_press(u32 w);
static u8 es_on;      /* menu: a page is open: 1 ETTR limits, 2 backup, 3 setting dial, 4 stored AF values, 5 about */
static u8 tab, row, es_row;
static void page(u32 n, int d) { if (d > 0) { es_on = (u8)n; es_row = row; row = 0; } }
static void et_reset(void);
#ifdef VFLOG
static u8 vf_n;
static void vf_press(void);
#endif
static void lens_set(int n)            /* choose a lens, -1 = none */
{
    if (n < 0) sr_want = 0;              /* no profile: the camera's own Input Focal Length counts */
    lens_sel = n + 1;
    cur_f = n >= 0 ? lenses[n].fmax : 0;
    cur_fl = n >= 0 ? (lenses[n].zmin ? lenses[n].zmin : lenses[n].focal) : 0;
    if (cur_grp && n >= 0) grp_last[cur_grp - 1] = (u8)(n + 1);
    if (hooks_on) set_sr_focal();
}
static u8 wh_pos;     /* menu: the position being set */
static void wh_here(void);
static void change(int d)
{
#ifdef VFLOG
    if (sel == IT_VFL) { if (d > 0) vf_press(); return; }
#endif
    if (sel == 13) { u32 x = (et_on | vf_set << 1) + (d > 0 ? 1u : 3u); et_on = x & 1; vf_set = (x >> 1) & 1; if (x & 3) et_last = x & 3; et_reset(); mark_dirty(polls); return; }   /* IT_ETTR */
    if (sel == IT_ETPR) { et_psel = (u8)((u32)(et_prot() + (d > 0 ? 1 : 4)) % 5 + 1); et_cap = (s16)et_bmax(); et_ceil = 0; mark_dirty(polls); return; }
    if (sel == IT_ETIG) { et_isel = (u8)((u32)(et_ign() + (d > 0 ? 1 : 4)) % 5 + 1); mark_dirty(polls); return; }
    if (sel == IT_ETX) { int x = et_bmax() / 256 + (d > 0 ? 1 : -1); et_xsel = (u8)(x < 1 ? 5 : x > 5 ? 1 : x); mark_dirty(polls); return; }
    if (sel == IT_ETDN) { int x = -et_bmin() / 256 + (d > 0 ? -1 : 1); et_dsel = (u8)(x < 1 ? 6 : x > 6 ? 1 : x);   /* left: more negative */ mark_dirty(polls); return; }
    if (sel == IT_ZOOM) { if (d > 0) zl_open(); return; }
    if (sel == IT_OTH) { oth_step(d); return; }
    if (sel == IT_ETTX) { int x = et_tmode() + (d > 0 ? 1 : 3); et_tsel = (u8)(x % 4 + 1); mark_dirty(polls); return; }
    if (sel == IT_ETMG) { int x = et_mtenth() + (d > 0 ? 1 : -1); et_msel = (u8)(x < 1 ? 10 : x > 10 ? 1 : x); mark_dirty(polls); return; }
    if (sel == IT_ETS) { page(1, d); return; }
    if (sel == IT_USB) { usb_set(usb_get() != 1); return; }
    if (sel == IT_GRP) {                 /* the lens stays if it is in the new group, else the one last used there or its first */
        int n;
        if (!ngrp) return;
        cur_grp = (u8)(d > 0 ? cur_grp < ngrp ? cur_grp + 1 : 0 : cur_grp ? cur_grp - 1 : ngrp);
        mark_dirty(polls);
        if (cur_lens < 0 || !cur_grp || lenses[cur_lens].grp == cur_grp) return;
        n = (int)grp_last[cur_grp - 1] - 1;
        if (n < 0) for (n = 0; n < (int)nlens && lenses[n].grp != cur_grp; n++) ;
        lens_set(n < (int)nlens ? n : -1);
        return;
    }
    if (sel == IT_FOC) { page(4, d); return; }
    if (sel == IT_ABOUT) { page(5, d); return; }
    if (sel == IT_FACE) { fc_on = !fc_on; mark_dirty(polls); return; }
    if (sel == IT_WH) { page(3, d); if (d > 0) wh_here(); return; }
    if (sel == IT_WPOS) { wh_pos = (u8)((wh_pos + (d > 0 ? 1 : 9)) % 10); return; }
    if (sel == IT_WFUN) { wh_map[wh_pos] = (u8)((wh_map[wh_pos] + (d > 0 ? 1 : WH_FN - 1)) % WH_FN); mark_dirty(polls); return; }
    if (sel == IT_BACK) { page(2, d); return; }
    if (sel >= IT_SAVE && sel <= IT_AFUN) { if (d > 0) cfg_press(sel - IT_SAVE + 1); return; }
    if (sel == 12) { iso_min = (u8)((iso_min + 3 + (d > 0 ? 2 : 1)) % 3);   /* left: lower (100 > 80 > 50), right: higher */ mark_dirty(polls); if (hooks_on) { const char *e = iso_apply(); if (e) msg = e; } return; }
    if (sel >= 5) { if (sel == 5) cal_choose(); else if (sel == 7) cal_target(); else if (sel == 11 && d > 0) ll_open();   /* IT_LL */ return; }   /* 8..10: config rows, read only */
    mark_dirty(polls);
    if (sel == 0) {
        int n = cur_lens;
        do { n += d; if (n < -1) n = (int)nlens - 1; if (n >= (int)nlens) n = -1; } while (n >= 0 && !lens_shown(n));
        lens_set(n);
    } else if (sel == 1) {
        u16 st[8];
        u32 m, i;
        if (cur_lens < 0) return;
        m = zoom_steps(&lenses[cur_lens], st);
        for (i = 0; i < m && st[i] != cur_fl; i++) ;
        if (i == m) i = 0;
        else if (d > 0) i = i + 1 < m ? i + 1 : 0;
        else i = i ? i - 1 : m - 1;
        cur_fl = st[i];
        if (hooks_on) set_sr_focal();
    } else if (sel == 2) {
        av_mode = !av_mode;
    } else if (sel == 3) {
        fz_off = !fz_off;
    } else if (sel == 4) {
        pk_steady = !pk_steady;
    }
}

/* dial detents from one dial byte: new nonzero value = 1 detent, then 1 more per 80 ms it stays */
static int dial(u8 raw, u8 *prev, u8 *run)
{
    int v = raw & 0x0F, n = 0;
    if (v & 8) v -= 16;
    if (v && (raw & 0x0F) != *prev) { n = v > 0 ? 1 : -1; *run = 0; }
    else if (v) { if (++*run >= 8) { n = v > 0 ? 1 : -1; *run = 0; } }
    *prev = raw & 0x0F;
    return n;
}


/* ---- graphical menu ----
 * The rear screen's OSD is a 720x480 RGBA layer (LCD OSD1, registers at 0x200C7000: +0x440 = buffer
 * address). Like the KP launcher, we show our own buffer there while the menu is open and put the
 * camera's back afterwards. Text comes from K1\FONT.BIN (two bitmap fonts made by tools/mkfont.py);
 * without it the old text menu is used. Pixels: u32 0xAABBGGRR. */
#define OSD1_SA      (*(volatile u32 *)0x200C7440u)
#define SCR_W 720
#define SCR_H 480
#define fw_pool_alloc ((u32 (*)(u32, u32, u32, u32))0x4065A1A4)
struct font { u16 cw, ch, asc, first, count, rb; const u8 *g; };
static struct font fnt[2];
static u32 *fb, fb_old;
#define C_BG     0xFF1E1812u   /* dark slate */
#define C_PANEL  0xFF2A221Au
#define C_ACC    0xFF2080FFu   /* orange */
#define C_TEXT   0xFFEBEBEBu
#define C_WARN   0xFF3838FFu   /* red */
#define C_DIM    0xFF8C8C8Cu
#define C_DARK   0xFF100C08u
static void gfx_load(void)
{
    u8 *b;
    u32 i;
    if (gfx_ok) return;
    b = (u8 *)((fw_pool_alloc(*(u32 *)0x412011C4u, 0x6040, 0, 0) + 7) & ~7u);
    if ((u32)b < 0x40000000u || fw_readfile("C:\\K1\\FONT.BIN", b, 0x6030) < 64) return;
    if (b[0] != 'K' || b[1] != '1' || b[2] != 'F' || b[3] != 'N' || b[4] < 2) return;
    for (i = 0; i < 2; i++) {
        const u8 *h = b + 8 + 16 * i;
        fnt[i].cw = (u16)(h[0] | h[1] << 8);  fnt[i].ch = (u16)(h[2] | h[3] << 8);
        fnt[i].asc = (u16)(h[4] | h[5] << 8); fnt[i].first = (u16)(h[6] | h[7] << 8);
        fnt[i].count = (u16)(h[8] | h[9] << 8); fnt[i].rb = (u16)(h[10] | h[11] << 8);
        fnt[i].g = b + (h[12] | h[13] << 8 | h[14] << 16 | (u32)h[15] << 24);
    }
    fb = (u32 *)((fw_pool_alloc(*(u32 *)0x412011C4u, SCR_W * SCR_H * 4 + 64, 0, 0) + 31) & ~31u);
    if ((u32)fb < 0x40000000u) { fb = 0; return; }
    gfx_ok = 1;
}
static void rect(int x, int y, int w, int h, u32 c)
{
    int i, j;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > SCR_W) w = SCR_W - x;
    if (y + h > SCR_H) h = SCR_H - y;
    for (j = y; j < y + h; j++) { u32 *r = fb + j * SCR_W + x; for (i = 0; i < w; i++) r[i] = c; }
}
static void frame(int x, int y, int w, int h, u32 c)
{
    rect(x, y, w, 1, c); rect(x, y + h - 1, w, 1, c); rect(x, y, 1, h, c); rect(x + w - 1, y, 1, h, c);
}
static u32 blend(u32 bg, u32 fg, u32 a)       /* a = 0..3 */
{
    u32 w = a * 85, r = 0, sh;
    for (sh = 0; sh < 24; sh += 8)
        r |= (((((bg >> sh) & 0xFF) * (255 - w) + ((fg >> sh) & 0xFF) * w + 128) * 257 >> 16) & 0xFF) << sh;
    return r | 0xFF000000u;
}
/* draws text at x,y (top), returns the x after it; max_x clips */
static int text(int f, int x, int y, const char *s, u32 c, int max_x)
{
    const struct font *F = &fnt[f];
    for (; *s; s++, x += F->cw) {
        u32 ch = (u8)*s, gy, gx;
        const u8 *g;
        if (x + F->cw > max_x) break;
        if (ch < F->first || ch >= (u32)F->first + F->count) ch = '?';
        g = F->g + (ch - F->first) * F->ch * F->rb;
        for (gy = 0; gy < F->ch; gy++) {
            u32 *row = fb + (y + gy) * SCR_W + x;
            for (gx = 0; gx < F->cw; gx++) {
                u32 a = (g[gy * F->rb + (gx >> 2)] >> (6 - 2 * (gx & 3))) & 3;
                if (a) row[gx] = a == 3 ? (c | 0xFF000000u) : blend(row[gx], c, a);
            }
        }
    }
    return x;
}
static int tlen(const char *s) { int n = 0; while (s[n]) n++; return n; }
/* wraps help text over up to 'lines' lines of width w (font 1) */
static void text_wrap(int x, int y, int w, const char *s, u32 c, int lines)
{
    int per = (int)udiv((u32)w, fnt[1].cw), n;
    char line[80];
    while (*s && lines-- > 0) {
        int len = tlen(s), cut = len <= per ? len : per, i;
        if (len > per) { i = per; while (i > 0 && s[i] != 0x20) i--; if (i > 0) cut = i; }
        for (n = 0; n < cut && n < 79; n++) line[n] = s[n];
        line[n] = 0;
        text(1, x, y, line, c, x + w);
        s += cut;
        while (*s == ' ') s++;
        y += fnt[1].ch + 2;
    }
}
static volatile u8 gfx_shown;   /* our buffer is on OSD1 (sa_wrap holds the camera's flips back) */
static void gfx_show(void)
{
    fw_dclean((u32)fb, SCR_W * SCR_H * 4);
    if (OSD1_SA != (u32)fb) { fb_old = OSD1_SA; OSD1_SA = (u32)fb; }
    gfx_shown = 1;
}
static void gfx_hide(void) { gfx_shown = 0; if (fb_old && OSD1_SA == (u32)fb) OSD1_SA = fb_old; fb_old = 0; }

/* ---- the camera's screen stays hidden under the menu ----
 * The status screen redraws (e.g. a blinking exposure warning) by flipping OSD1 to its other buffer with
 * the SA0 store 0x405525B4(plane, address, index), reached only by the tail branches at 0x405CB730 and
 * 0x405CF45C. Those go through sa_wrap: while the menu is shown, an OSD1 plane-0 flip keeps our buffer
 * on screen and only remembers the camera's address, which gfx_hide() puts back when the menu closes. */
#define fw_sa_set ((void (*)(u8 *, u32, u32))0x405525B4)
/* ---- small text box over the camera's own screen, without flicker ----
 * The camera draws the next screen into another buffer and flips to it, so text written once (script_osd)
 * comes and goes. The box is put into every buffer just before it is shown (sa_wrap) and into the one on
 * screen at every poll. What was under it is kept per buffer and put back when the box goes. A pixel still
 * equal to what we drew is ours; anything else was redrawn by the camera and is the new background.
 * Only the buffer on screen or about to be shown is touched: an older one may have been given back. */
#define GUI_MODE       (*(volatile u16 *)0x41225B6Cu)   /* mode manager 0x412221F0 + 0x397C */
#define OV_X 24                      /* the usual place */
#define OV_Y 56
#define OV_AT(x, y) ((u32)(y) * SCR_W + (x))         /* x: a multiple of 8 (cache lines) */
#define OV_W 256                     /* multiple of 8: whole cache lines */
#define OV_H 32
#define OV_N 3
#define OV_KEEP 2u                   /* box pixel: leave the camera's (alpha 0, never drawn) */
struct ov { u32 buf, at, last[OV_W * OV_H], under[OV_W * OV_H]; };
static struct ov *ov;                /* OV_N of them */
static struct ov *ov_prev;           /* the one synced last = the screen before this one */
static u32 *ov_img;                  /* the box as it should look */
static u8 ov_on, ov_next;
static u32 ov_at;                    /* place of the box: OV_AT(x, y) */
static u8 ov_gui;                    /* only on screens of this GUI mode (0: any) */
static volatile u8 ov_busy;
static u8 ov_red;                    /* the text is a warning */
#define fw_ov_inv ((void (*)(u32, u32))0x4091CCD0)      /* svc 13: clean+invalidate */
static void ov_sync(u32 buf)
{
    struct ov *o = 0, *pr = ov_prev;
    u32 i, x, y, k, on = ov_on && (!ov_gui || GUI_MODE == ov_gui);
    if (!ov || ov_busy || buf < 0x40000000u || (buf & 7) || buf == (u32)fb) return;
    ov_busy = 1;
    for (i = 0; i < OV_N; i++) if (ov[i].buf == buf) o = &ov[i];
    if (!o && !on) { ov_busy = 0; return; }
    if (o && o->at != ov_at) {         /* the box was elsewhere in this buffer: put back what is still ours */
        for (y = k = 0; y < OV_H; y++) {
            u32 *p = (u32 *)buf + o->at + y * SCR_W;
            fw_ov_inv((u32)p, OV_W * 4);
            for (x = 0; x < OV_W; x++, k++) if (p[x] == o->last[k]) p[x] = o->under[k];
            fw_dclean((u32)p, OV_W * 4);
        }
        o->buf = 0; if (pr == o) pr = 0;
        o = 0;
        if (!on) { ov_busy = 0; return; }
    }
    if (pr && pr->at != ov_at) pr = 0;
    if (!o) {
        for (i = 0; i < OV_N; i++) if (!ov[i].buf) o = &ov[i];   /* a free one, else the oldest */
        if (!o) { o = &ov[ov_next]; ov_next = (u8)(ov_next + 1 < OV_N ? ov_next + 1 : 0); }
        if (pr == o) pr = 0;
        o->buf = 0; o->at = ov_at;
        for (k = 0; k < OV_W * OV_H; k++) o->last[k] = o->under[k] = 1;       /* nothing of ours yet (alpha 0, never drawn) */
    }
    if (pr == o) pr = 0;
    for (y = k = 0; y < OV_H; y++) {
        u32 *p = (u32 *)buf + ov_at + y * SCR_W;
        fw_ov_inv((u32)p, OV_W * 4);
        for (x = 0; x < OV_W; x++, k++) {
            u32 c = p[x];
            if (pr && c == pr->last[k]) o->under[k] = pr->under[k];   /* our box, copied from the last screen (or the same) */
            else if (c != o->last[k]) o->under[k] = c;          /* the camera's: new background */
            p[x] = o->last[k] = on && ov_img[k] != OV_KEEP ? ov_img[k] : o->under[k];
        }
        fw_dclean((u32)p, OV_W * 4);
    }
    o->buf = on ? buf : 0;
    ov_prev = o;
    ov_busy = 0;
}
static int ov_alloc(void)
{
    static u8 tried;
    if (ov) return 1;
    if (tried) return 0;               /* no FONT.BIN: don't read the card at every poll */
    tried = 1;
    gfx_load();
    if (!gfx_ok) return 0;
    ov_img = (u32 *)fw_pool_alloc(*(u32 *)0x412011C4u, OV_W * OV_H * 4 + OV_N * sizeof(struct ov) + 32, 0, 0);
    if ((u32)ov_img < 0x40000000u) return 0;
    { struct ov *o = (struct ov *)(ov_img + OV_W * OV_H); u32 i; for (i = 0; i < OV_N; i++) o[i].buf = 0; ov = o; }
    return 1;
}
/* the box: text in font f; bar >= 0: a progress bar (0..100) after it. t = 0: box away.
 * Drawn in our menu buffer (not on screen now), then copied. 0 = not now, try again at the next poll */
static int ov_box(const char *t, u32 f, int bar)
{
    u32 x, y;
    int w;
    if (!ov || gfx_shown || ov_busy) return 0;
    if (t) {
        w = tlen(t) * fnt[f].cw + 11;
        if (bar >= 0) w = OV_W;
        if (w > OV_W) w = OV_W;
        rect(0, 0, OV_W, OV_H, OV_KEEP);
        rect(0, 0, w, OV_H, C_BG); frame(0, 0, w, OV_H, C_DIM);
        x = (u32)text((int)f, 6, (OV_H - fnt[f].ch) / 2, t, ov_red ? C_WARN : C_ACC, OV_W);
        if (bar >= 0) {
            int bx = (int)x + 8, bw = OV_W - 8 - bx;
            frame(bx, 10, bw, 12, C_DIM);
            rect(bx + 2, 12, (int)udiv((u32)((bw - 4) * bar), 100), 8, C_ACC);
        }
        ov_busy = 1;
        for (y = 0; y < OV_H; y++) for (x = 0; x < OV_W; x++) ov_img[y * OV_W + x] = fb[y * SCR_W + x];
        ov_busy = 0;
    }
    ov_on = t != 0;
    ov_sync(OSD1_SA);
    return 1;
}
static void ov_home(void) { ov_at = OV_AT(OV_X, OV_Y); ov_gui = 0; }
/* messages in the box, for n polls (~0.1 s); they go before the ETTR text */
static u8 ov_msg;                    /* a message is (to be) shown */
static u16 ov_until;
static void ov_say(const char *t, u16 now, u32 n)
{
    u8 red = ov_red;
    ov_red = 0;
    ov_home();
    if (!ov_alloc() || !ov_box(t, 1, -1)) { ov_red = red; return; }
    ov_msg = 1; ov_until = (u16)(now + n);
}
static int ov_warn(const char *t, u16 now)        /* in red, until ov_warn_off() or another message */
{
    ov_red = 1;
    ov_home();
    if (!ov_alloc() || !ov_box(t, 1, -1)) { ov_red = 0; return 0; }
    ov_msg = 1; ov_until = (u16)(now + 30000);
    return 1;
}
static void ov_warn_off(u16 now) { if (ov_msg && ov_red) ov_until = now; }
static void ov_tick(u16 now)
{
    if (!ov_msg) return;
    if ((s16)(now - ov_until) < 0) ov_sync(OSD1_SA);
    else if (ov_box(0, 0, -1)) ov_msg = 0;
}
static void sa_wrap(u8 *plane, u32 addr, u32 idx)
{
    if (idx == 0 && fb && (plane[4] << 14) + (plane[5] << 12) == 0x5000) {   /* 0x200C7000 = OSD1 */
        if (gfx_shown) {
            fb_old = addr & ~7u;
            sa_held++;
            addr = (u32)fb;
        } else ov_sync(addr);
    }
    fw_sa_set(plane, addr, idx);
}


/* ---- AF fine adjustment: measure and suggest (reads memory only, writes nothing) ----
 * The AF processor's defocus for the selected point is an s16 at (*0x401803B0) + 0xB4 (A's memory):
 * negative near focus, ~2 units per Fine Adjustment step (body: Apply All/One 0, +5, -5 at a fixed lens position). With the lens focused by Live View contrast AF
 * and then locked in MF, the viewfinder reading shows how far phase detect is from it. */
#define fw_dcleaninv ((void (*)(u32, u32))0x4091CCD0)   /* svc 13: clean+invalidate L1 D range */
#define fw_getset    ((u32 (*)(u32, u32, u32))0x4063DA90)
static u32 rd_a(u32 a)
{
    u32 st = irq_off(), v;
    fw_dcleaninv(a, 4);
    v = *(volatile u32 *)a;
    irq_restore(st);
    return v;
}
static int a_defocus(int *d)
{
    u32 p = rd_a(0x401803B0u);
    if (!((p >= 0xBFC00000u) || (p >= 0x40100000u && p < 0x40200000u))) return 0;
    *d = (s16)rd_a(p + 0xB4);
    return 1;
}
#define CAL_ROUNDS 3
#define CAL_SETTLE 30            /* ~300 ms of each press is ignored */
static u8 cal_run, cal_hold, cal_np, cal_nr, cal_ns, cal_lv, cal_dirty, cal_have, cal_mode;
static u16 cal_done;             /* steps left to show "done" */
static s16 cal_buf[64], cal_pm[8], cal_rv[CAL_ROUNDS], cal_last;
static s8 cal_sug, cal_spread, cal_now_;
#define CAL_MAX 30              /* the camera menu edits -10..+10; stored and used up to s8 (see details.md) */
static u8 cal_lim;               /* suggestion clamped to -CAL_MAX..+CAL_MAX */
static s16 cal_d;
static u8 cal_rn;                /* rounds behind the result */
static u8 goto_res;              /* one-shot: open the menu on the af adjust result row */
static u8 afw_zoom;              /* write row: 1 = as a zoom point at the calibration's focal length, 0 = for the whole lens */
static u8 afw_st;                /* write row: 0 idle, 1 asked to confirm, 2 written, 3 refused */
static u32 afw_t;                /* time of the first press */
static const char *afw_err;

static int median(s16 *a, u32 n)
{
    u32 i, j;
    for (i = 1; i < n; i++) { s16 v = a[i]; for (j = i; j && a[j - 1] > v; j--) a[j] = a[j - 1]; a[j] = v; }
    return a[n / 2];
}
static int cal_applied(void)     /* correction the AF processor uses now */
{
    return *(volatile u8 *)0x41602080u ? (s8)*(volatile u8 *)0x41602081u : 0;
}
static void cal_refresh(void)    /* 0 Off, 1 Apply All, 2 Apply One */
{
    u32 s1 = *(volatile u32 *)0x4126F8C8u;
    if (s1) cal_mode = (u8)(fw_getset(s1, 0x18B, 0xFF) & 3);
}
static int snum(int v, char *o)  /* signed decimal, returns length */
{
    u32 i = 0;
    o[i++] = v < 0 ? '-' : '+';
    i += num((u32)(v < 0 ? -v : v), o + i);
    return (int)i;
}
static void cal_osd(const char *t, const char *col)
{
    say("3", t, col);
}
static void cal_status(void)
{
    char b[40];
    u32 i = 0;
    const char *s = " AF CAL R";
    while (*s) b[i++] = *s++;
    i += num(cal_nr + 1, b + i); b[i++] = '/'; i += num(CAL_ROUNDS, b + i);
    b[i++] = ' '; b[i++] = 'P'; i += num(cal_np, b + i);
    if (cal_np) { b[i++] = ' '; b[i++] = 'd'; i += (u32)snum(cal_last, b + i); }
    b[i++] = ' '; b[i] = 0;
    cal_osd(b, 0);
}
static void cal_clear(void)
{
    const char *av[4] = { "script_osdclr", "3", "3", 0 };
    fw_osdclr(3, av);
}
/* Sound as in the shell's AUD_beep (0x4099C554): obj = 0x4049E91C(0x4049E758()), play 0x404EA2C4(obj, 1 = "af").
 * (AUD_stbeep only stops a sound.) Plays only when the sound object is idle. */
#define fw_aud_get   ((u32 (*)(void))0x4049E758)
#define fw_aud_obj   ((u32 (*)(u32))0x4049E91C)
#define fw_aud_play  ((u32 (*)(u32, u32))0x404EA2C4)
static void cal_beep(u32 n)          /* the rear screen is usually dark in the viewfinder: beeps instead */
{
    u32 o = fw_aud_obj(fw_aud_get());
    while (n--) { fw_aud_play(o, 1); if (n) fw_dly_tsk(250); }
}
/* ---- save / restore camera settings (config tab) ----
 * One line per value, "iii s vv": setting id, slot (0 = normal modes, 2..6 = U1..U5), value; only the ids
 * below. Read with 0x4063DA90, written with 0x4063C0A0, as the camera's menus do (both copies; the camera
 * stores them itself at power-off). The writer checks no ranges, so a file is only used when it is complete
 * and its checksum is right: every value then came out of a camera with this firmware.
 * C25 (AF fine adjustment, 0x18B) is left out: it belongs to the body.
 * The job runs with the menu still on screen but every camera task running (cfg_run). */
static const u16 cfg_id[] = {        /* 0x8000: kept per slot */
    0x8173, 0x8174, 0x8175, 0x8176, 0x8177, 0x8178, 0x8179, 0x817A, 0x817B, 0x817C, 0x817D, 0x817E,
    0x817F, 0x8180, 0x8181, 0x8182, 0x8183, 0x8184, 0x0185, 0x8186, 0x8187, 0x8188, 0x8189, 0x818A,
    0x818C, 0x02E0, 0x02E3, 0x02B0, 0x02DC, 0x02DD, 0x02DF, 0x02DE, 0x02DA, 0x02DB, 0x02B6, 0x02B5,
    0x02BC, 0x02B7, 0x0231, 0x80A0, 0x80A1, 0x80A6, 0x80A7, 0x80A8, 0x80A9, 0x80A2, 0x80DA, 0x80DE,
    0x806B, 0x806C, 0x8065, 0x80CF, 0x80D7, 0x00D9, 0x8090, 0x01BD, 0x008C, 0x009D, 0x0099, 0x008D,
    0x008E, 0x01FA, 0x01F5, 0x01F6, 0x01F7, 0x01F8, 0x01F9, 0x01E6, 0x01E7, 0x01E8, 0x01E9, 0x01EA,
    0x01EB, 0x02B1, 0x02BF, 0x02BE, 0x80C3, 0x80C4, 0x80BD, 0x80C1, 0x80AA, 0x80AB, 0x80AC, 0x80AD,
    0x80AE, 0x80AF, 0x80B0, 0x80B1, 0x028C, 0x0291, 0x0297, 0x0299 };
#define NCFG (sizeof(cfg_id) / sizeof(cfg_id[0]))
#define CFG_FILE  "C:\\K1\\SETTINGS.TXT"
#define CFG_UNDO  "C:\\K1\\SETUNDO.TXT"
#define CFG_HEAD  "K1SET1 251\n"
#define CFG_AF    "C:\\K1\\AFTUNE.TXT"
#define CFG_AFUN  "C:\\K1\\AFUNDO.TXT"
#define CFG_AFHD  "K1AFT1 251\n"       /* same length as CFG_HEAD */
#define CFG_FULL  "C:\\K1\\SETFULL.TXT"
static u32 shot_ms;                  /* MS_NOW at the last capture seen */
static u8 shot_seen;
static char cfg_msg[7][24];          /* menu values of save, restore, undo; the same for AF; empty = ">" */
static u8 cfg_arm;                   /* row asked once: 1 save, 2 restore, 3 undo; 4..6 the same for the AF values */
static u32 cfg_t;
static u8 cfg_req;                   /* job asked for: 1..6 */
static u32 cfg_put(char *o, const char *t) { u32 i = 0; while (t[i]) { o[i] = t[i]; i++; } o[i] = 0; return i; }
static u32 hexn(u32 v, u32 n, char *o) { u32 i; for (i = 0; i < n; i++) o[i] = "0123456789ABCDEF"[(v >> (4 * (n - 1 - i))) & 15]; return n; }
static int hexv(const char *p, u32 n)
{
    int v = 0;
    while (n--) { char c = *p++; if (c >= '0' && c <= '9') v = v * 16 + c - '0'; else if (c >= 'A' && c <= 'F') v = v * 16 + c - 'A' + 10; else return -1; }
    return v;
}
static u32 cfg_sum(const char *p, u32 n) { u32 h = 0x811C9DC5u; while (n--) h = (h ^ (u8)*p++) * 0x01000193u; return h; }
static u32 cfg_s1(void) { u32 s1 = *(volatile u32 *)0x4126F8C8u; return s1 >= 0x41200000u && s1 < 0x48000000u && !(s1 & 3) ? s1 : 0; }
static int cfg_mem(void) { if (!cfg_buf) cfg_buf = fw_alloc(0x6030); return (u32)cfg_buf >= 0x40000000u; }
/* walk the values: i = table index, sl = slot; 0 at the end */
static int cfg_next(const u32 *i, u32 *id)
{
    if (*i >= NCFG) return 0;
    *id = cfg_id[*i] & 0x7FFF;
    return 1;
}
static void cfg_step(u32 *i, u32 *sl)
{
    if ((cfg_id[*i] & 0x8000) && *sl < 6) *sl = *sl ? *sl + 1 : 2;
    else { *sl = 0; (*i)++; }
}
/* AF Fine Adjustment as 108 u16: C25 (0x18B) in slot 0, 2..6; the Apply All value; the number of lenses; the
 * camera's 20 entries of 5 {series, id, 1, value, recency}. One line of 4 hex digits each. */
#define NAF 108
static u16 af_cur[NAF], af_new[NAF];
static void af_get(u16 *v);
static u32 af_diff(void);
static void af_put(void);
static u32 cfg_end(char *b, u32 n)
{
    u32 h = cfg_sum(b, n);
    n += cfg_put(b + n, "SUM "); n += hexn(h, 8, b + n); b[n++] = '\n'; b[n] = 0;
    return n;
}
static u32 af_format(char *b)
{
    u32 n = cfg_put(b, CFG_AFHD), i;
    af_get(af_cur);
    for (i = 0; i < NAF; i++) { n += hexn(af_cur[i], 4, b + n); b[n++] = '\n'; }
    return cfg_end(b, n);
}
static u32 cfg_format(char *b)       /* the current values as file text, returns the length */
{
    u32 s1 = cfg_s1(), n, i = 0, sl = 0, id;
    n = cfg_put(b, CFG_HEAD);
    while (cfg_next(&i, &id)) {
        n += hexn(id, 3, b + n); b[n++] = ' '; b[n++] = (char)('0' + sl); b[n++] = ' ';
        n += hexn(fw_set_get((void *)s1, id, sl) & 0xFF, 2, b + n); b[n++] = '\n';
        cfg_step(&i, &sl);
    }
    return cfg_end(b, n);
}
/* read and check a file: 0 or the reason; the values are then in cfg_buf (settings) or af_new (AF) */
static const char *cfg_load(const char *file, int af)
{
    int n;
    u32 i = 0, sl = 0, id, p;
    char w[16];
    if (!cfg_mem()) return "no memory";
    n = fw_readfile(file, cfg_buf, 0x6030);
    if (n <= 0) return "nothing saved yet";
    cfg_buf[n < 0x6000 ? n : 0x6000] = 0;
    for (i = p = 0; cfg_buf[i]; i++) if (cfg_buf[i] != '\r') cfg_buf[p++] = cfg_buf[i];   /* MED_fputs may write CR LF */
    cfg_buf[p] = 0;
    { const char *h = af ? CFG_AFHD : CFG_HEAD; for (p = 0; h[p]; p++) if (cfg_buf[p] != h[p]) return "file not usable"; }
    if (af) for (i = 0; i < NAF; i++, p += 5) {
        int v = hexv(cfg_buf + p, 4);
        if (v < 0 || cfg_buf[p + 4] != '\n') return "file not usable";
        af_new[i] = (u16)v;
    }
    else for (i = 0; cfg_next(&i, &id); cfg_step(&i, &sl), p += 9) {
        if (hexv(cfg_buf + p, 3) != (int)id || cfg_buf[p + 3] != ' ' || cfg_buf[p + 4] != (char)('0' + sl) || cfg_buf[p + 5] != ' '
            || hexv(cfg_buf + p + 6, 2) < 0 || cfg_buf[p + 8] != '\n') return "file not usable";
    }
    i = cfg_put(w, "SUM "); hexn(cfg_sum(cfg_buf, p), 8, w + i);
    for (i = 0; i < 12; i++) if (cfg_buf[p + i] != w[i]) return "file changed/damaged";
    if (af && af_new[7] > 20) return "file not usable";
    return 0;
}
static u32 cfg_diff(int put)         /* values in cfg_buf that differ from the camera's; put: write those */
{
    u32 s1 = cfg_s1(), i = 0, sl = 0, id, p = sizeof(CFG_HEAD) - 1, c = 0;
    for (; cfg_next(&i, &id); cfg_step(&i, &sl), p += 9) {
        u32 v = (u32)hexv(cfg_buf + p + 6, 2);
        if ((fw_set_get((void *)s1, id, sl) & 0xFF) == v) continue;
        c++;
        if (put) fw_set_put((void *)s1, id, v, sl);
    }
    return c;
}
static const char *cfg_write(const char *file, u32 n)   /* n bytes of cfg_buf, whole lines */
{
    const char *op[4] = { "MED_fopen", file, "w", 0 };
    const char *pu[3] = { "MED_fputs", 0, 0 };
    const char *cl[2] = { "MED_fclose", 0 };
    u32 a, k;
    if (fw_med_fopen(3, op) != 0) return "card error";
    /* MED_fputs takes < 0x400 bytes and ends the text with a line end itself: send whole lines, the last LF cut */
    for (a = 0; a < n; a = k + 1) {
        k = a + 900 < n ? a + 900 : n - 1;
        while (cfg_buf[k] != '\n') k--;
        cfg_buf[k] = 0;
        pu[1] = cfg_buf + a;
        fw_med_fputs(2, pu);
        fw_dly_tsk(20);
    }
    fw_med_fclose(1, cl);
    return 0;
}
static const char *cfg_save(const char *file, int af)   /* write and read back */
{
    if (!cfg_mem()) return "no memory";
    if (cfg_write(file, af ? af_format(cfg_buf) : cfg_format(cfg_buf)) || cfg_load(file, af)) return "card error";
    return (af ? af_diff() : cfg_diff(0)) ? "changed meanwhile" : 0;
}
/* The camera's whole settings block as hex, for later: 0x4698 bytes at S1+0x14 (size as in 0x4063B8C4), 64 per
 * line. The mod never reads it (it is too large for fw_readfile). May hold the copyright name and Wi-Fi password. */
static void cfg_full(void)
{
    const char *op[4] = { "MED_fopen", CFG_FULL, "w", 0 };
    const char *pu[3] = { "MED_fputs", cfg_buf, 0 };
    const char *cl[2] = { "MED_fclose", 0 };
    u32 s1 = cfg_s1(), a, i, k, r;
    if (fw_med_fopen(3, op) != 0) return;
    for (a = 0; a < 0x4698; ) {
        for (i = 0, r = 0; r < 7 && a < 0x4698; r++, a += 64) {
            if (r) cfg_buf[i++] = '\n';
            i += hexn(a, 4, cfg_buf + i); cfg_buf[i++] = ' ';
            for (k = 0; k < 64 && a + k < 0x4698; k++) i += hexn(*(volatile u8 *)(s1 + 0x14 + a + k), 2, cfg_buf + i);
        }
        cfg_buf[i] = 0;
        fw_med_fputs(2, pu);
        fw_dly_tsk(20);
    }
    fw_med_fclose(1, cl);
}
static const char *cfg_file(u32 w) { return w == 5 ? CFG_AF : w == 6 ? CFG_AFUN : w == 2 ? CFG_FILE : CFG_UNDO; }
static void cfg_press(u32 w)         /* w: 1 save, 2 restore, 3 undo; 4..6 AF. First OK asks, a second within 8 s does it */
{
    char *m = cfg_msg[w - 1];
    const char *e;
    u32 t = MS_NOW - cfg_t, i;
    if (cfg_arm == w && t < 400) return;          /* one dial turn may give several steps */
    if (cfg_arm == w && t <= 8000) { cfg_arm = 0; 
        /* never while the camera may still write a picture (a DNG ended up empty that way) */
        if (GUI_MODE == 281 || (shot_seen && MS_NOW - shot_ms < 15000)) { cfg_put(m, "wait 15 s after a shot"); return; }
        cfg_put(m, w == 1 || w == 4 ? "saving ..." : "restoring ..."); cfg_req = (u8)w; return; }
    cfg_arm = 0;
    if (!cfg_s1()) { cfg_put(m, "no settings object"); return; }
    if (w == 1 || w == 4) cfg_put(m, "OK again to save");
    else {
        if ((e = cfg_load(cfg_file(w), w > 3)) != 0) { cfg_put(m, e); return; }
        if (!(i = w > 3 ? af_diff() : cfg_diff(0))) { cfg_put(m, "no differences"); return; }
        cfg_put(m + num(i, m), " differ: OK again");
    }
    cfg_arm = (u8)w; cfg_t = MS_NOW;
}
#ifdef VFLOG
static void vf_press(void)
{
    if (GUI_MODE == 281 || (shot_seen && MS_NOW - shot_ms < 15000)) cfg_put(cfg_msg[6], "wait 15 s after a shot");
    else { cfg_put(cfg_msg[6], "writing ..."); cfg_req = 7; }
}
static const char *vf_write(void);
#endif
static void cfg_job(void)            /* from cfg_run, with the camera's tasks running; the result goes to the menu row */
{
    u32 w = cfg_req, i;
    char *m = cfg_msg[w - 1];
    const char *e;
    cfg_req = 0;
#ifdef VFLOG
    if (w == 7) e = cfg_mem() ? vf_write() : "no memory";
    else
#endif
    if (!cfg_s1()) e = "no settings object";
    else if (w == 1) { e = cfg_save(CFG_FILE, 0); if (!e) cfg_full(); }
    else if (w == 4) e = cfg_save(CFG_AF, 1);
    else {
        e = w == 2 ? cfg_save(CFG_UNDO, 0) : w == 5 ? cfg_save(CFG_AFUN, 1) : 0;      /* the way back first; without it nothing is changed */
        if (!e) e = cfg_load(cfg_file(w), w > 3);
    }
    if (e) cfg_put(m, e);
    else if (w == 1 || w == 4 || w == 7) cfg_put(m, w == 7 ? "written" : "saved");
    else if (w > 3) { i = af_diff(); af_put(); cfg_put(m + num(i, m), " restored"); }
    else { cfg_diff(1); cfg_put(m, "done: switch off and on"); }
}
/* event log K1\AFCAL.TXT (appended): "t_ms event mode a b" */
static void cal_log(const char *ev, int a, int b)
{
    char l[64];
    u32 i = 0;
    const char *op[4] = { "MED_fopen", "C:\\K1\\AFCAL.TXT", "a", 0 };
    const char *pu[3] = { "MED_fputs", l, 0 };
    const char *cl[2] = { "MED_fclose", 0 };
    { u32 v = MS_NOW, k = 10; char d[10]; do { d[--k] = (char)('0' + v % 10); v /= 10; } while (v && k); while (k < 10) l[i++] = d[k++]; }
    l[i++] = ' ';
    while (*ev) l[i++] = *ev++;
    l[i++] = ' '; i += num(GUI_MODE, l + i);
    l[i++] = ' '; i += (u32)snum(a, l + i);
    l[i++] = ' '; i += (u32)snum(b, l + i);
    l[i++] = '\r'; l[i] = 0;
    if (fw_med_fopen(3, op) != 0) { op[2] = "w"; if (fw_med_fopen(3, op) != 0) return; }
    fw_med_fputs(2, pu);
    fw_med_fclose(1, cl);
}
static void cal_lens(void);
static int zp_any(void);
static void cal_finish(void)
{
    char b[40];
    u32 i = 0, k;
    int d, mn, mx, now, sg;
    cal_run = 0; goto_res = 1;            /* next menu open: af adjust tab, result row */
    cal_refresh();
    cal_log("finish", cal_nr, cal_np);
    if (!cal_nr) { cal_clear(); return; }
    mn = mx = cal_rv[0];
    for (k = 1; k < cal_nr; k++) { if (cal_rv[k] < mn) mn = cal_rv[k]; if (cal_rv[k] > mx) mx = cal_rv[k]; }
    d = median(cal_rv, cal_nr);
    now = cal_applied();
    sg = now - (d >= 0 ? (d + 1) >> 1 : -((1 - d) >> 1));   /* 2 units = 1 step */
    cal_lim = sg > CAL_MAX || sg < -CAL_MAX;
    if (sg > CAL_MAX) sg = CAL_MAX;
    if (sg < -CAL_MAX) sg = -CAL_MAX;
    cal_d = (s16)d; cal_spread = (s8)(mx - mn > 127 ? 127 : mx - mn); cal_sug = (s8)sg; cal_now_ = (s8)now;
    cal_rn = cal_nr; cal_have = 1; ac_auto = 0; afw_st = 0;
    cal_lens();
    afw_zoom = cal_mm && zp_any();        /* a zoom that has points already: another point */
    { const char *s = " AF CAL DONE: set "; while (*s) b[i++] = *s++; }
    i += (u32)snum(sg, b + i);
    { const char *s = " (menu) "; while (*s) b[i++] = *s++; }
    b[i] = 0;
    cal_osd(b, "1");
    cal_log("result", d, sg);
    cal_beep(3);
    cal_done = 400;
}
static void cal_close_round(void)
{
    cal_rv[cal_nr++] = (s16)median(cal_pm, cal_np);
    cal_log("round", cal_nr, cal_rv[cal_nr - 1]);
    cal_np = 0;
    if (cal_nr >= CAL_ROUNDS) cal_finish(); else { cal_dirty = 1; cal_beep(2); }
}
static u32 cal_t_toggle;
static void cal_toggle(void)
{
    if (MS_NOW - cal_t_toggle < 1500) return;      /* one dial turn may give several steps */
    cal_t_toggle = MS_NOW;
    if (cal_run) {
        if (cal_np >= 2 && cal_nr < CAL_ROUNDS) cal_close_round();
        if (cal_run) cal_finish();
        return;
    }
    cal_run = 1; cal_hold = cal_np = cal_nr = cal_ns = 0; cal_lv = 0; cal_done = 0;
    cal_refresh();
    cal_log("start", cal_applied(), 0);
    cal_dirty = 1;
}
static void ac_step(void);
static void sw_run(void);
static int sw_can(void);
static u8 *lv_service(void);
static int ram_obj(u32 p, u32 vt);
/* called every ~10 ms from k1poll */
static void cal_step(void)
{
    if (ac_st) { ac_step(); return; }
    u32 m = GUI_MODE;
    if (cal_done && !--cal_done) cal_clear();
    if (!cal_run) return;
    { static u16 lm; if (m != lm) { lm = (u16)m; cal_log("mode", K_HALF, 0); } }
    if (m == 3) {
        if (cal_hold) { cal_hold = 0; cal_ns = 0; }
        if (!cal_lv) { cal_lv = 1; if (cal_np >= 2) cal_close_round(); else if (cal_np) { cal_np = 0; cal_dirty = 1; } }
    } else if (m != 81 && m != 30 && m != 281 && m && (K_HALF || K_AFB) && !PWR_OFF) {
        int d;
        cal_lv = 0;
        if (cal_hold < 255) cal_hold++;
        if (cal_hold > CAL_SETTLE && cal_ns < 64 && a_defocus(&d)) cal_buf[cal_ns++] = (s16)d;
    } else if (cal_hold) {
        cal_hold = 0;
        cal_log("press", cal_ns, cal_ns ? median(cal_buf, cal_ns) : 0);
        if (cal_ns >= 3 && cal_np < 8) {
            cal_last = (s16)median(cal_buf, cal_ns); cal_pm[cal_np++] = cal_last; cal_dirty = 1;
            cal_beep(1);
            if (cal_nr == CAL_ROUNDS - 1 && cal_np >= 3) cal_close_round();   /* last round: no LV needed */
        }
        cal_ns = 0;
    }
    if (cal_run && cal_dirty) { cal_dirty = 0; cal_status(); }
}

/* ---- writing the suggested value as the camera's own AF Fine Adjustment "Apply One" ----
 * Done as the camera's AF Fine Adjustment screen does it (0x407DDBA0 on entry, 0x407DE924 on OK):
 * sync the settings object from the common copy if they differ (0x4063B95C / 0x4063B8C4), read the
 * mounted lens (lens info object: 0x40642FE8 ctor, 0x40620FF4(helper, info), 0x40643284 dtor) into
 * the object's lens key (0x4063D6E4: S+0x46B4 = series, S+0x46B6 = id), then 0x4063D784(S, 1, value)
 * looks the lens up in the per-lens table (S+0x618 count, 10-byte entries), updates or appends it
 * (when full the camera would replace the least recently used: we refuse instead) and writes the
 * common copy [S+0xC] too. 0x4063D904 = the lens can have a value (series not 0/1/2).
 * Mode 0x18B = 2 (Apply One) with 0x4063C0A0 as the menu items do. 0x4062687C(helper) then syncs the
 * helper's settings object and rebuilds shared variable 0x1C for the AF processor (0x405E008C:
 * 0x405DE59C fills +0x40 on / +0x41 value via 0x4063DAE0, 0x405D9118 sends it), as several camera
 * paths do after a settings change; no camera-menu round-trip needed. It is called with the camera
 * tasks running again: with them paused (our menu) it never returned. */
#define fw_set_diff   ((u32 (*)(u32))0x4063B95C)
#define fw_set_sync   ((void (*)(u32))0x4063B8C4)
#define fw_li_ctor    ((void (*)(void *))0x40642FE8)
#define fw_li_dtor    ((void (*)(void *))0x40643284)
#define fw_li_get     ((void (*)(void *, void *))0x40620FF4)
#define fw_afa_key    ((void (*)(u32, void *))0x4063D6E4)
#define fw_afa_ok     ((u32 (*)(u32))0x4063D904)
#define fw_afa_known  ((u32 (*)(u32))0x4063D92C)
#define fw_afa_value  ((int (*)(u32))0x4063D9F4)
#define fw_afa_count  ((u32 (*)(u32))0x4063DCC8)
#define fw_afa_store  ((void (*)(u32, u32, int))0x4063D784)
#define fw_afa_eff    ((void (*)(u32, u32))0x4063DA5C)
#define fw_af_apply   ((void (*)(void *))0x4062687C)
#define fw_afa_cur    ((int (*)(u32, void *))0x4063DAE0)   /* effective value for a lens info, also stored to S+0x612 */
#define fw_afa_tbl    ((void (*)(u32, u16 *))0x4063DCE0)   /* all 20 entries -> u16[100] */
#define fw_afa_tblset ((void (*)(u32, const u16 *, u32))0x4063DC80)   /* u16[100] -> S and copy (USB vendor command path) */
#define fw_afa_cntset ((void (*)(u32, u32, u32))0x4063DC18)          /* count -> S and copy (same path) */
static u32 afa_s1(void)
{
    u32 s1 = *(volatile u32 *)0x4126F8C8u;
    if (s1 < 0x41200000u || s1 >= 0x48000000u || (s1 & 3)) return 0;
    if (fw_set_diff(s1)) fw_set_sync(s1);
    return s1;
}
static void afa_mount_key(u32 s1, u32 eff)   /* mounted lens -> S's lens key; eff: and its value -> S+0x612 */
{
    u32 info[0x24];
    fw_li_ctor(info);
    fw_li_get(HELPER, info);
    fw_afa_key(s1, info);
    if (eff) fw_afa_cur(s1, info);
    fw_li_dtor(info);
}
static const char *af_store(int v, u32 menu)      /* v = the mounted lens's own value (Apply One); menu: our menu is open, camera paused */
{
    u32 s1 = afa_s1(), ser, id;
    int old;
    if (!s1) return "camera not ready";
    afa_mount_key(s1, 0);
    ser = *(volatile u8 *)(s1 + 0x46B4); id = *(volatile u16 *)(s1 + 0x46B6);
    cal_log("lens", (int)ser, (int)id);
    if (!fw_afa_ok(s1)) return "no AF lens";
    old = fw_afa_known(s1) ? fw_afa_value(s1) : 99;
    if (old == 99 && fw_afa_count(s1) >= 20) return "camera list full (20)";
    fw_afa_store(s1, 1, v);
    fw_set_put((void *)s1, 0x18B, 2, sr_slot());
    fw_afa_eff(s1, (u32)v);
    if (menu) resume_camera();        /* the rebuild waits on camera tasks (hung with them paused) */
    fw_af_apply(HELPER);
    if (menu) pause_camera();
    cal_refresh();
    cal_log("write", v, old);
    cal_log("applied", cal_applied(), cal_mode);
    return 0;
}
static const char *cal_zoom(void);
static void zl_lens(void);
static int cal_same(void);
static const char *cal_write(void)
{
    zl_lens();
    if (!cal_same()) return "another lens is mounted";
    return afw_zoom ? cal_zoom() : af_store(cal_sug, 1);
}
static void cal_wr_press(void)       /* first press asks, a second one within 5 s writes */
{
    u32 t = MS_NOW - afw_t;
    if (!cal_have || cal_run) return;             /* nothing to write yet */
    if (afw_st == 1 && t < 400) return;           /* one dial turn may give several steps */
    if (afw_st != 1 || t > 5000) { afw_st = 1; afw_t = MS_NOW; return; }
    afw_err = cal_write();
    afw_st = afw_err ? 3 : 2;
    if (afw_err) cal_log("refused", cal_sug, 0);
}

static void cal_choose(void) { if (gfx_ok && !cal_run) ac_hand = !ac_hand; else cal_toggle(); }
static void cal_target(void)         /* left/right: whole lens or zoom point (the text menu has only the first) */
{
    if (!gfx_ok) { cal_wr_press(); return; }
    if (cal_have && !cal_run && cal_mm) { afw_zoom = !afw_zoom; afw_st = 0; }
}

/* ---- AF Fine Adjustment for save / restore (see cfg_*) ---- */
#define fw_afa_all    ((u32 (*)(u32))0x4063D9DC)               /* Apply All value */
#define fw_afa_allset ((void (*)(u32, u32, u32))0x4063D750)    /* -> S and copy */
static void af_get(u16 *v)
{
    u32 s1 = afa_s1(), i;
    for (i = 0; i < 6; i++) v[i] = (u16)(fw_getset(s1, 0x18B, i ? i + 1 : 0) & 0xFF);
    v[6] = (u16)fw_afa_all(s1);
    v[7] = (u16)fw_afa_count(s1);
    fw_afa_tbl(s1, v + 8);
    for (i = 8 + 5 * (v[7] > 20 ? 20 : v[7]); i < NAF; i++) v[i] = 0;
}
static u32 af_missing(const u16 *a, const u16 *b, int val)   /* lenses of a that b lacks (val: or has with another value) */
{
    u32 i, j, c = 0;
    for (i = 0; i < a[7] && i < 20; i++) {
        const u16 *x = a + 8 + i * 5;
        for (j = 0; j < b[7] && j < 20; j++) { const u16 *y = b + 8 + j * 5; if (x[0] == y[0] && x[1] == y[1]) break; }
        if (j >= b[7] || j >= 20 || (val && x[3] != b[8 + j * 5 + 3])) c++;
    }
    return c;
}
static u32 af_diff(void)             /* af_new against the camera: lenses, C25 modes, Apply All value */
{
    u32 i, c;
    af_get(af_cur);
    c = af_missing(af_new, af_cur, 1) + af_missing(af_cur, af_new, 0);
    for (i = 0; i < 7; i++) if (af_new[i] != af_cur[i]) c++;
    return c;
}
static void af_put(void)             /* the whole list replaced; then as after a change in the lens list */
{
    u32 s1 = afa_s1(), i;
    fw_afa_tblset(s1, af_new + 8, 0xFF);
    fw_afa_cntset(s1, af_new[7], 0xFF);
    fw_afa_allset(s1, af_new[6], 0xFF);
    for (i = 0; i < 6; i++) fw_set_put((void *)s1, 0x18B, af_new[i], i ? i + 1 : 0);
    afa_mount_key(s1, 1);
    fw_af_apply(HELPER);
    cal_refresh();
}

static u8 oth_dirty;                 /* Apply All value changed: tell the AF when the menu closes */
static void oth_step(int d)
{
    u32 s1 = afa_s1();
    int v;
    if (!s1) return;
    v = (s16)fw_afa_all(s1) + d;
    if (v > CAL_MAX || v < -CAL_MAX) return;
    fw_afa_allset(s1, (u32)v, 0xFF);
    oth_dirty = 1;
}
/* ---- zooms: AF adjustment by focal length (K1\AFZOOM.TXT) ----
 * Points "series id mm value"; between two points the value follows log(focal length), outside it is the
 * nearest point's. The camera's own table keeps its single value (used without the mod, or without points).
 * In Apply One, k1poll puts the value for the present focal length where the camera keeps the one in use
 * (0x405DD92C, the camera's own update of just that byte: 0x41602081 and the message to the AF core); the
 * camera writes its table's value there again after a lens or settings change, the next poll corrects it. */
struct zpt { u16 ser, id, mm; s16 v; };
#define ZP_MAX 32
#define ZP_LENS 6                    /* points per lens */
#define fw_af_val  ((void (*)(u32, u32))0x405DD92C)     /* [HELPER+0x18], value */
#define fw_li_mm   ((u32 (*)(u32, void *))0x40632EBC)   /* focal length the lens reports, mm */
static volatile u8 rm_try;          /* a computer tries values: zoom points rest */
static struct zpt zp[ZP_MAX], zl;    /* zl: mounted lens: series, id, focal length; v unused */
static u8 zp_n, zp_dirty, zp_fail, zl_act, zl_try;    /* zl_act: our value is in use */
static void zl_lens(void)
{
    u32 info[0x24];
    typedef u32 (*itf)(void *, u32);
    info[0] = 0;
    fw_li_ctor(info);
    fw_li_get(HELPER, info);
    if (info[0] >= 0x40000000u && info[0] < 0x48000000u && !(info[0] & 3)) {
      itf it = (itf)((u32 *)info[0])[2];
      zl.ser = (u16)(it(info, 1) & 0xFF);
      zl.id = (u16)((it(info, 0xF) & 0x3FFF) | it(info, 7) << 14);      /* as 0x4063DAE0 */
      zl.mm = (u16)fw_li_mm(0, info);
    }
    fw_li_dtor(info);
}
static void cal_lens(void) { zl_lens(); cal_ser = zl.ser; cal_id = zl.id; cal_mm = zl.mm; }
static u32 zp_list(u8 *ix)           /* the mounted lens's points, by focal length */
{
    u32 n = 0, i, j;
    for (i = 0; i < zp_n; i++) {
        if (zp[i].ser != zl.ser || zp[i].id != zl.id || n >= ZP_LENS) continue;
        for (j = n; j && zp[ix[j - 1]].mm > zp[i].mm; j--) ix[j] = ix[j - 1];
        ix[j] = (u8)i; n++;
    }
    return n;
}
static int zp_any(void) { u8 ix[ZP_LENS]; return zp_list(ix) != 0; }
static int cal_same(void) { return cal_ser == zl.ser && cal_id == zl.id; }
static int zl_near(u32 a, u32 b) { u32 d = a > b ? a - b : b - a; return d * 20 <= b; }    /* within 5 % */
static int zp_put(int v)             /* a point for lens and focal length in zl; replaces one within 5 %. 0 = no room */
{
    u8 ix[ZP_LENS];
    u32 n = zp_list(ix), i, k;
    for (i = 0; i < n; i++) if (zl_near(zp[ix[i]].mm, zl.mm)) break;
    if (i < n) k = ix[i];
    else if (n >= ZP_LENS || zp_n >= ZP_MAX) return 0;
    else k = zp_n++;
    zp[k] = zl; zp[k].v = (s16)v;
    zp_dirty = 1;
    return 1;
}
static const char *cal_zoom(void)    /* the calibration's value as a zoom point, at the focal length it was done at (menu open) */
{
    u32 s1 = afa_s1();
    u16 mm = zl.mm;
    int ok;
    if (!s1) return "camera not ready";
    if (zl.ser < 3) return "no AF lens";
    zl.mm = cal_mm; ok = zp_put(cal_sug); zl.mm = mm;
    if (!ok) return "no room: delete a point";
    cal_refresh();
    if (cal_mode != 2) {              /* the points work with Apply One */
        fw_set_put((void *)s1, 0x18B, 2, sr_slot());
        resume_camera(); fw_af_apply(HELPER); pause_camera();
        cal_refresh();
    }
    zl_try = 0;
    cal_log("zoom", cal_mm, cal_sug);
    return 0;
}
static int zp_value(int *v)          /* value for the mounted lens now; 0 = no points */
{
    u8 ix[ZP_LENS];
    u32 n = zp_list(ix), k;
    const struct zpt *a, *b;
    int la, d, q, w;
    if (!n || zl.ser < 3 || !zl.mm) return 0;
    for (k = 0; k < n && zp[ix[k]].mm < zl.mm; k++) ;
    if (k == 0 || k == n) { *v = zp[ix[k ? n - 1 : 0]].v; return 1; }
    a = &zp[ix[k - 1]]; b = &zp[ix[k]];
    la = log2q8(a->mm); d = log2q8(b->mm) - la;
    q = (log2q8(zl.mm) - la) * (b->v - a->v);
    if (d <= 0) { *v = b->v; return 1; }
    w = q < 0 ? -(int)udiv((u32)(-q) + (u32)d / 2, (u32)d) : (int)udiv((u32)q + (u32)d / 2, (u32)d);
    *v = a->v + w;
    return 1;
}
static void zp_poll(void)
{
    u32 c = *(volatile u32 *)(HELPER + 0x18);
    int v;
    if (ac_st || rm_try || (!zp_n && !zl_act) || K_HALF || K_AFB || GUI_MODE == 281 || PWR_OFF || !afa_s1()) return;
    { u16 mm = zl.mm; zl_lens(); if (zl.mm != mm) zl_try = 0; }
    cal_refresh();
    if (cal_mode == 2 && zp_value(&v)) {
        zl_act = 1;
        if (cal_applied() == v) zl_try = 0;
        else if (zl_try < 10 && c >= 0x41200000u && c < 0x48000000u && !(c & 3)) { zl_try++; fw_af_val(c, (u32)v & 0xFF); }   /* not for ever, should it have no effect */
    } else if (zl_act) { zl_act = 0; fw_af_apply(HELPER); }      /* back to the camera's own value */
}
static void zp_load(char *t)         /* the file's text */
{
    zp_n = 0;
    while (*t && zp_n < ZP_MAX) {
        int f[4]; u32 k;
        for (k = 0; k < 4; k++) {
            int neg = 0;
            while (*t == ' ' || *t == '\t') t++;
            if (*t == '+' || *t == '-') neg = *t++ == '-';
            if (!is_digit(*t)) break;
            for (f[k] = 0; is_digit(*t); t++) if (f[k] < 100000) f[k] = f[k] * 10 + *t - '0';
            if (neg) f[k] = -f[k];
        }
        if (k == 4 && f[0] >= 3 && f[0] <= 15 && f[1] >= 0 && f[1] <= 0xFFFF && f[2] > 0 && f[2] <= 5000 && f[3] >= -CAL_MAX && f[3] <= CAL_MAX) {
            zp[zp_n].ser = (u16)f[0]; zp[zp_n].id = (u16)f[1]; zp[zp_n].mm = (u16)f[2]; zp[zp_n++].v = (s16)f[3];
        }
        while (*t && *t != '\n') t++;
        if (*t) t++;
    }
}
static void zp_save(void)            /* always the same length: "w" doesn't truncate */
{
    char l[32];
    const char *op[4] = { "MED_fopen", ZP_FILE, "w", 0 };
    const char *pu[3] = { "MED_fputs", l, 0 };
    const char *cl[2] = { "MED_fclose", 0 };
    u32 i, k;
    zp_dirty = 0;
    zp_fail = fw_med_fopen(3, op) != 0;
    if (zp_fail) return;
    cfg_put(l, "# series id mm value    ");
    fw_med_fputs(2, pu);
    for (i = 0; i < ZP_MAX; i++) {
        k = 0;
        if (i < zp_n) {
            k = num(zp[i].ser, l); l[k++] = ' '; k += num(zp[i].id, l + k); l[k++] = ' ';
            k += num(zp[i].mm, l + k); l[k++] = ' '; k += (u32)snum(zp[i].v, l + k);
        }
        while (k < 24) l[k++] = ' ';
        l[k] = 0;
        fw_med_fputs(2, pu);
    }
    fw_med_fclose(1, cl);
}
/* the page: the mounted lens's points, then a row that adds one at the present focal length */
static u8 zl_sel, zl_ask;            /* zl_ask: OK pressed once on a point (delete) */
static u32 zl_t;
static int zl_new(int *meas)         /* value for a new point: the calibration's, if done here, else the one in use */
{
    *meas = cal_have && !cal_run && cal_ser == zl.ser && cal_id == zl.id && zl_near(cal_mm, zl.mm);
    return *meas ? cal_sug : cal_applied();
}
static void zl_move(int d)
{
    u8 ix[ZP_LENS];
    u32 n = zp_list(ix) + 1;
    zl_ask = 0;
    zl_sel = (u8)(d < 0 ? (zl_sel ? zl_sel - 1 : n - 1) : (zl_sel + 1u < n ? zl_sel + 1 : 0));
}
static void zl_step(int d)
{
    u8 ix[ZP_LENS];
    u32 n = zp_list(ix);
    int v;
    zl_ask = 0;
    if (zl_sel >= n) return;
    v = zp[ix[zl_sel]].v + d;
    if (v > CAL_MAX || v < -CAL_MAX) return;
    zp[ix[zl_sel]].v = (s16)v; zp_dirty = 1;
}
static void zl_ok(void)
{
    u8 ix[ZP_LENS];
    u32 n = zp_list(ix), i, t = MS_NOW - zl_t;
    int m;
    if (zl_sel < n) {                  /* a point: OK twice deletes it */
        if (zl_ask && t < 400) return;
        if (!zl_ask || t > 5000) { zl_ask = 1; zl_t = MS_NOW; return; }
        zl_ask = 0;
        for (i = ix[zl_sel]; i + 1 < zp_n; i++) zp[i] = zp[i + 1];
        zp_n--; zp_dirty = 1;
        return;
    }
    if (zl.ser < 3 || !zl.mm) return;
    for (i = 0; i < n; i++) if (zp[ix[i]].mm == zl.mm) break;
    if (i < n) { zp[ix[i]].v = (s16)zl_new(&m); zp_dirty = 1; zl_sel = (u8)i; return; }      /* same focal length: replaced */
    if (n >= ZP_LENS || zp_n >= ZP_MAX) return;
    zp[zp_n] = zl; zp[zp_n++].v = (s16)zl_new(&m); zp_dirty = 1;
    n = zp_list(ix);
    for (i = 0; i < n; i++) if (zp[ix[i]].mm == zl.mm) zl_sel = (u8)i;
}

/* ---- automatic calibration (AF lens, lever at AF) ----
 * Per round: Live View, focus moved away, contrast AF, back to the viewfinder, the AF sensor's readings there: they say how
 * many Fine Adjustment steps the viewfinder AF is off (2.45 per step). At least 6 rounds; rounds far from the middle one
 * don't count; done when the average is sure to 0.4 step, or after 12. Nothing is stored: the result goes to the menu's
 * setting row.
 * The calls are those of the camera's own USB remote control (0x9011, 0xD035):
 *  - 0x40413FE4(0x40413B38(), 6 / 0): the remote control's Live View (GUI mode 14) on / off;
 *  - event 5 {w, h, x, y} to the camera controller 0x4048BE2C(): contrast AF; it answers our listener (+8) with 0x7000001
 *    and 7 numbers; */
#define fw_gm_obj  ((void *(*)(void))0x40413B38)
#define fw_gm_go   ((u32 (*)(void *, u32))0x40413FE4)
#define fw_cc      ((u32 *(*)(void))0x4048BE2C)
#define fw_ev_ctor ((void (*)(u32 *))0x4061C804)
#define fw_ev_id   ((void (*)(u32 *, u32))0x4061C834)
#define fw_ev_n    ((void (*)(u32 *, u32))0x4061C844)
#define fw_ev_arg  ((void (*)(u32 *, u32, u32))0x4061C8B4)
#define fw_ev_dtor ((void (*)(u32 *))0x4061C81C)
#define fw_res_ctor ((void (*)(u32 *))0x4061C934)
#define fw_res_get ((u32 (*)(u32 *, u32))0x4061CA08)
#define fw_res_dtor ((void (*)(u32 *))0x4061C944)
#define fw_is_af   ((u32 (*)(u32))0x4062AE08)            /* only logged: was 0 in the viewfinder although the lever was at AF (?) */
#define AC_MIN 6
#define AC_MAX 12
#define AC_LV 14                 /* GUI mode of the remote control's Live View: rear screen off, its own message */
/* Lens series 8 and up have their own focus motor. (The firmware's test above is only right after a contrast AF with this
 * lens: until then it still tells about the one of the contrast AF before.) No sweep there: contrast AF rounds. */
#define SER_MOT 8
static u8 ac_ok;                    /* the contrast AF says it has found the focus (result item 0; body: 0 in every round that went wrong) */
static u8 ac_lost, ac_open;           /* rounds without focus; 1 = open the menu when done */
static s16 ac_away;                 /* pulses away from focus before each contrast AF */
static int ac_back;                 /* pulses back after a lost round */
static int sw_rate;                 /* 1/10 step per 100 pulses, signed, as far as known */
static u8 ac_r, ac_hit, ac_lis, ac_left, ac_bn;
static u32 ac_t, ac_lv0, ac_lt;
static int ac_ld;
static u32 ac_res[2], ac_vt[4], ac_obj[1];
static s16 ac_x[AC_MAX], ac_d[AC_MAX], ac_buf[64];      /* results in 1/10 step; medians; readings of a round */
static u32 ac_cb(void *o, u32 code, u32 *res)     /* on the GUI's task: contrast AF has ended */
{
    (void)o; (void)res;
    if (code == 0x7000001u) ac_hit = 1;
    return 0;
}
static int ac_cdaf(void)
{
    u32 ev[4], *cc = fw_cc();
    typedef u32 (*post)(u32 *, u32 *, u32 *);
    if (ac_lis && MS_NOW - ac_lt > 30000) ac_lis = 0;
    if (cc[2] || ac_lis) return 0;                 /* a computer controls the camera, or the last one never ended */
    ac_vt[2] = (u32)&ac_cb; ac_obj[0] = (u32)ac_vt;
    ac_hit = 0;
    fw_res_ctor(ac_res);
    fw_ev_ctor(ev); fw_ev_id(ev, 5); fw_ev_n(ev, 4);
    fw_ev_arg(ev, 0, 0x30); fw_ev_arg(ev, 1, 0x30); fw_ev_arg(ev, 2, 360); fw_ev_arg(ev, 3, 240);
    cc[2] = (u32)ac_obj; ac_lis = 1; ac_lt = MS_NOW;
    ((post)((u32 *)cc[0])[3])(cc, ev, ac_res);
    fw_ev_dtor(ev);
    return 1;
}
static void ac_cdaf_end(void)
{
    u32 *cc = fw_cc();
    if (!ac_lis) return;
    if (ac_hit) { ac_ok = fw_res_get(ac_res, 0) != 0; if (!ac_ok) cal_log("autolv", 0, ac_lost); fw_res_dtor(ac_res); ac_lis = 0; }
    if (cc[2] == (u32)ac_obj) cc[2] = 0;           /* not ended: usable again after 30 s */
}
/* The AF sensor goes on measuring by itself after Live View. (No viewfinder AF from here: ReleaseCheckService method 7
 * (0x8006B, 1) sent twice took pictures and spoilt the next Live View.) */
#define fw_cafs    (*(volatile u32 *)0x4124DD04u)       /* ContrastAfService */
#define fw_lensmot ((u32 (*)(u32))0x405FC9F8)           /* lens with its own motor: the wait has no time limit there */
/* Live View: focus by pulses and wait. As the USB focus command (0x404CFBFC) does it, but that one waits without a limit
 * for the lens drive to be free, which froze the camera (D FA 28-105 at 28 mm, 300 pulses). 0 = the drive isn't free. */
#define fw_flg_clr  ((u32 (*)(u32, u32))0x4065D620)
#define fw_flg_set  ((u32 (*)(u32, u32))0x4065D5B8)
#define fw_flg_wait ((u32 (*)(u32, u32, u32 *, int))0x4065D688)     /* 1 = came, 0 = time over */
#define fw_ld_go    ((void (*)(u32, u32, u32, u32, u32, u32, u32, u32))0x404A2B68)
#define fw_ld_step  ((void (*)(u32))0x404A2E24)
#define fw_ld_stop  ((void (*)(u32, u32))0x404A05B8)
static u32 sw_ok(u32 p);
static int af_move(u32 c, int n)
{
    u32 o = *(volatile u32 *)(c + 0x70), k, mot;
    volatile u8 *done = (volatile u8 *)(c + 0xBF15);
    if (!sw_ok(o)) return 0;
    ((void (*)(u32, u32))(*(u32 **)o)[6])(o, c + 4);
    fw_flg_clr(o + 0x2C, 2); fw_flg_set(o + 0x2C, 1);
    if (!fw_flg_wait(o + 0x2C, 2, 0, 3000)) { cal_log("moveblocked", n, 0); return 0; }
    *done = 0;
    fw_ld_go(o, (u32)(n < 0 ? -n : n), 4000, n < 0, *(volatile u32 *)(c + 0x3E60), 0, 0, 0);
    mot = fw_lensmot(*(volatile u32 *)(c + 0x74));
    for (k = 0; k < 15 && *done != 1; k++) { u32 j; for (j = 0; j < 10; j++) { fw_dly_tsk(10); if (mot) { fw_ld_step(o); if (*done == 1) break; } } }
    if (*done != 1) cal_log("moveslow", n, (int)mot);
    fw_ld_stop(o, 0);
    fw_flg_set(o + 0x2C, 0x80);
    return 1;
}
static int sdiv(int a, int b);
static void ac_defocus(int n)                 /* so that the contrast AF really has to find the focus */
{
    u32 c = fw_cafs;
    if (c < 0x41200000u || c >= 0x48000000u || (c & 3)) return;
    if (zl.ser >= SER_MOT || fw_lensmot(*(volatile u32 *)(c + 0x74))) {      /* own motor: 40 pulses are ~30 steps on the D FA 28-105 at 105 mm, 3 at 28 mm */
        int m = zl.mm && zl.mm < 60 ? 100 : 40;
        n = n > m ? m : n < -m ? -m : n;
        if (!ac_back) n = n < 0 ? -m : m;
    }
    af_move(c, n);
}
static void ac_next(u32 st) { ac_st = (u8)st; ac_t = MS_NOW; }
static u32 tenths(int v, char *o, int sign)     /* 1/10 step -> "+7.2" */
{
    u32 i = 0, a = (u32)(v < 0 ? -v : v), q = udiv(a, 10);
    if (sign) o[i++] = v < 0 ? '-' : '+';
    i += num(q, o + i); o[i++] = '.'; o[i++] = (char)('0' + a - q * 10);
    return i;
}
static u32 ac_text(char *t)                       /* "+7.2 (+-0.3)" */
{
    u32 i = tenths(ac_val, t, 1);
    i += cfg_put(t + i, " (+-"); i += tenths(ac_se, t + i, 0); t[i++] = ')'; t[i] = 0;
    return i;
}
static void ac_fit(void)                          /* ac_val, ac_se (error of the average), ac_used from the rounds so far */
{
    s16 b[AC_MAX];
    u32 i, n = ac_r, k = 0, q = 0, e;
    int med, lim, sum = 0;
    for (i = 0; i < n; i++) b[i] = ac_x[i];
    median(b, n);                                 /* sorts */
    med = b[(n - 1) / 2] + b[n / 2]; med = med < 0 ? -(int)((u32)-med / 2) : med / 2;
    for (i = 0; i < n; i++) b[i] = (s16)(ac_x[i] < med ? med - ac_x[i] : ac_x[i] - med);
    lim = median(b, n) * 4; if (lim < 15) lim = 15;
    for (i = 0; i < n; i++) { int d = ac_x[i] - med; if (d <= lim && d >= -lim) { sum += d; k++; } }
    e = (u32)(sum < 0 ? -sum : sum); e = udiv(e * 2 + k, 2 * k);
    ac_val = (s16)(med + (sum < 0 ? -(int)e : (int)e));
    for (i = 0; i < n; i++) { int d = ac_x[i] - med; if (d <= lim && d >= -lim) { d = ac_x[i] - ac_val; q += (u32)(d * d); } }
    ac_used = (u8)k;
    ac_se = 99;
    if (k > 1) for (e = 0; e < 99; e++) if (e * e * k * (k - 1) >= q) { ac_se = (u8)e; break; }
}
static void ac_leave(const char *t)               /* back to the viewfinder and the camera's own value */
{
    u32 k;
    for (k = 0; k < 200 && ac_lis && !ac_hit && !PWR_OFF; k++) fw_dly_tsk(10);      /* a contrast AF under way ends first */
    ac_cdaf_end();
    for (k = 0; k < 80 && GUI_MODE != 1 && GUI_MODE != 3 && !PWR_OFF; k++) {      /* never stay in the remote Live View */
        if (GUI_MODE == AC_LV && k % 20 == 0) fw_gm_go(fw_gm_obj(), 0);
        fw_dly_tsk(100);
    }
    ac_st = 0; zl_try = 0;
    fw_af_apply(HELPER);                          /* the zoom points follow in zp_poll */
    ov_say(t, polls, 60);
    fw_dly_tsk(500);
    for (k = 0; k < ac_r; k++) cal_log("auto", ac_x[k], ac_d[k]);
    cal_beep(3);
}
static void ac_start(void)
{
    ac_r = ac_lost = ac_open = 0; ac_back = sw_rate = 0; ac_away = 200;
    cal_refresh(); cal_lens();                    /* lens and focal length of this calibration */
    cal_have = 0; afw_st = 0;
    cal_log("autolens", zl.ser, zl.id); cal_log("autostart", cal_applied(), zl.mm);
    ac_next(1);
}
static void ac_say(void)                          /* "AF CAL 7: +7.2" */
{
    char t[26]; u32 i = cfg_put(t, "AF CAL ");
    i += num((u32)ac_r + 1, t + i);
    if (ac_r > 2) { t[i++] = ':'; t[i++] = ' '; i += tenths(ac_val, t + i, 1); }
    t[i] = 0;
    ov_say(t, polls, 60);
}
static void ac_round(void) { ac_say(); cal_beep(1); fw_gm_go(fw_gm_obj(), 6); ac_lv0 = 0; ac_next(2); }
static void ac_finish(void)
{
    char t[30];
    u32 e;
    if (ac_se > 10 || ac_used * 3 < ac_r * 2) { ac_leave("AF CAL: NO CLEAR RESULT"); return; }
    e = udiv((u32)(ac_val < 0 ? -ac_val : ac_val) + 5, 10);
    cal_lim = e > CAL_MAX; if (cal_lim) e = CAL_MAX;
    cal_sug = (s8)(ac_val < 0 ? -(int)e : (int)e);
    ac_auto = 1; cal_have = 1; goto_res = 1;
    afw_zoom = cal_mm && zp_any();                /* a zoom that has points already: another point */
    ac_text(t + cfg_put(t, "AF CAL: "));
    ac_leave(t);
    cal_log("autoresult", ac_val, ac_se);
    ac_open = 1; ac_t = MS_NOW;
}
/* The GUI mode passes through 0 and now and then 281 for ~0.1 s on the way into and out of Live View. (281 is the capture
 * screen, too, but no picture comes from it here.) So every step waits for the mode it needs. */
static void ac_step(void)                         /* every ~10 ms while it runs */
{
    u32 m = GUI_MODE, t = MS_NOW - ac_t;
    int d;
    if (PWR_OFF) { ac_cdaf_end(); ac_st = 0; return; }
    if (ac_st > 1 && (K_HALF || K_AFB)) { cal_log("autokey", K_HALF, K_AFB); ac_leave("AF CAL STOPPED"); return; }
    switch (ac_st) {
    case 1:                                       /* the menu has closed */
        if (t < 1500) return;
        if (!hooks_on || (m != 1 && m != 3)) { if (t > 15000) ac_leave("AF CAL: WRONG SCREEN"); return; }
        if (zl.ser < 3) { ac_leave("AF CAL: NOT AN AF LENS"); return; }
        if (!fw_is_af((u32)HELPER)) { ac_leave("AF CAL: SET LEVER TO AF"); return; }
        if (sw_can()) { sw_run(); return; }
        ac_round(); return;
    case 2:                                       /* Live View comes up */
        if (m != AC_LV) { ac_lv0 = 0; if (t > 10000) ac_leave("AF CAL: NO LIVE VIEW"); return; }
        if (!ac_lv0) { ac_lv0 = MS_NOW; if (!ac_lv0) ac_lv0 = 1; return; }
        if (MS_NOW - ac_lv0 < 1300) return;
        ac_defocus(ac_back ? ac_back : ac_r & 1 ? -ac_away : ac_away); ac_back = 0;
        ac_next(3); return;
    case 3:
        if (t < 400) return;
        if (!ac_cdaf()) { ac_leave("AF CAL: LV AF BUSY"); return; }
        ac_next(4); return;
    case 4:
        if (!ac_hit) { if (t > 12000) ac_leave("AF CAL: LV AF NO ANSWER"); return; }
        ac_cdaf_end(); ac_left = 0;
        ac_next(5); return;
    case 5:
        if (t < 300) return;
        if (!ac_left) { ac_left = 1; fw_gm_go(fw_gm_obj(), 0); return; }
        if (m != 1) { if (t > 10000) ac_leave("AF CAL: LIVE VIEW STAYS"); return; }
        ac_bn = 0; ac_ld = 0x7FFF;
        ac_next(6); return;
    case 6:                                       /* a changed reading is a new one */
        if (m != 1) { ac_next(5); return; }       /* not quite back yet: ac_left stays, only waits */
        if (a_defocus(&d) && d != ac_ld) { ac_ld = d; if (t >= 300 && ac_bn < 64) ac_buf[ac_bn++] = (s16)d; }
        if (t < 1500) return;
        if (ac_bn < 8) { if (t > 6000) ac_leave("AF CAL: NO AF READING"); return; }
        zl_lens();
        if (!cal_same() || !zl_near(cal_mm, zl.mm)) { ac_leave("AF CAL: LENS CHANGED"); return; }
        d = median(ac_buf, ac_bn);
        if (!ac_ok || d > 100 || d < -100) {      /* focus not found (100: 40 steps). Back towards it, again */
            cal_log("autolost", d, GUI_MODE);
            if (++ac_lost > 8) { ac_leave("AF CAL: LV AF FAILS"); return; }
            if (d > 40 || d < -40) { int q = sw_rate < 0 ? -sw_rate : sw_rate; if (q < 900) q = 900;
              ac_back = sdiv(d * 20000, 49 * q); if (sw_rate < 0) ac_back = -ac_back;
              if (ac_back > 300) ac_back = 300;
              if (ac_back < -300) ac_back = -300; }
            ac_round(); return;
        }
        if (d > 200) d = 200;
        if (d < -200) d = -200;
        ac_d[ac_r] = (s16)d;
        ac_x[ac_r++] = (s16)(cal_applied() * 10 - (d >= 0 ? (int)udiv((u32)d * 200 + 24, 49) : -(int)udiv((u32)-d * 200 + 24, 49)));    /* 2.45 units per step */
        ac_fit();
        if (ac_r >= AC_MAX || (ac_r >= AC_MIN && ac_se <= 4 && ac_used * 3 >= ac_r * 2)) { ac_finish(); return; }
        ac_round(); return;
    }
}

/* ---- focus sweep: the automatic calibration for lenses focused by the camera's motor ----
 * Zoom lenses have play in the focus drive (55-300: ~110 pulses = 12 steps), so the place where the contrast AF stops isn't
 * the sharpest one. Here focus goes in steps in one direction and stands still while the contrast is measured; the AF
 * sensor, read before and after, tells which AF value belongs to which place. In 1/10 step: "value" of a place = the AF
 * fine adjustment that would make the camera focus there. u: 1/10 step per 100 pulses towards larger values. */
#define SW_N 24
#define SW_FAST 225              /* u above this: the steps would be less than ~8 pulses, and those don't move the lens reliably
                                  * (D FA 100 macro: ~900, moves of 1 and 2 pulses did nothing). Contrast AF rounds instead. */
static u32 sw_s[SW_N];
static const char *sw_err;
static const char sw_nored[] = "AF CAL: NO AF READING", sw_fast[] = "fast drive or own motor: rounds";
static int sw_key(void) { return PWR_OFF || K_HALF || K_AFB; }
static int sw_wait(u32 ms) { for (; ms >= 10; ms -= 10) { if (sw_key()) return 0; fw_dly_tsk(10); } return !sw_key(); }
static int sw_lv(int on)
{
    u32 k;
    fw_gm_go(fw_gm_obj(), on ? 6 : 0);
    for (k = 0; k < 1000 && GUI_MODE != (on ? AC_LV : 1); k++) if (!sw_wait(10)) return 0;
    return k < 1000 && sw_wait(on ? 1300 : 400);
}
static int sdiv(int a, int b)                     /* rounded */
{
    u32 n = (u32)(a < 0 ? -a : a), d = (u32)(b < 0 ? -b : b), q = d ? udiv(n + d / 2, d) : 0;
    return (a < 0) != (b < 0) ? -(int)q : (int)q;
}
static int sw_read(int *o)                        /* leaves Live View, reads the AF sensor for 1 s, comes back: value of this place */
{
    u32 k, n = 0; int d, l = 0x7FFF;
    sw_err = "AF CAL STOPPED";
    if (!sw_lv(0)) return 0;
    for (k = 0; k < 100; k++) {
        if (a_defocus(&d) && d != l) { l = d; if (n < 64 && d < 1000 && d > -1000) ac_buf[n++] = (s16)(cal_applied() * 10 - sdiv(d * 200, 49)); }
        if (!sw_wait(10)) return 0;
    }
    if (n < 6) { sw_err = sw_nored; return 0; }
    zl_lens();
    if (!cal_same() || !zl_near(cal_mm, zl.mm)) { sw_err = "AF CAL: LENS CHANGED"; return 0; }
    *o = median(ac_buf, n);
    return sw_lv(1);
}
static u32 sw_ok(u32 p) { return p >= 0x41200000u && p < 0x48000000u && !(p & 3) ? p : 0; }
/* contrast (horizontal) and brightness of up to 35 windows, as the USB remote control measures them: sets the windows up,
 * waits for two frames. Only while Live View runs. */
#define fw_af_meas ((u32 (*)(u32, u32 *, u32 *))0x404CFD00)
#define fw_af_area ((void (*)(u32))0x4060FB40)          /* hands the AF area over; the remote control calls it first */
/* the big live view service [0x412589C0 + 4] (not the GUI's one from lv_service()). 0 = usable, else what is wrong */
static u32 sw_lvs(u32 c, u32 *o)
{
    u32 l = *(volatile u32 *)0x412589C4u; u8 *g = lv_service();
    if (!g || g[0xC] != 2 || GUI_MODE != AC_LV) return 1;
    if (!ram_obj(l, 0x40D6FB34u)) return 2;
    if (*(volatile u32 *)(l + 0xDB5C) != c) return 3;
    if (!sw_ok(*(volatile u32 *)(l + 0xDB2C)) || !sw_ok(*(volatile u32 *)(l + 0xDB50))) return 4;
    if (*(volatile u8 *)(l + 0xDD74) >= 11) return 5;          /* the camera asserts on that */
    *o = l;
    return 0;
}
static int sw_meas(u32 c, u32 *h)                 /* average of 3, all windows */
{
    static u32 a[35], b[35]; u32 k, i, l, n;
    sw_err = "AF CAL: NO CONTRAST VALUE";
    if (sw_lvs(c, &l)) return 0;
    fw_af_area(l);
    n = *(volatile u16 *)(c + 0x90);
    if (!*(volatile u32 *)(c + 0x7C) || !n || n > 35) return 0;
    *h = 0;
    for (k = 0; k < 3; k++) {
        fw_af_meas(c, a, b);
        for (i = 0; i < n; i++) *h += a[i] >> 2;
        if (sw_key()) { sw_err = "AF CAL STOPPED"; return 0; }
    }
    return *h != 0;
}
static void sw_line(const char *t)
{
    const char *op[4] = { "MED_fopen", "C:\\K1\\ACSWEEP.TXT", "a", 0 };
    const char *pu[3] = { "MED_fputs", t, 0 };
    const char *cl[2] = { "MED_fclose", 0 };
    if (fw_med_fopen(3, op) != 0) { op[2] = "w"; if (fw_med_fopen(3, op) != 0) return; }
    fw_med_fputs(2, pu);
    fw_med_fclose(1, cl);
}
static void sw_log(const char *a, u32 n, const int *v)
{
    static char t[440]; u32 i = cfg_put(t, a), k;
    for (k = 0; k < n; k++) { t[i++] = ' '; if (v[k] < 0) t[i++] = '-'; i += num((u32)(v[k] < 0 ? -v[k] : v[k]), t + i); }
    t[i++] = '\r'; t[i++] = '\n'; t[i] = 0;
    sw_line(t);
}
static int sw_move(u32 c, int n)                 /* in parts: one order has a limit */
{
    while (n) { int m = n > 300 ? 300 : n < -300 ? -300 : n; if (!af_move(c, m)) { sw_err = "AF CAL: FOCUS BLOCKED"; return 0; } n -= m; }
    return 1;
}
/* scale: back in parts until the lens has really moved twice (the first pulses only take up the play) */
static int sw_scale(u32 c, int *v, int *u)
{
    int v0, a, b, n = 20, k, m, d, last = 0, moved = 0;
    if (!sw_read(&v0)) return 0;
    a = v0;
    for (k = 0; k < 9; k++) {
        if (!sw_move(c, -n)) return 0;
        if (!sw_wait(100)) return 0;
        if (!sw_read(&b)) { if (sw_err == sw_nored) sw_err = sw_fast; return 0; }      /* far out of focus */
        { int g[3]; g[0] = -n; g[1] = b; g[2] = v0; sw_log("scale", 3, g); }
        m = a > b ? a - b : b - a;
        d = sdiv((a - b) * 100, n);
        if (m >= 25 && (d < 0 ? -d : d) > (sw_rate < 0 ? -sw_rate : sw_rate)) sw_rate = d;
        if (m >= 100 && sdiv(m * 100, n) > SW_FAST) { if (sw_move(c, n)) sw_err = sw_fast; return 0; }
        /* twice the same way: a fast drive moves by some steps to and fro after small moves */
        if (m >= 25 && (last < 0 ? -last : last) >= 10 && (last < 0) == (a < b)) { *u = sdiv((a - b) * 100, n); *v = b; return *u != 0; }
        if (m >= 10) moved = 1;
        if (m >= 10 && !(last && (last < 0) != (a < b))) { n = sdiv(n * 50, m); if (n < 10) n = 10; if (n > 200) n = 200; } else n = n < 60 ? 2 * n : 120;
        last = a - b; a = b;
    }
    sw_err = moved ? sw_fast : "AF CAL: FOCUS STUCK";
    return 0;
}
/* centre of the part of the curve above 40 % of its height, in 1/100 place; 0: no peak; -1 - k: cut off at an
 * end, highest at place k. *w: half its width */
static int sw_peak(int *w)
{
    u32 k, m = 0, lo = 0xFFFFFFFFu, hi = 0, t, a, b, q = 0, s = 0;
    for (k = 0; k < SW_N; k++) { if (sw_s[k] < lo) lo = sw_s[k]; if (sw_s[k] > hi) { hi = sw_s[k]; m = k; } }
    if (hi - lo < hi / 50) return 0;                          /* less than 2 % */
    t = lo + (hi - lo) / 5 * 2;
    for (a = m; a && sw_s[a - 1] > t; a--) ;
    for (b = m; b + 1 < SW_N && sw_s[b + 1] > t; b++) ;
    if (!a || b + 1 >= SW_N) return -(int)m - 1;              /* cut off at an end */
    if (b - a < 2) return 0;
    for (k = a; k <= b; k++) { u32 x = udiv(sw_s[k] - t, (hi - t) / 1000 + 1); s += x; q += x * (k - a); }
    *w = (int)(b - a) * 50 + 50;
    return (int)(a * 100 + udiv(q * 100 + s / 2, s));
}
static const char *sw_go(void)
{
    u32 c = fw_cafs, k, l;
    int v, u, vs, cen, half = 210, play = -1, g, n, st, v1, p, w, i, stood, tr = 0;
    if (!sw_lv(1)) return "AF CAL: NO LIVE VIEW";
    if (!ac_cdaf()) return "AF CAL: LV AF BUSY";
    for (k = 0; k < 1200 && !ac_hit; k++) if (!sw_wait(10)) return "AF CAL STOPPED";
    ac_cdaf_end();
    if (k >= 1200) return "AF CAL: LV AF NO ANSWER";
    if (!sw_wait(300)) return "AF CAL STOPPED";
    if (fw_lensmot(*(volatile u32 *)(c + 0x74))) return sw_fast;
    if ((i = (int)sw_lvs(c, &l)) != 0) { sw_log("check", 1, &i); return "AF CAL: CHECK FAILED"; }
    if (!sw_read(&cen) || !sw_scale(c, &v, &u)) return sw_err;
    if (u > SW_FAST || u < -SW_FAST) return sw_fast;
    while (tr++ < 7) {
        /* to the start, "half" before the centre (in the direction of positive pulses), play taken up */
        i = u < 0 ? -1 : 1;
        vs = cen - i * half;
        g = play < 0 ? sdiv(12000, u * i) : play + sdiv(3000, u * i);
        if (g > 140 && play < 0) g = 140;
        if (g < 10) g = 10;
        stood = vs - sdiv(g * u, 100);
        if (!sw_move(c, sdiv((vs - v) * 100, u) - g)) return sw_err;
        if (!sw_wait(60)) return "AF CAL STOPPED";
        if (!sw_move(c, g)) return sw_err;
        for (k = 0; ; k++) {
            if (!sw_wait(100) || !sw_read(&v)) return sw_err;
            if (play < 0) {                                   /* the way it hasn't moved is the play */
                n = sdiv((v - stood) * 100, u);
                if (n < sdiv(1000, u * i) && k < 4) { if (!sw_move(c, g < 100 ? g : 100)) return sw_err; g += g < 100 ? g : 100; continue; }
                play = n < g ? g - n : 0;
            }
            n = sdiv((vs - v) * 100, u);                      /* pulses still to the start */
            if (n < sdiv(2000, u * i) || k >= 6) break;
            if (!sw_move(c, n)) return sw_err;
        }
        n = sdiv((cen + i * half - v) * 100, u);
        st = sdiv(n, SW_N - 1);
        { int q[6]; q[0] = cen; q[1] = half; q[2] = u; q[3] = play; q[4] = v; q[5] = st; sw_log("sweep: centre half u play start step", 6, q); }
        if (st < 7) return sw_fast;
        for (k = 0; k < SW_N; k++) {
            if (k && !sw_move(c, st)) return sw_err;
            if (!sw_wait(60) || !sw_meas(c, &sw_s[k])) return sw_err;
        }
        if (!sw_read(&v1)) return sw_err;
        n = sdiv((v1 - v) * 100, st * (SW_N - 1));
        sw_log("h", SW_N, (int *)sw_s);
        p = sw_peak(&w);
        { int q[4]; q[0] = v1; q[1] = n; q[2] = p; q[3] = w = p > 0 ? w : 0; sw_log("end u peak width", 4, q); }
        if (sdiv(n * 10, u) < 6 || sdiv(n * 10, u) > 15) return "AF CAL: UNEVEN DRIVE";
        u = n; i = v; v = v1;
        if (p == 0) return "AF CAL: NO CLEAR PEAK";
        if (p < 0) { cen = i + sdiv((-1 - p) * (v1 - i), SW_N - 1); continue; }      /* again around the highest place */
        cen = i + sdiv(p * (v1 - i), (SW_N - 1) * 100);
        half = sdiv(w * 2 * (v1 > i ? v1 - i : i - v1), (SW_N - 1) * 100);
        if (half < 60) half = 60;
        n = sdiv((u < 0 ? -u : u) * 92, 100); if (half < n) half = n;      /* steps of 8 pulses or more */
        if (half > 210) half = 210;
        ac_d[ac_r] = 0; ac_x[ac_r++] = (s16)cen;
        ac_fit();
        if (ac_se < 2) ac_se = 2;                             /* two like values are luck */
        if (ac_r >= 5 || (ac_r >= 3 && ac_se <= 4 && ac_used >= 3)) return 0;
        ac_say();
    }
    return "AF CAL: NO CLEAR PEAK";
}
static int sw_can(void)                           /* lens focused by the camera's motor */
{
    u32 c = fw_cafs;
    return sw_ok(c) && zl.ser < SER_MOT;
}
static void sw_run(void)                          /* in one go, about 80 s; everything else of the mod waits */
{
    const char *t; u32 k;
    ac_say(); cal_beep(1);
    { int v[4]; v[0] = zl.ser; v[1] = zl.id; v[2] = zl.mm; v[3] = cal_applied(); sw_log("lens", 4, v); }
    t = sw_go();
    if (t == sw_fast && (GUI_MODE != AC_LV || sw_lv(0))) { sw_line(t); sw_line("\r\n");
        k = (u32)(sw_rate < 0 ? -sw_rate : sw_rate); if (k < 300) k = 300;
        ac_away = (s16)udiv(15000, k); if (ac_away < 15) ac_away = 15;      /* ~15 steps; 200 pulses are 180 steps on the 100 macro */
        ac_round(); return;
    }
    if (t) { sw_line(t); sw_line("\r\n"); ac_leave(t); } else ac_finish();
}

/* ---- saved lenses: the camera's Apply One table (S+0x618 count, 10-byte entries {series, id, 1, value,
 * recency}), shown in our menu. A value is changed as the camera's AF Fine Adjustment screen does it:
 * the entry's series/id into S's lens key, 0x4063D784(S, 1, value) (updates S and the common copy, makes
 * it the most recent), then the mounted lens key back. The camera has no per-lens delete; it is done
 * with the setters the USB vendor command "set AF adjust table" uses (0x4063DC80 table, 0x4063DC18 count,
 * both copies): entry removed, later ones moved up, recency numbers above it lowered (as 0x406526A8 does).
 * Then 0x4063DAE0 (mounted lens value -> S+0x612) and the notify 0x4062687C as for the write row. */
#include "lensnames.h"
#define LL_ROWS 7
#define LL_DEL  (-99)
static u8 ll_on, ll_n, ll_sel, ll_top, ll_st, ll_mnt;   /* ll_st: 0, 1 asked, 2 done, 3 refused; ll_mnt = index + 1 */
static s16 ll_val;                /* pending value of the selected entry (LL_DEL: delete) */
static u16 ll_e[100];
static u32 ll_t;
static const char *ll_err;
static char *ll_txt;              /* K1\LENSNAME.TXT */
static void ll_load(void)
{
    u32 s1 = afa_s1(), i, ms, mi;
    ll_n = 0; ll_mnt = 0;
    if (!s1) return;
    afa_mount_key(s1, 0);
    ms = *(volatile u8 *)(s1 + 0x46B4); mi = *(volatile u16 *)(s1 + 0x46B6);
    i = fw_afa_count(s1);
    ll_n = (u8)(i > 20 ? 20 : i);
    fw_afa_tbl(s1, ll_e);
#ifdef EMU_LL_FILL        /* emulator test: fill the table through the camera's own store */
    if (ll_n < 3) {
        static const u16 f[] = { 4, 12, 3, 8, 64, -5, 8, 62, 12, 7, 243, 15, 4, 24, -2, 5, 10, 0, 8, 66, 7, 4, 39, -1, 7, 58, 18, 9, 77, -20 };
        for (i = 0; i < sizeof(f) / sizeof(f[0]); i += 3) {
            *(volatile u8 *)(s1 + 0x46B4) = (u8)f[i]; *(volatile u16 *)(s1 + 0x46B6) = f[i + 1];
            fw_afa_store(s1, 1, (s16)f[i + 2]);
        }
        afa_mount_key(s1, 0);
        i = fw_afa_count(s1); ll_n = (u8)(i > 20 ? 20 : i);
        fw_afa_tbl(s1, ll_e);
    }
#endif
    for (i = 0; i < ll_n; i++) if (ms > 2 && ll_e[i * 5] == ms && ll_e[i * 5 + 1] == mi) ll_mnt = (u8)(i + 1);
    if (ll_sel >= ll_n) ll_sel = ll_n ? ll_n - 1 : 0;
    ll_val = (s16)ll_e[ll_sel * 5 + 3];
}
static void ll_open(void)
{
    int n;
    if (!ll_txt) ll_txt = (char *)fw_pool_alloc(*(u32 *)0x412011C4u, 0x6030, 0, 0);
    if ((u32)ll_txt < 0x40000000u) ll_txt = 0;
    else if ((n = fw_readfile("C:\\K1\\LENSNAME.TXT", ll_txt, 0x6030)) <= 0) ll_txt[0] = 0;
    ll_on = 1; ll_st = 0; ll_top = 0;
    ll_load();
    if (ll_mnt) ll_sel = ll_mnt - 1;
    ll_val = (s16)ll_e[ll_sel * 5 + 3];
}
static void zl_open(void) { ll_open(); ll_on = 2; zl_lens(); zl_sel = 0; zl_ask = 0; }
static int rdnum(const char **p)
{
    const char *s = *p;
    int v = 0, k = 0;
    while (*s == ' ' || *s == '\t') s++;
    while (*s >= '0' && *s <= '9') { v = v * 10 + *s++ - '0'; k++; }
    *p = s;
    return k ? v : -1;
}
static void ll_name(u32 ser, u32 id, char *o, u32 max)   /* user name, built-in name or "" */
{
    const char *s = ll_txt, *n = 0;
    u32 i = 0;
    while (s && *s && !n) {          /* lines "series id name"; others ignored */
        const char *l = s;
        if (rdnum(&l) == (int)ser && rdnum(&l) == (int)id && (*l == ' ' || *l == '\t')) { while (*l == ' ' || *l == '\t') l++; n = l; }
        while (*s && *s != '\n') s++;
        if (*s) s++;
    }
    for (s = lens_names; !n && *s; s += 2, s += tlen(s) + 1)
        if ((u8)s[0] == ser && (u8)s[1] == id) n = s + 2;
    while (n && *n && *n != '\r' && *n != '\n' && i < max) o[i++] = *n++;
    o[i] = 0;
}
static void ll_step(int d)
{
    int v = ll_val;
    if (!ll_n) return;
    if (v == LL_DEL) { if (d > 0) v = -CAL_MAX; }
    else { v += d; if (v > CAL_MAX) v = CAL_MAX; if (v < -CAL_MAX) v = LL_DEL; }
    ll_val = (s16)v; ll_st = 0;
}
static const char *ll_apply(u32 i, int v)
{
    u32 s1 = afa_s1(), n, ser = ll_e[i * 5], id = ll_e[i * 5 + 1], j;
    u16 t[100];
    int old = (s16)ll_e[i * 5 + 3];
    if (!s1) return "camera not ready";
    n = fw_afa_count(s1);
    fw_afa_tbl(s1, t);
    if (i >= n || n > 20 || t[i * 5] != ser || t[i * 5 + 1] != id) return "list changed";
    cal_log("llens", (int)ser, (int)id);
    if (v == LL_DEL) {
        u32 x = t[i * 5 + 4];
        for (j = 0; j < n; j++) if (t[j * 5 + 4] > x) t[j * 5 + 4]--;
        for (j = i * 5; j + 5 < n * 5; j++) t[j] = t[j + 5];
        for (j = (n - 1) * 5; j < n * 5; j++) t[j] = 0;
        fw_afa_tblset(s1, t, 0xFF);
        fw_afa_cntset(s1, n - 1, 0xFF);
    } else {
        *(volatile u8 *)(s1 + 0x46B4) = (u8)ser; *(volatile u16 *)(s1 + 0x46B6) = (u16)id;
        fw_afa_store(s1, 1, v);
    }
    afa_mount_key(s1, 1);             /* the mounted lens's key and value back */
    resume_camera();
    fw_af_apply(HELPER);
    pause_camera();
    cal_refresh();
    if (v == LL_DEL) cal_log("ldelete", old, (int)n - 1); else cal_log("lwrite", v, old);
    cal_log("applied", cal_applied(), cal_mode);
    return 0;
}
static void ll_ok(void)              /* first press asks, a second one within 5 s writes / deletes */
{
    u32 t = MS_NOW - ll_t;
    if (!ll_n || ll_val == (s16)ll_e[ll_sel * 5 + 3]) return;
    if (ll_st == 1 && t < 400) return;
    if (ll_st != 1 || t > 5000) { ll_st = 1; ll_t = MS_NOW; return; }
    ll_err = ll_apply(ll_sel, ll_val);
    ll_st = ll_err ? 3 : 2;
    if (ll_err) cal_log("refused", ll_val, 0); else ll_err = ll_val == LL_DEL ? "deleted" : "written";
    ll_load();
}
static void ll_move(int d)
{
    if (!ll_n) return;
    ll_sel = (u8)(d < 0 ? (ll_sel ? ll_sel - 1 : ll_n - 1) : (ll_sel + 1 < ll_n ? ll_sel + 1 : 0));
    ll_val = (s16)ll_e[ll_sel * 5 + 3]; ll_st = 0;
}

/* menu model: tabs of items; an item is an id handled by change() / item_value() */
#define TABS 5
static const char *const tab_name[TABS] = { "lens", "exposure", "focus", "AF tune", "setup" };
static const u8 tab_items[TABS][6] = { { IT_LENS, IT_FOCAL, IT_AV, IT_NONE }, { IT_ETTR, IT_ETPR, IT_ETS, IT_ISO, IT_NONE }, { IT_FACE, IT_FZ, IT_PK, IT_NONE },
    { IT_CAL, IT_RES, IT_SET, IT_FOC, IT_NONE }, { IT_WH, IT_USB, IT_BACK, IT_ABOUT,
#ifdef VFLOG
    IT_VFL,
#endif
    IT_NONE } };
static const char *const item_name[44] = { "profile", "focal length", "Av exposure", "zoom to point", "focus peaking", "calibrate", "result", "save value", "version", "lens profiles", "patches", "saved lenses", "lowest ISO", "ETTR", "ettr state", "ettr calls", "max brighten", "ETTR limits", "max darken", "safety margin", "save settings", "restore settings", "undo restore", "save AF values", "restore AF values", "undo AF restore", "backup", "LV text", "zoom points", "default value", "USB mode", "setting dial", "ignore small", "vf log", "protect", "position", "function", "group", "stored values", "point on face", "next face", "about", "SR focal length", "shutter count" };
#define KEYS_HELP "Hold Lock 1.5 s to open. Front dial: tab. Up/down: item. Rear dial or left/right: value. OK: run/confirm. Half-press, MENU, INFO or Lock close."
static const char *const item_help[44] = {
    "Lens profile from K1\\LENSES.TXT: name in the pictures (EXIF), max aperture, and the Shake Reduction focal length.",
    "Focal length for Shake Reduction and EXIF. Zoom profiles (24-105mm in the name) step through the zoom range.",
    "Av mode with a K/M lens (S profile): the lens stops down to its ring at the release and the shutter time is lengthened.",
    "Zoom in review and playback opens at the focus point: LV AF frame or the selected viewfinder AF point.",
    "How Live View focus peaking (camera menu: Contrast Detection AF > Focus Peaking) shows edges: blinking or steady.",
    "Tripod, flat target at 50x focal length, wide open, centre point, good light. Automatic: lever AF, OK, hands off for 1-2 minutes. By hand (left/right), 3 rounds: LV, focus, lever MF, leave LV, half-press 3x.",
    "Automatic: the best value and how sure it is. By hand: how far the viewfinder AF is from the Live View focus, in steps, with the spread between rounds; under 0.5: nothing to change, a spread over 1: repeat.",
    "The value in use now. After a calibration the measured one: left/right chooses whole lens (all focal lengths, in the camera) or, for a zoom, only this focal length (zoom point). OK twice saves. * = beyond the camera menu's +-10.",
    KEYS_HELP,
    "Lenses and groups read from K1\\LENSES.TXT when the camera was switched on.",
    "The mod's changes to the running firmware: installed 10-15 s after switching on, paused while this menu is open. Nothing is flashed. Stopped: switch off and on.",
    "The camera's AF Fine Adjustment values per lens (Apply One, up to 20). OK or right: open the list, to change or delete the value of any lens in it.",
    "Lowest ISO the dial offers. 80 is the sensor's real floor (a little more highlight room). 50, 64, 70 add exposure without lower gain: like ISO 80 shot brighter, less highlight room. Auto ISO stays at 100+.",
    "Exposes to the right: the brightest part just below clipping, within the ETTR limits (below). Live View (stills, movie), viewfinder (status screen: ETTR) or both. P/Sv/Tv/Av/TAv. Exposure compensation adds on top.",
    "",
    "",
    "How much brighter than normal metering ETTR may go: +1 to +5 EV.",
    "OK or right: how much brighter or darker ETTR may go, safety margin, small highlights, LV text. MENU, INFO or Lock: back.",
    "How much darker than normal metering ETTR may go for highlights: -1 to -6 EV. Brighter highlights clip.",
    "Distance kept below raw clipping (0.1 to 1.0 EV). Light sources smaller than a metering cell (lamps, reflections) still clip.",
    "Saves the camera's settings (Custom 1-24 and 26, buttons, dials, AF, display, language, dates ...; also U1-U5) to K1\\SETTINGS.TXT, and a full copy to SETFULL.TXT (private: may hold name and Wi-Fi password). OK twice, then wait for \"saved\".",
    "Puts the saved settings back. OK shows how many differ, OK again restores. The present ones go to K1\\SETUNDO.TXT first. Switch off and on afterwards. Not AF adjustment, names, Wi-Fi.",
    "Puts back the settings from before the last restore. OK shows how many differ, OK again does it. Switch off and on afterwards.",
    "Saves AF Fine Adjustment to K1\\AFTUNE.TXT: all lenses, the Apply All value and Off/All/One (also of U1-U5). OK twice. These values belong to this body: not for another camera.",
    "Puts the saved AF Fine Adjustment back; the camera's present list is replaced. OK shows how many differ, OK again restores. The present one goes to K1\\AFUNDO.TXT first. Only for this body.",
    "Puts back the AF Fine Adjustment from before the last restore. OK shows how many differ, OK again does it.",
    "OK or right: save and restore the camera's settings and the AF Fine Adjustment on the card. MENU, INFO or Lock: back.",
    "The ETTR value in Live View: off, always, or for 2 or 5 seconds when ETTR starts and when the shift has moved by 1/3 EV or more.",
    "For zooms: AF adjustment values at up to 6 focal lengths for the mounted lens, kept in K1\\AFZOOM.TXT. OK or right: open.",
    "The camera's Apply All value. With Apply One it is used for every lens that has no value of its own, also manual ones: a starting value for this body. It is not added to the saved lenses' values.",
    "What the camera is on the USB cable, as in its own menu: MSC = card reader, PTP = tethering (K-1 Mother). Used the next time the cable is plugged in.",
    "What the setting dial does at each position of the function dial. OK or right: open.",
    "Viewfinder: bright spots up to this share of the metering area (lamps, sun, reflections) may clip and don't darken the picture. Off: the brightest metering cell decides.",
#ifdef VFLOG
    "Test: metering data of up to 16 viewfinder shots, kept in memory. OK writes them to a new file K1\\VF1_xxxx.TXT and clears them. Switching off loses what isn't written.",
#else
    "",
#endif
    "What ETTR keeps from clipping. All colours: red, green and blue in the RAW file. Red, green, blue: only that one. Brightness: the whole; strong colours may clip.",
    "Position of the function dial. The page opens with the one it is at now.",
    "Setting dial at this position: camera = as stock, nothing = clicks do nothing. Two-value settings change over on every click.",
    "Lens group: the [name] lines in K1\\LENSES.TXT. The profile row steps through its lenses only; all = every lens.",
    "AF Fine Adjustment kept in the camera: per lens, per focal length of a zoom, and the default for all other lenses. OK or right: open.",
    "Viewfinder, AF area Select, good light: while metering, the point nearest to a face (or eye) is chosen, also for manual lenses. Your own point comes back when the face is gone.",
    "",
    "Version, shutter count, lens profiles, Shake Reduction focal length and patch status. OK or right: open.",
    "Focal length for Shake Reduction. AF lens: its own. Other lenses: the lens profile's, about a second after this menu closes; Input Focal Length in the camera's menu follows. Profile none: what is set there.",
    "How often the shutter was released, from the camera's own counter." };
#define LL_HELP "Up/down: lens (| = mounted). Left/right or rear dial: value; below -30: delete. OK twice: write. MENU, INFO, Lock: back; half-press: close."
static const u8 es_items[7] = { IT_ETX, IT_ETDN, IT_ETMG, IT_ETIG, IT_ETTX, IT_NONE };
static const u8 bk_items[7] = { IT_SAVE, IT_REST, IT_UNDO, IT_AFSV, IT_AFRS, IT_AFUN, IT_NONE };
static const u8 wh_items[3] = { IT_WPOS, IT_WFUN, IT_NONE };
static const u8 grp_items[5] = { IT_GRP, IT_LENS, IT_FOCAL, IT_AV, IT_NONE };    /* tab lens with groups in the file */
static const u8 sto_items[4] = { IT_LL, IT_ZOOM, IT_OTH, IT_NONE };
static const u8 abt_items[6] = { IT_VER, IT_CNT, IT_LP, IT_SRF, IT_PATCH, IT_NONE };
static const u8 *const pages[5] = { es_items, bk_items, wh_items, sto_items, abt_items };
static const u8 page_it[5] = { IT_ETS, IT_BACK, IT_WH, IT_FOC, IT_ABOUT };      /* the row that opens it */
static const u8 *cur_items(void) { return es_on ? pages[es_on - 1] : !tab && ngrp ? grp_items : tab_items[tab]; }
/* rows without effect now are shown dim (they can still be set): why, else 0 */
static const char *row_idle(u32 id)
{
    if (id == IT_AV && (cur_lens < 0 || lenses[cur_lens].type != 'S')) return "Not used now: only for an S profile (K/M lens). ";
    if (id == IT_FOCAL && cur_lens < 0) return "Not used now: no lens profile chosen. ";
    if ((id == IT_ETPR || id == IT_ETS) && !et_on && !vf_set) return "Not used now: ETTR is off. ";
    if (id == IT_ETIG && !vf_set) return "Not used now: ETTR isn't on for the viewfinder. ";
    if (id == IT_ETTX && !et_on) return "Not used now: ETTR isn't on for Live View. ";
    return 0;
}
static u32 nrows(void) { const u8 *it = cur_items(); u32 n = 0; while (n < 6 && it[n] != IT_NONE) n++; return n; }
static u32 steps10(int u, char *o, int sign)   /* units (2 per step) -> "+0.5" ("0.1" without sign) */
{
    u32 i = 0, a = (u32)(u < 0 ? -u : u), t = a * 5;
    if (sign) o[i++] = u < 0 ? '-' : '+';
    i += num(t / 10, o + i); o[i++] = '.'; o[i++] = (char)('0' + t % 10);
    return i;
}
/* setting dial ("wheel"): the function dial's positions, code of each (0x4062F868), and what the wheel can do there */
static const char wh_pname[10][6] = { "empty", "+/-", "ISO", "CH/CL", "BKT", "HDR", "grid", "SR", "crop", "Wi-Fi" };
static const u8 wh_code[10] = { 0xF, 0xB, 3, 7, 5, 1, 9, 0xD, 0xC, 0xE };
static const u8 wh_it[WH_FN] = { IT_NONE, IT_NONE, IT_ETTR, IT_ETPR, IT_USB, IT_LENS, IT_FOCAL, IT_AV, IT_PK, IT_ISO, IT_GRP, IT_FACE, IT_FNXT };   /* the index is saved */
static const char *wh_fname(u32 f) { return f >= WH_FN || !f ? "camera" : f == 1 ? "nothing" : item_name[wh_it[f]]; }
static int wh_fd; static void fc_step(int d, char *t); static void lc_wrap(u32 lock);
static void item_value(u32 id, char *t)
{
    const struct lens *l = cur_lens >= 0 ? &lenses[cur_lens] : 0;
    u32 i = 0;
    switch (id) {
    case IT_LENS:
        { const char *n = l ? l->name : "none"; while (n[i] && i < 26) { t[i] = n[i]; i++; } } break;
    case IT_FOCAL:
        if (l && cur_fl) { i = num(cur_fl % 10000, t); t[i++] = 'm'; t[i++] = 'm'; if (l->zmin) { t[i++] = ' '; t[i++] = '<'; t[i++] = '>'; } }
        else { t[i++] = '-'; t[i++] = '-'; }
        break;
    case IT_AV: { const char *v = av_mode ? "on" : "off"; while (v[i]) { t[i] = v[i]; i++; } } break;
    case IT_FZ: { const char *v = fz_off ? "off" : "on"; while (v[i]) { t[i] = v[i]; i++; } } break;
    case IT_CAL: { const char *v = cal_run ? "stop" : ac_hand ? "by hand" : "automatic"; while (v[i]) { t[i] = v[i]; i++; } } break;
    case IT_RES:
        if (cal_run) {
            t[i++] = 'R'; i += num(cal_nr + 1, t + i); t[i++] = '/'; i += num(CAL_ROUNDS, t + i);
            t[i++] = ' '; t[i++] = 'P'; i += num(cal_np, t + i);
        } else if (cal_have && ac_auto) {
            i = ac_text(t); i += cfg_put(t + i, ", "); i += num(ac_used, t + i); i += cfg_put(t + i, " rounds");
        } else if (cal_have) {
            const char *v = " step (spread ";       /* in steps: 2 units = 1 step, shown to 0.1 */
            i += steps10(cal_d, t, 1); while (*v) t[i++] = *v++;
            i += steps10(cal_spread, t + i, 0); t[i++] = ')';
        } else { t[i++] = '-'; }
        break;
    case IT_SET:
        if (!cal_have || cal_run) {
            const char *v = cal_mode == 1 ? " (apply all)" : cal_mode == 2 ? " (apply one)" : " (off)";
            i += (u32)snum(cal_applied(), t); while (*v) t[i++] = *v++;
        } else if (afw_st == 3) { const char *v = afw_err; while (*v) t[i++] = *v++; }
        else {
            i = cfg_put(t, afw_st == 1 ? "OK again: " : "");
            i += (u32)snum(cal_sug, t + i);
            if (cal_sug > 10 || cal_sug < -10) t[i++] = '*';
            if (afw_st == 2) i += cfg_put(t + i, " saved");
            i += cfg_put(t + i, afw_zoom ? " at " : " whole lens");
            if (afw_zoom) { i += num(cal_mm, t + i); i += cfg_put(t + i, " mm"); }
            if (!afw_st) { i += cfg_put(t + i, " (now "); i += (u32)snum(cal_applied(), t + i); t[i++] = ')'; }
        }
        break;
    case IT_VER: { const char *v = "K-1 MOD " K1MOD_VERSION "  fw 2.51"; while (*v) t[i++] = *v++; } break;
    case IT_LP: i = num(nlens, t); { const char *v = " loaded"; while (*v) t[i++] = *v++; }
        if (ngrp) { i += cfg_put(t + i, ", "); i += num(ngrp, t + i); i += cfg_put(t + i, ngrp == 1 ? " group" : " groups"); } break;
    case IT_SRF: {
        int k;
        if (af_lens()) {                 /* the block's value is only for lenses without contacts */
            zl_lens();
            if (zl.ser >= 3 && zl.mm) { i = num(zl.mm, t); i += cfg_put(t + i, " mm "); }
            i += cfg_put(t + i, "(from the lens)"); break;
        }
        k = sr_sent();
        if (k < 0) { t[i++] = '-'; break; }
        i = num(sr_fl[k], t); i += cfg_put(t + i, " mm");
        if (sr_want && sr_want != k + 1) { i += cfg_put(t + i, " (soon "); i += num(sr_fl[sr_want - 1], t + i); i += cfg_put(t + i, ")"); }
        } break;
    case IT_CNT: {          /* ReleaseCounterInformation: u32 at [0x4126F8C4 + 0x30] (reader 0x402530D8) */
        u32 p = *(volatile u32 *)0x4126F8F4u;
        if (p < 0x41200000u || p >= 0x48000000u || (p & 3)) t[i++] = '-'; else i = num(*(volatile u32 *)p, t);
        } break;
    case IT_PATCH: {        /* "installed  mf A/B sa N" (test counters) or "stopped N ERROR" */
        const char *v = !hooks_on ? (polls < INSTALL_POLLS ? "waiting" : "installing") : inst_err ? "stopped " : "installed";
        while (*v) t[i++] = *v++;
        if (inst_err) { i += num(inst_step, t + i); t[i++] = ' '; v = inst_err; while (*v && i < 38) t[i++] = *v++; }
    } break;
    case IT_LL: { u32 s1 = *(volatile u32 *)0x4126F8C8u, c = s1 >= 0x41200000u && s1 < 0x48000000u && !(s1 & 3) ? *(volatile u16 *)(s1 + 0x618) : 0; i = num(c > 20 ? 20 : c, t); t[i++] = ' '; t[i++] = '>'; } break;
    case IT_PK: { const char *v = pk_steady ? "steady" : "blink"; while (v[i]) { t[i] = v[i]; i++; } } break;
    case IT_ETTR: i = cfg_put(t, vf_set ? et_on ? "LV + viewfinder" : "viewfinder" : et_on ? "Live View" : "off"); break;
    case IT_ETX: i = (u32)snum(et_bmax() / 256, t); t[i++] = ' '; t[i++] = 'E'; t[i++] = 'V'; break;
    case IT_ETDN: i = (u32)snum(et_bmin() / 256, t); t[i++] = ' '; t[i++] = 'E'; t[i++] = 'V'; break;
    case IT_ETMG: { u32 m = (u32)et_mtenth(); t[i++] = (char)('0' + m / 10); t[i++] = '.'; t[i++] = (char)('0' + m % 10); t[i++] = ' '; t[i++] = 'E'; t[i++] = 'V'; } break;
    case IT_ETS: t[i++] = '>'; break;
    case IT_BACK: t[i++] = '>'; break;
    case IT_USB: i = usb_name(t); break;
    case IT_GRP: {
        u32 k, n = 0;
        for (k = 0; k < nlens; k++) n += (u32)lens_shown((int)k);
        i = cfg_put(t, cur_grp ? grp_name[cur_grp - 1] : ngrp ? "all" : "none"); t[i++] = ' '; t[i++] = '('; i += num(n, t + i); t[i++] = ')';
        } break;
    case IT_FOC: case IT_WH: case IT_ABOUT: t[i++] = '>'; break;
    case IT_FACE: i = cfg_put(t, fc_on ? "on" : "off"); break;
    case IT_FNXT: fc_step(wh_fd, t); return;
    case IT_WPOS: i = cfg_put(t, wh_pname[wh_pos]); break;
    case IT_WFUN: i = cfg_put(t, wh_fname(wh_map[wh_pos])); break;
    case IT_ETPR: { static const char x[5][12] = { "brightness", "all colours", "red", "green", "blue" }; i = cfg_put(t, x[et_prot()]); } break;
    case IT_ETIG: { static const char x[5][6] = { "off", "0.2 %", "0.5 %", "1 %", "2 %" }; i = cfg_put(t, x[et_ign()]); } break;
#ifdef VFLOG
    case IT_VFL: if (cfg_msg[6][0]) { i = cfg_put(t, cfg_msg[6]); if (!vf_n) break; t[i++] = ' '; t[i++] = ' '; } i += num(vf_n, t + i); i += cfg_put(t + i, " >"); break;
#endif
    case IT_ZOOM: { u32 k, c = 0; for (k = 0; k < zp_n; k++) if (zp[k].ser == zl.ser && zp[k].id == zl.id) c++; if (c) { i = num(c, t); t[i++] = ' '; } t[i++] = '>'; } break;
    case IT_OTH: { u32 s1 = afa_s1(); if (s1) i = (u32)snum((s16)fw_afa_all(s1), t); if (cal_mode != 2) i += cfg_put(t + i, cal_mode ? " (apply all: every lens)" : " (off)"); } break;
    case IT_ETTX: { static const char x[4][7] = { "off", "2 s", "5 s", "always" }; const char *v = x[et_tmode()]; while (v[i]) { t[i] = v[i]; i++; } } break;
    case IT_SAVE: case IT_REST: case IT_UNDO: case IT_AFSV: case IT_AFRS: case IT_AFUN: { const char *v = cfg_msg[id - IT_SAVE][0] ? cfg_msg[id - IT_SAVE] : ">"; while (v[i]) { t[i] = v[i]; i++; } } break;
    case IT_ISO: { const char *v = iso_min == 2 ? "50" : iso_min == 1 ? "80" : "100"; while (v[i]) { t[i] = v[i]; i++; } } break;
    }
    t[i] = 0;
}
static u32 ll_code(u32 i, char *t)  /* "4 12" */
{
    u32 k = num(ll_e[i * 5] % 1000, t), v = ll_e[i * 5 + 1], n = 0;
    char d[6];
    t[k++] = ' ';
    do { d[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) t[k++] = d[--n];
    t[k] = 0;
    return k;
}
static void ll_draw(void)
{
    u32 i, k;
    char t[72];
    if (!ll_n) {
        text(0, 44, 120, "no lenses saved", C_TEXT, SCR_W - 40);
        text_wrap(44, 160, SCR_W - 88, "Camera: Custom menu > AF Fine Adjustment > Apply One, or AF tune > save value.", C_DIM, 3);
    }
    if (ll_sel < ll_top) ll_top = ll_sel;
    if (ll_sel >= ll_top + LL_ROWS) ll_top = (u8)(ll_sel - LL_ROWS + 1);
    if (ll_top + LL_ROWS > ll_n) ll_top = (u8)(ll_n > LL_ROWS ? ll_n - LL_ROWS : 0);   /* after a delete */
    for (i = ll_top; i < ll_n && i < ll_top + (u32)LL_ROWS; i++) {
        int y = 112 + (int)(i - ll_top) * 34, sel_ = i == ll_sel, v = (s16)ll_e[i * 5 + 3];
        if (sel_) rect(32, y - 2, SCR_W - 64 - 16, 32, C_ACC);
        if (ll_mnt == i + 1) rect(34, y, 5, 28, sel_ ? C_DARK : C_ACC);
        ll_code(i, t);
        text(1, 46, y + 4, t, sel_ ? C_DARK : C_DIM, 130);
        ll_name(ll_e[i * 5], ll_e[i * 5 + 1], t, 30);
        text(0, 134, y, t, sel_ ? C_DARK : C_TEXT, 520);
        k = (u32)snum(v, t);
        if (v > 10 || v < -10) t[k++] = '*';
        if (sel_ && ll_val != v) {
            t[k++] = ' '; t[k++] = '>'; t[k++] = ' ';
            if (ll_val == LL_DEL) { t[k++] = 'd'; t[k++] = 'e'; t[k++] = 'l'; }
            else k += (u32)snum(ll_val, t + k);
        }
        t[k] = 0;
        text(0, SCR_W - 52 - (int)k * fnt[0].cw, y, t, sel_ ? C_DARK : C_ACC, SCR_W - 40);
    }
    if (ll_n > LL_ROWS) {                /* scroll bar */
        rect(SCR_W - 42, 110, 4, 238, C_PANEL);
        rect(SCR_W - 42, 110 + (int)udiv(238u * ll_top, ll_n), 4, (int)udiv(238u * LL_ROWS, ll_n), C_DIM);
    }
    rect(24, 364, SCR_W - 48, 1, C_DIM);
    if (ll_st == 1 && ll_n) {
        const char *v = ll_val == LL_DEL ? "OK again to DELETE " : "OK again to write ";
        k = 0; while (*v) t[k++] = *v++;
        if (ll_val != LL_DEL) { k += (u32)snum(ll_val, t + k); t[k++] = ' '; }
        k += ll_code(ll_sel, t + k); t[k++] = ' ';
        ll_name(ll_e[ll_sel * 5], ll_e[ll_sel * 5 + 1], t + k, 70 - k);
        text(1, 24, 374, t, C_ACC, SCR_W - 24);
    } else if (ll_st >= 2) text(1, 24, 374, ll_err, C_ACC, SCR_W - 24);
    else text_wrap(24, 374, SCR_W - 48, LL_HELP, C_TEXT, 4);
}
#define ZL_HELP "AF adjustment by focal length, for Apply One; in between it is interpolated. Left/right: value. OK: add, or (twice) delete a point. Calibrate at 2 or 3 focal lengths and add each result here. The focal length is read when the menu opens."
static void zl_draw(void)
{
    u8 ix[ZP_LENS];
    u32 n = zp_list(ix), i, k;
    char t[72];
    int v, m;
    if (zl.ser < 3 || !zl.mm) { text(0, 44, 120, "no AF lens mounted", C_TEXT, SCR_W - 40); return; }
    ll_name(zl.ser, zl.id, t, 36);
    if (!t[0]) { k = num(zl.ser, t); t[k++] = ' '; num(zl.id, t + k); }
    text(1, 44, 112, t, C_DIM, 430);
    k = cfg_put(t, "in use now "); snum(cal_applied(), t + k);
    text(1, 520, 112, t, C_DIM, SCR_W - 28);
    for (i = 0; i <= n; i++) {
        int y = 138 + (int)i * 30, sel_ = i == zl_sel;
        u32 c = sel_ ? C_DARK : C_TEXT;
        if (sel_) rect(32, y - 1, SCR_W - 64, 29, C_ACC);
        if (i < n) {
            k = num(zp[ix[i]].mm, t); k += cfg_put(t + k, " mm"); text(0, 60, y, t, c, 330);
            snum(zp[ix[i]].v, t); text(0, 330, y, t, sel_ ? C_DARK : C_ACC, SCR_W - 40);
        } else {
            k = cfg_put(t, "+ "); k += num(zl.mm, t + k); cfg_put(t + k, " mm"); text(0, 34, y, t, c, 330);
            v = zl_new(&m); k = (u32)snum(v, t); cfg_put(t + k, m ? "  (calibrated)" : "  (in use now)");
            text(0, 330, y, t, sel_ ? C_DARK : C_DIM, SCR_W - 40);
        }
    }
    rect(24, 364, SCR_W - 48, 1, C_DIM);
    if (zl_ask) text(1, 24, 374, "OK again to delete this point", C_ACC, SCR_W - 24);
    else text_wrap(24, 374, SCR_W - 48, ZL_HELP, C_TEXT, 4);
}
static void gfx_draw(void)
{
    u32 i, n = nrows();
    char t[360];
    rect(0, 0, SCR_W, SCR_H, C_BG);
    /* header: version, where we are, the keys that matter here */
    text(0, 24, 10, "K-1 MOD", C_ACC, 300);
    {   const char *v = es_on || ll_on ? "MENU: back" : "front dial: tab   rear dial: value";
        int x = 24 + 8 * fnt[0].cw; u32 k = cfg_put(t, K1MOD_VERSION);
        if (es_on) { k += cfg_put(t + k, "  > "); k += cfg_put(t + k, item_name[page_it[es_on - 1]]); }
        if (ll_on) { k += cfg_put(t + k, "  > "); k += cfg_put(t + k, item_name[ll_on == 2 ? IT_ZOOM : IT_LL]); }
        text(1, x, 15, t, C_DIM, SCR_W - 24 - 11 * fnt[1].cw);
        text(1, SCR_W - 24 - tlen(v) * fnt[1].cw, 15, v, C_DIM, SCR_W); }
    rect(24, 44, SCR_W - 48, 2, C_ACC);
    /* tabs */
    for (i = 0; i < TABS; i++) {
        int x = 24 + (int)i * 136, w = 128;
        if (i == tab) rect(x, 56, w, 38, C_ACC); else frame(x, 56, w, 38, C_DIM);
        text(0, x + (w - tlen(tab_name[i]) * fnt[0].cw) / 2, 62, tab_name[i], i == tab ? C_DARK : C_TEXT, x + w);
    }
    /* content */
    frame(24, 104, SCR_W - 48, 250, C_DIM);
    if (ll_on) { if (ll_on == 2) zl_draw(); else ll_draw(); gfx_show(); return; }
    for (i = 0; i < n; i++) {
        u32 id = cur_items()[i];
        int y = 116 + (int)i * 40, sel_ = i == row; u32 idle = row_idle(id) != 0;
        if (sel_) rect(32, y - 4, SCR_W - 64, 36, C_ACC);
        t[0] = '0'; t[1] = (char)('1' + i); t[2] = 0;
        text(1, 44, y + 4, t, sel_ ? C_DARK : C_DIM, 80);
        text(0, 80, y, id == IT_SET && (!cal_have || cal_run) ? "value now" : item_name[id], sel_ ? C_DARK : idle ? C_DIM : C_TEXT, 330);
        item_value(id, t);
        text(0, 330, y, t, sel_ ? C_DARK : idle ? C_DIM : C_ACC, SCR_W - 40);
    }
    if (es_on == 3) for (i = 0; i < 10; i++) {          /* all positions at a glance */
        int x = 44 + (int)(i / 5) * 330, y = 216 + (int)(i % 5) * 26; u32 c = i == wh_pos ? C_ACC : wh_map[i] ? C_TEXT : C_DIM;
        text(1, x, y, wh_pname[i], c, x + 90); text(1, x + 96, y, wh_fname(wh_map[i]), c, x + 320);
    }
    /* help */
    rect(24, 364, SCR_W - 48, 1, C_DIM);
    if (msg) text(1, 24, 374, msg, C_ACC, SCR_W - 24);
    else if (n) { u32 id = cur_items()[row], k = row_idle(id) ? cfg_put(t, row_idle(id)) : 0; cfg_put(t + k, item_help[id]); text_wrap(24, 374, SCR_W - 48, t, C_TEXT, 4); }
    else text_wrap(24, 374, SCR_W - 48, KEYS_HELP, C_TEXT, 4);
    gfx_show();
}

/* ScreenControl: the stock key handler (0x405FBA74) wakes a dark rear screen with DisplayOn before its menu */
#define fw_sc_get   ((u32 (*)(void))0x4064BFA8)
#define fw_sc_ison  ((u32 (*)(u32))0x4064C3DC)
#define fw_sc_on    ((void (*)(u32))0x4064CFC0)
#define fw_sc_off   ((void (*)(u32, u32, u32))0x4064C428)
/* ---- Live View under the menu ----
 * Our menu pauses camera tasks; with LV running the picture kept updating under it (flicker). The stock
 * MENU stops LV with 0x405F7960(LVS) and restarts it with 0x405F708C(LVS, 0, 0); LVS = GuiApp
 * (*0x412221C8) + 0x164. We do the same around pause_camera() / resume_camera(). */
#define fw_lv_stop    ((void (*)(void *))0x405F7960)
#define fw_lv_start   ((void (*)(void *, u32, u32))0x405F708C)
static int ram_obj(u32 p, u32 vt) { return (p & 0xF8000003u) == 0x40000000u && *(u32 *)p == vt; }
static u8 *lv_service(void)
{
    u32 g = *(volatile u32 *)0x412221C8u, l;
    if (!ram_obj(g, 0x40D6BEF4u)) return 0;          /* GuiApp */
    l = *(volatile u32 *)(g + 0x164);
    return ram_obj(l, 0x40D6FC58u) ? (u8 *)l : 0;
}
static void cfg_run(void)            /* settings job: the menu stays on screen, the camera's tasks run */
{
    u32 i;
    /* keys up first, or the camera would see the OK press */
    for (i = 0; i < 300 && !PWR_OFF && (K_UP || K_DOWN || K_LEFT || K_RIGHT || K_INFO || K_MENU || K_LOCK || K_OK || K_HALF); i++) fw_dly_tsk(10);
    if (PWR_OFF) { cfg_req = 0; return; }
    resume_camera();
    fw_dly_tsk(300);
    cfg_job();
    fw_dly_tsk(100);
    pause_camera();
    if (OSD1_SA != (u32)fb) gfx_show();
}
static void run_menu(void)
{
    u32 sc = fw_sc_get(), woke = !fw_sc_ison(sc);
    u8 prev = 0x10, k, e, rep = 0, fp = 0, fr = 0, rp = 0, rr = 0;   /* wait for Lock release first */
    u16 idle = 0;
    int d;
    u8 *lvs = 0;
    if (GUI_MODE == 3 && (lvs = lv_service()) != 0) {
        if (lvs[0xC] == 2) { fw_lv_stop(lvs); fw_dly_tsk(300); }   /* LV running: stop it first */
        else lvs = 0;
    }
    pause_camera();
    if (woke) { fw_sc_on(sc); fw_dly_tsk(200); }
    gfx_load();
    msg = 0;
#ifdef EMU_GOTO
    if (!cal_have) goto_res = 1;     /* emulator: test the one-shot */
#endif
#if defined(EMU_HOTKEY_INFO) && !defined(EMU_NO_FAKE)   /* emulator test build: no real defocus, fake a result to write */
    if (!cal_have) { cal_have = 1; cal_d = 28; cal_sug = -4; cal_now_ = (s8)cal_applied(); cal_spread = 4; }
#endif
    if (gfx_ok) {
        u32 s1 = *(volatile u32 *)0x4126F8C8u;
        if (zp_n) zl_lens();
        /* camera setting 0x189 "Save Menu Location" (Custom 4, item 23): 1 = save, 0 = reset (menu opens on the first tab) */
        if (goto_res) { tab = 3; row = cal_have ? 2 : 1; goto_res = 0; }
        else if (!(s1 >= 0x41200000u && s1 < 0x48000000u && !(s1 & 3) && (fw_getset(s1, 0x189, 0xFF) & 0xFF) == 1)) { tab = 0; row = 0; }
        gfx_draw();
    }
    else { clear_lines(); sel = 0; draw(); }
    for (;;) {
        int fd, rd;
        fw_dly_tsk(10);
        if (PWR_OFF || ++idle > 6000) break;           /* switched off, or 60 s untouched */
        k = (u8)(K_UP | K_DOWN << 1 | K_LEFT << 2 | K_RIGHT << 3 | (K_INFO || K_MENU || K_LOCK || K_HALF) << 4 | K_OK << 5);   /* OK = apply, half-press = exit (as stock) */
        e = k & ~prev;
        if (k & 0x0C & prev) { if (++rep > 40) { e |= k & 0x0C; rep = 32; } } else rep = 0;
        prev = k;
        fd = dial(KEYS[8], &fp, &fr);
        rd = dial(KEYS[9], &rp, &rr);
        d = fd + rd;
        if (k || d) idle = 0;
        if (!(idle & 127) && !fw_sc_ison(sc)) { fw_sc_on(sc); woke = 1; }   /* went dark while open */
        if (gfx_ok && ll_on) {             /* saved lenses list */
            if ((e & 0x10) && K_HALF) { ll_on = 0; break; }   /* half-press: leave the menu (about to shoot) */
            if (e & 0x10) ll_on = 0;
            else if (e & 0x20) { if (ll_on == 2) zl_ok(); else ll_ok(); }
            else if ((e & 0x01) || fd < 0) { if (ll_on == 2) zl_move(-1); else ll_move(-1); }
            else if ((e & 0x02) || fd > 0) { if (ll_on == 2) zl_move(1); else ll_move(1); }
            else if ((e & 0x0C) || rd) { int x = rd ? rd : (e & 0x08) ? 1 : -1; if (ll_on == 2) zl_step(x); else ll_step(x); }
            else { if (OSD1_SA != (u32)fb) gfx_show(); continue; }
            gfx_draw();
            continue;
        }
        if (gfx_ok && es_on && (e & 0x10) && !K_HALF) { row = es_row; es_on = 0; gfx_draw(); continue; }   /* settings page: back to its row */
        if (e & 0x10) break;
        if ((e & 0x20) && !rd) {           /* OK: runs an action row; on a value row it confirms and closes */
            u32 it = gfx_ok && nrows() ? cur_items()[row] : IT_NONE;
            if (it == IT_SET) { cal_wr_press(); gfx_draw(); continue; }
            if (it == IT_CAL && !cal_run && !ac_hand) { ac_start(); break; }
            if (it == IT_CAL) { u8 was = cal_run; cal_toggle(); if (!was && cal_run) break; gfx_draw(); continue; }
            if (
#ifdef VFLOG
                it == IT_VFL ||
#endif
                it == IT_LL || it == IT_ZOOM || it == IT_ETS || it == IT_WH || it == IT_FOC || it == IT_ABOUT || (it >= IT_SAVE && it <= IT_BACK)) e |= 0x08; else break;
        }
        if (gfx_ok) {                      /* front dial: tab, up/down: item, rear dial or left/right: value */
            u32 n = nrows();
            if (fd) { es_on = 0; tab = (u8)(fd > 0 ? (tab + 1 < TABS ? tab + 1 : 0) : tab ? tab - 1 : TABS - 1); row = 0; gfx_draw(); }
            else if ((e & 0x01) && n) { row = row ? row - 1 : (u8)(n - 1); gfx_draw(); }
            else if ((e & 0x02) && n) { row = (u8)(row + 1 < n ? row + 1 : 0); gfx_draw(); }
            else if (((e & 0x0C) || rd) && n) {
                if (!rd) rd = (e & 0x08) ? 1 : -1;
                sel = cur_items()[row];
                { u8 was = cal_run; change(rd); if (!was && cal_run) break; }   /* calibration started: close the menu */
                gfx_draw();
                if (cfg_req) { cfg_run(); gfx_draw(); prev = 0x3F; }
            } else if (OSD1_SA != (u32)fb) gfx_show();   /* something put the camera's screen back */
            continue;
        }
        if (e & 0x01) { sel = sel ? sel - 1 : NITEMS - 1; draw(); }
        else if (e & 0x02) { sel = (u8)((sel + 1) % NITEMS); draw(); }
        else if ((e & 0x0C) || d) {
            if (!d) d = (e & 0x08) ? 1 : -1;
            if (sel == NITEMS - 1) break;
            change(d);
            draw();
        }
    }
    ll_on = 0; es_on = 0;
    if (state_dirty) save_state();
    if (zp_dirty) zp_save();
    if (hooks_on && cur_lens >= 0) { const char *e = exif_hook_install(); if (!e) e = lensmodel_install(); if (e) { msg = e; if (gfx_ok) gfx_draw(); else draw(); fw_dly_tsk(2000); } }
    while (!PWR_OFF && (K_UP || K_DOWN || K_LEFT || K_RIGHT || K_INFO || K_MENU || K_LOCK || K_OK || K_HALF)) fw_dly_tsk(10);
    if (gfx_ok) gfx_hide(); else clear_lines();
    if (woke) fw_sc_off(sc, 0, 1);          /* back to dark, as before */
    resume_camera();
    if (oth_dirty && !PWR_OFF) { oth_dirty = 0; fw_af_apply(HELPER); }
    /* LV back on, unless the camera was switched off, left LV or restarted it itself */
    if (lvs && !PWR_OFF && GUI_MODE == 3 && lv_service() == lvs && lvs[0xC] == 0 && lvs[0x23] == 0) fw_lv_start(lvs, 0, 0);
}


/* ---- rear dial sets the aperture, F-number on the status screen and in LV ----
 * GetRearDialControl 0x4062B924(helper) returns the rear dial's job; 0 = nothing (e.g. Av/M with a
 * lens that has no A position, after the camera has handled ISO/+-/Lock/metering toggles). The dial
 * task (AESwitchDial) asks it every key report at 0x403DA08C; we wrap that call to remember the
 * answer. Our poll then turns rear-dial clicks into aperture steps while the answer is 0, the mode
 * dial is on Av or M, a S/M profile is selected and the GUI shows the status screen (mode 1) or LV (3).
 * E-dial programming can put the aperture on the front dial instead (GetFrontDialControl 0x4062F2F0; setting
 * 0xAD for Av: 2, 4, 5; 0xAE / 0xAF for TAv / M: 1). Then the front dial does it, while the camera has no job for
 * it and the rear dial has its programmed one (not ISO, EV, AF mode ... with a button held).
 * Display: the status screen (0x4071F5E0, 0x4071BD20) and LV (0x40691400) ask "aperture known?"
 * 0x40620AE4 and "F x 10" 0x4062C9C0; with a S/M profile and no aperture from the camera our
 * wrappers answer yes / the menu value (only at those six call sites). */
#define fw_rear_role   ((int (*)(void *))0x4062B924)
#define fw_ap_known    ((int (*)(void *))0x40620AE4)
#define fw_ap_f10      ((int (*)(void *))0x4062C9C0)
#define fw_front_role  ((int (*)(void *))0x4062F2F0)
#define fw_exp_code    ((int (*)(void *, int))0x40620F78)       /* 3 TAv, 4 Av, 5 M (or 3 M, 5 TAv: same values) */
#define fw_prog_av     ((int (*)(void *))0x4062B8CC)
#define fw_prog_3      ((int (*)(void *))0x4062B8DC)
#define fw_prog_5      ((int (*)(void *))0x4062B8EC)
static volatile u8 ap_dial;          /* the dial that sets the aperture of a lens without A: 0 none now, 1 rear, 2 front */
static volatile u8 ap_free;          /* no aperture job for the camera on that dial: lens without A */

static void td_poll(void);
static int profile_sm(void) { return cur_lens >= 0 && cur_f && !af_lens() && lenses[cur_lens].type != 'A'; }

static int rear_role_wrap(void *h)
{
    int r = fw_rear_role(h), c = fw_exp_code(h, 0), p, rest = -1;     /* rest: the rear dial's own job when the front has the aperture */
    if (c == 4) { p = fw_prog_av(h); if (p == 2) rest = 4; else if (p == 4) rest = 3; else if (p == 5) rest = 0; }
    else if (c == 3 || c == 5) { p = c == 3 ? fw_prog_3(h) : fw_prog_5(h); if (p == 1) rest = 2; }
    if (rest < 0) { ap_free = r == 0; ap_dial = r == 0; }
    else { p = fw_front_role(h) == 0; ap_free = (u8)p; ap_dial = p && (r == rest || r == 0) ? 2 : 0; }
    return r;
}
/* "show an F-number?" at the status-screen (0x4071BDC0 cmp r6,#0) and LV (0x40691550 cmp r8,#0)
 * branches that pick F-- : replaced by bl to a stub that sets the flags from show_f(reg) */
__attribute__((used)) static int show_f(int known) { return (!known && profile_sm()) ? 1 : known; }
__attribute__((naked, used)) static void cmp_r6_stub(void)
{
    __asm__ volatile("push {r0, r1, r2, r3, r4, r5, r12, lr}\n"
                     "mov r0, r6\n"
                     "bl show_f\n"
                     "cmp r0, #0\n"
                     "pop {r0, r1, r2, r3, r4, r5, r12, lr}\n"
                     "bx lr\n");
}
__attribute__((naked, used)) static void cmp_r5_stub(void)
{
    __asm__ volatile("push {r0, r1, r2, r3, r4, r5, r12, lr}\n"
                     "mov r0, r5\n"
                     "bl show_f\n"
                     "cmp r0, #0\n"
                     "pop {r0, r1, r2, r3, r4, r5, r12, lr}\n"
                     "bx lr\n");
}
__attribute__((naked, used)) static void cmp_r8_stub(void)
{
    __asm__ volatile("push {r0, r1, r2, r3, r4, r5, r12, lr}\n"
                     "mov r0, r8\n"
                     "bl show_f\n"
                     "cmp r0, #0\n"
                     "pop {r0, r1, r2, r3, r4, r5, r12, lr}\n"
                     "bx lr\n");
}

static int ap_f10_wrap(void *h)
{
    if (profile_sm() && !fw_ap_known(h)) return cur_f;
    return fw_ap_f10(h);
}


/* rear-dial clicks outside our menu (called from k1poll, ~10 ms steps) */
static u8 rd_prev, rd_run, fd_prev, fd_run;
/* ---- aperture on the top display ----
 * The other core draws the top display. Without an aperture from the lens it takes the last but one entry (two dashes, 0xFF) of its
 * table of apertures, one table each for 1/2 and 1/3 EV: "F--". We let that entry name glyph 12 (unused, empty) and put our two
 * digits there: in the left one with the F symbol, in the right one with the decimal point (bit 1 of either byte). Data
 * only, no code. The tables are in the other core's memory, which we can write. */
static u8 td_on, td_err; static u16 td_f;
static const u8 td_glyph[10] = { 0x7D, 0x50, 0xE5, 0xF4, 0xD8, 0xBC, 0xBD, 0x5C, 0xFD, 0xFC };
#define TD_RIGHT 0x400F0731u      /* 16 glyphs each */
#define TD_LEFT  0x400F0741u
static void td_put(u32 a, u8 v)
{
    if (*(volatile u8 *)a == v) return;
    *(volatile u8 *)a = v; fw_dclean(a & ~31u, 32); fw_l2range(a & ~31u, 32);
}
static void td_poll(void)
{
    static const u32 dash[2] = { 0x400F0507u, 0x400F0531u };
    u32 i, on = profile_sm() && !fw_ap_known(HELPER) && !PWR_OFF, q;
    if (td_err || (!on && !td_on) || (on && td_on && td_f == cur_f)) return;
    if (!td_on) {                                 /* all as in firmware 2.51? */
        if ((L1[0x400] & 0xFFF08C03u) != 0x40000C02u) td_err = 1;
        for (i = 0; i < 2; i++) if (*(volatile u8 *)dash[i] != 0xFF) td_err = 2;
        for (i = 0; i < 16; i++) { u8 g = i < 10 ? td_glyph[i] : i == 11 ? 0xB1 : i == 15 ? 0x80 : 0; if (*(volatile u8 *)(TD_RIGHT + i) != g || *(volatile u8 *)(TD_LEFT + i) != g) td_err = 3; }
        if (td_err) return;
    }
    if (on) {
        q = udiv(cur_f < 100 ? cur_f : udiv(cur_f + 5u, 10), 10);
        i = (cur_f < 100 ? cur_f : udiv(cur_f + 5u, 10)) - q * 10;
        td_put(TD_RIGHT + 12, (u8)(td_glyph[i] | (cur_f < 100 ? 2 : 0)));
        td_put(TD_LEFT + 12, (u8)(td_glyph[q > 9 ? 9 : q] | 2));
        td_f = cur_f;
    }
    if (on != td_on) {
        for (i = 0; i < 2; i++) td_put(dash[i], on ? 0xCC : 0xFF);
        if (!on) { td_put(TD_RIGHT + 12, 0); td_put(TD_LEFT + 12, 0); }
        td_on = (u8)on;
    }
}
static void rear_dial_step(void)
{
    int d = dial(KEYS[9], &rd_prev, &rd_run), f = dial(KEYS[8], &fd_prev, &fd_run);
    if (GUI_MODE == 210 && (K_UP || K_DOWN || K_LEFT || K_RIGHT)) pz_moved = 1;   /* playback zoom */
    u8 md = KEYS[2] & 0x0F;
    if (ap_dial == 2) d = f;
    if (!d) return;
    if (!profile_sm() || !ap_dial || (md != 0x6 && md != 0xF)) return;
    if (GUI_MODE != 1 && GUI_MODE != 3) return;
    cur_f = fstep(cur_f, d);
    mark_dirty(polls);
}


/* ---- focuszoom: the instant-review zoom opens at the focus point ----
 * MakerNote 0x0224 (written per shot by 0x404D8CAC, 64 bytes): [3] = 1 for a Live View shot,
 * u16 LE at bytes 12..23 = 720, 480, w, h, x, y = contrast-AF frame in a 720 x 480 grid. We keep the last
 * one. The review screen (ImageViewMode, vtable 0x40D6A848) starts a zoom from the full view with
 * op 0xA of 0x406E5DCC, which sets the centre +0x90/+0x92 (u16, image pixels) to W/2, H/2
 * (W +0x6A, H +0x6C); at 0x406E5EC4 we jump to our own centre instead and continue at 0x406E5F14
 * (render; it clamps the centre itself). Viewfinder shots: centre as before (for now). */
static struct { u8 valid, lv, pt; u16 fw, fh, w, h, x, y; } fz;
/* Viewfinder AF points: MakerNote 0x000E (u16) low byte = point 1..33 (rows of 5, 7, 9, 7, 5, left to
 * right; high byte = area mode, e.g. 0x0114 = expanded around 20; 0xFFFF auto, 0xFFFE none).
 * Positions in 1/1000 of the picture, measured from the K-1 viewfinder layout. */
static const u16 vf_tab[33][2] = {
    {380, 374}, {439, 374}, {500, 374}, {561, 374}, {620, 374},
    {322, 437}, {380, 437}, {439, 437}, {500, 437}, {561, 437}, {620, 437}, {678, 437},
    {259, 500}, {322, 500}, {380, 500}, {439, 500}, {500, 500}, {561, 500}, {620, 500}, {678, 500}, {741, 500},
    {322, 565}, {380, 565}, {439, 565}, {500, 565}, {561, 565}, {620, 565}, {678, 565},
    {380, 629}, {439, 629}, {500, 629}, {561, 629}, {620, 629} };
static u8 vf_point(u32 v)          /* 0x000E value -> 1..33, 0 = none */
{
    v &= 0xFFFF;
    if (v == 0xFFFF || v == 0xFFFE) return 0;
    v &= 0xFF;
    return (u8)(v >= 1 && v <= 33 ? v : 0);
}
static void fz_snap(u8 *entry)
{
    u8 *d = *(u8 **)(entry + 0x10) ? *(u8 **)(entry + 0x10) : entry + 0xC;
    if (*(volatile u32 *)(entry + 8) < 24) { fz.valid = 0; return; }
    fz.lv = d[3];                      /* u16 LE at bytes 12..23 (checked on a K-1 II LV JPEG) */
    fz.fw = (u16)(d[12] | d[13] << 8); fz.fh = (u16)(d[14] | d[15] << 8);
    fz.w  = (u16)(d[16] | d[17] << 8); fz.h  = (u16)(d[18] | d[19] << 8);
    fz.x  = (u16)(d[20] | d[21] << 8); fz.y  = (u16)(d[22] | d[23] << 8);
    fz.valid = 1;
}
static void fz_vfpoint(u32 v) { fz.pt = vf_point(v); }
__attribute__((used)) static void fz_centre(u8 *ivm)
{
    u32 iw = *(volatile u16 *)(ivm + 0x6A), ih = *(volatile u16 *)(ivm + 0x6C), cx = iw / 2, cy = ih / 2;
    if (fz_off) goto done;
    /* the frame may reach past the 720 x 480 grid near an edge (body: x 480 + w 257): use its
     * centre and keep that inside the picture */
    if (fz.valid && fz.lv == 1 && fz.fw && fz.fh && fz.w && fz.h && fz.x < 2 * fz.fw && fz.y < 2 * fz.fh) {
        cx = udiv((2u * fz.x + fz.w) * iw, 2u * fz.fw);
        cy = udiv((2u * fz.y + fz.h) * ih, 2u * fz.fh);
        if (cx > iw) cx = iw;
        if (cy > ih) cy = ih;
    } else if (fz.valid && fz.lv == 0 && fz.pt) {     /* viewfinder shot: the selected AF point */
        cx = udiv(vf_tab[fz.pt - 1][0] * iw, 1000);
        cy = udiv(vf_tab[fz.pt - 1][1] * ih, 1000);
    }
done:
    *(volatile u16 *)(ivm + 0x90) = (u16)cx;
    *(volatile u16 *)(ivm + 0x92) = (u16)cy;
}
__attribute__((naked, used)) static void fz_review_stub(void)
{
    __asm__ volatile("mov r0, r4\n"
                     "bl fz_centre\n"
                     "ldr pc, =0x406E5F14\n"
                     ".ltorg\n");
}

/* ---- focuszoom in playback ----
 * The playback MakerNote reader (tag switch 0x4045A29C) hands 0x0224 to 0x4045948C(visitor, entry)
 * (bleq at 0x4045A4C0), which copies a few bytes into the picture's meta array [visitor+0xC]
 * (0x40488854: array[id] = value, 0x7A ids) and drops the AF frame. We wrap that call and keep the
 * frame in a small cache. That array is a temporary one, later copied to the picture's own array, so
 * the key is a fingerprint: which ids are already set when the MakerNote is read (IFD0 and Exif come
 * first: date, exposure, ...) and a hash of their values. Playback zoom start: CreateZoomOriginalImage sets
 * the centre with 0x40650CE8(&centre, W/2, H/2) at 0x40912030 (just "stm r0,{r1,r2}"); r9 = the
 * displayed image object, whose meta array is at +0x270. */
#define fw_mn_0224    ((void (*)(void *, void *))0x4045948C)
#define fw_entry_byte ((u32 (*)(void *, u32))0x405B222C)
#define NPZ 8
#define NMETA 0x7A
static struct { u32 key, mask[4]; u8 lv, pt; u16 fw, fh, w, h, x, y; } pz[NPZ];
static u8 pz_pending_pt;      /* 0x000E of the file being read (visited before 0x0224) */
#define fw_mn_000e    ((void (*)(void *, void *))0x40459DC4)
#define fw_entry_u16  ((u32 (*)(void *, u32))0x405B2244)
static void pz_af_wrap(void *vis, void *entry)
{
    fw_mn_000e(vis, entry);
    pz_pending_pt = entry ? vf_point(fw_entry_u16(entry, 0)) : 0;
}
static u32 pz_hash(const u32 *a, const u32 *mask)
{
    u32 i, h = 2166136261u;
    for (i = 0; i < NMETA; i++)
        if (mask[i >> 5] & (1u << (i & 31))) h = (h ^ a[i] ^ (i << 24)) * 16777619u;
    return h;
}
static u8 pz_next;
static u16 pz_u16(void *e, u32 i) { return (u16)((fw_entry_byte(e, i) & 0xFF) | (fw_entry_byte(e, i + 1) & 0xFF) << 8); }
static void pz_read_wrap(void *vis, void *entry)
{
    u32 m[4] = { 0, 0, 0, 0 }, key, i, k;
    const u32 *a;
    fw_mn_0224(vis, entry);
    if (!entry || *(volatile u32 *)((u8 *)entry + 8) < 24) return;   /* count: not a K-1 0x0224 */
    a = *(const u32 **)((u8 *)vis + 0xC);
    if ((u32)a < 0x40000000u || ((u32)a & 3)) return;
    for (k = 0; k < NMETA; k++)
        if (a[k] && k != 0x66 && k != 0x6B && k != 0x71 && k != 0x72) m[k >> 5] |= 1u << (k & 31);
    key = pz_hash(a, m);
    for (i = 0; i < NPZ && !(pz[i].key == key && pz[i].mask[0] == m[0] && pz[i].mask[1] == m[1] &&
                             pz[i].mask[2] == m[2] && pz[i].mask[3] == m[3]); i++) ;
    if (i == NPZ) { i = pz_next; pz_next = (u8)((pz_next + 1) % NPZ); }
    pz[i].key = key;
    for (k = 0; k < 4; k++) pz[i].mask[k] = m[k];
    pz[i].lv = (u8)fw_entry_byte(entry, 3);
    pz[i].pt = pz_pending_pt; pz_pending_pt = 0;
    pz[i].fw = pz_u16(entry, 12); pz[i].fh = pz_u16(entry, 14);
    pz[i].w = pz_u16(entry, 16);  pz[i].h = pz_u16(entry, 18);
    pz[i].x = pz_u16(entry, 20);  pz[i].y = pz_u16(entry, 22);
}
static int pz_find(u8 *img, u32 hw, u32 hh, u32 *cx, u32 *cy);
__attribute__((used)) static void pz_centre(u32 *pt, u32 hw, u32 hh, u8 *img)
{
    u32 cx = hw, cy = hh;
    pz_moved = 0;
    if (!fz_off) pz_find(img, hw, hh, &cx, &cy);
    pt[0] = cx; pt[1] = cy;
}
/* Browsing while zoomed: for a picture of the same size CreateZoomOriginalImage keeps the previous
 * centre ([zp+0x60] -> [zp+0x14], "strdne r0,r1,[r4,#0x14]" at 0x40911FDC). Unless the arrows moved
 * the view, use this picture's focus point instead (centre if it has none). */
__attribute__((used)) static void pz_keep(u8 *zp, u8 *img)
{
    u32 *c = (u32 *)(zp + 0x14), *saved = (u32 *)(zp + 0x60);
    u32 hw = *(u32 *)(zp + 0x20) / 2, hh = *(u32 *)(zp + 0x24) / 2, cx = hw, cy = hh;
    if (fz_off || pz_moved || !hw || !hh) { c[0] = saved[0]; c[1] = saved[1]; return; }
    pz_find(img, hw, hh, &cx, &cy);
    c[0] = cx; c[1] = cy;
}
__attribute__((naked, used)) static void pz_keep_stub(void)
{
    __asm__ volatile("push {r0, r1, r2, r3, r12, lr}\n"
                     "mov r0, r4\n"
                     "mov r1, r9\n"
                     "bl pz_keep\n"
                     "pop {r0, r1, r2, r3, r12, lr}\n"
                     "bx lr\n");
}
static int pz_find(u8 *img, u32 hw, u32 hh, u32 *pcx, u32 *pcy)
{
    const u32 *a = (const u32 *)(img + 0x270);
    u32 i, cx, cy;
    for (i = 0; i < NPZ; i++) {
        if (!pz[i].mask[0] && !pz[i].mask[1] && !pz[i].mask[2] && !pz[i].mask[3]) continue;
        u32 h = pz_hash(a, pz[i].mask);
        if (h == pz[i].key && pz[i].lv == 1 && pz[i].fw && pz[i].fh && pz[i].w && pz[i].h &&
            pz[i].x < 2 * pz[i].fw && pz[i].y < 2 * pz[i].fh) {
            cx = udiv((2u * pz[i].x + pz[i].w) * hw, pz[i].fw);   /* (x + w/2) / fw * 2hw */
            cy = udiv((2u * pz[i].y + pz[i].h) * hh, pz[i].fh);
            if (cx > 2 * hw) cx = 2 * hw;
            if (cy > 2 * hh) cy = 2 * hh;
            *pcx = cx; *pcy = cy;
            return 1;
        }
        if (h == pz[i].key && pz[i].lv == 0 && pz[i].pt) {   /* viewfinder: AF point */
            *pcx = udiv(vf_tab[pz[i].pt - 1][0] * 2 * hw, 1000);
            *pcy = udiv(vf_tab[pz[i].pt - 1][1] * 2 * hh, 1000);
            return 1;
        }
    }
    return 0;
}
__attribute__((naked, used)) static void pz_zoom_stub(void)
{
    __asm__ volatile("mov r3, r9\n"
                     "b pz_centre\n");
}

/* ---- Av exposure: the release request PermitMirrorUp 0x40560F74(drive, av, a2, a3, a4, a5, tv, ...)
 * (only caller 0x402625C0). av -> drive+0x138 = stop-down value for the lens (Av with a lens without
 * A position sends 0 = stay open; M sends 0x48 = lever fully released); tv = 8 x APEX + 68. */
typedef int (*pmu_fn)(void *, u32, u32, u32, u32, u32, u32, u32, u32, u32, u32);
#define fw_permit_mup ((pmu_fn)0x40560F74)
/* log2(x) in 1/256 units, x >= 1 (multiplications only - the Cortex-A9 has no divide) */
static int log2q8(u32 x)
{
    int ip = 0, i;
    unsigned long long m;
    while ((x >> ip) > 1) ip++;
    m = ((unsigned long long)x << 16) >> ip;            /* 1.0 .. 2.0 in Q16 */
    {
        int fr = 0;
        for (i = 7; i >= 0; i--) {
            m = (m * m) >> 16;
            if (m >= 0x20000) { m >>= 1; fr |= 1 << i; }
        }
        return ip * 256 + fr;
    }
}
/* aperture difference in the shutter code's units (1/8 EV): 16 x log2(F / Fmax) */
static int av_shift(u16 f10, u16 fmax10) { return (16 * (log2q8(f10) - log2q8(fmax10)) + 128) >> 8; }

/* All exposure paths end in 0x405634C0, which turns drive+0x4C into the shutter count with
 * 0x40563370(drive) (call at 0x40563690). We shift +0x4C right there. */
#define fw_tv_count ((void (*)(u8 *))0x40563370)
static int pend_shift;
static void tv_count_wrap(u8 *drv)
{
    if (pend_shift) {
        int t = (int)drv[0x4C] - pend_shift;
        drv[0x4C] = (u8)(t < 0x10 ? 0x10 : t);
        rq_tv2 = drv[0x4C];
        pend_shift = 0;
    }
    fw_tv_count(drv);
}

static int av_full_active(void);
static int pmu_wrap(void *d, u32 av, u32 a2, u32 a3, u32 a4, u32 a5, u32 tv, u32 a7, u32 a8, u32 a9, u32 a10)
{
    /* Av, S profile (auto-aperture K/M lens), camera not stopping down (av 0): free the lever and
     * lengthen the time by the difference between the dialled aperture and the lens maximum */
    if (av == 0 && av_full_active()) {
        av = 0x48;
        pend_shift = av_shift(cur_f, lenses[cur_lens].fmax);
    } else pend_shift = 0;
    rq_tv2 = 0;
    return fw_permit_mup(d, av, a2, a3, a4, a5, tv, a7, a8, a9, a10);
}

/* exposure time of shutter code c (8 x APEX + 68) for EXIF / MakerNote after our shift */
static const u32 pow2_8th[8] = { 65536, 71468, 77936, 84990, 92682, 101070, 110218, 120194 };  /* 2^(k/8) Q16 */
static void tv_to_exif(u32 c, u32 *num, u32 *den, u32 *mn)
{
    int e = (int)c - 68;
    if (e >= 0) {                     /* 1/x s, x = 2^(e/8) */
        u32 x = ((pow2_8th[e & 7] << (e >> 3)) + 0x8000u) >> 16;
        *num = 1; *den = x ? x : 1;
        /* MakerNote: 1e5 / x = 1e5 * 2^(-e/8): use 2^((8 - k)/8) / 2 per step */
        *mn = (u32)((100000ull * pow2_8th[(8 - (e & 7)) & 7]) >> 16) >> ((e >> 3) + ((e & 7) ? 1 : 0));
    } else {                          /* t = 2^(n/8) s */
        u32 n = (u32)-e, t10 = ((10u * pow2_8th[n & 7]) << (n >> 3)) >> 16;
        *num = t10 ? t10 : 1; *den = 10;
        *mn = (u32)((100000ull * pow2_8th[n & 7]) >> 16) << (n >> 3);
    }
}

/* ---- shifted shutter time on the status screen, LV and the other info screens ----
 * All Tv fields convert the code with 0x4062C7B4, which reads it as item 2 (bl 0x40631FB4 at
 * 0x4062C844); we wrap that one read. The release path is not affected. */
#define fw_item_get ((u32 (*)(void *, u32))0x40631FB4)
/* ---- lens and profile don't fit ----
 * The camera tells M42 / no lens (series 0), K/M (1), A (2) and AF lenses (3 and up) apart by the contacts. A profile for
 * another kind gives a red box until the mod menu is opened or both fit again; after that silent until lens, profile or power
 * changes. With an AF lens the profile is ignored, no warning. */
static int profile_mismatch(void)                 /* K/M against M42: then no Av exposure change */
{
    int s = lw_ser1 ? lw_ser1 - 1 : mn_series1 - 1;
    if (cur_lens < 0 || s < 0) return 0;
    if (lenses[cur_lens].type == 'S') return s == 0;
    if (lenses[cur_lens].type == 'M') return s == 1;
    return 0;
}
static u32 lw_quiet, lw_key; static u8 lw_n;      /* silenced and present pair of lens and profile; readings in a row that don't fit */
static void lw_poll(void)
{
    static const char *const kind[3] = { "NO/M42 LENS", "K/M LENS", "A LENS" };
    static u8 on;
    u32 s; int want, old;
    char t[26];
    if (GUI_MODE != 1 && GUI_MODE != 3) { ov_warn_off(polls); on = 0; return; }      /* not over the camera's menus */
    if (ac_st || PWR_OFF) return;
    if (!(polls % 10)) {                          /* about once a second */
        struct zpt z = zl;
        zl_lens(); s = zl.ser; zl = z;
        lw_ser1 = (u8)(s + 1 > 250 ? 250 : s + 1);
        if (s > 3) s = 3;                         /* AF */
        old = cur_lens; want = old < 0 ? -1 : lenses[old].type == 'M' ? 0 : lenses[old].type == 'S' ? 1 : 2;
        lw_key = (u32)(old + 1) << 8 | (s + 1);
        if (want < 0 || (u32)want == s || s == 3) { lw_n = 0; lw_quiet = 0; }
        else if (lw_n < 9) lw_n++;
    }
    s = (lw_key & 0xFF) - 1;
    if (lw_n < 2 || cur_lens < 0) { if (on) { ov_warn_off(polls); on = 0; } return; }      /* twice: a contact may flicker */
    if (lw_quiet == lw_key) { if (on) { ov_warn_off(polls); on = 0; } return; }
    if (ov_msg) return;                           /* ours, or another message first */
    s = cfg_put(t, kind[s]);
    s += cfg_put(t + s, ", PROFILE "); cfg_put(t + s, lenses[cur_lens].type == 'M' ? "M42" : lenses[cur_lens].type == 'S' ? "K/M" : "A");
    on = (u8)ov_warn(t, polls);
}
static int av_full_active(void)
{
    return av_mode && (KEYS[2] & 0x0F) == 0x6 && ap_free && !af_lens() && cur_lens >= 0 &&
           lenses[cur_lens].type == 'S' && cur_f > lenses[cur_lens].fmax && !profile_mismatch();
}
/* replaces the item-2 (shutter code) read inside 0x4062C7B4, which every screen's Tv field uses */
static u32 tv_disp_wrap(void *it, u32 n)
{
    u32 r = fw_item_get(it, n);
    int t;
    if (!av_full_active() || (r & 0xFF) < 0x10) return r;
    t = (int)(r & 0xFF) - av_shift(cur_f, lenses[cur_lens].fmax);
    return (u32)(t < 0x10 ? 0x10 : t);
}

/* ---- MF focus frame follows the magnifier ----
 * The magnifier (0x40697144) keeps its centre in frame coordinates (720x480, << 12). When it closes in MF
 * it only saves that centre (bl 0x405F8EC4 at 0x40697500; AF never gets there), so the frame stayed where
 * it was. We keep that save and then move the frame (top-left = centre - half the frame size, clamped to
 * the area the LV object's vt+0x154 reports) to LV object +0xE0/+0xE2, the settings (0x40628B2C) and the
 * AF-area copy (0x4086D86C). Rounded to the nearest pixel, and a close less than 3 px from the frame keeps
 * the frame as it is, so opening and closing without moving never creeps. If the camera puts the frame
 * back to where it was within ~1.5 s, k1poll moves it again (mf_poll). */
#define LV_VT          0x40D69414u
#define fw_mag_save    ((void (*)(void *, int, int))0x405F8EC4)
#define fw_frame_size  ((void (*)(int *, void *))0x4086D7A4)        /* {w, h} of the AF frame */
#define fw_af_pos_save ((void (*)(u32, int, int))0x40628B2C)        /* settings, x, y */
#define fw_af_area_set ((void (*)(void *, int, int))0x4086D86C)     /* LV object, x, y */
typedef void (*lv_bounds_fn)(void *, u16 *, u16 *, u16 *, u16 *);   /* LV vt+0x154: w, h, x0, y0 */
static u8 mf_recheck;               /* polls left to watch the frame */
static u8 *mf_lv;
static u16 mf_x, mf_y, mf_ox, mf_oy;
static int mf_clamp(int v, int lo, int span, int size)
{
    if (v > lo + span - size) v = lo + span - size;
    if (v < lo) v = lo;
    return v;
}
static int mf_near(int a, int b) { return a - b <= 2 && b - a <= 2; }
static void mf_close_hook(void *obj, int cx, int cy, u8 *lv)
{
    u16 w0 = 0, h0 = 0, x0 = 0, y0 = 0, ox, oy;
    int sz[2], x, y;
    fw_mag_save(obj, cx, cy);                         /* the camera's own save, unchanged */
    if (lv[0x41] == 1) return;                        /* movie LV: its frame is +0xE4/+0xE6, left alone */
    fw_frame_size(sz, lv);
    ((lv_bounds_fn)(*(u32 **)lv)[0x154 / 4])(lv, &w0, &h0, &x0, &y0);
    mf_closes++;
    x = mf_clamp(((cx + 0x800) >> 12) - sz[0] / 2, x0, w0, sz[0]);
    y = mf_clamp(((cy + 0x800) >> 12) - sz[1] / 2, y0, h0, sz[1]);
    ox = *(volatile u16 *)(lv + 0xE0); oy = *(volatile u16 *)(lv + 0xE2);
    if (mf_near(x, ox) && mf_near(y, oy)) return;     /* not moved: keep the frame exactly */
    *(volatile u16 *)(lv + 0xE0) = (u16)x;
    *(volatile u16 *)(lv + 0xE2) = (u16)y;
    fw_af_pos_save(*(u32 *)(lv + 0xC), x, y);
    fw_af_area_set(lv, (s16)x, (s16)y);
    mf_lv = lv; mf_x = (u16)x; mf_y = (u16)y; mf_ox = ox; mf_oy = oy;
    mf_recheck = 15;
}
/* at 0x40697500 the LV object is in r4 */
__attribute__((naked)) static void mf_close_stub(void)
{
    __asm__ volatile("mov r3, r4\n"
                     "b %0\n" :: "i"(mf_close_hook));
}
static void mf_poll(void)          /* every other poll while mf_recheck runs */
{
    u8 *lv = mf_lv;
    if (!mf_recheck) return;
    if (--mf_recheck & 1) return;
    if (GUI_MODE != 3 || (u32)lv < 0x40000000u || (u32)lv >= 0x48000000u || *(u32 *)lv != LV_VT) { mf_recheck = 0; return; }
    if (*(volatile u16 *)(lv + 0xE0) == mf_x && *(volatile u16 *)(lv + 0xE2) == mf_y) return;
    if (*(volatile u16 *)(lv + 0xE0) != mf_ox || *(volatile u16 *)(lv + 0xE2) != mf_oy) { mf_recheck = 0; return; }  /* moved by the user */
    *(volatile u16 *)(lv + 0xE0) = mf_x;
    *(volatile u16 *)(lv + 0xE2) = mf_y;
    mf_redo++;
    fw_af_pos_save(*(u32 *)(lv + 0xC), mf_x, mf_y);
    fw_af_area_set(lv, mf_x, (s16)mf_y);
}

/* ---- the patches, installed one per poll ---- */
#ifndef INSTALL_POLLS
#define INSTALL_POLLS 80                 /* ~9 s after loading */
#endif
/* ---- blinking focus peaking ----
 * The LV service 0x4057E2E0 reads "peaking on" (setting 0x90; 0x1BD in movie) with 0x40628F50 at
 * 0x4057E6CC and stores it at LV parameter block +0xE8; the edge-enhancement code re-reads that
 * flag and reloads its parameter set when it changes. Answering 0 in every other ~0.5 s phase
 * (get_tim's millisecond count, low word at 0x41211C58) makes the peaking edges blink. */
#define fw_peak_on ((u32 (*)(u32, u32, u32, u32))0x40628F50)
static u32 pk_wrap(u32 a, u32 b, u32 c, u32 d)
{
    u32 r = fw_peak_on(a, b, c, d);
    if (r && !pk_steady && (*(volatile u32 *)0x41211C58u & 0x200)) return 0;
    return r;
}

/* ---- Live View ETTR ----
 * The LV AE object (vtable 0x40D79FC8) measures m from the 32x32 log grid (ae+0xC04, u32 cells,
 * 256 per EV) and stores it at ae+0xC40 (HETA 0x40238F8C, once per LV AE cycle; HETB 0x40239524,
 * second metering path); the camera then drives err = z - m (z = ae+0xC44: 2355 at 0 EV, +256 per EV
 * of compensation) to zero. We store m - b instead: the camera's own AE then settles b brighter.
 * b is chosen so the grid's brightest cell would sit at the target, raw clip minus the margin (raw clip is at grid ~3425, body H29):
 * h = max - m does not depend on the exposure, so b = T - Z0 - h, rate- and hysteresis-limited.
 * The grid itself saturates at a varying level (3221 seen): >= 5 cells at the max, or a max that stops
 * following m, count as clipped: b steps down 1/3 EV (then waits ET_COOL cycles), the max is learned
 * as the ceiling and the target stays 40 below it. Half-press: b frozen (capture uses it).
 * No card writes here (a DNG was lost when a log was written during a save). */
#define AE_VT      0x40D79FC8u
#define ET_Z0      2355
#define ET_CEIL0   3425
#define ET_SATLO   3100
#define ET_SATC    5
#define ET_HYST    20
#define ET_UP      16
#define ET_DN      32
#define ET_SAT     85
#define ET_COOL    6
#define ET_GAP     2000
static u8 et_cool, et_ref, et_live, et_mode;
static int et_rm, et_rmx;
static u32 et_t;
static int et_ptr(u32 p) { return (p & 0xF8000003u) == 0x40000000u; }
static void et_restart(void) { et_cap = (s16)et_bmax(); et_ceil = ET_CEIL0; et_cool = 0; et_ref = 0; }
static void et_reset(void) { et_restart(); et_b = 0; et_live = 0; }
static int et_dial_ok(void)   /* mode dial: P 1, Sv 5, Av 6, Tv 7, TAv 14 (not M 15, B, X, USER) */
{
    u32 md = KEYS[2] & 0x0F;
    return md == 1 || md == 5 || md == 6 || md == 7 || md == 14;
}
__attribute__((noinline, used)) static void et_step(int m, int mx, int c, int comp)
{
    int h = mx - m, t, bt, hi, d, bmax = et_bmax(), bmin = et_bmin(), tg = et_target();
    int sat = comp <= 0 && mx >= ET_SATLO && c >= ET_SATC;
    if (mx >= ET_SATLO) {                  /* the max stops following m: at the grid's ceiling */
        if (!et_ref) { et_ref = 1; et_rm = m; et_rmx = mx; }
        else if (m - et_rm >= 32) { if (comp <= 0 && mx - et_rmx < 8) sat = 1; et_rm = m; et_rmx = mx; }
        else if (et_rm - m >= 32) { et_rm = m; et_rmx = mx; }
    } else et_ref = 0;
    if (et_cool) et_cool--;
    if (sat) {
        if (mx < et_ceil) et_ceil = (s16)mx;
        if (!et_cool) {
            int b = (et_b < et_cap ? et_b : et_cap) - ET_SAT;
            if (b < bmin) b = bmin;
            et_b = et_cap = (s16)b;
            et_cool = ET_COOL;
            et_nsat++;
        }
        return;
    }
    if (et_cap < bmax && mx < et_ceil - 64) et_cap = (s16)bmax;   /* clearly below clipping again */
    t = et_ceil - 40 < tg ? et_ceil - 40 : tg;
    bt = t - ET_Z0 - h;
    hi = et_cap < bmax ? et_cap : bmax;                          /* the limit may have been lowered */
    if (mx >= et_ceil - 16 && et_b < hi) hi = et_b;               /* at the ceiling: never brighter */
    if (bt > hi) bt = hi;
    if (bt < bmin) bt = bmin;
    d = bt - et_b;
    if (d <= ET_HYST && d >= -ET_HYST && bt != hi && bt != bmin) return;   /* limits are reached exactly */
    if (d > ET_UP) d = ET_UP;
    if (d < -ET_DN) d = -ET_DN;
    et_b = (s16)(et_b + d);
}
#ifdef CLOG
static void cl_alloc(void); static void cl_lv(u8 *ae); static void cl_vf(const u32 *const *p, u32 n, u32 bv, u32 er, int sh);
static u32 cl_calls, cl_why, cl_what;  /* viewfinder frames seen; why the last one was refused, and the value */
#endif
/* Protect colours: the brightest cell of the chosen channels instead of the grid's brightness (green and red, no blue).
 * src = [ae+4]: u16 columns, rows, +8 R, +0xC G1, +0x10 G2, +0x14 B: u16 per cell, before white balance, 12 bits; all
 * channels have the raw file's scale (body, 4 subjects). A neutral cell has the grid value 256 * log2(G) + 114. */
static int et_colour(u8 *ae, int *mx, int *c)
{
    static const u8 use[5] = { 0, 15, 1, 6, 8 };                 /* planes: bit 0 R, 1 G1, 2 G2, 3 B */
    u32 src = *(volatile u32 *)(ae + 4), set = use[et_prot()], i, k, m = 0, n = 0, lim;
    const volatile u16 *p[4];
    if (!set || src < 0x41200000u || src >= 0xC0000000u || (src & 3)) return 0;
    if (*(volatile u16 *)src != 32 || *(volatile u16 *)(src + 2) != 32) return 0;
    for (i = 0; i < 4; i++) { u32 a = *(volatile u32 *)(src + 8 + 4 * i); if (a < 0x41200000u || a >= 0xC0000000u || (a & 1)) return 0; p[i] = (const volatile u16 *)a; }
    for (i = 0; i < 4; i++) if (set >> i & 1) for (k = 0; k < 1024; k++) { u32 v = p[i][k]; if (v > m) m = v; }
    if (m < 2) return 0;
    lim = m - (m * 22 >> 10);                                    /* 8/256 EV below */
    for (k = 0; k < 1024; k++) for (i = 0; i < 4; i++) if ((set >> i & 1) && p[i][k] >= lim) { n++; break; }
    /* The grid's ceiling varies, so many cells at its maximum had to count as clipped; the planes end at 4095: an even
     * bright sky below that isn't clipped (body: overcast sky, 0.4 EV too dark) */
    *mx = log2q8(m) + 114; *c = m >= 3900 ? (int)n : 0;
    return 1;
}
__attribute__((noinline, used)) static u32 ettr_hook(u8 *ae, u32 m, u32 which)
{
    u32 now = MS_NOW, gap;
    if (which) et_nb++; else et_na++;
    if (!et_ceil) et_reset();                                    /* first call (bss) */
#ifdef CLOG
    if (!which && GUI_MODE == 3 && ram_obj((u32)ae, AE_VT)) cl_lv(ae);
#endif
    if (!et_on || !ram_obj((u32)ae, AE_VT) || !et_dial_ok()) { et_reset(); return m; }
    if (which) return et_live ? m - (u32)(int)et_b : m;          /* second metering: the frozen shift */
    gap = now - et_t; et_t = now;
    if (K_HALF) return et_live ? m - (u32)(int)et_b : m;         /* half-press / capture: frozen */
    if (GUI_MODE != 3) { et_live = 0; return m; }                 /* not still Live View */
    {
        u32 g = *(volatile u32 *)(ae + 0xC04), mc = *(volatile u32 *)(ae + 0xC), md = 0xFF, i, v;
        int mx = 0, c = 0, comp, z;
        if (!et_ptr(g)) { et_live = 0; return m; }
        if (et_ptr(mc)) md = *(volatile u32 *)(mc + 0xC) & 0xFF;
        if (gap > ET_GAP || md != et_mode) { et_restart(); et_mode = (u8)md; }
        if (!et_colour(ae, &mx, &c)) {
            for (i = 0; i < 1024; i++) { v = ((volatile u32 *)g)[i]; if (v > 8191) v = 8191; if ((int)v > mx) mx = (int)v; }
            for (i = 0; i < 1024; i++) { v = ((volatile u32 *)g)[i]; if (v > 8191) v = 8191; if ((int)v >= mx - 8) c++; }
        }
        z = *(volatile int *)(ae + 0xC44);
        comp = z - ET_Z0;
        if (comp > 1536 || comp < -1536) comp = 0;
        if ((int)m < 0 || (int)m > 8191) { et_live = 0; return m; }
        et_mx = (u16)mx; et_c = (u16)c;
        et_step((int)m, mx, c, comp);
        et_live = 1;
    }
    return m - (u32)(int)et_b;
}
/* stubs for "str r0,[r4,#0xC40]": r0 = m, r4 = ae; leave r0 = stored value (HETB reads it next) */
__attribute__((naked, used)) static void et_stub_a(void)
{
    __asm__ volatile("push {r1, r2, r3, r12, lr}\n"
                     "mrs r12, cpsr\n"
                     "push {r12}\n"
                     "mov r1, r0\n"
                     "mov r0, r4\n"
                     "mov r2, #0\n"
                     "bl ettr_hook\n"
                     "str r0, [r4, #0xC40]\n"
                     "pop {r12}\n"
                     "msr cpsr_f, r12\n"
                     "pop {r1, r2, r3, r12, lr}\n"
                     "bx lr\n");
}
__attribute__((naked, used)) static void et_stub_b(void)
{
    __asm__ volatile("push {r1, r2, r3, r12, lr}\n"
                     "mrs r12, cpsr\n"
                     "push {r12}\n"
                     "mov r1, r0\n"
                     "mov r0, r4\n"
                     "mov r2, #1\n"
                     "bl ettr_hook\n"
                     "str r0, [r4, #0xC40]\n"
                     "pop {r12}\n"
                     "msr cpsr_f, r12\n"
                     "pop {r1, r2, r3, r12, lr}\n"
                     "bx lr\n");
}
/* ---- viewfinder ETTR ----
 * The metering sensor's frames (10-30 per s while the meter is on) end at 0x4049A0F8 `str r0,[r4,#0x150]` (Bv):
 * r4 = as, r5 = d. Raw planes [d+8..0x14]: 30x45 cells, u32 sums of N = u16 [[d+0x18]+0xAC] samples of 0..255, in a
 * second mapping of the RAM (0xBD2C....). as+0x140 target (32 of 255), +0x144 error = target - measured.
 * Range: stock, a cell clips 3 EV above the metered level, about where the raw file does. While ETTR is on, the sensor
 * runs 2 EV darker. Its exposure control 0x404992A4 steers the error to 0; the three places where that function reads
 * the error take vf_bias off, so it settles 2 EV darker. Target and true error stay as they are, and the Bv formula
 * (0x40498270) contains the error, so Bv stays right (body: within 0.2 EV).
 * Shift: h = log2(P / 32) + error, P = the largest plane average of the brightest cell that isn't ignored. Body
 * calibration (12 shots with raw files): raw clips 2.9 EV above the metered level at EC 0. Shift = 2.9 - margin - h,
 * within max brighten / max darken; Bv is lowered by it (brighter); exposure compensation adds later. */
#define VF_CELLS 1350
static int vf_s;                     /* shift in use, 1/256 EV, + = brighter */
static u32 vf_st;
static u8 vf_on;                     /* the shift was applied to the last frame */
static volatile u32 vf_bias;         /* 0 or 0x200; read by the stubs */
/* One cell in the raw file's terms. The metering sensor's filters overlap differently (it reads red up to 1.7 EV too
 * high, depending on the light), so raw R, G, B are mixed from its planes; fitted to 4 subjects (neutral, red, blue,
 * lamplight: within 0.1 EV), scaled so that green keeps its value in daylight. A cell with a full plane counts as full. */
static u32 vf_cell(const u32 *const *p, u32 k, u32 n)
{
    static const s16 mix[3][3] = { { 542, 54, 97 }, { 86, 823, 236 }, { 47, -24, 1052 } };
    u32 i, w[4], full = 255 * n, pr = (u32)et_prot(), s = 0;
    int v[3], o[3], a;
    for (i = 0; i < 4; i++) if ((w[i] = p[i][k]) >= full) return full;      /* read once: the planes aren't cached */
    while ((n >> s) > 4096) s++;
    v[0] = (int)(w[0] >> s); v[1] = (int)((w[1] + w[2]) >> 1 >> s); v[2] = (int)(w[3] >> s);
    for (i = 0; i < 3; i++) { o[i] = (mix[i][0] * v[0] + mix[i][1] * v[1] + mix[i][2] * v[2]) >> 10; if (o[i] < 0) o[i] = 0; }
    if (pr == 0) a = ((o[0] + 2 * o[1] + o[2]) * 5) >> 4;        /* brightness; about green in daylight */
    else if (pr == 1) { a = o[0]; if (o[1] > a) a = o[1]; if (o[2] > a) a = o[2]; }
    else a = o[pr - 2];
    return (u32)a << s;
}
static int vf_shift(const u32 *const *p, u32 n, int err)
{
    static const u8 ign[5] = { 0, 3, 7, 14, 27 };        /* cells of 1350 */
    u32 top[28], k, i, j, a, c = ign[et_ign()];
    int h, w;
    for (i = 0; i <= c; i++) top[i] = 0;
    for (k = 0; k < VF_CELLS; k++) {                     /* top[0..c]: the brightest cells, falling */
        a = vf_cell(p, k, n);
        if (a <= top[c]) continue;
        for (j = c; j && top[j - 1] < a; j--) top[j] = top[j - 1];
        top[j] = a;
    }
    a = top[c];
    if (a > 255 * n) a = 255 * n;
    a = udiv(a * 16, n);                                 /* average x 16; n is a u16: 255 * 65535 * 16 fits */
    if (a < 16) a = 16;
    h = log2q8(a) - 9 * 256 + err;                       /* 16 x 32 = 2^9 */
    w = 742 - et_mtenth() * 256 / 10 - h;
    if (w > et_bmax()) w = et_bmax();
    if (w < et_bmin()) w = et_bmin();
    if (MS_NOW - vf_st > 1500 || !vf_on) vf_s = w;       /* metering just started */
    else { k = (u32)(w > vf_s ? w - vf_s : vf_s - w); if (k > 12) vf_s += (w - vf_s) / 4; }
    vf_st = MS_NOW; vf_on = 1;
    return vf_s;
}
#define VF_BIAS_STUB(name, load, rx, tmp) \
__attribute__((naked, used)) static void name(void) \
{ __asm__ volatile("push {" tmp "}\n" load "\n" "ldr " tmp ", =vf_bias\n" "ldr " tmp ", [" tmp "]\n" "sub " rx ", " rx ", " tmp "\n" "pop {" tmp "}\n" "bx lr\n" ".ltorg\n"); }
VF_BIAS_STUB(vf_e1, "ldr r0, [r0, #0x14C]", "r0", "r1")
VF_BIAS_STUB(vf_e2, "ldr r3, [r4, #0x14C]", "r3", "r1")
VF_BIAS_STUB(vf_e3, "ldr r1, [r4, #0x144]", "r1", "r2")
#ifdef VFLOG
static void vf_log(u32 as, u32 bv, const u32 *const *p, u32 n, int sh);
#endif
/* returns the Bv to store */
static void fc_hook(u32 as);
#ifdef SCLOG
static void sc_alloc(void); static void sc_hook(u32 as);
#endif
__attribute__((used)) static u32 vf_hook(u32 as, u32 bv, u32 d)
{
    const u32 *p[4];
    u32 k, i, n, on = vf_set && et_dial_ok();
    int sh = 0;
#ifdef CLOG
    cl_calls++; cl_why = 0;
#define CL_WHY(r, v) (cl_why = (r), cl_what = (v))
#else
#define CL_WHY(r, v) (void)0
#endif
    for (i = 0; i < 4; i++) { p[i] = *(const u32 **)(d + 8 + 4 * i); if ((u32)p[i] < 0x41200000u || (u32)p[i] >= 0xC0000000u || ((u32)p[i] & 3)) { CL_WHY(1 + i, (u32)p[i]); goto off; } }
    k = *(u32 *)(d + 0x18);
    if (k < 0x41200000u || k >= 0x80000000u || (k & 3)) { CL_WHY(5, k); goto off; }
    n = *(u16 *)(k + 0xAC);
    if (!n) { CL_WHY(6, k); goto off; }
    if (fc_on) fc_hook(as);
#ifdef SCLOG
    sc_hook(as);
#endif
    vf_bias = on ? 0x200 : 0;
    if (on) sh = vf_shift(p, n, *(int *)(as + 0x144)); else vf_on = 0;
#ifdef VFLOG
    vf_log(as, bv, p, n, sh);
#endif
#ifdef CLOG
    cl_vf(p, n, bv, *(u32 *)(as + 0x144), sh);
#endif
    return bv - (u32)sh;
off:
    vf_bias = 0; vf_on = 0;
    return bv;
}
__attribute__((naked, used)) static void vf_stub(void)
{
    __asm__ volatile("push {r0, r1, r2, r3, r12, lr}\n"
                     "mrs r12, cpsr\n"
                     "push {r12, lr}\n"
                     "mov r1, r0\n"
                     "mov r0, r4\n"
                     "mov r2, r5\n"
                     "bl vf_hook\n"
                     "str r0, [r4, #0x150]\n"
                     "str r0, [sp, #8]\n"
                     "pop {r12, lr}\n"
                     "msr cpsr_f, r12\n"
                     "pop {r0, r1, r2, r3, r12, lr}\n"
                     "bx lr\n");
}
/* the single-frame metering path, 0x4049AC34: the same store, d in r9 */
__attribute__((naked, used)) static void vf_stub2(void)
{
    __asm__ volatile("push {r0, r1, r2, r3, r12, lr}\n"
                     "mrs r12, cpsr\n"
                     "push {r12, lr}\n"
                     "mov r1, r0\n"
                     "mov r0, r4\n"
                     "mov r2, r9\n"
                     "bl vf_hook\n"
                     "str r0, [r4, #0x150]\n"
                     "str r0, [sp, #8]\n"
                     "pop {r12, lr}\n"
                     "msr cpsr_f, r12\n"
                     "pop {r0, r1, r2, r3, r12, lr}\n"
                     "bx lr\n");
}
#ifdef VFLOG
/* ---- viewfinder metering log (test builds: K1_CFLAGS=-DVFLOG) ----
 * The last frames are kept in a ring; at a capture (GUI mode 281: the ring stops by itself) the newest grid and
 * the numbers of all ring frames go to an entry in memory. Written to the card only from the menu. */
#define VF_RING  6
#define VF_SHOTS 16
struct vff { u32 t, bv, m, tg, er, n, g0, g1, g2; };
struct vfe { u32 t, ms, ec, dial; struct vff f[VF_RING]; u8 g[2 * VF_CELLS]; };
struct vfr { struct vff f; u8 g[2 * VF_CELLS]; };
static struct vfr *vf_ring;
static struct vfe *vf_e;
static u8 vf_cur, vf_have, vf_in, vf_fn;
static volatile u8 vf_hold;
static void vf_log(u32 as, u32 bv, const u32 *const *p, u32 n, int sh)
{
    struct vfr *q;
    const u32 *lg = *(const u32 **)(as + 0x24);
    u32 k, i, a, rec = udiv(65536, n);
    if (!vf_ring || vf_hold || GUI_MODE == 281 || (u32)lg < 0x41200000u || (u32)lg >= 0x80000000u || ((u32)lg & 3)) return;
    i = vf_cur + 1u < VF_RING ? vf_cur + 1u : 0;
    q = &vf_ring[i];
    q->f.t = MS_NOW; q->f.bv = bv; q->f.n = n;
    q->f.m = *(u32 *)(as + 0x13C); q->f.tg = *(u32 *)(as + 0x140); q->f.er = *(u32 *)(as + 0x144);
    q->f.g0 = (u32)sh; q->f.g1 = *(u32 *)(as + 0x174); q->f.g2 = *(u32 *)(as + 0x178);
    for (k = 0; k < VF_CELLS; k++) {
        u32 y = lg[k] >> 4;
        q->g[2 * k] = (u8)(y > 255 ? 255 : y);
        a = p[0][k];
        if (p[1][k] > a) a = p[1][k];
        if (p[2][k] > a) a = p[2][k];
        if (p[3][k] > a) a = p[3][k];
        q->g[2 * k + 1] = (u8)(a >= 255 * n ? 255 : (a * rec) >> 16);
    }
    vf_cur = (u8)i; if (vf_have < VF_RING) vf_have++;
}
static void vf_alloc(void)
{
    struct vfr *q;
    u32 b, i;
    static u8 tried;
    if (tried) return;
    tried = 1;
    b = fw_pool_alloc(*(u32 *)0x412011C4u, VF_RING * sizeof(struct vfr) + VF_SHOTS * sizeof(struct vfe) + 16, 0, 0);
    if (b < 0x40000000u) return;
    b = (b + 7) & ~7u;
    vf_e = (struct vfe *)b;
    q = (struct vfr *)(vf_e + VF_SHOTS);
    for (i = 0; i < VF_RING; i++) q[i].f.t = 0;
    vf_ring = q;
}
static void vf_poll(void)            /* every ~10 ms */
{
    struct vfe *x;
    struct vfr *q;
    u32 i, k;
    char b[32];
    if (GUI_MODE != 281) { vf_in = 0; return; }
    if (vf_in) return;
    vf_in = 1;
    if (!vf_ring) return;
    q = &vf_ring[vf_cur];
    if (!vf_have || MS_NOW - q->f.t > 1500) return;      /* no metering just before: a Live View shot */
    if (vf_n >= VF_SHOTS) { ov_say("VF LOG FULL: WRITE IT", polls, 30); return; }
    vf_hold = 1;
    x = &vf_e[vf_n];
    x->t = MS_NOW;
    k = cfg_s1();
    x->ms = k ? fw_getset(k, 0x0DA, 0xFF) & 0xFF : 0xFF;
    x->ec = k ? fw_getset(k, 0x2D, 0xFF) & 0xFF : 0xFF;
    x->dial = KEYS[2] & 15;
    for (i = 0, k = vf_cur; i < VF_RING; i++, k = k ? k - 1 : VF_RING - 1) x->f[i] = vf_ring[k].f;     /* newest first */
    for (i = 0; i < 2 * VF_CELLS; i++) x->g[i] = q->g[i];
    vf_n++; vf_have = 0;
    vf_hold = 0;
    i = cfg_put(b, "VF LOG "); num(vf_n, b + i);
    ov_say(b, polls, 25);
}
static const char *vf_write(void)    /* a new file K1\VF<n>_<time>.TXT; the entries are cleared */
{
    char name[] = "C:\\K1\\VF1_0000.TXT", *l = cfg_buf;
    const char *op[4] = { "MED_fopen", name, "w", 0 };
    const char *pu[3] = { "MED_fputs", l, 0 };
    const char *cl[2] = { "MED_fclose", 0 };
    u32 e, i, j, k, n;
    if (!vf_n) return "no shots yet";
    vf_fn = (u8)(vf_fn >= 9 ? 1 : vf_fn + 1);
    name[8] = (char)('0' + vf_fn); hexn((MS_NOW >> 6) & 0xFFFF, 4, name + 10);
    if (fw_med_fopen(3, op) != 0) return "card error";
    for (e = 0; e < vf_n; e++) {
        const struct vfe *x = &vf_e[e];
        n = cfg_put(l, "SHOT "); n += num(e + 1, l + n);
        n += cfg_put(l + n, " t "); n += hexn(x->t, 8, l + n);
        n += cfg_put(l + n, " mode "); n += hexn(x->ms, 2, l + n);
        n += cfg_put(l + n, " ec "); n += hexn(x->ec, 2, l + n);
        n += cfg_put(l + n, " dial "); n += hexn(x->dial, 1, l + n);
        for (i = 0; i < VF_RING; i++) {
            const u32 *w = &x->f[i].t;
            n += cfg_put(l + n, "\nF");
            for (k = 0; k < 9; k++) { l[n++] = ' '; n += hexn(w[k], 8, l + n); }
        }
        l[n] = 0;
        fw_med_fputs(2, pu);
        for (i = 0; i < 2 * VF_CELLS; ) {          /* a line per 30 cells */
            for (n = 0, k = 0; k < 7 && i < 2 * VF_CELLS; k++) {
                if (k) l[n++] = '\n';
                for (j = 0; j < 60; j++) n += hexn(x->g[i++], 2, l + n);
            }
            l[n] = 0;
            fw_med_fputs(2, pu);
        }
        fw_dly_tsk(20);
    }
    cfg_put(l, "END");
    fw_med_fputs(2, pu);
    fw_med_fclose(1, cl);
    vf_n = 0;
    return 0;
}
#endif
static u8 et_shown, et_quiet, et_drawn;
static s16 et_ann_b, et_val;
static u16 et_osd_at;
static void et_text(const char *s, int bb, int val)          /* "ETTR" or "ETTR -1.3" */
{
    char b[16];
    u32 i = 0, a = ((u32)(bb < 0 ? -bb : bb) * 10 + 128) >> 8;
    int v = !val ? 999 : bb < 0 ? -(int)a : (int)a;
    if (et_drawn && v == et_val) { ov_sync(OSD1_SA); return; }     /* the camera may have drawn over it */
    while (*s) b[i++] = *s++;
    if (val) {
        b[i++] = ' '; b[i++] = v < 0 ? '-' : '+';
        i += num(udiv(a, 10), b + i); b[i++] = '.'; b[i++] = (char)('0' + (a - 10 * udiv(a, 10)));
    }
    b[i] = 0;
    if (ov_box(b, 0, -1)) { et_drawn = 1; et_val = (s16)v; }
}
/* ---- viewfinder ETTR on the status screen ----
 * "ETTR", with the shift while the meter is on. In a place the camera leaves empty: the field left of the metering
 * mode, or else the top line. If the camera draws there, the box goes to the other place, or away. */
#define VB_W 128
static const u32 vb_at[2] = { OV_AT(48, 320), OV_AT(264, 10) };
static u32 vb_px(u32 a, u32 b)       /* clearly different colours */
{
    u32 i;
    for (i = 0; i < 24; i += 8) { int d = (int)(a >> i & 255) - (int)(b >> i & 255); if (d > 64 || d < -64) return 1; }
    return 0;
}
static int vb_free(u32 at)
{
    u32 x, y, n = 0, *p = (u32 *)(OSD1_SA & ~7u);
    if ((u32)p < 0x40000000u) return 0;
    p += at;
    for (y = 0; y < OV_H; y++, p += SCR_W) {
        fw_ov_inv((u32)p, VB_W * 4);
        for (x = 0; x < VB_W; x++) n += vb_px(p[x], p[0]);
    }
    return n < 8;
}
static int vb_step(void)             /* 1: the box is ours to handle */
{
    static u8 mine;
    u32 k, i, n = 0;
    if (!(vf_set && hooks_on && !inst_err && GUI_MODE == 1 && !cal_run && !gfx_shown && et_dial_ok())) {
        if (!mine) return 0;
        if (et_drawn && !ov_box(0, 0, -1)) return 1;
        et_drawn = 0; mine = 0;
        return 0;
    }
    if (!ov_alloc()) return 1;
    if (et_drawn && mine && ov_prev && ov_prev->at == ov_at) {          /* has the camera drawn something under it? */
        for (k = 0; k < OV_H; k++) for (i = 0; i < VB_W; i++) n += vb_px(ov_prev->under[k * OV_W + i], ov_prev->under[0]);
        if (n >= 8) { if (ov_box(0, 0, -1)) et_drawn = 0; return 1; }
    } else if (et_drawn && !mine) { if (ov_box(0, 0, -1)) et_drawn = 0; return 1; }
    mine = 1;
    if (!et_drawn) {
        for (k = 0; k < 2 && !vb_free(vb_at[k]); k++) ;
        if (k == 2) return 1;
        ov_at = vb_at[k]; ov_gui = 1;
    }
    et_text("ETTR", vf_s, vf_on && MS_NOW - vf_st < 1500);
    return 1;
}
/* from k1poll: "ETTR -1.3" in a box in LV. et_tsel: always, or for 2 / 5 s when ETTR starts working and after
 * the shift has moved by 1/3 EV or more since it was last announced, or never. While shown it follows the shift. */
static void et_osd(void)
{
    u32 m = (u32)et_tmode();
    int bb = et_b;
    if (ov_msg) { et_drawn = 0; return; }       /* a message has the box */
    if (vb_step()) return;
    if (!(m && et_on && et_live && GUI_MODE == 3 && MS_NOW - et_t < 1000 && !cal_run)) {
        if (et_drawn && ov_box(0, 0, -1)) et_drawn = 0;
        et_shown = 0;
        et_quiet = 0;                  /* announce again when it starts */
        return;
    }
    if (!et_quiet || bb - et_ann_b >= 85 || et_ann_b - bb >= 85) { et_shown = 1; et_quiet = 1; et_ann_b = (s16)bb; et_osd_at = polls; }
    else if (m != 3 && et_shown && (u16)(polls - et_osd_at) >= (m == 1 ? 20 : 50)) et_shown = 0;
    if (m == 3) et_shown = 1;
    if (!et_shown) { if (et_drawn && ov_box(0, 0, -1)) et_drawn = 0; return; }
    if (!ov_alloc()) return;
    ov_home();
    et_text("ETTR", bb, 1);
}
static int rm_param_wrap(u32 *op);
static void rm_put_wrap(void *st, u32 *w, u32 off, u32 size, u32 n);
static int wheel_wrap(u32 *gui, u32 *ev, u32 a2);
#define NINST 47
static const char *install_step_tab(u32 n)
{
    switch (n) {
    case 0:  return patch_word(EXIF_SETENTRY_VT, 0x40460F80u, (u32)&exif_setentry_hook);
    case 1:  return patch_word(MN_SETENTRY_VT, 0x404DB040u, (u32)&mn_setentry_hook);
    case 2:  return call_patch(0x4046C8E4, b_to(0x4046C8E4, 0x405B7804u), (u32)&add_after_a40c, 0);
    case 3:  return call_patch(0x40465404, b_to(0x40465404, 0x405B7804u), (u32)&add_after_a40c, 0);
    case 4:  return bl_patch(0x403DA08C, 0x4062B924u, (u32)&rear_role_wrap);
    case 5:  return bl_patch(0x4071BDD4, 0x4062C9C0u, (u32)&ap_f10_wrap);
    case 6:  return bl_patch(0x40691564, 0x4062C9C0u, (u32)&ap_f10_wrap);
    case 7:  return call_patch(0x4071BDC0, 0xE3560000u /* cmp r6,#0 */, (u32)&cmp_r6_stub, 1);
    case 8:  return call_patch(0x40691550, 0xE3580000u /* cmp r8,#0 */, (u32)&cmp_r8_stub, 1);
    case 9:  return bl_patch(0x4071F690, 0x4062C9C0u, (u32)&ap_f10_wrap);
    case 10: return call_patch(0x4071F67C, 0xE3550000u /* cmp r5,#0 */, (u32)&cmp_r5_stub, 1);
    case 11: return bl_patch(0x406D8C80, 0x4062C9C0u, (u32)&ap_f10_wrap);
    case 12: return call_patch(0x406D8C6C, 0xE3550000u /* cmp r5,#0 */, (u32)&cmp_r5_stub, 1);
    case 13: return bl_patch(0x402625C0, 0x40560F74u, (u32)&pmu_wrap);
    case 14: return bl_patch(0x40563690, 0x40563370u, (u32)&tv_count_wrap);
    case 15: return bl_patch(0x4062C844, 0x40631FB4u, (u32)&tv_disp_wrap);
    case 16: return call_patch(0x406E5EC4, 0xE1D406BCu /* ldrh r0,[r4,#0x6c] */, (u32)&fz_review_stub, 0);
    case 17: return call_patch(0x4045A4C0, bl_to(0x4045A4C0, 0x4045948Cu) & 0x0FFFFFFFu /* bleq */, (u32)&pz_read_wrap, 1);
    case 18: return bl_patch(0x40912030, 0x40650CE8u, (u32)&pz_zoom_stub);
    case 19: return call_patch(0x40911FDC, 0x11C401F4u /* strdne r0,r1,[r4,#0x14] */, (u32)&pz_keep_stub, 1);
    case 20: return call_patch(0x4045A54C, bl_to(0x4045A54C, 0x40459DC4u), (u32)&pz_af_wrap, 1);
    /* ---- MF focus frame in Live View: the camera hides and freezes the contrast-AF frame when
     * "is AF" 0x4062AE08(settings) is 0 (body lever at MF, or a lens without AF); these three
     * checks are bypassed (the frame position at LV object +0xE0/+0xE2 is kept by the camera) */
    case 21: return patch_word(0x4068EAF0, 0x0A00003Au, 0xE320F000u);  /* frame drawer 0x4068EAA8: MF hide -> nop */
    case 22: return patch_word(0x4069994C, 0x0A00004Eu, 0xE320F000u);  /* AF-point button: MF refusal -> nop */
    case 23: return patch_word(0x40699804, 0x0A00001Cu, 0x0A00000Eu);  /* magnifier: MF -> the AF "Select" path */
    case 24: return bl_patch(0x4057E6CC, 0x40628F50u, (u32)&pk_wrap);   /* focus peaking: blink */
    case 25: return iso_apply();                                         /* lowest ISO (menu: 100 / 80 / 50) */
    /* USB: while a script runs, the USB task's sub-order 5 skips the Idle cable check (b at 0x406A7AA0),
     * so a cable plugged in never switched to USB mode; the nop lets it fall into that check */
    case 26: return patch_word(0x406A7AA0, 0xEA00003Fu, 0xE1A00000u);
    case 27: return bl_patch(0x40697500, 0x405F8EC4u, (u32)&mf_close_stub);   /* MF frame follows the magnifier */
    case 28: return call_patch(0x405CB730, b_to(0x405CB730, 0x405525B4u), (u32)&sa_wrap, 0);   /* status screen flips */
    case 29: return call_patch(0x405CF45C, b_to(0x405CF45C, 0x405525B4u), (u32)&sa_wrap, 0);
    case 30: return bl_patch(0x404210FC, 0x405B7804u, (u32)&add_after_a40c);   /* LensModel in JPEGs */
    case 31: return jpeg_setentry_install();                                  /* JPEG values: FNumber, LensModel */
    case 32:
#ifdef CLOG
        cl_alloc();
#endif
        return call_patch(0x40238F8C, 0xE5840C40u /* str r0,[r4,#0xC40] */, (u32)&et_stub_a, 1);   /* ETTR: LV metering */
    case 39: return call_patch(0x404992AC, 0xE590014Cu /* ldr r0,[r0,#0x14c] */, (u32)&vf_e1, 1);     /* metering sensor exposure control */
    case 40: return call_patch(0x40499310, 0xE594314Cu /* ldr r3,[r4,#0x14c] */, (u32)&vf_e2, 1);
    case 41: return call_patch(0x40499474, 0xE5941144u /* ldr r1,[r4,#0x144] */, (u32)&vf_e3, 1);
    /* Viewfinder AF point with manual lenses: 0x403D9638 works out the AF area in use; for lens types 1 (K/M) and 2 (A)
     * it always gives 0 (centre). Without that branch they go the way of an AF lens at MF: Select with the chosen point. */
    /* MakerNote 0x000E (writer 0x4060653C) with manual focus: the camera skips the point and writes 0xFFFE. Without that
     * the selected point is recorded as with AF, and the zoom to the focus point has it in review and playback. */
    /* Multi-segment metering with manual lenses: 0x403D7878 takes centre-weighted for multi-segment when the lens type is
     * 0 (M42) or 1 (K/M); and the metering button doesn't offer it then (0x4062AB2C). Both conditions off. */
    case 45: return patch_word(0x403D789C, 0x0A000004u, 0xE320F000u);
    case 46: return patch_word(0x4062AB50, 0x03A04001u, 0xE320F000u);
    case 44: return bl_patch(0x4047A1B4, 0x4064BB6Cu, (u32)&lc_wrap);          /* Live View: main face */
    case 43: return patch_word(0x4060656C, 0x0A000030u, 0xE320F000u);
    case 42: return patch_word(0x403D9684, 0x0A000009u, 0xE320F000u);
    case 38: return call_patch(0x4049AC34, 0xE5840150u /* str r0,[r4,#0x150] */, (u32)&vf_stub2, 1);
    case 37:
#ifdef VFLOG
        vf_alloc();
#endif
#ifdef SCLOG
        sc_alloc();
#endif
        return call_patch(0x4049A0F8, 0xE5840150u /* str r0,[r4,#0x150] */, (u32)&vf_stub, 1);   /* ETTR: viewfinder metering */
    case 33: return call_patch(0x40239524, 0xE5840C40u /* str r0,[r4,#0xC40] */, (u32)&et_stub_b, 1);   /* ETTR: second metering */
    case 34: return bl_patch(0x408E7E1C, 0x405A71BCu, (u32)&rm_put_wrap);     /* AF adjustment over USB: the answer */
    case 36: return bl_patch(0x406865F4, 0x40681EC4u, (u32)&wheel_wrap);    /* setting dial */
    case 35: return bl_patch(0x408E7ED0, 0x405A66F4u, (u32)&rm_param_wrap);   /* ... and the order */
    }
    return 0;
}
/* install order: the screen flips (steady progress box), then lowest ISO, the others, and USB last:
 * a cable plugged in earlier would take the camera into USB mode in the middle of the installation */
static const u8 inst_order[NINST] = { 28, 29, 25, 0, 1, 31, 2, 3, 30, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 27, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 26 };
static const char *install_step(u32 n) { return n < NINST ? install_step_tab(inst_order[n]) : 0; }

/* start-up: a progress bar from the module's start to the last patch, then a message for ~3 s */
static void prog(void)
{
    u32 a = (polls < INSTALL_POLLS ? polls : INSTALL_POLLS) + inst_step;
    if (GUI_MODE == 281 || PWR_OFF || !ov_alloc()) return;
    if (GUI_MODE == 3 && inst_step < 2) { if (ov_on) ov_box(0, 0, -1); return; }   /* LV flips all the time: only once sa_wrap (the first two steps) is in */
    ov_home();
    ov_box("K-1 MOD", 1, (int)udiv(a * 100, INSTALL_POLLS + NINST));
}
static void ready_msg(const char *e)
{
    char b[40];
    u32 i;
    if (e) { i = cfg_put(b, "PATCHES STOPPED "); num(inst_step, b + i); }
    else {
        i = cfg_put(b, "MOD READY, ");
        if (nlens) { i += num(nlens, b + i); cfg_put(b + i, nlens == 1 ? " LENS" : " LENSES"); }
        else cfg_put(b + i, "NO LENSES");
    }
    ov_say(b, polls, e ? 100 : 30);
    if (!ov) say("4", b, "1");           /* no FONT.BIN */
}
/* ---- USB mode: setting 0x2B5 (global): 0 MSC, 1 PTP, the only two values the camera's menu has (item 0x409F3B70, values at 0x409F3B50); read when a cable
 * is plugged in. Setting dial: 0x40681EC4(gui, event) does what the function dial's position says; position code 0xF
 * (off, 0x4062F868) has no function there. wh_map says what the wheel does at each position; then the camera gets none of it. The GUI task only counts them, k1poll does the rest. */
#define fw_wheel   ((int (*)(u32 *, u32 *, u32))0x40681EC4)
#define fw_fdial   ((u32 (*)(u32))0x4062F868)
/* ---- the focus point goes to a face (viewfinder) ----
 * The camera looks for faces in the metering sensor's picture (only in good light: full-resolution mode 0) and puts them in
 * the packet for the AF core: as+0x10 = R, R+0x88 = packet, +6 number, 8 bytes each from +7: x (0-179), y (0-119), h, w, then
 * two eyes x, y (0 = none); 0.2 mm per step, the picture is 180 x 120. The metering hook copies it, k1poll sets the point as the
 * arrow keys do (0x4062C054) while the area is Select; the user's own point comes back when the face is gone. */
#define FC_MAX 5
#define FC_KEEP 3000                 /* ms without the face before the own point comes back (body: small faces drop out for up to ~2.4 s) */
#define fw_pt_set   ((void (*)(u32, u32, u32))0x4062C054)   /* helper, index 0-32, 1 */
#define fw_pt_get   ((u32 (*)(u32))0x4062C030)
#define fw_pt_light ((void (*)(u32))0x4062C100)             /* red point for 0.2 s */
#define fw_af_area_now ((u32 (*)(u32))0x4062B1E4)           /* 0 spot, 1 Select, 2-4 expanded, 5 zone, 6 auto */
struct face { u8 x, y, h, w, e[4]; };
static struct { volatile u32 seq, t; u32 n; struct face f[FC_MAX]; } fc_in;
static u8 fc_hold, fc_own, fc_cur, fc_x, fc_y, fc_n; static u32 fc_seen, fc_moved, fc_rest, fc_seq;
static volatile u32 fc_bad;
static void fc_hook(u32 as)          /* metering task: copy the faces of the last packet */
{
    u32 r = *(u32 *)(as + 0x10), p, n, i; const volatile u8 *b; u8 *o = (u8 *)fc_in.f;
    if (r < 0x41200000u || r >= 0x80000000u || (r & 3)) { fc_bad = r; return; }
    p = *(u32 *)(r + 0x88);
    if (p < 0x41200000u || p >= 0xC0000000u || (p & 3)) { fc_bad = p; return; }
    b = (const volatile u8 *)p;
    n = b[6];
    if (n > FC_MAX) n = 0;
    fc_in.seq++;                     /* odd: being written */
    for (i = 0; i < 8 * n; i++) o[i] = b[7 + i];
    fc_in.n = n; fc_in.t = MS_NOW;
    fc_in.seq++;
}
static const u8 fc_mn[33] = { 1, 2, 3, 4, 5, 7, 8, 9, 10, 11, 15, 16, 17, 18, 19, 23, 24, 25, 26, 27, 29, 30, 31, 32, 33, 13, 21, 6, 12, 14, 20, 22, 28 };   /* camera's index -> MakerNote point */
static int fc_abs(int a) { return a < 0 ? -a : a; }
static int fc_d2(int i, int x, int y)          /* point i to x, y: distance squared, 1/10 steps */
{
    const u16 *q = vf_tab[fc_mn[i] - 1];
    int dx = ((int)q[0] * 18 - x * 100) / 10, dy = ((int)q[1] * 12 - y * 100) / 10;
    return dx * dx + dy * dy;
}
static int fc_within(int i, const struct face *f, int a, int b)   /* is point i within a/b of the face's half size? */
{
    const u16 *q = vf_tab[fc_mn[i] - 1];
    return fc_abs((int)q[0] * 18 / 100 - f->x) * 2 * b <= f->w * a && fc_abs((int)q[1] * 12 / 100 - f->y) * 2 * b <= f->h * a;
}
static int fc_has(const struct face *f) { return (f->e[0] && f->e[1]) || (f->e[2] && f->e[3]); }      /* an eye is known */
static int fc_dist(int i, const struct face *f)     /* to the nearer eye, without one to the middle */
{
    int k, v = -1, t;
    for (k = 0; k < 4; k += 2) if (f->e[k] && f->e[k + 1]) { t = fc_d2(i, f->e[k], f->e[k + 1]); if (v < 0 || t < v) v = t; }
    return v < 0 ? fc_d2(i, f->x, f->y) : v;
}
static int fc_best(const struct face *f)     /* the point for a face; -1: none on it (a fifth more all round) */
{
    int i, best = -1, d = 0, v;
    for (i = 0; i < 33; i++) if (fc_within(i, f, 6, 5)) { v = fc_dist(i, f); if (best < 0 || v < d) { best = i; d = v; } }
    return best;
}
/* The point stays as long as it is well on the face: box and eyes jump about from frame to frame. It moves when it is
 * off the face, or when an eye has been less than half as far from another point for a second. */
static u32 fc_wt;
static int fc_stay(const struct face *f, int cur, int p)
{
    int dc = fc_dist(cur, f), d = fc_dist(p, f);
    if (cur == p) { fc_wt = 0; return 1; }
    if (!fc_within(cur, f, 4, 5)) return fc_within(cur, f, 6, 5) && dc < d + d / 2 + 900;
    if (!fc_has(f)) return 1;
    if (dc <= 4 * d + 900) { fc_wt = 0; return 1; }
    if (!fc_wt) { fc_wt = MS_NOW; if (!fc_wt) fc_wt = 1; }
    return MS_NOW - fc_wt < 1000;
}
static int fc_copy(struct face *f)   /* a consistent copy; number of faces, -1: no metering now */
{
    u32 s, i, n, k; 
    if (!fc_in.seq || MS_NOW - fc_in.t > 500) return -1;
    for (k = 0; k < 4; k++) {
        s = fc_in.seq; n = fc_in.n;
        for (i = 0; i < 8 * FC_MAX; i++) ((u8 *)f)[i] = ((volatile u8 *)fc_in.f)[i];
        if (!(s & 1) && s == fc_in.seq && n <= FC_MAX) return (int)n;
    }
    return 0;
}
static void fc_put(u32 i) { if (i < 33) { fw_pt_set((u32)HELPER, i, 1); fc_cur = (u8)i; } }
static void fc_go(u32 i) { if (i != fc_cur) { fc_put(i); fw_pt_light((u32)HELPER); fc_moved = MS_NOW; fc_wt = 0; } }
static void fc_take(void) { if (!fc_hold) { fc_own = (u8)fw_pt_get((u32)HELPER); fc_cur = fc_own; fc_hold = 1; fc_moved = MS_NOW - 1000; fc_wt = 0; } }
static u8 fc_same;                   /* still the face the point was chosen for */
static u8 fc_pick;                   /* chosen with the wheel: waited for longer */
static void fc_back(void) { fc_pick = 0; if (fc_hold) { fc_hold = 0; if (fw_pt_get((u32)HELPER) == fc_cur) fc_put(fc_own); } }
static int fc_near(const struct face *f, int n, int x, int y)   /* the face that was at x, y: the nearest, not too far; else -1 */
{
    int i, b = -1, d = 0;
    for (i = 0; i < n; i++) { int v = fc_abs(f[i].x - x) + fc_abs(f[i].y - y); if (v <= f[i].w / 2 + 12 && (b < 0 || v < d)) { b = i; d = v; } }
    return b;
}
/* The camera sees small faces only now and then, two hardly ever in the same frame: remember each for FC_KEEP. */
static struct face fc_m[FC_MAX]; static u32 fc_mt[FC_MAX]; static u8 fc_mc;
static void fc_old(void)             /* forget */
{
    u32 i, k = 0;
    for (i = 0; i < fc_mc; i++) if (MS_NOW - fc_mt[i] <= FC_KEEP) { fc_m[k] = fc_m[i]; fc_mt[k] = fc_mt[i]; k++; }
    fc_mc = (u8)k;
}
static void fc_note(const struct face *f, int n)
{
    int i, k; u32 j, o;
    fc_old();
    for (i = 0; i < n; i++) {
        k = fc_near(fc_m, fc_mc, f[i].x, f[i].y);
        if (k < 0 || (fc_mt[k] == MS_NOW && fc_abs(fc_m[k].x - f[i].x) > 2)) {      /* new, or its place is taken by another of this frame */
            if (fc_mc < FC_MAX) k = fc_mc++;
            else { for (o = 0, j = 1; j < FC_MAX; j++) if (MS_NOW - fc_mt[j] > MS_NOW - fc_mt[o]) o = j; k = (int)o; }
        }
        fc_m[k] = f[i]; fc_mt[k] = MS_NOW;
    }
}
static void fc_poll(void)            /* every ~10 ms */
{
    struct face f[FC_MAX]; int n, k, p; u32 a, keep = fc_pick ? 10000 : FC_KEEP;
    if (GUI_MODE == 281) return;                                       /* capture: nothing moves */
    if (!fc_on || PWR_OFF || GUI_MODE != 1) { fc_back(); fc_n = 0; fc_mc = 0; return; }
    if (fc_seq == fc_in.seq && !fc_hold) return;
    a = fw_af_area_now((u32)HELPER);
    if (a < 1 || a > 4) { fc_back(); fc_n = 0; fc_mc = 0; return; }
    n = fc_copy(f);
    fc_n = (u8)(n > 0 ? n : 0);
    if (n > 0 && fc_seq != fc_in.seq) fc_note(f, n);
    if (fc_hold && fw_pt_get((u32)HELPER) != fc_cur) { fc_hold = 0; fc_pick = 0; fc_rest = MS_NOW; if (!fc_rest) fc_rest = 1; }      /* moved by hand: leave it for 2 s */
    if (fc_rest) { if (MS_NOW - fc_rest < 2000) return; fc_rest = 0; }
    if (fc_seq == fc_in.seq || n <= 0) { if (fc_hold && MS_NOW - fc_seen > keep) fc_back(); fc_seq = fc_in.seq; return; }
    fc_seq = fc_in.seq;
    k = fc_near(f, n, fc_x, fc_y);
    if (!fc_hold && (k < 0 || MS_NOW - fc_seen > 30000)) k = 0;        /* the one of a moment ago, else the camera's first */
    if (k < 0) { if (MS_NOW - fc_seen <= keep) return; fc_pick = 0; fc_same = 0; k = 0; }
    if (!fc_hold) fc_same = 0;
    p = fc_best(&f[k]);
    if (p < 0) { if (fc_hold && MS_NOW - fc_seen > keep) fc_back(); return; }      /* face outside the points */
    fc_x = f[k].x; fc_y = f[k].y; fc_seen = MS_NOW;
    k = fc_same ? fc_stay(&f[k], fc_cur, p) : 0;
    fc_take();
    if (!k && MS_NOW - fc_moved >= 250) fc_go((u32)p);
    if (fc_cur == p) fc_same = 1;
}
/* Live View: the camera's own face detection in its own AF area mode. Its service writes count and main face under a lock that
 * frame, AF and magnifier take to read them; we change the main face just before the lock is released. */
#define fw_fds_unlock ((void (*)(u32))0x4064BB6C)
#define LC_MAX 15
static volatile u32 lc_want;         /* x | y << 16 of the face to go to, 0 none */
static volatile u32 lc_t; static u32 lc_seen; static u16 lc_x, lc_y, lc_fx[LC_MAX], lc_fy[LC_MAX]; static volatile u8 lc_n, lc_main, lc_on;
static u32 lc_ok(u32 a) { return a >= 0x41200000u && a < 0xC0000000u && !(a & 3); }
static int lc_near(const volatile u32 *l, int n, int x, int y)
{
    int i, b = -1, d = 0;
    for (i = 0; i < n; i++, l += 17) {
        int w = (int)l[2], v = fc_abs((int)l[0] + w / 2 - x) + fc_abs((int)l[1] + (int)l[3] / 2 - y);
        if (v <= w && (b < 0 || v < d)) { b = i; d = v; }
    }
    return b;
}
static void lc_wrap(u32 lock)        /* face service task, lock held */
{
    u32 s = lock - 0x128, c = *(u32 *)(s + 0xD4), l = *(u32 *)(s + 0xC8), q = lc_want; int n, i, k;
    if (GUI_MODE == 3 && lc_ok(c) && lc_ok(l)) {
        const volatile u32 *v = (const volatile u32 *)l;
        n = *(volatile u16 *)(c + 0x50);
        if (n > LC_MAX) n = 0;
        if (q) { lc_want = 0; lc_x = (u16)q; lc_y = (u16)(q >> 16); lc_on = 1; lc_seen = MS_NOW; }
        if (lc_on) {
            k = lc_near(v, n, lc_x, lc_y);
            if (k >= 0) { lc_x = (u16)(v[17 * k] + v[17 * k + 2] / 2); lc_y = (u16)(v[17 * k + 1] + v[17 * k + 3] / 2); lc_seen = MS_NOW; *(volatile u16 *)(c + 0x52) = (u16)k; }
            else if (MS_NOW - lc_seen > 2000) lc_on = 0;               /* gone: the camera's choice again */
        }
        for (i = 0; i < n; i++) { lc_fx[i] = (u16)(v[17 * i] + v[17 * i + 2] / 2); lc_fy[i] = (u16)(v[17 * i + 1] + v[17 * i + 3] / 2); }
        lc_main = (u8)*(volatile u16 *)(c + 0x52); lc_n = (u8)n; lc_t = MS_NOW;
    } else lc_on = 0;
    fw_fds_unlock(lock);
}
static void fc_step(int d, char *t)  /* setting dial: the next face to the right / left */
{
    int fx[LC_MAX], id[LC_MAX], n = 0, i, b = -1, w = -1, x, me = -1, c = 1, lv = GUI_MODE == 3; u32 j, a;
    if (lv) {
        if (MS_NOW - lc_t > 2000) { cfg_put(t, "AF area Face Detection"); return; }
        n = lc_n;
        for (i = 0; i < n; i++) { fx[i] = lc_fx[i] * 16 + i; id[i] = i; }
        me = lc_main;
    } else {
        a = fw_af_area_now((u32)HELPER);
        if (a < 1 || a > 4) { cfg_put(t, "AF area Select"); return; }
        if (MS_NOW - fc_in.t > 2000) { cfg_put(t, "half-press first"); return; }
        fc_old();
        for (i = 0; i < fc_mc; i++) if (fc_best(&fc_m[i]) >= 0) { fx[n] = fc_m[i].x * 16 + i; id[n++] = i; }
        if (fc_hold && (b = fc_near(fc_m, fc_mc, fc_x, fc_y)) >= 0) for (i = 0; i < n; i++) if (id[i] == b) me = i;
        b = -1;
    }
    if (!n) { cfg_put(t, "none found"); return; }
    x = me >= 0 && me < n ? fx[me] : fc_x * 16;
    for (i = 0; i < n; i++) {
        if (i == me) continue;
        if ((fx[i] - x) * d > 0 && (b < 0 || (fx[i] - fx[b]) * d < 0)) b = i;        /* next one that way */
        if (w < 0 || (fx[i] - fx[w]) * d < 0) w = i;                                  /* else round to the other end */
    }
    if (b < 0) b = w;
    if (b < 0) b = 0;                /* the only one */
    i = id[b];
    if (lv) { lc_want = (u32)lc_fx[i] | (u32)lc_fy[i] << 16; if (!lc_want) lc_want = 1; lc_main = (u8)i; }
    else {
        fc_x = fc_m[i].x; fc_y = fc_m[i].y; fc_seen = MS_NOW; fc_rest = 0;
        fc_take(); fc_pick = 1; fc_go((u32)fc_best(&fc_m[i]));
    }
    for (i = 0; i < n; i++) if (fx[i] < fx[b]) c++;                                   /* number from the left */
    j = num((u32)c, t); t[j++] = '/'; j += num((u32)n, t + j); t[j] = 0;
}
static volatile u8 wh_n;     /* clicks so far; only the GUI task writes these */
static volatile s8 wh_dir;
static volatile u8 wh_at;    /* and what they are for (index of wh_it) */
#define fw_wfunc ((void (*)(u32 *, u32))0x40680A24)
static u32 usb_get(void) { u32 s1 = afa_s1(); return s1 ? fw_getset(s1, 0x2B5, 0xFF) : 0xFF; }
static u32 usb_name(char *t)
{
    u32 v = usb_get(), i;
    if (v == 0 || v == 1) return cfg_put(t, v ? "PTP" : "MSC");
    i = cfg_put(t, "code "); return i + num(v, t + i);
}
static void usb_set(u32 v)
{
    u32 s1 = afa_s1();
    if (s1 && fw_getset(s1, 0x2B5, 0xFF) != v) fw_set_put((void *)s1, 0x2B5, v, 0xFF);
}
static u32 wh_index(u32 code) { u32 i = 0; while (i < 10 && wh_code[i] != code) i++; return i; }
static void wh_here(void) { u32 i = wh_index(fw_fdial((u32)HELPER)); wh_pos = (u8)(i < 10 ? i : 1); }
static int wheel_wrap(u32 *gui, u32 *ev, u32 a2)
{
    typedef int (*evf)(u32 *, u32);
    int n = ((evf)((u32 *)ev[0])[7])(ev, 0x2C);
    if (n && ((evf)((u32 *)ev[0])[6])(ev, 0x2C)) {
        u32 i = wh_index(fw_fdial(gui[2])), f = i < 10 ? wh_map[i] : 0;
        if (f) {
            if (f > 1) { wh_dir = (s8)(n > 0 ? 1 : -1); wh_at = (u8)f; wh_n++; }
            /* the camera gets none of it: leave as 0x40681EC4 does at the empty position */
            ((volatile u8 *)gui)[0xB8] = 0; gui[0xCC / 4] = (u32)(n > 4 ? 4 : n < -4 ? -4 : n);
            fw_wfunc(gui, 0);
            return 0;
        }
    }
    return fw_wheel(gui, ev, a2);
}
/* function dial turned to a position with a function of ours: say which, and its present value */
static void wheel_tell(void)
{
    static u8 at, n; char t[96]; u32 p = wh_index(fw_fdial((u32)HELPER)), i, f;      /* at = position + 1 */
    if (p + 1 != at) { if (at) n = 3; at = (u8)(p + 1); return; }      /* not at the start; wait till it rests */
    if (!n || --n) return;
    if (p >= 10 || PWR_OFF || (GUI_MODE != 1 && GUI_MODE != 3)) return;
    f = wh_map[p];
    if (!f || f >= WH_FN) return;
    i = cfg_put(t, f == 1 ? "setting dial: nothing" : wh_fname(f));
    if (f > 1 && wh_it[f] != IT_FNXT) { i += cfg_put(t + i, ": "); item_value(wh_it[f], t + i); }      /* next face: its value would step */
    t[36] = 0;
    ov_say(t, polls, 25);
}
static void wheel_poll(void)             /* two values: every click changes over, whichever way; a scale follows the wheel */
{
    static u8 seen;
    char t[96];
    u8 n = (u8)(wh_n - seen), f = wh_at, old = sel; int d = wh_dir;
    u32 i;
    if (!n) return;
    seen = (u8)(seen + n);
    if ((GUI_MODE != 1 && GUI_MODE != 3) || f < 2 || f >= WH_FN) return;
    sel = wh_it[f];
    if (sel == IT_ETTR) {                /* on and off; on = what it was last */
        if (n & 1) { u32 x = et_on | vf_set << 1; if (x) { et_last = (u8)x; x = 0; } else x = et_last ? et_last : 3; et_on = x & 1; vf_set = x >> 1; et_reset(); mark_dirty(polls); }
    } else if (sel == IT_ETPR || sel == IT_LENS || sel == IT_FOCAL || sel == IT_ISO || sel == IT_GRP) { if (n > 4) n = 4; while (n--) change(d); }
    else if (sel == IT_FNXT) { wh_fd = d; if (!fc_on && GUI_MODE == 1) { fc_on = 1; mark_dirty(polls); } }
    else if (n & 1) change(d);
    if ((sel == IT_LENS || sel == IT_GRP) && hooks_on && cur_lens >= 0) { const char *e = exif_hook_install(); if (!e) e = lensmodel_install(); if (e) msg = e; }
    i = cfg_put(t, item_name[sel]); i += cfg_put(t + i, ": ");
    item_value(sel, t + i);
    sel = old;
    t[36] = 0;
    ov_say(t, polls, 40);
}

/* ---- AF Fine Adjustment for a computer on the USB cable (K-1 Mother) ----
 * The camera has no PTP operation for it. Its operation 0x900F (state, 143 words) refuses any parameter
 * (0x405A66F4, answer 0x2006); with our mark as the first one we accept it, take the order, and put our
 * numbers into the last 16 words of that one answer. Without the mark everything is as stock.
 * Parameters: mark, order, value, number of the order. Orders: 0 look, 1 try (only the AF processor's present value,
 * 0x405DD92C, nothing saved; zoom points rest meanwhile), 2 store for the mounted lens as the menu does, 3 back to
 * the value it would have, 4 zoom point at the present focal length (replaces one within 5 %), 5 delete the lens's
 * zoom points, 6 tell zoom point <value>.
 * The PTP task only notes the order; k1poll carries it out. */
#define RM_MARK 0x4B314D4Fu
#define RM_N 16
#define fw_noparam ((int (*)(u32 *))0x405A66F4)
#define fw_putarr  ((void (*)(void *, u32 *, u32, u32, u32))0x405A71BC)
static u32 rm_w[RM_N];
static volatile u32 rm_ord, rm_val, rm_seq;
static volatile u8 rm_hit, rm_live;              /* rm_live: polls left to keep the numbers fresh */
static int rm_param_wrap(u32 *op)
{
    rm_hit = 0;
    if (rm_try) rm_live = 100;                       /* any state request: the computer is still there */
    if (op[7] != RM_MARK) return fw_noparam(op);
    if (op[8] && !rm_ord && op[10] != rm_seq) { rm_seq = op[10]; rm_val = op[9]; rm_ord = op[8]; }
    rm_hit = 1; rm_live = 100;
    return 1;
}
static void rm_put_wrap(void *st, u32 *w, u32 off, u32 size, u32 n)
{
    u32 i;
    if (rm_hit && n > RM_N) for (i = 0; i < RM_N; i++) w[n - RM_N + i] = rm_w[i];
    rm_hit = 0;
    fw_putarr(st, w, off, size, n);
}
static u32 rm_zoom(u32 ord, int v)      /* zoom points of the mounted lens */
{
    u8 ix[ZP_LENS];
    u32 n, i, k;
    zl_lens();
    if (zl.ser < 3 || !zl.mm) return 5;
    n = zp_list(ix);
    if (ord == 6) {
        if (v < 0 || (u32)v >= n) return 7;
        rm_w[15] = (u32)zp[ix[v]].mm << 16 | (u16)zp[ix[v]].v;
        return 0;
    }
    if (ord == 5) {
        for (i = k = 0; i < zp_n; i++) if (zp[i].ser != zl.ser || zp[i].id != zl.id) zp[k++] = zp[i];
        zp_n = (u8)k;
    } else {
        if (!zp_put(v)) return 8;
    }
    zp_dirty = 1; rm_try = 0; zl_try = 0;
    return 0;
}
static u32 rm_do(u32 ord, int v)        /* 0 done, else why not */
{
    u32 c = *(volatile u32 *)(HELPER + 0x18);
    if (GUI_MODE == 281 || K_HALF || K_AFB) return 1;                       /* busy */
    if (ord > 6) return 2;
    if ((ord == 1 || ord == 2 || ord == 4) && (v < -CAL_MAX || v > CAL_MAX)) return 3;
    if (!afa_s1()) return 4;
    if (ord == 3) { rm_try = 0; zl_try = 0; fw_af_apply(HELPER); return 0; }
    if (ord >= 4) return rm_zoom(ord, v);
    if (ord == 2) return af_store(v, 0) ? 5 : 0;                            /* no AF lens, or the list is full */
    if (!*(volatile u8 *)0x41602080u) return 6;                             /* AF Fine Adjustment is off */
    if (c < 0x41200000u || c >= 0x48000000u || (c & 3)) return 4;
    rm_try = 1;
    fw_af_val(c, (u32)v & 0xFF);
    return 0;
}
static void rm_poll(void)
{
    u32 s1, info[0x24], o = rm_ord;
    int d = 0;
    typedef u32 (*itf)(void *, u32);
    if (zp_dirty && GUI_MODE != 281 && MS_NOW - shot_ms > 15000) zp_save();      /* ordered over USB: not while a picture may still be written */
    if (!rm_live && !o) {
        if (rm_try) { rm_try = 0; zl_try = 0; fw_af_apply(HELPER); }      /* the computer has gone */
        return;
    }
    if (rm_live) rm_live--;
    if (o) { rm_w[5] = rm_do(o, (int)rm_val); rm_w[4] = rm_seq; }
    if ((s1 = afa_s1()) != 0 && GUI_MODE != 281) {
        itf it;
        cal_refresh();
        fw_li_ctor(info);
        fw_li_get(HELPER, info);
        it = (itf)((u32 *)info[0])[2];
        rm_w[9] = it(info, 1) & 0xFF;
        rm_w[10] = ((it(info, 0xF) & 0x3FFF) | it(info, 7) << 14) & 0xFFFF;      /* as 0x4063DAE0 */
        rm_w[11] = fw_li_mm(0, info);
        fw_afa_key(s1, info);
        rm_w[8] = fw_afa_known(s1) ? (u32)fw_afa_value(s1) : 99;
        fw_li_dtor(info);
        { u8 ix[ZP_LENS]; zl_lens(); rm_w[3] = zp_list(ix) | (u32)zp_dirty << 8 | (u32)zp_fail << 9; }
    }
    rm_w[6] = (u32)cal_applied(); rm_w[7] = *(volatile u8 *)0x41602080u ? cal_mode : 0;
    rm_w[12] = a_defocus(&d) ? (u32)d : 0x7FFFFFFFu;
    rm_w[13] = GUI_MODE; rm_w[14] = CAL_MAX;
    rm_w[0] = RM_MARK; rm_w[1] = 2; rm_w[2]++;
    if (o) rm_ord = 0;
}

#ifdef CLOG
/* ---- colour log (test builds: K1_CFLAGS=-DCLOG) ----
 * The metering planes (R, G1, G2, B per cell) of the last frame before a capture, from Live View (u16 planes) and from the
 * viewfinder's metering sensor (u32 sums), are kept in memory and written to K1\COLOUR.TXT 16 s after the last picture.
 * One byte per cell: 16 x log2(value); viewfinder values are brought to 16 x 255 first. */
#define CL_CELLS 4800
#define CL_SHOTS 12
struct cls { u32 t, kind, cols, rows, n, bv, er, sh; u16 v[4][CL_CELLS]; };
struct cle { u32 t, kind, cols, rows, n, bv, er, sh; u8 g[4][CL_CELLS]; };
static struct cls *cl_s;             /* two snapshots: one is being filled */
static struct cle *cl_e;
static u8 cl_cur, cl_n, cl_in, cl_no; static volatile u8 cl_hold;
static struct { u32 t, last, calls, why, what; } cl_m[CL_SHOTS]; static u8 cl_mn;   /* pictures without data */
static u32 cl_bad;                   /* last pointer or size refused */
static int cl_ok(u32 p, u32 a) { return p >= 0x41200000u && p < 0xC0000000u && !(p & (a - 1)); }
static void cl_alloc(void)
{
    static u8 tried; u32 b;
    if (tried) return;
    tried = 1;
    b = fw_pool_alloc(*(u32 *)0x412011C4u, 2 * sizeof(struct cls) + CL_SHOTS * sizeof(struct cle) + 16, 0, 0);
    if (b < 0x40000000u) return;
    b = (b + 7) & ~7u;
    cl_e = (struct cle *)b;
    { struct cls *q = (struct cls *)(cl_e + CL_SHOTS); q[0].t = q[1].t = 0; cl_s = q; }
}
static struct cls *cl_slot(void) { return !cl_s || cl_hold || GUI_MODE == 281 || MS_NOW - cl_s[cl_cur].t < 60 ? 0 : &cl_s[!cl_cur]; }
static void cl_lv(u8 *ae)            /* Live View metering frame */
{
    u32 src = *(volatile u32 *)(ae + 4), i, k, n; struct cls *q = cl_slot();
    if (!q) return;
    if (!cl_ok(src, 4)) { cl_bad = src; return; }
    q->cols = *(volatile u16 *)src; q->rows = *(volatile u16 *)(src + 2); n = q->cols * q->rows;
    if (!n || n > CL_CELLS) { cl_bad = n; return; }
    for (i = 0; i < 4; i++) {
        const volatile u16 *p = *(const volatile u16 **)(src + 8 + 4 * i);
        if (!cl_ok((u32)p, 2)) { cl_bad = (u32)p; return; }
        for (k = 0; k < n; k++) q->v[i][k] = p[k];
    }
    q->kind = 1; q->n = 0; q->bv = *(volatile u32 *)(ae + 0xC40); q->er = (u32)(int)et_b; q->sh = (u32)et_live;
    q->t = MS_NOW; cl_cur = !cl_cur;
}
static void cl_vf(const u32 *const *p, u32 n, u32 bv, u32 er, int sh)
{
    u32 i, k; struct cls *q = cl_slot();
    if (!q) return;
    for (i = 0; i < 4; i++) for (k = 0; k < VF_CELLS; k++) { u32 a = p[i][k]; if (a > 255 * n) a = 255 * n; q->v[i][k] = (u16)udiv(a * 16, n); }
    q->kind = 2; q->cols = 30; q->rows = 45; q->n = n; q->bv = bv; q->er = er; q->sh = (u32)sh;
    q->t = MS_NOW; cl_cur = !cl_cur;
}
static void cl_poll(void)            /* every ~10 ms */
{
    u32 i, k, n; char b[32];
    if (GUI_MODE == 281) {
        struct cls *q; struct cle *x;
        if (cl_in) return;
        cl_in = 1;
        if (!cl_s) return;
        q = &cl_s[cl_cur];
        if (!q->t || MS_NOW - q->t > 3000 || cl_n >= CL_SHOTS) {
            if (cl_mn < CL_SHOTS) { cl_m[cl_mn].t = MS_NOW; cl_m[cl_mn].last = q->t; cl_m[cl_mn].calls = cl_calls; cl_m[cl_mn].why = cl_why; cl_m[cl_mn++].what = cl_what; }
            ov_say(cl_n >= CL_SHOTS ? "COLOUR LOG FULL" : "NO COLOUR DATA", polls, 25); return; }
        cl_hold = 1;
        x = &cl_e[cl_n];
        for (i = 0; i < 8; i++) (&x->t)[i] = (&q->t)[i];
        n = q->cols * q->rows;
        for (i = 0; i < 4; i++) for (k = 0; k < n; k++) { u32 v = q->v[i][k]; x->g[i][k] = (u8)(v ? log2q8(v) >> 4 : 0); }
        cl_n++; q->t = 0; cl_hold = 0;
        i = cfg_put(b, "COLOUR "); i += num(cl_n, b + i); cfg_put(b + i, x->kind == 1 ? " LV" : " VF"); ov_say(b, polls, 25);
        return;
    }
    cl_in = 0;
    if ((!cl_n && !cl_mn) || ac_st || PWR_OFF || (GUI_MODE != 1 && GUI_MODE != 3) || K_HALF || K_AFB || MS_NOW - shot_ms < 16000) return;
    {
        static char l[300];
        const char *op[4] = { "MED_fopen", "C:\\K1\\COLOUR.TXT", "a", 0 }, *pu[3] = { "MED_fputs", l, 0 }, *cl[2] = { "MED_fclose", 0 };
        ov_say("WRITING COLOUR LOG", polls, 60);
        if (fw_med_fopen(3, op) != 0) { op[2] = "w"; if (fw_med_fopen(3, op) != 0) { cl_n = cl_mn = 0; ov_say("COLOUR LOG: CARD ERROR", polls, 30); return; } }
        for (n = 0; n < cl_n; n++) {
            const struct cle *x = &cl_e[n];
            u32 m = x->cols * x->rows, c;
            i = cfg_put(l, "SHOT "); i += num(++cl_no, l + i); i += cfg_put(l + i, " f "); i += num((u32)fw_ap_f10(HELPER), l + i);
            for (k = 0; k < 8; k++) { l[i++] = ' '; i += hexn((&x->t)[k], 8, l + i); }
            l[i++] = ' '; i += hexn(cl_bad, 8, l + i); l[i++] = '\n'; l[i] = 0;
            fw_med_fputs(2, pu);
            for (k = 0; k < 4; k++) for (c = 0; c < m; ) {
                for (i = 0; i < 240 && c < m; c++) i += hexn(x->g[k][c], 2, l + i);
                l[i++] = '\n'; l[i] = 0;
                fw_med_fputs(2, pu);
            }
            fw_dly_tsk(20);
        }
        for (n = 0; n < cl_mn; n++) {        /* time, time of the last frame kept, frames seen, reason, value */
            i = cfg_put(l, "MISS");
            for (k = 0; k < 5; k++) { l[i++] = ' '; i += hexn((&cl_m[n].t)[k], 8, l + i); }
            l[i++] = '\n'; l[i] = 0;
            fw_med_fputs(2, pu);
        }
        i = cfg_put(l, "END "); i += hexn(cl_calls, 8, l + i); l[i++] = '\n'; l[i] = 0; fw_med_fputs(2, pu);
        fw_med_fclose(1, cl);
        cl_n = cl_mn = 0;
        ov_say("COLOUR LOG SAVED", polls, 25);
    }
}
#endif
#ifdef SCLOG
/* ---- scene log (test builds: K1_CFLAGS=-DSCLOG), reads only ----
 * From the viewfinder's metering hook: as+0x10 = R (AeSensorRGBToAFService), R+0x88 = the packet for the AF core (0x1C0 bytes),
 * R+0xBC = svc (AeSensorService). Every change of faces / tracker / AF mode goes to a list in memory; at a capture also the
 * packet, the service's fields and (twice) the sensor's raw frame and the 720 x 480 picture. K1\SCENE.TXT, 16 s after the last. */
#define SC_EV 240
#define SC_SH 8
#define SC_IMG 100000u
#define SC_B 30
struct sce { u32 t; u8 b[SC_B]; };
struct scs { u32 t, p[40]; u8 pk[0x1C0], fl[0x160], sv[0x40]; };
static struct sce *sc_e; static struct scs *sc_s; static u8 *sc_i;
static volatile u32 sc_r, sc_as; static volatile u8 sc_nf; static u8 sc_ns, sc_in, sc_ni, sc_no, sc_sh[2]; static u16 sc_ne; static u32 sc_calls, sc_why, sc_iw[2], sc_ih[2], sc_ia[4];
static int sc_ok(u32 p) { return p >= 0x41200000u && p < 0xC0000000u && !(p & 3); }
static void sc_alloc(void)
{
    static u8 tried; u32 b;
    if (tried) return;
    tried = 1;
    b = fw_pool_alloc(*(u32 *)0x412011C4u, SC_EV * sizeof(struct sce) + SC_SH * sizeof(struct scs) + 4 * SC_IMG + 16, 0, 0);
    if (b < 0x40000000u) return;
    b = (b + 7) & ~7u;
    sc_s = (struct scs *)b; sc_i = (u8 *)(sc_s + SC_SH); sc_e = (struct sce *)(sc_i + 4 * SC_IMG);
}
static void sc_hook(u32 as)          /* metering task, each frame */
{
    u32 r = *(u32 *)(as + 0x10), svc, pk, i, same = 1; u8 b[SC_B]; volatile u8 *m = KEYS;
    sc_calls++;
    if (!sc_e || !sc_ok(r)) { sc_why = 1; return; }
    svc = *(u32 *)(r + 0xBC); pk = *(u32 *)(r + 0x88);
    if (!sc_ok(svc) || !sc_ok(pk)) { sc_why = 2; return; }
    sc_why = 0; sc_r = r; sc_as = as;
    b[0] = *(u8 *)(pk + 6); b[1] = *(u8 *)(pk + 0x1B8); b[2] = (u8)fw_is_af((u32)HELPER); b[3] = (u8)((u32 (*)(u32))0x4062B1E4)((u32)HELPER);
    b[4] = *(u8 *)(svc + 0x8CCF); b[5] = *(u8 *)(svc + 0x76); b[6] = *(u8 *)(svc + 0x93E0); b[7] = (u8)m[5];
    for (i = 0; i < 8; i++) b[8 + i] = *(u8 *)(pk + 7 + i);                       /* first face */
    b[16] = *(u8 *)(pk + 0x1B9); b[17] = *(u8 *)(pk + 0x1BC); b[18] = *(u8 *)(pk + 0x1BD); b[19] = *(u8 *)(*(u32 *)(r + 0x8C) + 0x204);
    i = *(u32 *)(*(u32 *)(as + 0x10) + 0x7C);                                     /* d: sensor mode, samples per cell */
    i = sc_ok(i) ? *(u32 *)(i + 0x18) : 0;
    b[20] = sc_ok(i) ? *(u8 *)(i + 0x24) : 0xEE; b[21] = sc_ok(i) ? *(u8 *)(i + 0xAD) : 0xEE; b[22] = sc_ok(i) ? *(u8 *)(i + 0xAC) : 0xEE;
    b[23] = *(u8 *)(as + 0x7C); b[24] = *(u8 *)(svc + 0x249); b[25] = (u8)(fc_on | fc_hold << 1 | (fc_rest ? 4 : 0) | vf_set << 3);
    b[26] = fc_cur; b[27] = (u8)fw_pt_get((u32)HELPER); b[28] = fc_n; b[29] = (u8)(fc_bad ? 1 : 0);
    sc_nf = b[0];
    if (sc_ne) { for (i = 0; i < 7; i++) if (sc_e[sc_ne - 1].b[i] != b[i]) same = 0; for (i = 20; i < SC_B; i++) if (sc_e[sc_ne - 1].b[i] != b[i]) same = 0; if (MS_NOW - sc_e[sc_ne - 1].t > 1000) same = 0; } else same = 0;
    if (!same && sc_ne < SC_EV) { for (i = 0; i < SC_B; i++) sc_e[sc_ne].b[i] = b[i]; sc_e[sc_ne].t = MS_NOW; sc_ne++; }
}
static void sc_image(u32 k, u32 a, u32 w, u32 h, u32 step)   /* 16-bit samples -> 8 bits, every step-th */
{
    const volatile u16 *p = (const volatile u16 *)a; u32 x, y, mx = 0, s = 0, n = 0; u8 *o = sc_i + k * SC_IMG;
    sc_ia[k] = a;
    if (!(k & 1)) { for (x = 0; x < w * h; x += 7) if (p[x] > mx) mx = p[x]; while ((mx >> s) > 255) s++; sc_sh[k >> 1] = (u8)s; }
    for (y = 0; y < h; y += step) for (x = 0; x < w && n < SC_IMG; x += step) o[n++] = (u8)(p[y * w + x] >> s);
}
static void sc_shot(void)
{
    u32 r = sc_r, svc, pk, i, a, f; struct scs *x = &sc_s[sc_ns];
    if (!sc_s || sc_ns >= SC_SH || !sc_ok(r)) return;
    svc = *(u32 *)(r + 0xBC); pk = *(u32 *)(r + 0x88); x->t = MS_NOW;
    for (i = 0; i < 0x1C0; i++) x->pk[i] = *(volatile u8 *)(pk + i);
    f = *(u32 *)(r + 0x84);
    for (i = 0; i < 0x160; i++) x->fl[i] = sc_ok(f) ? *(volatile u8 *)(f + i) : 0xEE;
    a = *(u32 *)(svc + 0x8C88);
    for (i = 0; i < 0x40; i++) x->sv[i] = sc_ok(a) ? *(volatile u8 *)(a + i) : 0xEE;
    for (i = 0; i < 40; i++) x->p[i] = 0;
    x->p[0] = sc_as; x->p[1] = r; x->p[2] = svc; x->p[3] = pk; x->p[4] = f; x->p[5] = *(u32 *)(r + 0x80); x->p[6] = *(u32 *)(svc + 0x8D68); x->p[7] = *(u32 *)(svc + 0x8C84);
    for (i = 0; i < 4; i++) x->p[8 + i] = *(u32 *)(svc + 0x8CD0 + 4 * i);      /* raw frames */
    for (i = 0; i < 8; i++) x->p[12 + i] = *(u32 *)(svc + 0x8CE4 + 4 * i);     /* +0xC: the 720 x 480 pictures */
    for (i = 0; i < 4; i++) x->p[20 + i] = *(u32 *)(svc + 0x24C + 4 * i);      /* scales of the face list */
    for (i = 0; i < 8; i++) x->p[24 + i] = *(u32 *)(svc + 0xEC + 4 * i);       /* face list as it comes in */
    for (i = 0; i < 8; i++) x->p[32 + i] = *(u32 *)(svc + 0x2C8 + 4 * i);
    if (sc_ni < 2) {
        u32 w = *(u16 *)(x->sv + 0x1C), h = *(u16 *)(x->sv + 0x1E), q = x->p[6] & 3;
        if (sc_ok(a) && w >= 60 && h >= 40 && w * h <= 4 * SC_IMG && sc_ok(x->p[8 + q])) {
            u32 st = w * h > SC_IMG ? 2 : 1;
            sc_iw[sc_ni] = (w + st - 1) >> (st - 1); sc_ih[sc_ni] = (h + st - 1) >> (st - 1); sc_image(2u * sc_ni, x->p[8 + q], w, h, st);
        }
        if (sc_ok(x->p[15 + sc_ni])) sc_image(2u * sc_ni + 1, x->p[15 + sc_ni], 720, 480, 2);
        sc_ni++;
    }
    sc_ns++;
}
static char sc_l[300];
static void sc_bytes(const u8 *p, u32 n)
{
    const char *pu[3] = { "MED_fputs", sc_l, 0 }; u32 i, c, k = 0;
    for (c = 0; c < n; ) { for (i = 0; i < 240 && c < n; c++) i += hexn(p[c], 2, sc_l + i); sc_l[i++] = '\n'; sc_l[i] = 0; fw_med_fputs(2, pu); if (!(++k & 31)) fw_dly_tsk(5); }
}
static void sc_poll(void)            /* every ~10 ms */
{
    static u8 nf; u32 i, n, k; char t[24];
    const char *op[4] = { "MED_fopen", "C:\\K1\\SCENE.TXT", "a", 0 }, *pu[3] = { "MED_fputs", sc_l, 0 }, *cl[2] = { "MED_fclose", 0 };
    if (GUI_MODE == 281) { if (!sc_in) { sc_in = 1; sc_shot(); } return; }
    sc_in = 0;
    if (sc_nf != nf) { nf = sc_nf; i = cfg_put(t, "FACES: "); num(nf, t + i); ov_say(t, polls, 30); { static u32 bp; if (nf && MS_NOW - bp > 1500) { bp = MS_NOW; cal_beep(1); } } }
    if (!sc_ns || ac_st || PWR_OFF || GUI_MODE != 1 || K_HALF || K_AFB || MS_NOW - shot_ms < 16000) return;
    ov_say("WRITING SCENE LOG", polls, 300);
    if (fw_med_fopen(3, op) != 0) { op[2] = "w"; if (fw_med_fopen(3, op) != 0) { sc_ns = 0; ov_say("SCENE LOG: CARD ERROR", polls, 30); return; } }
    i = cfg_put(sc_l, "LOG "); i += num(++sc_no, sc_l + i); sc_l[i++] = ' '; i += hexn(sc_calls, 8, sc_l + i); sc_l[i++] = ' '; i += num(sc_why, sc_l + i); sc_l[i++] = '\n'; sc_l[i] = 0; fw_med_fputs(2, pu);
    for (n = 0; n < sc_ne; n++) {
        i = cfg_put(sc_l, "E "); i += hexn(sc_e[n].t, 8, sc_l + i);
        for (k = 0; k < SC_B; k++) { sc_l[i++] = ' '; i += hexn(sc_e[n].b[k], 2, sc_l + i); }
        sc_l[i++] = '\n'; sc_l[i] = 0; fw_med_fputs(2, pu);
    }
    for (n = 0; n < sc_ns; n++) {
        i = cfg_put(sc_l, "SHOT "); i += hexn(sc_s[n].t, 8, sc_l + i); sc_l[i++] = '\n'; sc_l[i] = 0; fw_med_fputs(2, pu);
        for (k = 0, i = 0; k < 40; k++) { i += hexn(sc_s[n].p[k], 8, sc_l + i); sc_l[i++] = (k % 20 == 19) ? '\n' : ' '; if (k % 20 == 19) { sc_l[i] = 0; fw_med_fputs(2, pu); i = 0; } }
        sc_bytes(sc_s[n].pk, 0x1C0); sc_bytes(sc_s[n].fl, 0x160); sc_bytes(sc_s[n].sv, 0x40);
    }
    if (sc_no == 1) for (n = 0; n < 2u * sc_ni; n++) {
        u32 w = n & 1 ? 360 : sc_iw[n >> 1], h = n & 1 ? 240 : sc_ih[n >> 1];
        if (!sc_ia[n] || !w) continue;
        i = cfg_put(sc_l, "IMG "); i += num(n, sc_l + i); sc_l[i++] = ' '; i += num(w, sc_l + i); sc_l[i++] = ' '; i += num(h, sc_l + i); sc_l[i++] = ' '; i += num(sc_sh[n >> 1], sc_l + i); sc_l[i++] = ' '; i += hexn(sc_ia[n], 8, sc_l + i); sc_l[i++] = '\n'; sc_l[i] = 0; fw_med_fputs(2, pu);
        sc_bytes(sc_i + n * SC_IMG, w * h);
    }
    cfg_put(sc_l, "END\n"); fw_med_fputs(2, pu); fw_med_fclose(1, cl);
    sc_ns = 0; sc_ne = 0;
    ov_say("SCENE LOG SAVED", polls, 30);
}
#endif
static void sr_poll(void)
{
    u32 g;
    if (!sr_want || MS_NOW - sr_t < 800 || af_lens()) return;          /* an AF lens tells its own focal length */
    g = sr_gui();
    if (sr_sent() == sr_want - 1 && (!g || (fw_fl_recent(g, 0) & 0xFF) == sr_want - 1u)) { sr_try = 0; return; }
    if (sr_try >= 3) return;
    if (PWR_OFF || (GUI_MODE != 1 && GUI_MODE != 3) || K_HALF || K_AFB || ac_st || rm_try || MS_NOW - shot_ms < 2000) return;
    sr_try++;
    set_sr_focal();                      /* Input Focal Length may have been changed in the camera's menu: the profile wins */
    if (g) { fw_set_sync(g); fw_fl_choose(g, sr_want - 1u); }          /* as the camera's menu does it */
    fw_af_apply(HELPER);
}
int k1poll(int argc, char **argv)
{
    (void)argc; (void)argv;
    polls++;
    if (!(polls & 31)) cal_refresh();
    if (GUI_MODE == 281) { shot_ms = MS_NOW; shot_seen = 1; }
    if (state_dirty && (u16)(polls - dirty_at) >= 30) save_state();   /* ~3 s after the last change */
    if (!hooks_on) {
        last_gui = GUI_MODE;
        /* Install the patches only once the camera has finished starting (at least ~8 s after the
         * module was loaded, any screen but the start-up one), ONE patch per poll (~0.1 s apart). */
        const char *e;
        u32 i;
        for (i = 0; i < 10; i++) { if (polls >= 20) cal_step(); fw_dly_tsk(10); }   /* calibration needs no patches */
        if (polls >= 20 && GUI_MODE != 281 && GUI_MODE != 0 && !PWR_OFF && K_HOT) goto hot;   /* menu before the patches */
        if (polls < INSTALL_POLLS || GUI_MODE == 281 || GUI_MODE == 0) { prog(); return 0; }
        e = install_step(inst_step);
        if (e) { msg = inst_err = e; hooks_on = 1; ready_msg(e); return 0; }
        if (++inst_step >= NINST) { hooks_on = 1; set_sr_focal(); ready_msg(0); return 0; }
        prog();
        return 0;
    }
    lw_poll();
    ov_tick(polls);
    sr_poll();
    mf_poll();
    rm_poll();
    wheel_poll();
    wheel_tell();
    et_osd();
    if (polls & 1) zp_poll();
    td_poll();
    if (hooks_on) {          /* ~100 ms of 10 ms steps, so no rear-dial click is missed */
        u32 i;
        for (i = 0; i < 10 && !(!PWR_OFF && K_HOT); i++) { rear_dial_step(); cal_step(); fc_poll();
#ifdef VFLOG
            vf_poll();
#endif
#ifdef CLOG
            cl_poll();
#endif
#ifdef SCLOG
            sc_poll();
#endif
            fw_dly_tsk(10); }
    }
    if (ac_open && !ac_st) {               /* result of the automatic calibration: the menu opens on its row */
        u32 t = MS_NOW - ac_t;
        if (PWR_OFF || K_HALF || t > 10000) ac_open = 0;
        else if (t > 1000 && (GUI_MODE == 1 || GUI_MODE == 3)) { ac_open = 0; run_menu(); return 0; }
    }
hot:
    if (!PWR_OFF && K_HOT) {               /* held ~1.5 s, timed here (the poll rate varies) */
        u32 i;
        for (i = 0; i < 150; i++) {
            if (PWR_OFF || !K_HOT) return 0;
            fw_dly_tsk(10);
        }
        run_menu();
        lw_quiet = lw_key;
    }
    return 0;
}

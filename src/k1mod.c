/* pentax-k1-mod: lens profiles and Av exposure for lenses without an A position (K-1 Mark I 2.51).
 * Relocatable module, loaded from the SD card by k1load (script mode, nothing is flashed).
 * Shell commands: k1lens FILE (lens profiles + saved state), k1poll (called by the script loop). */
#include "fw.h"
#define fw_dly_tsk   ((int (*)(int))0x403B0578)   /* uITRON dly_tsk (ms) */
#define L1          ((volatile u32 *)0x01000000)
static u32 rq_tv2;   /* shutter code used for the current shot after our shift (0 = none) */
static void tv_to_exif(u32 c, u32 *num, u32 *den, u32 *mn);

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

static u32 num(u32 n, char *o)   /* decimal, returns length */
{
    u32 i = 0;
    if (n >= 100) o[i++] = (char)('0' + n / 100);
    if (n >= 10)  o[i++] = (char)('0' + n / 10 % 10);
    o[i++] = (char)('0' + n % 10);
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
/* With interrupts on, the task could be switched (and moved to the other core) in the middle of
 * the sequence below, so the by-address cache clean ran on the wrong core: random crashes when
 * patching a running camera. Hence IRQs off for the whole sequence. */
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
    ist = irq_off();
    put_table(al, (fw & ~0x8C00u) | 0x0C00u | 0x10u);
    sync_all();
    if (*p != old) err = "PATCH_OLD_MISMATCH";
    else {
        *p = neu;
        fw_dclean((u32)p, 4);
        fw_l2range(addr, 4);               /* PA = the real address */
    }
    put_table(al, save);
    sync_all();
    irq_restore(ist);
    if (!err && *(volatile u32 *)addr != neu) err = "PATCH_WRITE_FAILED";
    return err;
}

/* ---- lens profiles : C:\\K1\\LENSES.TXT, one lens per line "name, max aperture, type"
 * type A = lens with contacts (name only), S = K-mount auto aperture without contacts,
 * M = manual stop-down (M42 etc.). */
#define fw_readfile  ((int (*)(const char *, void *, u32))0x4065AAD0)  /* reads <= size-0x30, zero-terminates */
#define MAXLENS 32
struct lens { char name[33]; u8 type; u16 fmax; u16 focal; };   /* fmax = F x 10 */
static struct lens lenses[MAXLENS];
static u32 nlens;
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

static u16 focal_from_name(const char *n)   /* number directly before "mm", else before " f/" */
{
    const char *p;
    u32 v;
    for (p = n; *p; p++)
        if (p[0] == 'm' && p[1] == 'm' && p > n && is_digit(p[-1])) {
            const char *q = p; v = 0;
            while (q > n && is_digit(q[-1])) q--;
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

static void load_lenses(char *buf)
{
    char *line = buf;
    nlens = 0;
    while (*line && nlens < MAXLENS) {
        char *end = line, *c1 = 0, *c2 = 0, *p;
        while (*end && *end != '\n' && *end != '\r') end++;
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
            l->focal = focal_from_name(l->name);
            if (i && l->fmax >= 5 && l->fmax <= 450 && (l->type == 'A' || l->type == 'S' || l->type == 'M')) nlens++;
        }
        line = end;
        while (*line == '\n' || *line == '\r') line++;
    }
}

static const char *exif_hook_install(void);
static void load_state(void);
int k1lens(int argc, char **argv)
{
    char msg[16] = "LENSES ";
    char *buf = fw_alloc(0x1030);
    int n;
    if (!buf) { say("4", "LENSES_NO_MEMORY", "1"); return -1; }
    n = fw_readfile(argc > 1 ? argv[1] : "C:\\K1\\LENSES.TXT", buf, 0x1030);
    if (n <= 0) { say("4", "LENSES_NOT_FOUND", "1"); return -2; }
    load_lenses(buf);       /* the buffer is left allocated (small, once per power-on) */
    load_state();
    num(nlens, msg + 7);
    say("4", msg, "1");
    return 0;
}

static int streq(const char *a, const char *b);

/* ---- saved state: C:\\K1\\STATE.TXT = "<F x 10> A<Av exposure 0/1> <lens name>" (one line) ----
 * Written with the firmware shell's own file commands (MED_fopen "w" / MED_fputs / MED_fclose;
 * they share one file handle at 0x41202D40), read back at start-up by k1lens. */
#define fw_med_fopen   ((int (*)(int, const char **))0x4099E6F4)
#define fw_med_fputs   ((int (*)(int, const char **))0x409A0D10)
#define fw_med_fclose  ((int (*)(int, const char **))0x4099E990)
#define STATE_FILE     "C:\\K1\\STATE.TXT"
static u8 av_mode;    /* Av exposure: 0 off, 1 on (lens stops down at release, longer shutter time) */
static u8 state_dirty;
static u16 dirty_at;

static void save_state(void)
{
    char line[64];
    const char *op[4] = { "MED_fopen", STATE_FILE, "w", 0 };
    const char *pu[3] = { "MED_fputs", line, 0 };
    const char *cl[2] = { "MED_fclose", 0 };
    u32 i = 0, k;
    const char *n = cur_lens >= 0 ? lenses[cur_lens].name : "";
    i += num(cur_lens >= 0 ? cur_f : 0, line + i); line[i++] = ' ';
    line[i++] = 'A'; line[i++] = (char)('0' + av_mode); line[i++] = ' ';
    for (k = 0; n[k] && i < sizeof(line) - 1; k++) line[i++] = n[k];
    while (i < 60) line[i++] = ' ';   /* "w" doesn't truncate: overwrite what an older, longer line left */
    line[i] = 0;
    if (fw_med_fopen(3, op) != 0) return;
    fw_med_fputs(2, pu);
    fw_med_fclose(1, cl);
    state_dirty = 0;
}
static void mark_dirty(u16 now) { state_dirty = 1; dirty_at = now; }

static void load_state(void)   /* after load_lenses */
{
    char b[0x40 + 0x30];
    u32 f = 0, i;
    char *p = b, *nm;
    if (fw_readfile(STATE_FILE, b, sizeof(b)) <= 0) return;
    while (is_digit(*p)) f = f * 10 + (u32)(*p++ - '0');
    while (*p == ' ') p++;
    while (is_digit(*p)) p++;                       /* older files: a zebra value */
    while (*p == ' ') p++;
    if (p[0] == 'A' && p[1] >= '0' && p[1] <= '2' && p[2] == ' ') { av_mode = p[1] != '0'; p += 3; }
    nm = p;
    while (*p && *p != '\r' && *p != '\n') p++;
    *p = 0;
    while (p > nm && p[-1] == ' ') *--p = 0;
    for (i = 0; *nm && i < nlens; i++)
        if (streq(lenses[i].name, nm)) {
            lens_sel = (int)i + 1;
            cur_f = (f >= lenses[i].fmax && f <= 450) ? (u16)f : lenses[i].fmax;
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
static int mn_series1;      /* LensType byte 0 + 1 of the last MakerNote written, 0 = none yet */
static void fz_snap(u8 *entry);
static u8 mismatch_new;     /* set when a picture shows a lens that doesn't fit the profile type */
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
        if (*(u16 *)d == 0 && cur_lens >= 0 && cur_f && lenses[cur_lens].type != 'A')
            fw_set16(entry, 0, cur_f);
    }
    if (entry && *(volatile u16 *)(entry + 4) == 0x0224) fz_snap(entry);   /* AF info: focuszoom */
    if (entry && *(volatile u16 *)(entry + 4) == 0x3F) {     /* LensType: 2 bytes, part 0 = series */
        mn_series1 = (int)(fw_entry_get(entry, 0) & 0xFF) + 1;
        if (profile_mismatch()) mismatch_new = 1;
    }
    return r;
}
static int lens_series(void) { return mn_series1 - 1; }   /* MakerNote is filled before LensModel */

static void apply_fnumber(u8 *entry)   /* after the camera filled it: our aperture if it wrote 0 */
{
    shot_manual = fw_entry_get(entry, 0) == 0;
    if (shot_manual && cur_lens >= 0 && cur_f && lenses[cur_lens].type != 'A') {
        fw_entry_set(entry, 0, cur_f);
        fw_entry_set(entry, 1, 10);
    }
}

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
 * 0xA434 holding the profile name. Builders: 0x4046C8E4 (Exif/JPEG + PEF writer), 0x40465404 (DNG). */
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

/* Which name goes into LensModel for this file ("" = none):
 *  S/M profile: only when the camera didn't know the aperture (a lens without contacts);
 *  A profile:   only when the camera reports an A-series lens (lens type 2).
 * Lens type = MakerNote LensType byte 0 (body: AF 3, M42 0; K/M 1 and A 2 per exiftool). */
static const char *lensmodel_name(void)
{
    if (cur_lens < 0) return "";
    if (lenses[cur_lens].type == 'A') return last_series == 2 ? lenses[cur_lens].name : "";
    if (last_series >= 0) return last_series <= 1 ? lenses[cur_lens].name : "";   /* K/M = 1, M42 = 0 */
    return shot_manual ? lenses[cur_lens].name : "";
}

static const u32 a40c_site[2] = { 0x4046C8E4, 0x40465404 };

/* both sites are tail calls: "pop {...,lr}; b add" -> "b add_after_a40c" */
static u32 bl_to(u32 site, u32 target) { return 0xEB000000u | (((target - site - 8) >> 2) & 0x00FFFFFFu); }
static u32 b_to(u32 site, u32 target) { return 0xEA000000u | (((target - site - 8) >> 2) & 0x00FFFFFFu); }

/* ---- calls into our code from firmware sites ----
 * bl/b reach +-32 MB. Our heap block lands near 0x4226xxxx, so some sites are in range and some are
 * not, and where exactly depends on the heap (the body differs from the emulator). Every site goes
 * through call_patch(), which uses a veneer when needed: the factory test command MED_utest
 * (0x409A0544, 1064 bytes, only reachable by typing it in the serial shell) is overwritten with
 * "ldr pc,[pc,#-4]; .word target" pairs, one per distinct target. */
#define VENEER_BASE  0x409A0544u
#define NVENEER      16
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
    return patch_word(site, old, link ? bl_to(site, target) : b_to(site, target));
}
static const char *bl_patch(u32 site, u32 orig_target, u32 target)
{
    return call_patch(site, bl_to(site, orig_target), target, 1);
}

static const char *lensmodel_install(void)
{
    u32 i, mine = (u32)&add_after_a40c;
    for (i = 0; i < 2; i++) {
        u32 site = a40c_site[i];
        const char *e = call_patch(site, b_to(site, 0x405B7804u), mine, 0);
        if (e) return e;
    }
    return 0;
}

static const char *exif_hook_install(void)
{
    u32 cur = *(volatile u32 *)EXIF_SETENTRY_VT, mine = (u32)&exif_setentry_hook;
    const char *e = 0;
    if (cur != mine) e = patch_word(EXIF_SETENTRY_VT, 0x40460F80u, mine);
    if (!e && *(volatile u32 *)MN_SETENTRY_VT != (u32)&mn_setentry_hook)
        e = patch_word(MN_SETENTRY_VT, 0x404DB040u, (u32)&mn_setentry_hook);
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

#define NITEMS 3      /* LENS, AV EXPOSURE, CLOSE */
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
    sayp("1", "K-1 MOD", 0);
    sayp("2", "", 0);
    sayp("3", l ? l->name : "NO LENS PROFILE", sel == 0);
    sayp("4", av_mode ? "AV EXPOSURE  ON" : "AV EXPOSURE  OFF", sel == 1);
    sayp("5", "CLOSE", sel == 2);
    sayp("6", msg ? msg : !profile_mismatch() ? "" :
              lenses[cur_lens].type == 'S' ? "LAST PIC: M42 LENS" : "LAST PIC: K/M LENS", msg || profile_mismatch());
    sayp("7", "", 0);
}

static u16 polls;
static void change(int d)
{
    mark_dirty(polls);
    if (sel == 0) {
        int n = cur_lens + d;
        if (n < -1) n = (int)nlens - 1;
        if (n >= (int)nlens) n = -1;
        lens_sel = n + 1;
        cur_f = n >= 0 ? lenses[n].fmax : 0;
    } else if (sel == 1) {
        av_mode = !av_mode;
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

static void run_menu(void)
{
    u8 prev = 0x10, k, e, rep = 0, fp = 0, fr = 0, rp = 0, rr = 0;   /* wait for Lock release first */
    u16 idle = 0;
    int d;
    pause_camera();
    clear_lines();
    sel = 0; msg = 0;
    draw();
    for (;;) {
        fw_dly_tsk(10);
        if (PWR_OFF || ++idle > 6000) break;           /* switched off, or 60 s untouched */
        k = (u8)(K_UP | K_DOWN << 1 | K_LEFT << 2 | K_RIGHT << 3 | (K_INFO || K_MENU || K_LOCK || K_OK) << 4);
        e = k & ~prev;
        if (k & 0x0C & prev) { if (++rep > 40) { e |= k & 0x0C; rep = 32; } } else rep = 0;
        prev = k;
        d = dial(KEYS[8], &fp, &fr) + dial(KEYS[9], &rp, &rr);
        if (k || d) idle = 0;
        if (e & 0x10) break;
        if (e & 0x01) { sel = sel ? sel - 1 : NITEMS - 1; draw(); }
        else if (e & 0x02) { sel = (u8)((sel + 1) % NITEMS); draw(); }
        else if ((e & 0x0C) || d) {
            if (!d) d = (e & 0x08) ? 1 : -1;
            if (sel == NITEMS - 1) break;
            change(d);
            draw();
        }
    }
    if (state_dirty) save_state();
    if (cur_lens >= 0) { const char *e = exif_hook_install(); if (!e) e = lensmodel_install(); if (e) { msg = e; draw(); fw_dly_tsk(2000); } }
    while (!PWR_OFF && (K_UP || K_DOWN || K_LEFT || K_RIGHT || K_INFO || K_MENU || K_LOCK || K_OK)) fw_dly_tsk(10);
    clear_lines();
    resume_camera();
}


/* ---- rear dial sets the aperture, F-number on the status screen and in LV ----
 * GetRearDialControl 0x4062B924(helper) returns the rear dial's job; 0 = nothing (e.g. Av/M with a
 * lens that has no A position, after the camera has handled ISO/+-/Lock/metering toggles). The dial
 * task (AESwitchDial) asks it every key report at 0x403DA08C; we wrap that call to remember the
 * answer. Our poll then turns rear-dial clicks into aperture steps while the answer is 0, the mode
 * dial is on Av or M, a S/M profile is selected and the GUI shows the status screen (mode 1) or LV (3).
 * Display: the status screen (0x4071F5E0, 0x4071BD20) and LV (0x40691400) ask "aperture known?"
 * 0x40620AE4 and "F x 10" 0x4062C9C0; with a S/M profile and no aperture from the camera our
 * wrappers answer yes / the menu value (only at those six call sites). */
#define fw_rear_role   ((int (*)(void *))0x4062B924)
#define fw_ap_known    ((int (*)(void *))0x40620AE4)
#define fw_ap_f10      ((int (*)(void *))0x4062C9C0)
#define GUI_MODE       (*(volatile u16 *)0x41225B6Cu)   /* mode manager 0x412221F0 + 0x397C */
static volatile int rear_role1;     /* last rear-dial job + 1 (0 = not seen yet) */
#define rear_role (rear_role1 - 1)

static int profile_sm(void) { return cur_lens >= 0 && cur_f && lenses[cur_lens].type != 'A'; }

static int rear_role_wrap(void *h) { int r = fw_rear_role(h); rear_role1 = r + 1; return r; }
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

static const char *dial_install(void)
{
    const char *e;
    e = bl_patch(0x403DA08C, 0x4062B924u, (u32)&rear_role_wrap);
    /* display: status screen 0x4071BD20 and LV 0x40691400 - F x 10 calls and the F-- decision */
    if (!e) e = bl_patch(0x4071BDD4, 0x4062C9C0u, (u32)&ap_f10_wrap);
    if (!e) e = bl_patch(0x40691564, 0x4062C9C0u, (u32)&ap_f10_wrap);
    if (!e) e = call_patch(0x4071BDC0, 0xE3560000u /* cmp r6,#0 */, (u32)&cmp_r6_stub, 1);
    if (!e) e = call_patch(0x40691550, 0xE3580000u /* cmp r8,#0 */, (u32)&cmp_r8_stub, 1);
    /* the second status-screen drawer 0x4071F5E0 (used on the body): F x 10 and its F-- decision */
    if (!e) e = bl_patch(0x4071F690, 0x4062C9C0u, (u32)&ap_f10_wrap);
    if (!e) e = call_patch(0x4071F67C, 0xE3550000u /* cmp r5,#0 */, (u32)&cmp_r5_stub, 1);
    /* the status screen's F field is drawn by 0x406D8BA4 */
    if (!e) e = bl_patch(0x406D8C80, 0x4062C9C0u, (u32)&ap_f10_wrap);
    if (!e) e = call_patch(0x406D8C6C, 0xE3550000u /* cmp r5,#0 */, (u32)&cmp_r5_stub, 1);
    return e;
}

/* rear-dial clicks outside our menu (called from k1poll, ~10 ms steps) */
static u8 rd_prev, rd_run;
static void rear_dial_step(void)
{
    int d = dial(KEYS[9], &rd_prev, &rd_run);
    u8 md = KEYS[2] & 0x0F;
    if (!d) return;
    if (!profile_sm() || rear_role != 0 || (md != 0x6 && md != 0xF)) return;
    if (GUI_MODE != 1 && GUI_MODE != 3) return;
    cur_f = fstep(cur_f, d);
    mark_dirty(polls);
}


/* ---- focuszoom: the instant-review zoom opens at the focus point ----
 * MakerNote 0x0224 (written per shot by 0x404D8CAC, 64 bytes): [3] = 1 for a Live View shot,
 * u16 LE at [6..17] = 720, 480, w, h, x, y = contrast-AF frame in a 720 x 480 grid. We keep the last
 * one. The review screen (ImageViewMode, vtable 0x40D6A848) starts a zoom from the full view with
 * op 0xA of 0x406E5DCC, which sets the centre +0x90/+0x92 (u16, image pixels) to W/2, H/2
 * (W +0x6A, H +0x6C); at 0x406E5EC4 we jump to our own centre instead and continue at 0x406E5F14
 * (render; it clamps the centre itself). Viewfinder shots: centre as before (for now). */
static struct { u8 valid, lv; u16 fw, fh, w, h, x, y; } fz;
static void fz_snap(u8 *entry)
{
    u8 *d = *(u8 **)(entry + 0x10) ? *(u8 **)(entry + 0x10) : entry + 0xC;
    if (*(volatile u32 *)(entry + 8) < 18) { fz.valid = 0; return; }
    fz.lv = d[3];
    fz.fw = (u16)(d[6] | d[7] << 8);   fz.fh = (u16)(d[8] | d[9] << 8);
    fz.w  = (u16)(d[10] | d[11] << 8); fz.h  = (u16)(d[12] | d[13] << 8);
    fz.x  = (u16)(d[14] | d[15] << 8); fz.y  = (u16)(d[16] | d[17] << 8);
    fz.valid = 1;
}
static u32 udiv(u32 n, u32 d)          /* no divide instruction on the Cortex-A9 */
{
    u32 q = 0, b;
    if (!d) return 0;
    for (b = 32; b-- > 0;) if ((n >> b) >= d) { n -= d << b; q |= 1u << b; }
    return q;
}
__attribute__((used)) static void fz_centre(u8 *ivm)
{
    u32 iw = *(volatile u16 *)(ivm + 0x6A), ih = *(volatile u16 *)(ivm + 0x6C), cx = iw / 2, cy = ih / 2;
    if (fz.valid && fz.lv == 1 && fz.fw && fz.fh && fz.w && fz.h &&
        fz.x + fz.w <= fz.fw && fz.y + fz.h <= fz.fh) {
        cx = udiv((2u * fz.x + fz.w) * iw, 2u * fz.fw);
        cy = udiv((2u * fz.y + fz.h) * ih, 2u * fz.fh);
    }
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
/* The camera tells K/M lenses (LensType 1) from M42 / no lens (0), but we only learn it from the
 * last picture's MakerNote. S profile on a lens seen as M42, or M profile on a K/M lens: warn after
 * the shot, and no Av exposure change while it lasts (a new picture updates it). */
static int profile_mismatch(void)
{
    int s = mn_series1 - 1;
    if (cur_lens < 0 || s < 0) return 0;
    if (lenses[cur_lens].type == 'S') return s == 0;
    if (lenses[cur_lens].type == 'M') return s == 1;
    return 0;
}
static int av_full_active(void)
{
    return av_mode && (KEYS[2] & 0x0F) == 0x6 && rear_role == 0 && cur_lens >= 0 &&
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

static u8 hooks_on;
static u16 warn_until;
int k1poll(int argc, char **argv)
{
    (void)argc; (void)argv;
    polls++;
    if (state_dirty && (u16)(polls - dirty_at) >= 30) save_state();   /* ~3 s after the last change */
    if (!hooks_on) {
        /* Install the patches only once the camera has finished starting: at least ~8 s after the
         * module was loaded and with the status screen or Live View showing. (Before, k1poll
         * returned at once, so poll 35 came ~0.5 s after loading, while the camera was still
         * starting up.) */
        fw_dly_tsk(100);
        if (polls < 80 || (GUI_MODE != 1 && GUI_MODE != 3)) return 0;
    }
    if (!hooks_on && nlens) {
        const char *e = exif_hook_install();
        if (!e) e = lensmodel_install();
        if (!e) e = dial_install();
        if (!e) e = bl_patch(0x402625C0, 0x40560F74u, (u32)&pmu_wrap);
        if (!e) e = bl_patch(0x40563690, 0x40563370u, (u32)&tv_count_wrap);
        if (!e) e = bl_patch(0x4062C844, 0x40631FB4u, (u32)&tv_disp_wrap);
        if (!e) e = call_patch(0x406E5EC4, 0xE1D406BCu /* ldrh r0,[r4,#0x6c] */, (u32)&fz_review_stub, 0);
        hooks_on = 1;
        if (e) msg = e;
    }
    if (mismatch_new) {                    /* warning on OSD line 2 for ~3 s */
        mismatch_new = 0;
        say("2", lenses[cur_lens].type == 'S' ? " LENS IS M42 - PROFILE S? " : " LENS IS K/M - PROFILE M? ", "1");
        warn_until = (u16)(polls + 30);
    }
    if (warn_until && polls == warn_until) {
        const char *av[4] = { "script_osdclr", "2", "2", 0 };
        fw_osdclr(3, av);
        warn_until = 0;
    }
    if (hooks_on) {          /* ~100 ms of 10 ms steps, so no rear-dial click is missed */
        u32 i;
        for (i = 0; i < 10 && !(!PWR_OFF && K_HOT); i++) { rear_dial_step(); fw_dly_tsk(10); }
    }
    if (!PWR_OFF && K_HOT) {               /* held ~1.5 s, timed here (the poll rate varies) */
        u32 i;
        for (i = 0; i < 150; i++) {
            if (PWR_OFF || !K_HOT) return 0;
            fw_dly_tsk(10);
        }
        run_menu();
    }
    return 0;
}

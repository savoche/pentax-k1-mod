/* k1load: runs once from 0x48F00000. Copies the menu module (appended to this file by build.py)
 * into a firmware heap block, relocates it, cleans the caches and registers its shell commands. */
#include "fw.h"
struct cmd { char name[16]; u32 off; };
struct hdr { u32 magic, size, bss, nrel, rel_off, ncmd; struct cmd cmd[8]; u32 n1, chunk, sum; };
/* The module image + reloc table (size + 4*nrel bytes) is split: the first n1 bytes follow the header
 * in MENU.BIN, the rest is read in chunks of at most `chunk` bytes from K1\\MENU2.BIN, MENU3.BIN ...
 * MENU9.BIN (each file stays under the 0x6000 read limit). `sum` = rotate-add checksum of the whole
 * payload before relocation, so damaged or mixed-up parts are refused. */
#define fw_readfile ((int (*)(const char *, void *, u32))0x4065AAD0)  /* reads <= size-0x30, zero-terminates */
extern const struct hdr k1_hdr;   /* placed by the linker script right after the loader */

static u32 payload_sum(const u32 *p, u32 n)
{
    u32 s = 0;
    while (n--) s = ((s << 5) | (s >> 27)) + *p++;
    return s;
}

static void say(const char *t)
{
    const char *av[6] = { "script_osd", "2", "2", t, "1", 0 };
    fw_osd(5, av);
}

__attribute__((section(".text.entry")))
int k1load(int argc, char **argv)
{
    const struct hdr *h = &k1_hdr;
    const u8 *img = (const u8 *)h + sizeof(*h);
    const u32 *rel;
    u8 *p;
    u32 i, n, total = h->size + 4 * h->nrel, room;
    char part;
    (void)argc; (void)argv;
    if (h->magic != 0x4E4D314Bu || h->ncmd > 8) { say("MENU_BAD_FILE"); return -1; }
    room = (h->size + h->bss > total ? h->size + h->bss : total) + 0x40;
    p = fw_alloc(room);
    if (!p || ((u32)p & 3)) { say("MENU_NO_MEMORY"); return -2; }
    for (i = 0; i < h->n1; i++) p[i] = img[i];
    for (i = h->n1, part = '2'; i < total; i += n, part++) {
        char name[] = "C:\\K1\\MENU2.BIN", err[] = "MENU2_MISSING";
        n = total - i < h->chunk ? total - i : h->chunk;
        name[10] = part; err[4] = part;
        if (part > '9' || !n || fw_readfile(name, p + i, n + 0x30) != (int)n) { say(err); return -3; }
    }
    if (payload_sum((const u32 *)p, total / 4) != h->sum) { say("MENU_BAD_PARTS"); return -4; }
    rel = (const u32 *)(p + h->rel_off);
    for (i = 0; i < h->nrel; i++) *(u32 *)(p + rel[i]) += (u32)p;
    for (i = 0; i < h->bss; i++) p[h->size + i] = 0;   /* after the relocs: bss overlays the reloc table */
    fw_dclean((u32)p, h->size + h->bss);
    fw_l2range((u32)p, h->size + h->bss);
    for (i = 0; i < h->ncmd; i++) fw_addcmd(p + h->cmd[i].off, h->cmd[i].name);
    say("MENU_LOADED");
    return 0;
}

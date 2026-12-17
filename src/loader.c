/* k1load: runs once from 0x48F00000. Copies the menu module (appended to this file by build.py)
 * into a firmware heap block, relocates it, cleans the caches and registers its shell commands. */
#include "fw.h"
struct cmd { char name[16]; u32 off; };
struct hdr { u32 magic, size, bss, nrel, rel_off, ncmd; struct cmd cmd[8]; };
extern const struct hdr k1_hdr;   /* placed by the linker script right after the loader */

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
    const u32 *rel = (const u32 *)(img + h->rel_off);
    u8 *p;
    u32 i;
    (void)argc; (void)argv;
    if (h->magic != 0x4E4D314Bu || h->ncmd > 8) { say("MENU_BAD_FILE"); return -1; }
    p = fw_alloc(h->size + h->bss);
    if (!p || ((u32)p & 3)) { say("MENU_NO_MEMORY"); return -2; }
    for (i = 0; i < h->size; i++) p[i] = img[i];
    for (i = 0; i < h->bss; i++) p[h->size + i] = 0;
    for (i = 0; i < h->nrel; i++) *(u32 *)(p + rel[i]) += (u32)p;
    fw_dclean((u32)p, h->size + h->bss);
    fw_l2range((u32)p, h->size + h->bss);
    for (i = 0; i < h->ncmd; i++) fw_addcmd(p + h->cmd[i].off, h->cmd[i].name);
    say("MENU_LOADED");
    return 0;
}

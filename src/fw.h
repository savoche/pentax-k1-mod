/* K-1 Mark I firmware 2.51 entry points */
typedef unsigned int u32; typedef unsigned short u16; typedef unsigned char u8;
#define fw_osd       ((int (*)(int, const char **))0x40905090)  /* script_osd handler */
#define fw_osdclr    ((int (*)(int, const char **))0x4090525C)  /* script_osdclr handler */
#define fw_dclean    ((void (*)(u32, u32))0x4091CCB8)           /* svc 12: clean L1 D range */
#define fw_l2clean   ((void (*)(void))0x40385234)               /* PL310 clean all ways (IRQs off for long) */
#define fw_l2range   ((void (*)(u32, u32))0x40385364)           /* PL310 clean PA range (0x7B0) */
#define fw_alloc     ((void *(*)(u32))0x409045EC)               /* ScriptSystemWrapper_MemoryAllocate */
#define fw_addcmd    ((int (*)(void *, const char *))0x4065A67C) /* shell: add command (func, name) */
#define KEYS         ((volatile u8 *)0x41600020)                /* shared key bitmap (active low) */

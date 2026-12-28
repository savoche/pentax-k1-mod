# Loading and patching via script mode (K-1 Mark I, fw 2.51)

Code in this repository: `src/loader.c`, `src/k1mod.c`, `build.py`, `card/`,
`docs/details.md`. Nothing is flashed; everything is redone at every power-on from the card.

## 1. One-time switch: script mode on
- Card in slot 1, formatted in the camera, with only two files in its root:
  - `DEVELOP.MOD`, the 10-byte developer key;
  - `00077970.562`, i.e. `C:\%08ld.%03ld` = model 0x13092 / project 0x232, containing `[SCRIPT_EN_MODE EN]`.
- Open the card door and switch on. The developer app reads the tokens, sets a flag in the CAMERA_MODE record
  and the camera switches itself off. `[SCRIPT_EN_MODE DIS]` undoes it, on a card with no `script` folder.
- From then on, every boot runs `C:\script\startup.ttl` if it exists. Without that file the camera boots normally.

## 2. The boot script (`script\startup.ttl`)
```
mpause 4000
sendln "SYS_rcftb C:\K1\MENU.BIN 0x48F00000 0x6000"
mpause 500
sendln "SYS_rcf C:\K1\CMD.TXT"
mpause 300
sendln "k1load"
mpause 300
sendln "k1lens C:\K1\LENSES.TXT"
mpause 300
:poll
sendln "k1poll"
mpause 10
goto poll
```
- **The language:** TTL-like. `sendln` hands a line to the firmware's debug shell, whose commands are listed
  in `A:\cmd_dc.txt`. `mpause` waits in ms, and `:label` / `goto` make the poll loop.
- **`SYS_rcftb FILE ADDR SIZE`** reads a file into RAM at ADDR. It reads at most SIZE − 0x30 bytes, and SIZE is
  capped at 0x6000.
- **`SYS_rcf FILE`** adds shell commands from a text file of `name , 0xADDR` lines. Our `K1\CMD.TXT` has one
  line, `k1load , 0x48f00000`, so typing `k1load` calls address 0x48F00000.
- **The result:** two shell commands, "load a file to an address" and "call an address", give arbitrary code
  execution. Any autorun/script facility with these two primitives, or with a memory write plus a call, is
  enough.

## 3. The loader (`k1load`, `src/loader.c`, linked at 0x48F00000)
- **`MENU.BIN` layout:** loader code, then a header, then the module image, then a relocation table.
  - Header: magic `K1MN`, image size, bss size, reloc count/offset, command count, up to 8 × {name[16], offset},
    n1 = how many payload bytes are in this file, the chunk size of the other parts and a checksum of the payload.
- **Steps:**
  1. Allocate a heap block through the firmware's script-system allocator (0x409045EC).
  2. Copy the image there. The part beyond n1 is read in chunks from `K1\MENU2.BIN`, `MENU3.BIN` …
     `MENU9.BIN` with the firmware's file read (0x4065AAD0), because of the 0x6000 limit. A missing part
     shows `MENU3_MISSING` etc.; a payload checksum mismatch (damaged or mixed-up files) `MENU_BAD_PARTS`.
  3. Apply the relocations. The module is linked at 0 with clang `-mno-movt --emit-relocs`, and only
     R_ARM_ABS32 relocations are allowed. No .data section is allowed; zero the bss.
  4. Clean the L1 D-cache by range (svc 12) and the PL310 L2 by range.
  5. Register the module's commands (`k1poll`, `k1lens`) with the shell's add-command function 0x4065A67C.
- **So the module lives in normal heap, survives as long as the camera runs, and is called from the script
  loop.** `k1poll` runs every 10–100 ms in the script task's context. That's our "main loop": it reads keys,
  draws our menu (its own framebuffer on OSD layer 1) and installs the patches.

## 4. Installing patches into the running firmware
- **Timing:** wait about 9 s after loading and until the GUI is out of its start-up mode, then install
  **one patch per k1poll call**. Patching earlier, or many patches at once, crashed the camera.
- **`patch_word(addr, old, new)`:**
  1. The code is mapped read-only. Map a temporary RW alias of the 1 MB section at another VA.
  2. With **IRQs off** (firmware svc 7 / svc 6): check that the old word is there, write the new one, clean the
     L1 line.
  3. With IRQs back on: clean L2, remove the alias.
  4. Invalidate TLB, I-cache and branch predictor **inner-shareable**, so both cores see it. We put our own
     handler on an unused SVC slot (`svc 14`).
- **Why IRQs off:** otherwise the task can migrate to the other core mid-patch, which gave random crashes.
  **Why short:** keeping IRQs off across the L2 (PL310) lock wait caused power-offs.
- **`call_patch` / `bl_patch`:** turn a `bl`/`b` into a call to our code. If the target is beyond ±32 MB
  (the heap is far from the code), go through a small veneer written over a dead factory-test command,
  and keep the original condition code.
- **Typical hooks:**
  - a wrapper that calls the original function and changes its result (EXIF values, focus peaking flag, AF data);
  - replacing a `mov r0,#imm` (lowest ISO);
  - nop-ing a branch (MF focus frame).

## 5. Porting to other bodies (e.g. a K-3 II autorun)
- **Two primitives:** get a file's bytes into executable RAM, and get the CPU to call into it once.
  - **Calling:** a shell/command "call address", a function pointer in RAM you can overwrite from the script,
    or a command dispatcher that takes an address.
  - **Loading:** any file-to-RAM read, or a memory-write command (even word by word) plus enough script length.
- **K-3 / K-5 strings (1.43 / 1.16):**
  - the same developer-mode tokens, including `SCRIPT_EN_MODE EN/DIS`;
  - `C:\%08ld.%03ld` mode files;
  - a BASIC-like interpreter for `C:\AUTORUN.%03ld` (END/EXIT/PAUSE/WAIT/GOTO/IFGOTO/PRINT/GOSUB/WHILE/
    FILEOUT/FSEARCH/TIMERON…, `#DEFINE`) with "Command Not Support / Rejected / Illegal Parameter" errors.
  - Which dispatcher the non-keyword lines reach is unknown. If it's the vendor command group table (the
    USB/SCSI layer), group 6 has memory read and **write**, with no address check. That would give the "load"
    half, but we never used the write ourselves.
  - The K-1/KP `DEVELOP.MOD` key bytes are not in the K-3/K-5 images, so the key differs there.
- **Once code runs:** everything in §3–4 applies unchanged, apart from the K-3 II's own addresses.

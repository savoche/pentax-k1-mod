# How it works (K-1 Mark I, firmware 2.51)

## Loading
- Script mode makes the camera run `C:\script\startup.ttl` at every switch-on. The script uses the
  firmware shell: `SYS_rcftb` loads `K1\MENU.BIN` to 0x48F00000, `SYS_rcf K1\CMD.TXT` registers
  `k1load` at that address, then `k1load`, `k1lens K1\LENSES.TXT` and a loop calling `k1poll`.
- `k1load` (src/loader.c) copies the module into a firmware heap block (0x409045EC), relocates it
  (R_ARM_ABS32 only), cleans the caches and registers `k1poll` / `k1lens` (0x4065A67C).
- `SYS_rcftb` and the firmware's file read (0x4065AAD0) read at most 0x6000 - 0x30 bytes, so the module
  and its reloc table are split: the first part follows the header in `MENU.BIN` (split at 0x5800),
  `k1load` reads the rest from `K1\MENU2.BIN` (and `MENU3.BIN` … when the module grows) straight into the
  heap block, checks the payload checksum (`MENU_BAD_PARTS`), then relocates and clears bss.
- **Code patches** (src/k1mod.c `patch_word`): the code region is mapped read-only. A read/write
  alias of the 1 MB section is mapped for the write, the caches are cleaned, the alias removed; the
  TLB, I-cache and branch predictor of both cores are invalidated by our handler for the unused
  `svc 14` (SVC table entry 0x01007230). The whole sequence runs with interrupts off (firmware
  svc 7 / svc 6): a task switch in the middle could move it to the other core and leave the caches
  inconsistent (random crashes when patching a running camera). Calls more than 32 MB away go through veneers written over the
  factory test command MED_utest (0x409A0544).
- Patches are installed once the camera has started: at least ~8 s after loading, with the
  status screen or Live View showing. One patch per poll (~0.1 s); the two screen-flip patches (steady progress bar), then lowest ISO go first, the USB patch last (a cable plugged in earlier would interrupt the installation).
  Nothing installs while the mod menu is open. The patches row (setup > about) shows *waiting* / *installing* /
  *installed* (or *stopped N* and the failing step).
- The module may be split over MENU2…MENU9.BIN (header: part count, chunk size, payload checksum); damaged or
  mixed-up parts give MENU_BAD_PARTS and nothing runs.
- EXIF: the f-number and LensModel are filled in PEF, DNG and JPEG. JPEGs use their own value setter (0x404208C8),
  which calls the base SetEntry directly at 0x404208D8, and the JPEG builder adds 0xA40C with a `bl` at 0x404210FC;
  both are patched as well as the PEF/DNG paths.
- They install with or without `K1\LENSES.TXT` (earlier builds installed none without a lens
  profile); every hook that uses the profile checks that one is selected. `STATE.TXT` is read either way.

## Menu
- Lock (key bitmap 0x41600020, byte 1 bit 6) held 1.5 s. While the menu is open ten UI tasks are
  suspended (ReleaseDriveService, ReleaseCheckService, SwitchService, Scheduler, AppSwitcher,
  CameraUiService, GuiApp, SchdlrGui, SchedulerUi, AESwitchDial). Text via the shell's `script_osd`.
- Camera setting 0x189 = Custom menu 4 item 23 "Save Menu Location" (found by diffing settings 0..0x1AD with k1sdump): 0 = Reset Menu Location (the camera's menu opens on its first tab), 1 = Save. The camera keeps the last menu page in 0x0FA and the item in 0x0FB (0xFB = 9 with the cursor in the tab bar). The mod's menu follows 0x189 (read with 0x4063DA90).
- State in `K1\STATE.TXT` (shell MED_fopen / MED_fputs / MED_fclose), written ~3 s after the last change or when the menu closes.
  Line 1: `<F x 10> A<av> Z<zoom> P<peaking> I<iso> L<focal> <lens name>`; line 2: `E<ettr> X<max brighten> D<max darken> M<margin x 10> T<LV text> V<viewfinder ETTR> S<ignore small, 1-5> C<protect, 1-5> G<last ETTR choice> F<point on face> K<lens group> H<what the wheel does at each function dial position, 10 characters from '0'>` (no spaces from V on).
  0.8.6 and older read only the first 64 bytes and stop the lens name at the line end, so they ignore line 2.

## Aperture
- Rear-dial job: GetRearDialControl 0x4062B924, called by AESwitchDial at 0x403DA08C (wrapped). Job 0
  (nothing) in Av/M with a lens without A position → our rear-dial step, when the GUI shows the
  status screen or Live View (mode id u16 at 0x41225B6C: 1 / 3). Step size from C1 EV Steps
  (setting via 0x40623680: 1 = 1/3, 0 = 1/2).
- Aperture on the front dial: GetFrontDialControl 0x4062F2F0; both answer 0 instead of 1 (aperture) for a lens
  without A. E-Dial Programming tells which dial it is: setting 0xAD (Av) = 2, 4 or 5, 0xAE / 0xAF (TAv, M) = 1 mean
  front. Then front-dial clicks set the aperture and Av exposure stays on; the camera's settings are only read.
- Display: "F-number known?" decisions at 0x406D8C6C (status screen), 0x40691550 (Live View),
  0x4071BDC0, 0x4071F67C, and the F x 10 calls next to them, answer with the dialled aperture.
- EXIF: Exif-IFD SetEntry (vtable word 0x40D88F1C → 0x40460F80; the JPEG setter 0x404208C8 calls it with a bl at 0x404208D8, also wrapped) and MakerNote SetEntry
  (0x40D911AC → 0x404DB040) are wrapped: FNumber 0x829D, MakerNote 0x13, LensModel 0xA434 (a new
  entry added after 0xA40C: PEF 0x4046C8E4, DNG 0x40465404, JPEG 0x404210FC), lens series from MakerNote LensType 0x3F.

## Aperture on the top display and in the viewfinder
- The other core (code at 0x400xxxxx) draws both, from the same digits. Its aperture tables 0x400F04EC (1/2 EV) and 0x400F0509 (1/3 EV)
  hold two digits per byte; the last but one entry, 0xFF = two dashes (bytes 0x400F0507, 0x400F0531), is taken when the lens gives
  no aperture. Digit shapes: 0x400F0731 (right digit; bit 1 = decimal point) and 0x400F0741 (left; bit 1 = the F), 16 each.
- Shape 12 is unused: our two digits go there and the two entries become 0xCC. Data only, no code of the other core is changed; the
  original bytes are checked first and put back when the profile isn't used. L1 and L2 clean; shown at once on the body.

## Lens and profile
- Series of the mounted lens: item 1 of the lens info object (0x40642FE8, 0x40620FF4), read once a second: 0 M42 or none, 1 K/M, 2 A,
  3 and up AF. Two readings in a row that don't fit the profile give the red box.

## Shake Reduction focal length
- Input Focal Length = setting 0x7E, an index into the camera's 38-entry list (8 ... 2000 mm). EXIF reads it. Written with
  0x4063C0A0(settings, 0x7E, index, slot); settings pointer at 0x4126F8C8, slot = item 0x5E of the store [0x4124FBAC + 0x1C].
- The camera menu's line shows the first of 9 recent values (0x4063C098([helper + 0xC], 0)), not the setting. The menu's own routine
  0x4063C128([helper + 0xC], index) writes both; helper = 0x4124FBAC.
- Shake Reduction runs on the other processor. It gets the camera's settings as one block (0xA7 bytes at [[helper + 0x18] + 0x88], built by
  0x405DE59C); byte 0x71 is this focal length in the lens code (table 0x40CC4104). Writing the setting doesn't send it, so the mod calls
  0x4062687C(helper) once the choice has settled (0.8 s). Its reader on that processor was not found; no other way for the value was.
- Not done with an AF lens or without a profile. *SR focal length* in the menu is read back from the block.
- Shutter count: u32 at *[0x4126F8C4 + 0x30] (reader 0x402530D8).
- Zoom steps: 3 steps for a zoom ratio up to 2, 4 up to 3, 5 up to 6, 6 above; geometric between the
  ends, snapped to the camera's list.

## Av exposure
- The release request PermitMirrorUp 0x40560F74 (called at 0x402625C0) gets av = 0 (stay open) in Av
  with a lens without A position. We send 0x48 (lever fully released, as in M).
- The shutter code (8 x APEX + 68, 8 per EV) is lowered by 16 x log2(F / Fmax) (= 8 x the EV difference) in the
  call that turns it into the shutter count (0x40563370 at 0x40563690).
- EXIF ExposureTime 0x829A and MakerNote 0x12 are set from the code used.
- Display: every Tv field converts the code with 0x4062C7B4, which reads it at 0x4062C844 (wrapped).

## Zoom to the focus point (zoom to point)
- Instant review (ImageViewMode, vtable 0x40D6A848): the first zoom from the full view runs op 0xA of
  0x406E5DCC, which sets the centre u16 +0x90/+0x92 to W/2, H/2. At 0x406E5EC4 we branch to our own
  centre and continue at 0x406E5F14 (the renderer clamps it).
- Source of the point: MakerNote 0x0224 (64 bytes; byte 3 = 1 for Live View; u16 LE at bytes 12-23 =
  720, 480, w, h, x, y of the AF frame) and 0x000E (low byte = viewfinder AF point 1-33, row by row
  5-7-9-7-5; 0xFFFF Auto), taken from the MakerNote writer as the picture is saved.
- Playback: the MakerNote reader (0x4045A29C) passes 0x000E to 0x40459DC4 (call at 0x4045A54C) and
  0x0224 to 0x4045948C (bleq at 0x4045A4C0); both are wrapped and the point is kept for the 8 most
  recently read pictures. The reader fills a temporary meta array, so a picture is recognised by a
  fingerprint of the ids already set when the MakerNote is read and a hash of their values, compared
  with the displayed picture's own array (image object + 0x270) when the zoom starts:
  CreateZoomOriginalImage 0x40911E74 sets the centre at 0x40912030 (`bl 0x40650CE8`, wrapped; r9 =
  image) or, when browsing while zoomed, keeps the previous centre at 0x40911FDC (`strdne`, wrapped).
  Arrow keys while zoomed (GUI mode 210) keep the position for the following pictures.
- Viewfinder point positions (1/1000 of the picture) were measured from the K-1 viewfinder layout.

## Focus frame in MF
- "Is AF" = 0x4062AE08(settings), 0 for the lever at MF and for lenses without AF. Three of its
  checks are changed: the LV frame drawer (0x4068EAF0 beq -> nop), the AF-point button
  (0x4069994C beq -> nop) and the magnifier start (0x40699804: MF takes the Select path,
  `beq 0x40699844`). The frame position (LV object +0xE0/+0xE2) is kept by the camera itself.
- The frame follows the magnifier: on an MF close the magnifier (0x40697144) only saves its centre
  (frame coordinates 720x480 << 12) with `bl 0x405F8EC4` at 0x40697500. That call goes to our hook,
  which keeps the save, skips movie LV, turns the centre into the frame's top-left (rounded, clamped to
  the area from LV vt+0x154) and writes LV object +0xE0/+0xE2, the settings (0x40628B2C) and the AF-area
  copy (0x4086D86C). A close less than 3 px from the frame leaves it alone (no creep); if the camera
  moves the frame back within ~1.5 s, k1poll puts it at the magnifier position again.

## Viewfinder AF point with manual lenses
- The AF area in use (ModeInformation field 5: 0 centre, 1 Select, 2-4 expanded, 5 zone, 6 auto) is worked out in
  0x403D9638 from the chosen area and the lens type: types 1 (K/M) and 2 (A) always get 0. The branch at
  0x403D9684 is removed, so they get 1 (Select) for Select and the expanded areas, as an AF lens at MF does;
  spot, zone and auto still give the centre.
- MakerNote 0x000E is 0xFFFE for every viewfinder picture with manual focus (0x4060653C, branch at 0x4060656C).
  The branch is removed, so the selected point is recorded and the focus zoom opens there.

## Graphical menu
- The rear screen's OSD is a 720x480 RGBA layer (LCD OSD1 registers at 0x200C7000, buffer address at
  +0x440; pixel word 0xAABBGGRR). While the menu is open the mod shows its own buffer there (allocated
  from memory pool 0, 0x4065A1A4) and puts the camera's back afterwards, as the KP launcher does. If
  something switches the layer back while the menu is open, the mod takes it again.
- Text: K1\FONT.BIN, two monospace fonts (13x27 and 10x21 px, 2 bits per pixel) made by
  tools/mkfont.py from DejaVu Sans Mono.
- MENU.BIN is built with -Os: the card script loads it with a 24 KB limit.
- Over Live View the menu first stops LV as the camera's own MENU does (0x405F7960(LVS), LVS =
  GuiApp *0x412221C8 + 0x164, LV state byte +0xC = 2 running), waits 300 ms, and restarts it after closing
  with 0x405F708C(LVS, 0, 0) if the camera is still on, in LV, and LV is still stopped.
- Over the status screen: its redraws (e.g. a blinking warning) flip OSD1 with the SA0 store
  0x405525B4(plane, address, index), reached only by tail branches at 0x405CB730 and 0x405CF45C. Both go
  through `sa_wrap`: while the menu is shown, an OSD1 plane-0 flip keeps the menu buffer and only the
  camera's address is remembered; closing the menu puts the latest one back.


## Blinking focus peaking
- Focus Peaking = setting 0x90 (movie: 0x1BD). The LV service 0x4057E2E0 reads it with 0x40628F50 at
  0x4057E6CC and stores it at LV parameter block +0xE8; row select (0x4022B9D0), change detection
  (0x4022BF4C) and the edge parameter compute (0x40230BD8) read that byte, so a change reloads the
  edge-enhancement set.
- The `bl` at 0x4057E6CC goes to `pk_wrap`, which returns 0 while bit 9 of get_tim's millisecond count
  (low word 0x41211C58) is set: about 0.5 s on, 0.5 s off. Movie Live View blinks as well.

## ISO 50
- ISO step table 0x40CC3E28 (index 1 = 50, 2 = 64, 3 = 70, 4 = 80, 5 = 100). Two getters return the
  lowest index as `mov r0,#5`; both become `mov r0,#1`:
  - 0x40623B68: the range of StartMode, the control panel (0x4072C5A4/0x4072CA28) and two more screens
    (0x4074B278, 0x40791AE4);
  - 0x40623B60 (end of 0x40623B3C): the exposure program's ISO range, stored as Sv at [r6,#0x60] by
    0x403D38D8 (max at [r6,#0x5E]). This one clamps the ISO button + dial; it is recomputed hundreds
    of times a minute, so the late patch takes effect at once (patching 0x40623B68 alone left 100).
- Emulator: M and P with the ISO button + rear dial go to 50 and stop there; a saved 50 survives a
  power cycle (shown before the patches are in). ISO button + green still gives AUTO, and Auto ISO
  keeps its own minimum (100 seen in Live View). The Mark I emulator cannot finish a capture, so the
  EXIF ISO was not checked there.

## ETTR (Live View)
- LV AE object, vtable 0x40D79FC8 (slot 5 0x40238DC4 metering per LV AE cycle, slot 6 0x4023943C second metering).
  Grid pointer ae+0xC04: 32x32 u32 cells, about 256 x log2(luminance), following the real exposure (also the
  light loss of fast apertures). Measured value m at ae+0xC40, target z at ae+0xC44 (2355 at 0 EV, +256 per EV of
  compensation), err = z - m at ae+0xC4C. Metering mode [[ae+0xC]+0xC] (0 multi, 1 centre-weighted, 2 spot).
- Hooks: HETA 0x40238F8C and HETB 0x40239524, both `str r0,[r4,#0xC40]` (E5840C40), replaced by `bl` (via a veneer)
  to a stub that stores m - b and leaves it in r0 (HETB computes err from r0 next). The camera's own AE then
  settles b brighter; flags and registers are kept.
- Shift b (1/256 EV, + = brighter): h = grid max - m does not depend on the exposure, so b = target - 2355 - h,
  limited to max brighten / max darken, hysteresis 20, at most +16 / -32 per cycle. Target = 3425 - margin x 256
  (raw clip at grid ~3425: body calibration log2(raw p99.9 above black) = max/256 + 0.6 +-0.15, multi/CW/spot,
  ISO 100 and 400).
- The grid saturates at a varying level (3221 and 3397 seen). >= 5 cells within 8 of the max (max >= 3100), or a
  max that stays put while m rises by 32, count as clipped: b steps down 85 (1/3 EV), is capped there, waits
  6 cycles, and the max is learned as the ceiling; the target is then at most ceiling - 40. The cap is lifted when
  the max is 64 below the ceiling; the ceiling resets after a 2 s gap in the LV metering or a metering-mode change.
  Positive compensation skips the clipped test (the clipping is wanted); at the ceiling b never rises.
- Active with ETTR on, mode dial P/Sv/Tv/Av/TAv (1/5/7/6/14) and GUI mode 3 (still and movie LV). Half-press
  (and AE-L): b frozen; HETB only applies the frozen b. Small light sources (smaller than a cell) still clip.
- No card writes from this path (a DNG once ended up 0 bytes when a diagnostic log was written during a save).
  The LV text is shown in the box described below.

## ETTR (viewfinder)
- AE sensor frames (10-30 per s while the meter is on): function 0x40499C00, `as` in r4, `d` in r5. Raw planes
  [d+8..0x14]: 30x45 cells, u32 sums of N = u16 [[d+0x18]+0xAC] samples of 0..255. as+0x140 target (32 of 255),
  as+0x13C measured, as+0x144 error (both 256 x log2), as+0x150 Bv. The cells cover x 8-91.5 %, y 8-92 % of the frame.
- Range: a cell saturates 2.95 EV above the metered level, about where the raw file clips (2.9 EV). While viewfinder
  ETTR is on the sensor runs 2 EV darker: its exposure control 0x404992A4 steers the error to 0, and its three reads
  (0x404992AC, 0x40499310: as+0x14C; 0x40499474: as+0x144) go through stubs that subtract 0x200. The true error stays
  at +2 EV and the Bv formula (0x40498270) contains it, so Bv stays the same (body: within 0.2 EV).
- Shift: h = log2(P / 32) + error for the brightest cell left after ignoring 0, 3, 7, 14 or 27 of 1350; shift =
  2.9 EV - margin - h, within max brighten / max darken; dead band 0.05 EV, a quarter of the difference per frame.
  Bv is lowered by the shift where it is stored (0x4049A0F8, and 0x4049AC34 for single-frame metering).
- Mode dial P/Sv/Tv/Av/TAv only; otherwise, and with any unexpected pointer, the sensor runs as stock.
- Status screen (GUI mode 1): the text box shows `ETTR`, plus the shift while the meter is on, in the empty field left
  of the metering mode (48, 320). If the camera draws there it moves to the top line (264, 10), or stays away.
- A metering log for test builds: `K1_CFLAGS=-DVFLOG python3 build.py`.

## Faces
- One service class (FaceDetectionService) for Live View and for the metering sensor. 0x40479AB4 writes its result with the lock
  service+0x128 held: [service+0xD4] block: +0x50 u16 number, +0x52 u16 main face; [service+0xC8] list, 0x44 bytes per face:
  u32 x, y, w, h.
- **Live View:** 0x405836EC reads them under the same lock for frames, AF and magnifier. `lc_wrap` sits on the unlock call at
  0x4047A1B4 and puts the chosen face into +0x52. Found again by place from result to result, dropped after 2 s without it.
- **Viewfinder:** the metering task (0x40499C00) fills a packet [[as+0x10]+0x88] for the AF core: +6 number, from +7 8 bytes per
  face: x (0-179, left to right), y (0-119), h, w, two eyes x, y (0 = none). Searched only while the sensor runs at full
  resolution (as+0x7C = 0). Point: 0x4062C054(helper, index 0-32, 1), now 0x4062C030, red light 0x4062C100, AF area 0x4062B1E4.
- The point stays while it is well on the face (4/5 of its half size); it moves when off it, or when an eye has been less than half
  as far from another point for 1 s. Faces are remembered for 3 s for the dial, a chosen one is waited for 10 s.

## Matrix metering with manual lenses
- 0x403D7878 writes the metering mode in use (item 0x17) from obj+0x280 (0 multi-segment, 1 centre-weighted, 2 spot). With lens type
  obj+0x244 = 0 (M42) or 1 (K/M) it writes centre-weighted instead of multi-segment: branch at 0x403D789C removed.
- 0x4062AB2C tells the metering button whether multi-segment is unavailable, yes for the same lens types: 0x4062AB50 (`moveq r4,#1`) removed.
  The refusals that depend on the exposure mode stay.

## Text box over the camera's screen

ETTR's Live View text, the start-up progress bar and short messages use one 256×32 box at (24, 56).
The camera composes its screen (OSD1, 720×480 RGBA) in several buffers and flips between them, so text
drawn once with `script_osd` sits in one of them only and flickers, and clearing it leaves an empty strip.
All flips of OSD1 end in the SA0 store 0x405525B4, reached from 0x405CB730 and 0x405CF45C; both go through
`sa_wrap` (also used to keep the camera's screen hidden under the menu). It draws the box into the buffer
just before it is shown (`ov_sync`); each poll does the same for the one on screen. The pixels under the box
are kept per buffer (3 slots): a pixel still equal to what we drew is ours, anything else was redrawn by the
camera and becomes the new background; they are put back when the box goes. Only the buffer on screen or about
to be shown is touched. In Live View the progress bar waits until the two flip patches are in (the first two steps).

## Backup of settings and AF adjustments

- The settings object S1 = [0x4126F8C8]; its block is 0x4698 bytes at S1+0x14, with a second copy at [S1+0xC]
  (0x4063B8C4, 0x4063B95C). Values are single bytes by id: ids from 0x1AE at block+0x2D0+id−0x1AE; lower ids per
  mode bank at block+0x7F6+bank·0x58A+id, bank from slot and id by the table at 0x40CBE752 (slot 0 normal, 2-6 U1-U5).
  Read 0x4063DA90(S1, id, slot), write 0x4063C0A0(S1, id, value, slot) (both copies, no range check).
- `SETTINGS.TXT`: `K1SET1 251`, a line `id slot value` per value (hex; a fixed list of 92 ids), `SUM` + FNV-1a checksum.
  Restore accepts only a file with exactly these ids and the right checksum and writes only values that differ.
- `AFTUNE.TXT`: `K1AFT1 251` and 108 u16: C25 (0x18B) in slots 0 and 2-6, the Apply All value (S1+0x616), the lens count
  (S1+0x618) and the 20 × 5 table (S1+0x61A). Restore replaces the table (0x4063DC80, 0x4063DC18, 0x4063D750) and then
  notifies the AF as after a change in the saved lenses list.
- `SETFULL.TXT`: the whole block as hex; written only, never read by the mod.
- The menu stays on screen during the job, but the camera's paused tasks run. Nothing is written within 15 s of a
  picture: a picture still being written to the card once ended up empty.
- `fw_readfile` (0x4065AAD0) froze the camera when a file was larger than the buffer; the mod gives it 0x6030 bytes
  (its own limit) for every file a user can edit.

## Card builder
`docs/index.html` is made by `tools/mkbuilder.py` (run by build.py) from `tools/builder.html` and the
files in `card/` (every `K1\MENU*.BIN` part) and `setup/`. It checks the firmware file's sha256, unpacks the LZ77 block stream
(format as documented by pentax-firmware-tool) up to the key at image offset 0x9F8309 and checks the
key's sha256. Neither the firmware nor the key is in the page.

## Screen wake for the menu
- ScreenControl = 0x4064BFA8(); IsOn 0x4064C3DC(sc); DisplayOn 0x4064CFC0(sc) (the stock key handler
  0x405FBA74 calls it at 0x405FBE10 before its menu); DisplayOff 0x4064C428(sc, 0, 1).
- The menu calls DisplayOn when IsOn is 0 (then waits 200 ms), re-checks about every 1.3 s, and
  calls DisplayOff on close if it woke the screen.

## AF fine-adjustment calibration
- Viewfinder phase-detect defocus of the selected point: s16 at `[0x401803B0] + 0xB4` (image A memory,
  read with clean+invalidate by address, IRQs off); near = negative; about 2 units per Fine Adjustment
  step (Apply All and Apply One 0 / +5 / -5 at a fixed lens position: about +10 / -11 units). The reading already includes
  the correction in use: shared bytes 0x41602080 (on) / 0x41602081 (s8 value).
- Settings: mode id 0x18B (0 off, 1 apply all, 2 apply one), apply-all value id 0x4E0 (S1+0x616);
  per-lens table S1+0x618 = count, then 10-byte entries {series, id (= EXIF LensType), 1, value, index}.
- Procedure: samples while the shutter is half-pressed (KEYS[5] bit 4) or the AF button held
  (KEYS[5] bit 0) outside Live View, skipping the first 300 ms; median per press (≥ 3 samples), per round
  (≥ 2 presses, closed on entering Live View), and over 3 rounds; suggested = current − round(d / 2).
- **Automatic** (the calls are those of the camera's USB remote control; GUI mode 14 = its Live View):
  - Live View on / off: 0x40413FE4(0x40413B38(), 6 / 0). The mode passes through 0 and now and then 281 on the way.
    After Live View the AF sensor measures by itself, no AF command needed; about 2.45 units per step.
  - Contrast AF: event 5 (0x30, 0x30, 360, 240) to the camera controller 0x4048BE2C(), method 3; the listener at +8 is
    called with 0x07000001 at the end; result item 0 (0x4061CA08) = focus found.
  - Focus by pulses: as 0x404CFBFC(ContrastAfService [0x4124DD04], n), but with time limits: the stock one waits without
    limit for the lens drive and, for lenses with a motor, for the end of the move (froze with a D FA 28-105).
    0x405FC9F8 (lens has its own motor) is only right after a contrast AF with the mounted lens.
  - Contrast: 0x4060FB40(live view service [0x412589C4], vtable 0x40D6FB34) hands the AF area over, 0x404CFD00(service, h[35], y[35])
    measures up to 35 windows (count u16 service+0x90) over two frames.
  - Sweep: move back until the lens has really moved twice (scale; the first pulses only take up the play), then 24 places
    of at least 8 pulses in one direction, AF sensor before and after; the centre of the curve above 40 % of its height
    gives the value. 3-5 sweeps, each narrower around the last result; average without outliers, error of the average.
  - Rounds (steps would be under 8 pulses, or own motor): focus ~15 steps away, contrast AF, AF sensor; 6-12 rounds whose contrast AF
    reports success.
- Beep: 0x404EA2C4(obj, 1) with obj = 0x4049E91C(0x4049E758()) (the play call of the shell's
  AUD_beep; AUD_stbeep only stops a sound).
- Writing the value (menu row "write", OK twice): done as the camera's AF Fine Adjustment screen does it.
  Sync the settings object S1 from the common copy if they differ (0x4063B95C / 0x4063B8C4); read the
  mounted lens into S1's lens key with a lens info object (0x40642FE8 ctor, 0x40620FF4(0x4124FBAC, info),
  0x4063D6E4(S1, info): S1+0x46B4 = series, S1+0x46B6 = id; 0x40643284 dtor); 0x4063D904(S1) = lens can
  have a value (series not 0/1/2, else "no AF lens"). 0x4063D784(S1, 1, value) (the screen's OK handler
  0x407DE924) updates or appends the entry in S1 and the common copy [S1+0xC] (when 20 are stored the
  camera replaces the least recently used: we refuse instead). Mode 0x18B = 2 with 0x4063C0A0; S1+0x612 with
  0x4063DA5C. 0x4062687C(0x4124FBAC) then syncs the helper's settings object and rebuilds and sends shared
  var 0x1C (0x405E008C: 0x405DE59C fills +0x40/+0x41 via 0x4063DAE0; 0x405D9118 sends), so the AF uses it
  at once. It must run with the camera tasks resumed (called with our menu's tasks paused it never returned).
  Emulator (F 50/1.4, series 3 id 0x20): table `01 00 | 03 00 20 00 01 00 FC FF 00 00`, mode 2, shared
  bytes 01/FC at once, the camera's menu shows Apply One -4, kept over power-off. AFCAL.TXT: `lens series id`,
  `write value old` (old +99 = new entry), `applied value mode`.
- Beyond ±10 (suggest/write up to ±20, `CAL_MAX`): nothing clamps it. 0x4063D784 and the table/settings stores (0x406526A8,
  0x40652470, 0x40652428, 0x4063C0A0 -> 0x406526F0) are raw stores; the per-lens value is s16, the shared byte s8 (builder sxtb 0x405DF208),
  A's term x = v*10/4 without a limit. Emulator: +15, +20, -30 written; table, S1+0x612 and shared byte 0x41602081 as written; a clean
  power-off and cold boot kept the value and the whole settings block (S1+0x14..+0x1014, common copy too) was otherwise unchanged.
  Camera menu (C4 item 25, draw 0x407DD4EC): shows the number (+15, +20, -30); slider marker x = 0x72 + (v+10)*24 (only clamped
  below -10, drawn off the scale/clipped above +10, no table index); the arrows and keys work only while -10 < v < 10 in that direction,
  so an out-of-range value can only be stepped toward 0 by 1 (+15 right: stays, left: +14); MENU cancels, OK keeps it. No crash.
- Saved lenses list (AF tune > stored values). Table read with 0x4063DCE0(S1, u16[100]) (20 entries from S+0x14 slot 0) and
  0x4063DCC8 (count), after the S1/copy sync; the mounted lens's key via the lens info object as above marks its row. Entry field 4
  is a recency number (0 = oldest; 0x40652658 finds 0 to replace when full), not a position: 0x4063D784 lowers the numbers above the
  entry's own (0x406526A8) and gives it count-1. Field 2 = 1 (0 makes 0x4063DAE0 fall back to the Apply All value).
  Change (any lens): the entry's series/id into S1+0x46B4/+0x46B6, 0x4063D784(S1, 1, v) (the camera screen's store, both copies),
  then the mounted key back and 0x4063DAE0(S1, info) (mounted lens value -> S+0x612 and copy), then the notify 0x4062687C with
  the camera tasks resumed. 0x4063DAE0 reads the lens from the info object, not from S's key, so the key swap does not touch the AF.
  Delete: the camera has none per lens; its screen's *Reset Individual Settings* clears the whole table (emulator: count 0, all
  entries 0, both copies). We use the setters of the USB vendor command that writes the whole table (0x40889A48 in
  VendorCommandUser.cpp: 0x4063DC18(S, count, 0xFF), 0x4063DC80(S, u16[100], 0xFF), both write S and the copy): entry removed,
  later ones moved up, recency numbers above its own lowered, last slot zeroed, count - 1; then as for a change.
  Emulator (10 entries made with the camera's store, test build -DEMU_LL_FILL): changes of non-mounted lenses (value and recency
  as the camera screen makes them), deletes of the last, a middle and the mounted entry; S1 table == copy after each; mounted
  key and S+0x612 / shared 0x41602080/81 unchanged by other lenses' changes (01/FC), at once for the mounted lens (01/FE, after
  its delete 01/00 = the Apply All fallback); kept over power-off; the camera screen afterwards shows "Unset" for a deleted lens,
  stores a new value (appended, recency 8) and its Reset clears all. AFCAL.TXT: `llens series id`, `lwrite new old`,
  `ldelete old count`. Names: built-in `src/lensnames.h` (tools/mklensnames.py from exiftool's Pentax LensType table: Pentax
  series 3-8, ids < 256, 152 lenses, 2.75 KB), overridden by `K1\LENSNAME.TXT` (8.3 name: the long name was not found by the
  camera's file read in the emulator).
- Menu row *lowest ISO* (100 / 80 / 50 = index 5 / 4 / 1) re-patches both sites at once (`iso_apply`, saved as `I<n>` in STATE.TXT). Body RAW test: gain at ISO 80 ≈ 0.84× of ISO 100 (real); at 70/64/50 it stays ≈ 0.8× (pull).

## AF Fine Adjustment over USB (for K-1 Mother)
- No PTP operation of the camera reaches the AF adjustment: its setter (group handler 0x408892E0, order 0x16) belongs to
  the other USB protocol. Vendor operation 0x900F (state, 143 words, handler 0x408E7B94) refuses parameters (0x405A66F4 → 0x2006).
- Two calls are wrapped: 0x408E7ED0 (parameter check) and 0x408E7E1C (array writer 0x405A71BC). First parameter 0x4B314D4F:
  order, value, order number; the last 16 of the 143 words carry the mod's answer. Any other call stays as stock.
- Orders are done in `k1poll`: 1 try (0x405DD92C, only the AF processor's present value, not saved; the zoom points rest
  meanwhile, for at most 10 s after the last state request), 2 store (Apply One, as the menu row), 3 back (0x4062687C),
  4 zoom point at the present focal length (replaces one within 5 %), 5 delete the lens's zoom points, 6 read one.
  AFZOOM.TXT is written 15 s after the last capture at the earliest. Refused during a capture, half-press or AF button.

## USB mode (setup tab, setting dial)
- Setting 0x2B5 (global) = USB Connection: 0 MSC, 1 PTP, the only two values of the camera's menu item (0x409F3B70, values at
  0x409F3B50). Read when USB starts, so with a cable in it has to be plugged in again.
- 0x40681EC4(gui, event) does what the function dial's position says with the setting dial's clicks; its only call (0x406865F4) is
  wrapped. Position code 0xF (0x4062F868; off) has no function there. The GUI task only counts the clicks, `k1poll` changes the setting.

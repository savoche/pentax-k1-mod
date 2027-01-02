# pentax-k1-mod

Additions for the original **Pentax K-1** (Mark I), firmware **2.51**, that run from the SD card.
**Nothing is flashed:** the camera's firmware is not changed. The code is loaded into memory at every
switch-on from the card in slot 1 and is gone when the card is removed.
Sister project of [pentax-k3-mod](https://github.com/savoche/pentax-k3-mod) and
[pentax-k5-mod](https://github.com/savoche/pentax-k5-mod).

> **Use at your own risk.** Tested on one K-1 body, nothing more. This repository contains no
> Ricoh firmware.

## What it looks like

The mod's own menu on the rear screen (hold **Lock** for 1.5 s). Screenshots rendered from the
menu's own drawing code; the calibration result, lens values and the like are example data.

| | |
|---|---|
| <img src="docs/images/menu_1_lens.png" width="360" alt="Lens tab"> | <img src="docs/images/menu_2_exposure.png" width="360" alt="Exposure tab"> |
| Lens: profile for manual lenses, focal length, Av exposure | Exposure: ETTR, what it protects, lowest ISO |
| <img src="docs/images/menu_2b_ettr_limits.png" width="360" alt="ETTR limits page"> | <img src="docs/images/menu_3_focus.png" width="360" alt="Focus tab"> |
| ETTR limits: how far it may go, safety margin, small highlights, text in Live View | Focus: point on a face, zoom to the focus point, peaking |
| <img src="docs/images/menu_4_af_tune.png" width="360" alt="AF tune tab"> | <img src="docs/images/menu_4a_calibration.png" width="360" alt="Result of an automatic calibration"> |
| AF tune: AF fine-adjustment calibration | An automatic calibration has ended: the result, ready to save for this focal length |
| <img src="docs/images/menu_4c_stored_values.png" width="360" alt="Stored values page"> | <img src="docs/images/menu_4b_saved_lenses.png" width="360" alt="Saved lenses list"> |
| Stored values: per lens, per focal length, and the default | The camera's saved per-lens AF adjustments |
| <img src="docs/images/menu_5_setup.png" width="360" alt="Setup tab"> | <img src="docs/images/menu_5b_setting_dial.png" width="360" alt="Setting dial page"> |
| Setup: setting dial, USB mode, backup, about | Setting dial: what it does at each position of the function dial |
| <img src="docs/images/menu_5c_backup.png" width="360" alt="Backup page"> | <img src="docs/images/boxes.png" width="360" alt="Small text boxes"> |
| Backup: save and restore the camera's settings and AF adjustments | The small boxes over the camera's own screens |

To try it: open the [card builder](https://savoche.github.io/pentax-k1-mod/), drop Ricoh's K-1 2.51
firmware download on it and follow the steps in the zip (see *Install* below).

## Features

| Feature | What it does | Status |
|---|---|---|
| Lens profiles | Your manual lenses in `K1\LENSES.TXT` (name, maximum aperture, type). The chosen lens is written to the pictures as the lens model (EXIF LensModel), limits the aperture to the lens's maximum and sets the Shake Reduction focal length (*Input Focal Length*, nearest value of the camera's list) from the number before `mm` in the name; the pictures get the exact one (EXIF FocalLength). A zoom (`24-105mm` in the name) gets a FOCAL line in the menu that steps through 3-6 focal lengths across its range. Kept over power-off. If the mounted lens is of another kind than the profile (M42, K/M, A), a red box such as *K/M LENS, PROFILE M42* appears on the status screen and in Live View until you open the mod menu or both fit again; the pictures get the profile's data all the same. With an AF lens the profile is ignored, except that the name of an `A` profile starting with Sigma, Tamron, Tokina or Samyang goes into the pictures. **Shake Reduction:** about a second after the choice the camera is made to send the new focal length to the processor that runs Shake Reduction, and *Input Focal Length* in the camera menu shows it too. The profile goes before a value set there by hand; with an AF lens or profile *none* the camera's own value counts. How much steadier the pictures get hasn't been measured. | works |
| Aperture for lenses without contacts | With a K/M (type `S`) or M42 (type `M`) lens in Av or M, the **rear dial** (or the front dial, if *E-Dial Programming* puts the aperture there) sets the aperture you use, in 1/3 or 1/2 stops following C1 *EV Steps*. It is shown on the status screen, in Live View, **on the top display and in the viewfinder** (instead of F--), and written to the pictures (EXIF FNumber, also shown in playback). | works |
| Av exposure | With a K/M lens (type `S`) in **Av**, the lens stops down to the aperture set on its ring at the release, and the shutter time is lengthened from the open-aperture reading by the difference between the dialled aperture and the lens maximum. The status screen and Live View show the lengthened time, and it is written to the pictures (EXIF ExposureTime). Set the dial to the same aperture as the ring. On/off in the menu. | works |
| Matrix metering with manual lenses | Multi-segment metering can be chosen with K/M and M42 lenses too, in the viewfinder and in Live View, with the camera's own metering button; the stock camera uses centre-weighted instead. No menu row. The camera doesn't know these lenses' largest aperture, so its judgement of bright and dark scenes can be a little different from a lens with contacts. | works |
| Focus frame in MF | In Live View with manual focus (lever at MF, or a lens without AF) the AF frame stays visible and can be moved as in AF (AF Active Area *Select*: AF point button, then the arrows); the magnifier (OK) opens at the frame, and the frame moves to where the magnified view was moved. The frame keeps its position over AF/MF switches and when the magnifier closes. | works |
| Focus point with manual lenses | In the **viewfinder** the focus point can be chosen with lenses without AF too, instead of being locked to the centre (AF Active Area *Select*: AF point button, then the arrows). The focus confirmation follows the chosen point. With manual focus the point is also recorded in the picture, so the zoom (below) opens there. Spot, Zone and Auto use the centre, the expanded areas act like Select. | works |
| Blinking focus peaking | With Focus Peaking on (camera menu: Contrast Detection AF > Focus Peaking), the peaking in Live View blinks (about 0.5 s on, 0.5 s off), which makes the highlighted edges easier to see. *blink / steady* in the menu (steady = as stock). Idea from the K-3 II mod. | works |
| AF fine-adjustment calibration | For AF lenses: measures how far the viewfinder AF is from the sharpest focus on the sensor and suggests the AF Fine Adjustment value. Tripod, flat target with fine detail at about 50× the focal length, **lens wide open**, good light (dim light gave clearly wrong results), centre AF point, no USB cable. Tab *AF tune* → *calibrate*, left/right chooses the way, OK starts and closes the menu. **Automatic:** AF/MF lever at AF, hands off for 1-2 minutes: the camera goes in and out of Live View (dark screen, "remote capture enabled") and moves the focus by itself; no pictures are taken. 3 beeps and e.g. `AF CAL: +7.1 (+-0.3)` = the value and how sure it is, then the menu opens on the *save value* row. Half-press stops it. Depending on the lens, it steps through the focus and measures the contrast at each place (this also works with the play many zooms have in their focus drive), or compares 6-12 autofocus rounds (lenses with their own motor or a very fast focus drive). For a second opinion run it again, or use [K-1 Mother](https://github.com/savoche/K-1-Mother), which measures real pictures; both usually agree within 1-3 steps. **Calibrate in the kind of light you shoot in:** the +- only tells how well the sweeps or rounds of this run agree, and the value itself changes with the light (DA 55-300 at 55 mm: +7.5 in good light, +3.2 in dimmer light). **By hand:** each of 3 rounds: focus in Live View, lever to MF, leave Live View, half-press (or AF button) 3 times; a beep confirms each press, 2 beeps end a round (going back to Live View starts the next one), 3 beeps the calibration. **Saving:** the *save value* row shows the value (a * marks values beyond the camera menu's ±10). Left/right chooses *whole lens* (the camera's own AF Fine Adjustment, *Apply One* for the mounted lens, exactly as the camera menu does) or, for a zoom, *at 98 mm* (a zoom point, see below); OK twice saves it and the AF uses it at once. Values up to ±30 are suggested and written (the camera keeps and uses them; its own menu shows them but edits only ±10, its keys just step such a value back toward 0). Logs: `K1\AFCAL.TXT`, `K1\ACSWEEP.TXT`. | automatic: works (FA 28, FA 31, FA 50, D FA 100 Macro, D FA 28-105, DA 55-300; not tried with SDM or PLM lenses); by hand: works (FA 50, D FA 100 Macro; checked with photos) |
| Saved lenses | Tab *AF tune* → *stored values* → *saved lenses* (OK or right) lists the camera's *Apply One* AF Fine Adjustment values (up to 20 lenses): lens codes, name and value; a bar marks the mounted lens. Up/down choose a lens, left/right or the rear dial change its value (±30), OK twice writes it, for **any** lens in the list, not only the mounted one, the same way the camera menu stores a value. Stepping below −30 shows *del*: OK twice then deletes that lens's entry (the camera itself can only *Reset Individual Settings*, i.e. all of them). MENU, INFO or Lock go back; a half-press closes the menu. Names: a built-in table of Pentax AF lenses, or your own in `K1\LENSNAME.TXT` (`series id name` per line, the two numbers the list shows; for third-party lenses). Logged in `K1\AFCAL.TXT`. | works |
| Zoom points and default value | Tab *AF tune* → *stored values*. **Zoom points:** for a zoom that needs a different AF Fine Adjustment along its range: up to 6 points per lens (32 in all), each a focal length and a value, kept in `K1\AFZOOM.TXT`. Zoom to the focal length, calibrate there and save the value on the *save value* row as *at ... mm*, or add a point by hand on the *zoom points* page, or let [K-1 Mother](https://github.com/savoche/K-1-Mother) measure and save it; the mod sets the value between the points while you zoom. OK twice deletes a point. **Default value:** the camera's *Apply All* value, which the camera also uses in *Apply One* for every lens without its own entry. Both work only with AF Fine Adjustment on *Apply One*. `AFZOOM.TXT` is not part of the backup page. | zoom points work (F 35-70, DA 55-300); *default value* not yet confirmed on the camera |
| AF fine adjustment from a computer | With [K-1 Mother](https://github.com/savoche/K-1-Mother) on a PC and the camera on USB (PTP): it tries AF Fine Adjustment values with real viewfinder AF and pictures, measures the sharpness and finds the best value in one to two minutes; you decide whether it is saved, for the whole lens or as a zoom point. | works |
| ETTR | Exposure to the right, in **Live View** (stills and movie) and with the **viewfinder**: the camera's metering is shifted so the brightest part of the scene sits just below raw clipping. Meant for RAW; JPEGs just come out brighter or darker. Tab *exposure* → *ETTR*: off, Live View, viewfinder or both. *protect* = what must not clip: brightness (the whole; strong colours may clip), all colours (default: red, green and blue in the RAW file), or only red, green or blue. *ETTR limits* (OK or right): *max brighten* (+1 to +5 EV over normal metering, default +2), *max darken* (−1 to −6 EV, default −4), *safety margin* (0.1 to 1.0 EV, default 0.5), *ignore small* (viewfinder: bright spots up to this share of the metering area may clip). Any metering mode, in P, Sv, Tv, Av and TAv (not M, B, X or USER); exposure compensation adds on top; AE-L and a held half-press freeze it. Live View shows a small box *ETTR −1.3* (EV against normal metering); *LV text*: off, always, or for 2 s (default) or 5 s when ETTR starts and whenever its shift has moved by 1/3 EV or more. With the viewfinder the status screen shows *ETTR*. The viewfinder's metering sensor is coarser than Live View and doesn't see the outer 8 % of the frame, so the two can differ by up to about 1/2 EV. Light sources smaller than a metering cell (small lamps, reflections) can still clip. | works |
| Backup of settings and AF adjustments | Tab *setup* → *backup* opens a page with two separate sets, each with *save*, *restore* and *undo*. **Settings** (`K1\SETTINGS.TXT`): Custom functions 1-24 and 26, buttons, e-dials, AF modes, metering, Auto ISO, RAW format, card slots, Live View and viewfinder displays, instant review, language, cities, date format and more, also of U1-U5. **AF adjust** (`K1\AFTUNE.TXT`): all lenses' AF Fine Adjustment, the *Apply All* value and Off / Apply All / Apply One; these belong to this body, don't use them on another one. OK asks, OK again does it; restore first shows how many values differ, and saves the present ones for *undo* (`SETUNDO.TXT`, `AFUNDO.TXT`). After restoring settings, switch off and on. A damaged or edited file is refused. **Not restored:** file and folder names, copyright, Wi-Fi/GPS, movie settings, Custom Image. *Save settings* therefore also writes `K1\SETFULL.TXT`, a complete copy of the settings memory for later; it may contain your copyright name and Wi-Fi password, so don't share it. Copy the files to your computer: a backup on the card only is lost when the card is formatted. Settings from another body: untested. | works |
| USB mode | Tab *setup* → *USB mode* changes the camera's USB Connection between MSC (card reader) and PTP (tethering), also from the setting dial (below). Unplug the cable and plug it in again after a change. | works |
| Setting dial | Tab *setup* → *setting dial* chooses, for **every position of the function dial**, what the setting dial does there: *camera* (as stock), *nothing*, ETTR, protect, USB mode, lens profile, lens group, focal length, Av exposure, focus peaking, lowest ISO, point on face or next face. Two-value settings change over on every click. A small box shows the new value. Turning the function dial to a position with one of these functions shows which one it is, and its present value. As delivered every position is stock. | works |
| Focus point on a face | Tab *focus* → *point on face* (default off). **Viewfinder**, AF Active Area *Select* or expanded: while the camera meters, the focus point nearest to a face (to an eye, if the camera finds one) is chosen, **also with manual lenses**, with the focus confirmation there. Your own point comes back about 3 s after the face is gone; a point moved by hand wins for 2 s. It uses the camera's own face detection on the metering sensor: needs good light, and works best with faces of about half the frame height or more; smaller ones are only seen now and then. Only the 33 points in the middle of the frame can be used. | works |
| Next face | A function for the setting dial: steps through the faces from left to right. In the viewfinder among the faces seen in the last 3 s, in **Live View** with AF area *Face Detection*: main frame, AF and the magnifier (also with manual focus) go to the chosen face. A box shows *next face: 2/3*. | works |
| Lowest ISO | Tab *exposure* → *lowest ISO*: 100 (stock), 80 or 50. ISO 80 is the sensor's real lowest gain (measured: about 0.8× of ISO 100), so a little more highlight room. 70, 64 and 50 only add exposure at the ISO 80 gain (a pull: less highlight room), e.g. instead of an ND filter. Auto ISO keeps its 100 minimum. | works |
| Zoom to the focus point | Zooming in with the rear dial in **instant review and in playback** opens at the focus point instead of the centre: the AF frame for Live View pictures, the selected AF point for viewfinder pictures, also with manual focus (Select and the expanded modes; Auto opens in the centre). Browsing to the next picture while zoomed opens that picture at its own focus point, unless you moved the view with the arrows: then the position is kept, for comparing pictures, until you zoom in again. Tab *focus* → *zoom to point*. Idea from the K-3 II mod. | works |

The menu opens when you **hold Lock for 1.5 s** (Lock has no function of its own unless the rear dial
is turned while it is held). It is a full-screen panel with five tabs: *lens*, *exposure*, *focus*, *AF tune* and *setup*. The front dial
switches tabs, up/down choose a row, the rear dial or left/right change its value. OK or right opens a row marked `>` and MENU goes back;
OK also runs *calibrate*, *save value* and the backup rows, and on any other row it closes the menu. A help text explains the chosen row.
Rows without effect at the moment are grey, and the help text says why; they can still be set. A half-press closes the menu from
anywhere, MENU, INFO or Lock from a tab. The menu opens where it was left when the camera's *Save Menu Location* (Custom menu 4, item 23)
is on, otherwise on the first tab. *setup* → *about* shows the version, the **shutter count** (the camera's own counter), the number of lens profiles, the focal length used for Shake Reduction and the patch status (*waiting* for the
first ~9 s after switching on, then *installing*, then *installed*; the install pauses while the menu is open, so give the camera ~15 s
before opening it). While the menu is open, Live View is paused and the status screen stays hidden under it (no flicker).
If the rear screen is dark (switched off with INFO or timed out), the menu switches it on and back off
when it closes. It needs `K1\FONT.BIN` on the card; without it a plain text menu is used.

The camera records whether a lens without contacts is a K/M lens or an M42 lens (or none). The mod
learns this from each picture: if the last picture shows an M42 lens with an `S` profile, or a K/M
lens with an `M` profile, it shows a warning after the shot and in the menu, and Av exposure stays
off until a picture shows a matching lens. The first picture after a lens change can therefore still
use the previous lens's type.

The aperture value is only as exact as the lens: a lens whose real aperture differs from the ring marking
gives a slightly brighter or darker picture than the meter expects.

## Lens list

`K1\LENSES.TXT`, one lens per line: `name, maximum aperture, type`. Up to 250 lenses, names up to 32
characters. The focal length is taken from the number before `mm` in the name; `24-105mm` makes it a
zoom. Shake Reduction and the camera menu's *Input Focal Length* get the nearest value of the camera's
list about a second after the choice; *setup* → *about* → *SR focal length* shows what is in use.

- `S`: K-mount lens with an aperture lever but no A position (Pentax K, M, ...): aperture, EXIF and Av exposure.
- `M`: lens that stops down itself (M42 on an adapter, ...): aperture and EXIF.
- `A`: lens with contacts: only the name goes into the pictures (the camera knows the aperture). Also for Sigma, Tamron,
  Tokina and Samyang AF lenses, whose codes the camera can't tell apart; choose *none* when another AF lens of these makers is on.

```
Pentax-M 50mm f/1.7, 1.7, S
Helios 44-2 58mm f/2, 2, M
```

**Groups.** With many lenses, put lines with a name in square brackets between them (up to 30 groups). The lens tab then gets a
*group* row, and the *profile* row and the setting dial step through that group's lenses only; *all* shows every lens.
Lenses above the first group line are only in *all*.

```
[Wide]
Pentax-M 28mm f/2.8, 2.8, S
[Portrait]
Helios 44-2 58mm f/2, 2, M
```

**Black (painted) K mounts.** The camera tells the kind of lens by which of its contacts touch bare metal. Contacts seen in the
order of the pins 1, 2, A, 4, 5, 6, 7 (pin 7: the raised one closest to six o'clock; A = pin 3, recessed, no part in this):

| Mount | Camera sees | |
|---|---|---|
| bare metal everywhere | K/M | |
| painted all over, M42 adapter | M42 or no lens | the camera doesn't stop a K lens down |
| painted, only pin 7 on metal | A | doesn't fit an `S` profile |
| painted, one or more of pins 1, 2, 4, 5, 6 on metal, pin 7 not | K/M | stops down, fits an `S` profile |

So on a black K mount make the contact (bare spot or conductive tape) at pin 1, 2, 4, 5 or 6, not at pin 7. An M42 adapter with a
scratch in its paint can give a contact now and then. Table and advice by Nij. Thank you!

## Install

**Easiest: the card builder.** Open [the builder page](https://savoche.github.io/pentax-k1-mod/)
(or `docs/index.html` from this repository) and drop Ricoh's K-1 2.51 download (`k1_v251.zip`) on it.
It runs in the browser only: it takes the developer-mode key `DEVELOP.MOD` from the firmware and makes a
zip with three folders: `1_script_mode_on`, `2_mod` and `3_uninstall`, each with the steps below.

By hand:

1. **Switch script mode on (once).** Card in slot 1, formatted in the camera, with only two files in
   its root: `00077970.562` from `setup/script-mode-on/` and `DEVELOP.MOD`. `DEVELOP.MOD` is the
   10-byte key the camera's developer mode expects; it is not included here. It is the same file as
   for the Pentax KP's script mode (see [pentax-kp-fw](https://github.com/sinu0/pentax-kp-fw)).
   Open the card door, switch on: the camera switches itself off after about 2 s (flag saved).
   Switch off, close the door, delete the two files.
   Undo: the same with `setup/script-mode-off/00077970.562`.
2. **Copy the `card` folder's contents** (`script\startup.ttl`, all `K1\MENU*.BIN` parts (`MENU.BIN` to `MENU5.BIN`), `K1\FONT.BIN`,
   `K1\CMD.TXT`, `K1\LENSES.TXT`, `K1\LENSNAME.TXT`) to the root of the card in slot 1, and edit `K1\LENSES.TXT`
   (`K1\LENSNAME.TXT` is optional: names for the saved lenses list). **When updating, delete the old
   `K1\MENU*.BIN` files first:** a left-over part from another version gives `MENU_BAD_PARTS`.
3. Switch on. After a few seconds a small box with a progress bar (*K-1 MOD*) appears upper left on the
   screen (in Live View only near the end). The menu works from then on; the other features become active
   about 10-15 s after switch-on, once the camera has finished starting: the box then says
   `MOD READY, n LENSES` for ~3 s (or `PATCHES STOPPED n` if a patch could not be installed; *setup* →
   *about* → *patches* tells more). Opening the menu pauses the installation.

The mod writes `K1\STATE.TXT` (chosen lens, aperture, Av exposure, zoom to point, peaking, lowest ISO, ETTR, lens group, point on face and the setting dial's functions), `K1\AFZOOM.TXT` (zoom points; keep a copy before you format the card) and the backup files when you save or restore. To stop using the mod,
remove the `script` folder from the card (or switch script mode off).

**USB:** with a running script the camera never noticed a USB cable; the mod fixes that once its patches are
installed (~15 s after switching on). **Switch on without the cable and plug it in after *MOD READY*.** With the cable in at
switch-on (seen with USB Connection = PTP) the camera goes straight into USB mode and doesn't run the script, so the mod isn't
loaded, also not after unplugging: switch off and on again without the cable.

## Control from a computer

[K-1 Mother](https://github.com/savoche/K-1-Mother) controls the K-1 over USB: Live View, settings, series and automatic AF Fine Adjustment.

## Build

`K1\MENU.BIN` and its further parts (`MENU2.BIN` to `MENU4.BIN`) are built from `src/` with `python3 build.py` (needs clang, ld.lld and the LLVM
binutils). It holds only this project's code; the addresses it uses are those of firmware 2.51.

How it works and the firmware addresses: [docs/details.md](docs/details.md). How the code is loaded and patched in via script mode: [docs/script-mode.md](docs/script-mode.md).

## License

[MIT](LICENSE), except `card/K1/FONT.BIN` (DejaVu/Bitstream Vera font licence); see [NOTICE.md](NOTICE.md).

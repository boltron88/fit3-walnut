# Walnut-CGB for the Galaxy Fit3 — Game Boy / Game Boy Color emulator app

`walnut.c` is a `.f3x` app that runs Game Boy and Game Boy Color ROMs on the watch (SM-R390,
firmware `R390XXU0AZA3`). The emulator core is [Walnut-CGB](https://github.com/Mr-PauI/Walnut-CGB)
(MIT), vendored **unchanged** at `src/third-party/walnut-cgb/walnut_cgb.h` with its `LICENSE`;
the small headers in `src/third-party/walnut-cgb/include/` only stand in for `<stdlib.h>`,
`<string.h>` and `<time.h>` so the core compiles freestanding. Sound is compiled out
(`ENABLE_SOUND=0`); the app is silent.

## How it works

- The ROM (e.g. the patched `Pokemon - Crystal 251 Version (v3.3).gbc`) is **not** loaded into
  RAM. It is read from `/user/walnut.gb` through Walnut's `gb_rom_read*` callbacks, with a
  8-slot × 16 kB bank cache, seeking with the firmware's `FS_TABLE[5]` seek (thunk at
  `0x2c0c57b0`; see "What remains unverified").
- All app state — the `gb_s` core (~50 kB), the ROM cache, the framebuffer and the UI — lives in
  one `app_malloc` block. The 240×216 screen is rendered at 1.5× (160×144 × 1.5) from the core's
  scanline callback (`lcd_draw_line`), using the core's own RGB565 palette for CGB games and a
  4-shade table for DMG games.
- Cart RAM (the battery save) is a separate allocation, loaded from `/user/walnut.sav` at start
  and written back in 128-byte chunks when the app closes.
- Controls are touch pills under the screen: plus-shaped D-pad on the left (Up top-centre,
  Left/Right middle arms, Down bottom-centre); on the right, large **A**/**B** pills with
  smaller **Start**/**Select** pills below them, and a **Menu** pill in the bottom-right
  corner. Pressed pills darken. The watch has a single touch point, so holding two buttons
  at once (e.g. diagonal movement or A + direction) is not possible. Buttons are momentary:
  a bit is set on press and cleared on release, with a 1 s watchdog (tracking only the bits
  the app itself set) as a safety net against a missed release event.
- **The back/right swipe does not close the app.** The app's back handler always reports
  "handled" (the hub then consumes the gesture and stays), so an accidental swipe during play
  does nothing. To leave, press the watch's hardware side key: the hub sends the watch to
  its face, the app window is deleted, and `destroy` runs the normal cleanup (stop timer,
  save battery save, free everything).
- **Menu / savestates.** The Menu pill opens an overlay with *Save state*, *Load state*,
  *Auto-save state on exit* and *Auto-load state on start* toggles (stored in
  `/user/walnut.opt`), plus *Close*. Savestates live in `/user/walnut.state`, separate from
  `/user/walnut.sav`. Walnut-CGB has no serialization API, so a state file is the full
  `gb_s` image plus cart RAM with a header (magic, struct size, cart size, ROM header
  bytes). On load, every function pointer and `direct.priv` inside the restored struct is
  re-pointed at the current session before use; mismatched struct size or ROM header is
  rejected. Auto-save writes the state from `destroy`; auto-load restores it at start.

## Build

With a real `arm-none-eabi-gcc`:

```sh
python3 -I src/f3x/build_f3x.py src/watch/apps/walnut.c local/f3x/walnut.f3x \
    --opt=-Os --icon buildtmp/walnut-icon.png --include src/third-party/walnut-cgb/include
python3 -I src/f3x/build_f3x.py --check local/f3x/walnut.f3x
```

On this Termux device there is no bare-metal GCC, so `tools/clang/` provides a `clang`/`ld.lld`
shim under the same names (it also adds `-mno-movt`, which the `.f3x` relocator needs):

```sh
export PATH="$PWD/tools/clang:$PATH"
python3 -I src/f3x/build_f3x.py src/watch/apps/walnut.c local/f3x/walnut.f3x \
    --include src/third-party/walnut-cgb/include
```

The shipped build uses `--opt=-Os`: on-watch A/B in diag mode (Polished Crystal, 600
frames per build, CPU time inside the emulator) measured **-Os 115.7 fps achievable**
(5,182 ms), -O2 113.8 (5,272), -O3 110.3 (5,439), -Oz 106.8 (5,617). `-Os` is both the
fastest and the smallest: **image 25,524 bytes, `.f3x` file 27,833 bytes** - under the
stock 32,768-byte cap, and also legal under the raised
64 KB hub cap (see the performance note below).
`build_f3x.py --check` accepts it, and `src/f3x/test_f3x_format.py` passes (23 checks,
including the four sample apps).

On-watch performance (status-line readout, Polished Crystal): battle-start transition
~28 fps, battle animations 25–30 fps (dips to ~25), overworld walking ~full speed
(accumulator-paced), static dialogue ~22 fps (core-bound, see below). Pacing is a
wall-clock accumulator at 59.7275 Hz (max 3 core frames per 8 ms tick, debt clamped;
non-displayed frames are not drawn). Frame cost is dominated by the core (~15–20 ms
moving, ~40 ms in static dialogue) plus the firmware redraw,
which per-slice invalidation (12 slices) keeps to changed rows only. The framebuffer uses
cf4 `LV_IMG_CF_TRUE_COLOR` (2 B/px RGB565 LE, no alpha blend; cf5 alpha was ~half the
frame time). PGO was measured and rejected: at `-O2` it changed nothing on-watch, and
the `-O3` PGO build (34,240 bytes, needs the raised hub cap) made battle animations
faster (40+ peaks) but the battle-start transition worse (17 fps) and overworld worse —
the host profile only covered boot/title paths. A direct-ROM-fetch core patch (bank-cache
pointer instead of per-byte callback in `__gb_read`, host-hash-validated) also measured
no gain and is disabled (`WALNUT_FIT3_FASTROM` off; guarded patch dormant in the vendored
header). Remaining floor: static dialogue scenes are core-bound (~40 ms core/frame,
window/text engine) regardless of frontend overheads; moving scenes run the core in
15–20 ms and the accumulator holds them at full speed.

Hub cap: the stock hub accepts images up to 32,768 bytes (`MAX_IMAGE` in hub.c). The watch
in this project runs a minimally patched hub (the same firmware package with the single
`movw` immediate for that bound changed from `0x7FF0` to `0xFFF0`, i.e. a 64 KB cap, CRC
recomputed; rollback is re-flashing the original package). The shipped app fits either cap.

## Install on the watch

1. Open the Application Hub on the watch once (it creates `/user/hub`).
2. Install the app into a free hub slot:

   ```sh
   python3 -I src/device/f3x_install.py install local/f3x/walnut.f3x --addr AA:BB:CC:DD:EE:FF
   ```

3. Copy the ROM to `/user/walnut.gb`. `f3x_install.py` deliberately only writes hub slots, so
   use the toolkit's own file-write protocol directly (2 MB, a few minutes over Bluetooth):

   ```sh
   F3_ADDR=AA:BB:CC:DD:EE:FF python3 -I src/device -c "
   import f3_link as L, f3_flash as F
   link = L.open_link()
   F.write_file(link, open('/path/to/Pokemon - Crystal 251 Version (v3.3).gbc','rb').read(), '/user/walnut.gb')
   link.close()"
   ```

   The save file `/user/walnut.sav` is created by the app itself.
4. Open **Walnut-CGB** from the hub. With no ROM present it shows the controls and
   "No ROM: put walnut.gb in /user" in the status line.

## What is tested

- **Build**: produces a valid `.f3x` (above), no `.data`/`.bss`, undefined-symbol-free link
  under `--gc-sections`.
- **Core + patched ROM pairing (on the PC)**: the vendored core was host-compiled and run
  against the patched Crystal 251 ROM with the same fread-based bank-cache callbacks the watch
  glue uses. It initialises as MBC3/CGB (128 ROM banks masked, 4 RAM banks = 32 kB) and reaches
  the Crystal title screen ("Press Start") with no core errors. This validates the core and the
  patched ROM, **not** the watch glue.
- **Format tests**: `src/f3x/test_f3x_format.py` still passes after the `--opt`/`--include`
  builder additions (both default to the old behaviour).

## What remains unverified on the watch

Verified on hardware (SM-R390, firmware `R390XXU0AZA3`): the image executes from the
heap, file seek, rendering (colours, cf5 descriptor, invalidation), button press/release incl.
Start, the consumed back-swipe, side-key exit with save-on-destroy, and manual
save/load states (host-verified bit-identical restore, then confirmed on-watch). The seek was the one real bug
found — the correct target is the `FS_TABLE[5]` thunk at `0x2c0c57b0` called with the thumb bit
set; the previously guessed `0x2c1430c4` with a clear LSB executed in ARM state and rebooted the
watch (bisected with probe builds in slots 1–5, since removed).

Still unverified:

- **Frame rate in gameplay.** The status line shows measured fps; 30 fps was measured on the
  (blank-screen) build before the palette fix, core-bound. Re-measure on the fixed build.
- **In-game save cycle.** The app's save-on-destroy write to `/user/walnut.sav` works (32 kB
  written on exit), and the companion relay can download/upload the file byte-identically (see
  below), but a full save-exit-relaunch-Continue cycle in a real game is still to be confirmed.
- **Touch feel.** Single-touch only (no diagonals, no simultaneous buttons), as noted above.
- **RTC.** Host-driven, synced to the watch wall clock via the loader's `rtc_get_time`
  (`0x2c0cb8f4`, `int out[9]`). Crystal displays `RTC + wStart*` (measured `wStart` = +360 s),
  so the seed is `RTC = wall - 360 s` (`RTC_SEED_OFFSET_S`); restored at boot from
  `/user/walnut.rtc` (WRT3: wall + RTC bytes + time-of-day seed offset) advanced by real
  elapsed time. WRT3's offset field was overflowing (absolute day count in 32 bits), which
  reset the clock to 00:00:00 on every boot; it now stores only the time-of-day offset and
  out-of-range values from old files are ignored (re-seeded from wall).

## Save transfer (cross-play)

The companion app's relay (`RelayReceiver`) can move the save between the watch and the phone:

```
python3 buildtmp/f3via.py <MAC> saveget          # watch /user/walnut.sav -> Download/Fit3/walnut.sav (+ toolkit local/saves/)
python3 buildtmp/f3via.py <MAC> saveput <file.sav>  # a PC-emulator .sav -> watch /user/walnut.sav (verified after write)
```

Uploads are size-checked (1..131072 bytes) and read back compared byte for byte before success
is reported. Note the in-game RTC base differs between emulators, so clock state inside a
cross-played save will disagree with wall time after transfer.

## Untested risk to know before installing

The app writes `/user/walnut.sav` on exit and reads `/user/walnut.gb` throughout play. It does
not touch firmware, slots other than its own, or any other file. The main on-watch unknowns are
the heap-executed image size above and the stream of file reads during emulation; if the watch
misbehaves, remove the app's hub slot with `f3x_install.py remove --slot N`.

# Fit3 Walnut - Game Boy / Game Boy Color on the Galaxy Fit3

A Game Boy / Game Boy Color emulator app for the Samsung Galaxy Fit3
(SM-R390), built for the [fit3-toolkit](https://github.com/yksen/fit3-toolkit).
Sound is compiled out; everything runs from `/user/walnut.gb` with battery
saves in `/user/walnut.sav`.

## What is here

- `src/walnut.c` - the watch app: rendering, pacing, touch controls, ROM bank
  cache, save/state/RTC handling.
- `src/walnut_cgb.h` - the Walnut-CGB emulator core (MIT, see below), with
  small local patches marked `FIT3 LOCAL PATCH` (scanline cache, frame skip,
  etc.).
- `docs/WALNUT.md` - how it works, how it was measured and what is untested.
- `third-party/walnut-cgb/LICENSE` - the core's MIT license.

No Game Boy ROMs, no Samsung firmware and no other retail assets are included,
and none can be: they are not ours to redistribute.

## Credits

- **Walnut-CGB emulator core** - Mr-PauI (MIT license, see
  `third-party/walnut-cgb/LICENSE`).
- **fit3-toolkit** (watch app framework, `ui.h` firmware bindings, build and
  install tooling) - yksen, Apache-2.0.
- **LVGL** - the watch firmware's graphics library (MIT), used through the
  toolkit.
- **Galaxy Fit3** - Samsung Electronics; this project is not affiliated with
  or endorsed by Samsung.

## Target and status

Made for personal use, centred on **Pokémon Polished Crystal** (a Crystal
hack) running on the author's own Fit3, and shared as-is in case it is useful
to others - not as a general-purpose emulator distribution. No ROMs are
included and none will be.

## Limitations

- **Single touch only.** The Fit3 panel reports one finger, so there are no
  diagonals and no simultaneous presses (e.g. A plus a direction): one D-pad or
  button at a time.
- **No sound.** Audio is compiled out of the core; the app is silent.
- **No link cable / multiplayer.**
- **Fast, not cycle-accurate emulation.** Most games run, but timing-sensitive
  code can glitch: blargg's `cpu_instrs` and `instr_timing` pass, `mem_timing`
  does not, and the mooneye / SameSuite timing suites do not pass.
- **Speed is game-dependent**: roughly 28 fps in Crystal's overworld on the
  device (paced at 59.7 Hz with frame skipping), lower in battle animations
  and static dialogue; some games run below full speed.
- The 160x144 screen is scaled 1.5x to the watch's 240x216.
- ROMs must use a mapper the core supports (MBC1/2/3/5 family); saves are
  512 B to 128 KB.

## Building

Build with the toolkit's `.f3x` builder:

    python3 -I src/f3x/build_f3x.py src/watch/apps/walnut.c out.f3x --opt=-Os \
        --icon walnut-icon.png --include src/third-party/walnut-cgb/include

`-Os` was the fastest of `-O2/-O3/-Os/-Oz` on the device (see
`docs/WALNUT.md`). Installing needs a Fit3 with the toolkit's Bluetooth
patches; see the toolkit documentation.

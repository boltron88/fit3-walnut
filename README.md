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

## Building

Build with the toolkit's `.f3x` builder:

    python3 -I src/f3x/build_f3x.py src/watch/apps/walnut.c out.f3x --opt=-Os \
        --icon walnut-icon.png --include src/third-party/walnut-cgb/include

`-Os` was the fastest of `-O2/-O3/-Os/-Oz` on the device (see
`docs/WALNUT.md`). Installing needs a Fit3 with the toolkit's Bluetooth
patches; see the toolkit documentation.

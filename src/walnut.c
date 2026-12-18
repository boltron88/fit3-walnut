/* SPDX-License-Identifier: Apache-2.0 */
/* apps/walnut.c: Game Boy / Game Boy Color emulator on the Galaxy Fit3 (firmware R390XXU0AZA3).
 *
 * Core: Walnut-CGB (MIT, vendored unchanged in ../../third-party/walnut-cgb/, with minimal
 * freestanding stub headers in ../include because the firmware has no libc). Sound is compiled
 * out (ENABLE_SOUND 0); the watch app model has no audio path anyway.
 *
 * Platform notes (src/watch/README.md, docs/f3x.md): the .f3x image is relocated into the heap
 * Platform notes (src/watch/README.md, docs/f3x.md): the .f3x image is relocated into the heap
 * and capped at 32 kB of code on the stock hub (the flashed hub128p firmware raises it to
 * 64 kB); the shipped -O3 build measures ~30.5 kB. All state lives in one app_malloc block
 * (Walnut struct below, including the gb_s context, a 2-way 16-slot ROM cache and the scaled
 * framebuffer). The ROM is never held whole in RAM: gb_rom_read* callbacks stream 16 kB banks
 * from /user/walnut.gb through the firmware's f_open/f_read plus the FS_TABLE[5] seek thunk at
 * 0x2c0c57b0 (verified on hardware; a reopen-and-skip fallback covers a seek that ever answers
 * wrong). Cart RAM is a second block sized from the header after gb_init and is written back to
 * /user/walnut.sav in 128-byte chunks on destroy.
 *
 * Controls: a plus-shaped D-pad (up/left/right/down) on the left, A, B, Start and Select on
 * the right; a gamepad bit is set on EV_PRESSED and cleared on release/click, and the pressed
 * pill darkens. The display is a single touch point, so holding two directions (or a direction
 * with A) at once is not possible on this hardware.
 *
 * Exiting: the back (right-swipe) gesture is deliberately consumed - walnut_back always
 * returns 1, "handled", so an accidental horizontal swipe while playing cannot leave the
 * emulator. To leave, press the watch's side key: the hub's key policy (world_event (0,8)
 * returns 0x2c4) sends the short press to the watch face, the window is deleted, and
 * EV_DELETE runs walnut_destroy - that stops the timer, saves cart RAM and frees the state.
 * Preserve this: never return 0 from walnut_back, or swipes will exit the app again.
 *
 * Frame pacing: a wall-clock accumulator at 59.7275 Hz runs as many core frames as are due
 * per tick (max 3, debt clamped), displaying only the last; skipped frames are not drawn.
 * Per-slice hashes invalidate only changed slices. The cart RTC re-syncs to the watch wall
 * clock every 30 s. See WALNUT.md for the measured performance history. */
#include "ui.h"
#include "icons.h"
#include <stddef.h>

/* the core uses memcpy/memset/memcmp and may abort() on an unreachable path; the firmware has
 * no libc, so provide tiny freestanding versions (also the __aeabi_* helpers clang may emit) */
/* word-at-a-time: these run on hot paths (per-scanline row copies, 324 kB savestates,
 * save-file chunks), where a byte loop is ~4x slower */
void *memcpy(void *dst, const void *src, size_t n) {
    u8 *d = (u8 *)dst; const u8 *s = (const u8 *)src;
    if ((((u32)d | (u32)s) & 3u) == 0) {                  /* both 4-byte aligned: copy words */
        u32 *dw = (u32 *)d; const u32 *sw = (const u32 *)s;
        for (; n >= 4; n -= 4) *dw++ = *sw++;
        d = (u8 *)dw; s = (const u8 *)sw;
    }
    while (n--) *d++ = *s++;
    return dst;
}
void *memset(void *dst, int v, size_t n) {
    u8 *d = (u8 *)dst;
    if (((u32)d & 3u) == 0 && (v & 0xFF) == 0) {          /* the common case: aligned zero fill */
        u32 *dw = (u32 *)d;
        for (; n >= 4; n -= 4) *dw++ = 0;
        d = (u8 *)dw;
    }
    while (n--) *d++ = (u8)v;
    return dst;
}
int memcmp(const void *a, const void *b, size_t n) {
    const u8 *x = (const u8 *)a, *y = (const u8 *)b;
    while (n--) { if (*x != *y) return (int)*x - (int)*y; x++; y++; }
    return 0;
}
void abort(void) { for (;;) { } }                        /* unreachable in the core; never spins in practice */
void *__aeabi_memcpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
void *__aeabi_memcpy4(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
void *__aeabi_memcpy8(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
void *__aeabi_memset(void *d, int v, size_t n) { return memset(d, v, n); }
void *__aeabi_memclr(void *d, size_t n) { return memset(d, 0, n); }
void *__aeabi_memclr4(void *d, size_t n) { return memset(d, 0, n); }
void *__aeabi_memclr8(void *d, size_t n) { return memset(d, 0, n); }

struct gb_s;                                             /* so the header's early prototypes name the same struct */
/* WALNUT_FIT3_FASTROM experiment: measured no gain on-watch (callback overhead was not the
 * bottleneck), so the fast path stays disabled; the guarded patch in walnut_cgb.h is dormant. */
#define WALNUT_FIT3_LINE_CACHE 1   /* whole-scanline BG+window cache in __gb_draw_line (header patch) */
/* WALNUT_FIT3_TILECACHE experiment: host validation found a stale-tile bug (a VRAM write
 * path bypasses the invalidation bumps), so it stays disabled; the guarded patch in
 * walnut_cgb.h is dormant. The scanline cache below is the validated win. */
#define ENABLE_SOUND 0
#define WALNUT_GB_HIGH_LCD_ACCURACY 0   /* low-accuracy LCD: host-verified identical pixels
                                         * on Crystal's title frame, ~5-10% less core time.
                                         * (The earlier blank-screen builds were caused by the
                                         * inverted joypad handler, not this.) */
#include "../../third-party/walnut-cgb/walnut_cgb.h"

#define ROM_PATH "/user/walnut.gb"
#define SAV_PATH "/user/walnut.sav"
#define ROM_BANK 0x4000u
#define CACHE_SETS 8
#define CACHE_SLOTS (CACHE_SETS * 2)                     /* 2-way set-associative: 16 x 16 kB banks in RAM */
#define VIEW_W 240                                       /* 160 x 1.5 */
#define VIEW_H 216                                       /* 144 x 1.5 */
#define NSLICE 12
#define SLICE_H (VIEW_H / NSLICE)                        /* 18 rows per independently-invalidated slice */
/* Game Boy Color styling (Atomic Purple shell): body, bezel and button colours (RGB565) */
#define C_GBC_BODY  0x5950u   /* #5E2A84 deep atomic purple (screen surround) */
#define C_GBC_BEZEL 0x2105u   /* #23232E charcoal screen bezel */
#define C_GBC_DPAD  0x3188u   /* #333344 */
#define C_GBC_DPAD_P 0x10a3u  /* pressed #17171F */
#define C_GBC_AB    0xb9adu   /* #B9366B magenta-red A/B */
#define C_GBC_AB_P  0x792au   /* pressed #7E2450 */
#define C_GBC_SYS   0x39c9u   /* #3A3A4A Start/Select/Menu-grey */
#define C_GBC_SYS_P 0x2105u   /* pressed #23232E */
#define C_GBC_MENU  0x7a75u   /* #7B4CA8 menu pills */
#define C_GBC_TEXT  0xde7eu   /* #D8CFF5 status text */
#define FB_BYTES (VIEW_W * VIEW_H * 2)                   /* cf4 LV_IMG_CF_TRUE_COLOR: RGB565 LE, 2 B/px (Workbench mapdraw.h) */
static const u16 DMG4[4] = { 0xFFFF, 0xBDF7, 0x739C, 0x0000 };  /* DMG shades as RGB565 (matches draw_line) */
#define SAVE_CHUNK 128

typedef struct Walnut Walnut;
struct Walnut {
    struct gb_s gb;
    u8 cache[CACHE_SLOTS][ROM_BANK];
    u8 fb[FB_BYTES];
    u8 *cart_ram;
    u32 cart_ram_size;
    u32 cache_bank[CACHE_SLOTS];
    u8 cache_victim[CACHE_SETS];                         /* bank + 1 per slot, 0 = empty */
    i32 rom_fd;
    u32 rom_pos;
    u8 seek_broken;
    u8 started;
    u8 faulted;
    u8 fault_code;
    u8 ram_dirty;
    u32 last_ms;

    u32 slice_hash[NSLICE], slice_hash_last[NSLICE];   /* per-slice hashes: only changed slices redraw */
    u32 rtc_sync_ms;                                     /* last wall-driven RTC update */
    u32 rtc_ckpt_ms;                                     /* last 30 s persist checkpoint */
    u32 rtc_anchor_total;                                /* cart RTC seconds at the anchor */
    u32 rtc_anchor_tick;                                 /* lv_tick at the anchor */

    u32 pace_acc;                                        /* frame-pacing accumulator (0.01 ms units) */
    u32 last_pace_ms;
    u8 render_on;                                     /* draw_line runs only for the displayed frame */

    u32 last_bank;                                       /* ROM fast path: last bank served */
    const u8 *last_ptr;



    u16 fault_addr;
    lv_timer_t *timer;
    lv_obj_t *img_obj[NSLICE];
    lv_obj_t *l_status;
    lv_obj_t *l_up, *l_down, *l_left, *l_right, *l_a, *l_b, *l_start, *l_select;
    lv_obj_t *b_left, *b_up, *b_down, *b_right, *b_b, *b_a, *b_select, *b_start, *b_menu;
    lv_obj_t *panel, *m_save, *m_load, *m_reboot, *m_autoS, *m_autoL, *m_close;
    lv_obj_t *l_autoS, *l_autoL;
    char t_status[TXT_MAX], t_autoS[TXT_MAX], t_autoL[TXT_MAX];
    u8 opt_autoS, opt_autoL;
    u8 held_bits;                                        /* shadow of the joypad bits WE set (watchdog) */
    u32 last_btn_ms;                                     /* sticky-button watchdog timestamp */
    Icon img[NSLICE];
};

/* ---- lazy ROM bank cache -------------------------------------------------- */

/* FS_TABLE[5] seek (docs/symbols.csv, "likely"): (fd, int64 offset, whence) -> int64 position.
 * If it ever answers something that is not the offset we asked for, stop trusting it and fall
 * back to reopen-and-skip for the rest of the session. */
typedef long long (*fs_seek_fn)(i32, long long, i32);
/* FS_TABLE[5] in the firmware image (fs_api_table_image) points at the thunk at 0x2c0c57b0,
 * which normalises the whence byte and branches to the seek implementation at 0x2c1430c4.
 * The pointer must carry the Thumb bit (like F() above): calling the even implementation
 * address directly enters ARM state and faults the watch - verified on hardware. */
#define FS_SEEK ((fs_seek_fn)(0x2c0c57b0u | 1))
#define lv_obj_invalidate(o) F(0x2c2782a8, void, (lv_obj_t *))(o)   /* not in ui.h; "likely" in docs/symbols.csv */

static int rom_seek_to(Walnut *w, u32 off) {
    if (w->rom_fd < 0) return 0;
    if (off == w->rom_pos) return 1;
    if (!w->seek_broken) {
        long long r = FS_SEEK(w->rom_fd, (long long)off, 0);
        if ((u32)r == off && (u32)((unsigned long long)r >> 32) == 0) { w->rom_pos = off; return 1; }
        w->seek_broken = 1;
    }
    f_close(w->rom_fd);
    w->rom_fd = f_open(ROM_PATH, "r");
    if (w->rom_fd < 0) { w->rom_pos = off; return 0; }
    u8 sink[64];
    u32 left = off;
    while (left) {
        u32 want = left < sizeof sink ? left : sizeof sink;
        i32 n = f_read(w->rom_fd, sink, want);
        if (n <= 0) { w->rom_pos = off - left; return 0; }
        left -= (u32)n;
    }
    w->rom_pos = off;
    return 1;
}

/* returns the cache slot holding bank (loading it on a miss), or -1 on IO failure */
static i32 rom_slot(Walnut *w, u32 bank) {
    u32 base = (bank & (CACHE_SETS - 1)) * 2;
    u32 slot;
    if (w->cache_bank[base] == bank + 1) return (i32)base;
    if (w->cache_bank[base + 1] == bank + 1) return (i32)(base + 1);
    if (w->cache_bank[base] == 0) slot = base;
    else if (w->cache_bank[base + 1] == 0) slot = base + 1;
    else { slot = base + w->cache_victim[bank & (CACHE_SETS - 1)]; w->cache_victim[bank & (CACHE_SETS - 1)] ^= 1; }
    if (!rom_seek_to(w, bank * ROM_BANK)) return -1;
    u8 *dst = w->cache[slot];
    u32 got = 0;
    while (got < ROM_BANK) {
        i32 n = f_read(w->rom_fd, dst + got, ROM_BANK - got);
        if (n <= 0) break;
        got += (u32)n; w->rom_pos += (u32)n;
    }
    while (got < ROM_BANK) dst[got++] = 0xff;            /* short file: pad like open bus */
    w->cache_bank[slot] = bank + 1;
    return (i32)slot;
}

/* last-bank pointercache: opcode fetch is per-byte, so the common case costs one compare */
static const u8 *rom_ptr(Walnut *w, u32 address) {
    u32 bank = address >> 14;
    if (w->last_bank == bank) return w->last_ptr;
    i32 slot = rom_slot(w, bank);
    if (slot < 0) return 0;
    w->last_bank = bank;
    w->last_ptr = w->cache[slot];
    return w->last_ptr;
}

static uint8_t walnut_rom_read(struct gb_s *gb, const uint_fast32_t address) {
    Walnut *w = (Walnut *)gb->direct.priv;
    const u8 *p = rom_ptr(w, address);
    return p ? p[address & (ROM_BANK - 1)] : 0xff;
}
static uint16_t walnut_rom_read16(struct gb_s *gb, const uint_fast32_t address) {
    /* fast path: both bytes in the same cached bank */
    Walnut *w = (Walnut *)gb->direct.priv;
    if ((address & (ROM_BANK - 1)) != ROM_BANK - 1) {
        const u8 *p = rom_ptr(w, address);
        if (p) { p += address & (ROM_BANK - 1); return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
    }
    return (uint16_t)walnut_rom_read(gb, address) | ((uint16_t)walnut_rom_read(gb, address + 1) << 8);
}
static uint32_t walnut_rom_read32(struct gb_s *gb, const uint_fast32_t address) {
    /* fast path: all four bytes in the same cached bank */
    Walnut *w = (Walnut *)gb->direct.priv;
    u32 off = address & (ROM_BANK - 1);
    if (off <= ROM_BANK - 4) {
        const u8 *base = rom_ptr(w, address);
        if (base) {
            const u8 *p = base + off;
            return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        }
    }
    return (uint32_t)walnut_rom_read16(gb, address) | ((uint32_t)walnut_rom_read16(gb, address + 2) << 16);
}

/* ---- cart RAM (the .sav file) ---------------------------------------------- */

static uint8_t walnut_cart_ram_read(struct gb_s *gb, const uint_fast32_t address) {
    Walnut *w = (Walnut *)gb->direct.priv;
    if (!w->cart_ram || address >= w->cart_ram_size) return 0xff;
    return w->cart_ram[address];
}
static void walnut_cart_ram_write(struct gb_s *gb, const uint_fast32_t address, const uint8_t val) {
    Walnut *w = (Walnut *)gb->direct.priv;
    if (!w->cart_ram || address >= w->cart_ram_size) return;
    w->cart_ram[address] = val;
    w->ram_dirty = 1;
}

static void walnut_error(struct gb_s *gb, const enum gb_error_e err, const uint16_t address) {
    Walnut *w = (Walnut *)gb->direct.priv;
    if (!w->faulted) { w->faulted = 1; w->fault_code = (u8)err; w->fault_addr = address; }
}

/* ---- rendering: one scanline at a time, 1.5x nearest ------------------------ */

static void walnut_draw_line(struct gb_s *gb, const uint8_t *pixels, const uint_fast8_t line_) {
    Walnut *w = (Walnut *)gb->direct.priv;
    u32 line = line_;
    if (line >= 144 || !w->render_on) return;   /* skipped frames are not drawn at all */
    /* NOTE: fixPalette must be read per pixel, never cached: the core fills it lazily as the
     * game writes the palette registers, so a first-line snapshot is all zeros (blank screen).
     * The cgbMode branch is hoisted out of the pixel loop instead. */
    const u16 *pal = gb->cgb.fixPalette;
    const int cgb = gb->cgb.cgbMode;
    u32 dy0 = line + ((line + 1) >> 1);                  /* ceil(line * 1.5) */
    u8 *row = w->fb + dy0 * VIEW_W * 2;
    u32 dx = 0;
    u32 lh = 0;
    u16 *row16 = (u16 *)row;                             /* fb is 4-byte aligned, VIEW_W*2 is even */
    for (u32 sx = 0; sx < 160; sx++) {
        u16 c = cgb ? pal[pixels[sx] & 0x3f] : DMG4[pixels[sx] & 3];
        lh = lh * 33u + c + ((u32)sx << 16);
        row16[dx++] = c;
        if ((sx & 1) == 0) row16[dx++] = c;
    }
    {
        u32 s0 = dy0 / SLICE_H;
        w->slice_hash[s0] = w->slice_hash[s0] * 33u + lh;
        if (dy0 + 1 < VIEW_H && dy0 + 1 < (line + 1) + ((line + 2) >> 1)) {
            memcpy(row + VIEW_W * 2, row, VIEW_W * 2);
            if ((dy0 + 1) / SLICE_H != s0) w->slice_hash[s0 + 1] = w->slice_hash[s0 + 1] * 33u + lh;
        }
    }
}


/* ---- save file -------------------------------------------------------------- */

static void walnut_load_save(Walnut *w) {
    if (!w->cart_ram || !w->cart_ram_size) return;
    memset(w->cart_ram, 0, w->cart_ram_size);
    i32 fd = f_open(SAV_PATH, "r");
    if (fd < 0) return;
    u32 off = 0;
    while (off < w->cart_ram_size) {
        i32 n = f_read(fd, w->cart_ram + off, w->cart_ram_size - off);
        if (n <= 0) break;
        off += (u32)n;
    }
    f_close(fd);
    w->ram_dirty = 0;
}

static void walnut_save(Walnut *w) {
    if (!w->cart_ram || !w->cart_ram_size || !w->ram_dirty) return;
    i32 fd = f_open(SAV_PATH, "w");
    if (fd < 0) return;
    u32 off = 0;
    while (off < w->cart_ram_size) {
        u32 want = w->cart_ram_size - off;
        if (want > SAVE_CHUNK) want = SAVE_CHUNK;         /* small writes: a single 2 kB write once restarted the watch */
        i32 n = f_write(fd, w->cart_ram + off, want);
        if (n <= 0) break;
        off += (u32)n;
    }
    f_close(fd);
    w->ram_dirty = 0;
}

/* ---- savestates (distinct from the battery save at SAV_PATH) --------------------
 * Walnut-CGB has no serialization API, and a raw gb_s dump embeds function pointers plus
 * direct.priv (a heap address from the saving session), so a plain memcpy restore would
 * crash in a later session. The state file therefore stores the gb_s image + cart RAM with
 * a header (magic, sizes, the ROM header bytes for validation); on load the image is copied
 * back and every callback/priv field is re-pointed at this session's functions via
 * state_fixups(). Same app build only: the gb_s size in the header must match exactly. */
#define STATE_PATH "/user/walnut.state"
#define OPT_PATH "/user/walnut.opt"

static int state_write_all(i32 fd, const void *p, u32 n) {
    const u8 *b = (const u8 *)p;
    while (n) {
        u32 want = n > 256 ? 256 : n;
        i32 wr = f_write(fd, b, want);
        if (wr <= 0) return 0;
        b += (u32)wr; n -= (u32)wr;
    }
    return 1;
}

static int state_read_exact(i32 fd, void *p, u32 n) {
    u8 *b = (u8 *)p;
    while (n) {
        i32 r = f_read(fd, b, n);
        if (r <= 0) return 0;
        b += (u32)r; n -= (u32)r;
    }
    return 1;
}

static void state_fixups(Walnut *w) {
    w->gb.direct.priv = w;
    w->gb.gb_rom_read = walnut_rom_read;
    w->gb.gb_rom_read_16bit = walnut_rom_read16;
    w->gb.gb_rom_read_32bit = walnut_rom_read32;
    w->gb.gb_cart_ram_read = walnut_cart_ram_read;
    w->gb.gb_cart_ram_write = walnut_cart_ram_write;
    w->gb.gb_error = walnut_error;
    w->gb.gb_serial_tx = 0;
    w->gb.gb_serial_rx = 0;
    w->gb.gb_bootrom_read = 0;
    w->gb.display.lcd_draw_line = walnut_draw_line;
}

static int walnut_state_save(Walnut *w) {
    i32 fd = f_open(STATE_PATH, "w");
    if (fd < 0) return 0;
    static const char magic[8] = { 'W', 'L', 'S', 'T', '1', 0, 0, 0 };
    u32 gbs = (u32)sizeof(struct gb_s);
    u32 cart = w->cart_ram_size;
    u8 hdr[80];
    for (u32 i = 0; i < sizeof hdr; i++) hdr[i] = walnut_rom_read(&w->gb, 0x100 + i);
    int ok = state_write_all(fd, magic, 8) && state_write_all(fd, &gbs, 4) &&
             state_write_all(fd, &cart, 4) && state_write_all(fd, hdr, sizeof hdr) &&
             state_write_all(fd, &w->gb, gbs) &&
             (!cart || state_write_all(fd, w->cart_ram, cart));
    f_close(fd);
    return ok;
}

static int walnut_rtc_sync(Walnut *w);   /* defined below */
/* The save stores a setup offset (wStart* in home/time.asm InitTime), so Crystal displays
 * RTC + wStart (FixTime). The seed cancels it: RTC = wall - wStart. It is rebased
 * against the offset recorded in the persist file (never applied twice). */
#define RTC_SEED_OFFSET_S (-360)
static u32 walnut_rtc_total_s(const u8 *b);
static void walnut_rtc_set_total(Walnut *w, u32 tot);

static int walnut_state_load(Walnut *w, int sync_rtc) {
    /* sync_rtc (menu loads): after restoring, sync the cart RTC to the watch wall clock
     * instead of rewinding to the saved time. Auto-load at startup passes 0 and keeps the
     * saved RTC (the session one is freshly zeroed, then synced at create before load). */
    i32 fd = f_open(STATE_PATH, "r");
    if (fd < 0) return 0;
    char magic[8]; u32 gbs = 0, cart = 0; u8 hdr[80];
    int ok = state_read_exact(fd, magic, 8) && state_read_exact(fd, &gbs, 4) &&
             state_read_exact(fd, &cart, 4) && state_read_exact(fd, hdr, sizeof hdr) &&
             gbs == (u32)sizeof(struct gb_s) && cart == w->cart_ram_size &&
             magic[0] == 'W' && magic[1] == 'L' && magic[2] == 'S' && magic[3] == 'T' && magic[4] == '1';
    if (ok) {
        for (u32 i = 0; i < sizeof hdr && ok; i++)
            if (hdr[i] != walnut_rom_read(&w->gb, 0x100 + i)) ok = 0;
    }
    if (ok) ok = state_read_exact(fd, &w->gb, gbs) && (!cart || state_read_exact(fd, w->cart_ram, cart));
    f_close(fd);
    if (!ok) return 0;
    state_fixups(w);
    if (sync_rtc) walnut_rtc_sync(w);
    return 1;
}

static void walnut_opt_save(Walnut *w) {
    u8 o[2];
    o[0] = w->opt_autoS; o[1] = w->opt_autoL;
    blob_save(OPT_PATH, o, 2);
}

static void walnut_opt_load(Walnut *w) {
    u8 o[2] = { 0, 0 };
    if (blob_load(OPT_PATH, o, 2)) { w->opt_autoS = o[0] != 0; w->opt_autoL = o[1] != 0; }
}

/* ---- wall-clock RTC -----------------------------------------------------------
 * The loader's RTC_GET (docs/symbols.csv line 482, "likely"): void rtc_get_time(int out[9]),
 * out[1]=sec [2]=min [3]=hour [4]=day [5]=month [6]=year [7]=wday. Syncs the cart RTC to the
 * watch clock at boot, on menu state-load, and every 30 s in the tick (the emulator runs
 * slower than real time at low fps, so without periodic resync the clock drifts behind).
 * Note: a deliberately different in-game clock set during Crystal's setup will be corrected
 * back to wall time at the next 30 s resync. */
static int walnut_rtc_sync(Walnut *w) {
    i32 t[9];
    for (int i = 0; i < 9; i++) t[i] = 0;
    F(0x2c0cb8f4, void, (i32 *))(t);

    if (t[1] < 0 || t[1] > 59 || t[2] < 0 || t[2] > 59 || t[3] < 0 || t[3] > 23 ||
        t[4] < 1 || t[4] > 31 || t[5] < 1 || t[5] > 12) return 0;
    {   /* day of year (loader year format unknown: normalise to a full year for leap) */
        static const u8 mdays[12] = { 0,31,28,31,30,31,30,31,31,30,31,30 };
              
        int year = t[6];
        if (year < 100) year += 2000; else if (year < 1000) year += 1900;
        int leap = (year % 400 == 0) || (year % 4 == 0 && year % 100 != 0);
        int yday = t[4] - 1;
        for (int m = 1; m < t[5]; m++) yday += mdays[m] + (m == 2 && leap);
        struct tm tmv;
        memset(&tmv, 0, sizeof tmv);
        tmv.tm_sec = t[1]; tmv.tm_min = t[2]; tmv.tm_hour = t[3]; tmv.tm_yday = yday;
        {   /* forward-only guard (menu-load sync): never move the cart clock backward */
            u32 wall_s = (u32)yday * 86400u + (u32)t[3] * 3600u + (u32)t[2] * 60u + (u32)t[1];
            const u8 *lb = w->gb.rtc_latched.bytes;
            u32 lat_s = (u32)(lb[3] | ((lb[4] & 1u) << 8)) * 86400u + (u32)(lb[2] & 31u) * 3600u +
                        (u32)(lb[1] & 63u) * 60u + (u32)(lb[0] & 63u);
            long long adj_s = (long long)wall_s + RTC_SEED_OFFSET_S;   /* RTC = wall + seed (see FixTime) */
            if (adj_s <= (long long)lat_s) { w->rtc_sync_ms = lv_tick_get(); return 1; }
        }
        gb_set_rtc(&w->gb, &tmv);
        {   long long cur = (long long)walnut_rtc_total_s(w->gb.rtc_real.bytes) + RTC_SEED_OFFSET_S;
            if (cur < 0) cur = (long long)walnut_rtc_total_s(w->gb.rtc_real.bytes) % 86400LL + 86400LL + RTC_SEED_OFFSET_S;
            walnut_rtc_set_total(w, (u32)cur);
            w->rtc_anchor_total = walnut_rtc_total_s(w->gb.rtc_real.bytes);
            w->rtc_anchor_tick = lv_tick_get();
        }
        w->gb.rtc_real.reg.high &= (uint8_t)~0x40;   /* clear halt bit */
        /* also update the latched copy the game actually reads: it only refreshes on the
         * game's latch sequence, which may be rare (Pokegear/save moments) */
        memcpy(w->gb.rtc_latched.bytes, w->gb.rtc_real.bytes, sizeof w->gb.rtc_real.bytes);
        w->gb.rtc_latched.reg.high &= (uint8_t)~0x40;
        w->gb.counter.rtc_count = 0;
    }
    w->rtc_sync_ms = lv_tick_get();
    return 1;
}

/* ---- persistent RTC (battery-backed behaviour) ---------------------------------
 * The cart RTC is saved with a wall timestamp on destroy (and periodically), then
 * restored at boot advanced by the real elapsed time - like the hardware RTC chip,
 * which keeps ticking while the console is off. No periodic snapping: the game's
 * displayed clock is RTC + wStart* (home/time.asm FixTime: the offset stored when the
 * clock was set at new game), so preserving RTC phase preserves that offset exactly,
 * with no jumps and no gain. */
#define RTC_PATH "/user/walnut.rtc"

static u32 walnut_rtc_total_s(const u8 *b) {
    return (u32)(b[3] | ((b[4] & 1u) << 8)) * 86400u + (u32)(b[2] & 31u) * 3600u +
           (u32)(b[1] & 63u) * 60u + (u32)(b[0] & 63u);
}

static void walnut_rtc_set_total(Walnut *w, u32 tot) {
    u32 days = tot / 86400u, rem = tot % 86400u;
    w->gb.rtc_real.bytes[0] = (u8)(rem % 60u);
    w->gb.rtc_real.bytes[1] = (u8)((rem / 60u) % 60u);
    w->gb.rtc_real.bytes[2] = (u8)(rem / 3600u);
    w->gb.rtc_real.bytes[3] = (u8)(days & 0xFFu);
    w->gb.rtc_real.reg.high = (u8)((days >> 8) & 1u);   /* day bit 8; halt/carry clear */
    memcpy(w->gb.rtc_latched.bytes, w->gb.rtc_real.bytes, sizeof w->gb.rtc_real.bytes);
}

/* wall time as (days, secs-of-day); days = year*366 + yday (monotonic to within the
 * leap-cycle approximation, which cancels in elapsed differences over short spans) */
static int walnut_wall_now(Walnut *w, u32 *days, u32 *secs) {
    i32 t[9];
    for (int i = 0; i < 9; i++) t[i] = 0;
    F(0x2c0cb8f4, void, (i32 *))(t);

    if (t[1] < 0 || t[1] > 59 || t[2] < 0 || t[2] > 59 || t[3] < 0 || t[3] > 23 ||
        t[4] < 1 || t[4] > 31 || t[5] < 1 || t[5] > 12) return 0;
    static const u8 mdays[12] = { 0,31,28,31,30,31,30,31,31,30,31,30 };
    int year = t[6];
    if (year < 100) year += 2000; else if (year < 1000) year += 1900;
    int leap = (year % 400 == 0) || (year % 4 == 0 && year % 100 != 0);
    int yday = t[4] - 1;
    for (int m = 1; m < t[5]; m++) yday += mdays[m] + (m == 2 && leap);
    *days = (u32)year * 366u + (u32)yday;
    *secs = (u32)t[3] * 3600u + (u32)t[2] * 60u + (u32)t[1];
    return 1;
}

static void walnut_rtc_persist_save(Walnut *w) {
    u32 days, secs;
    if (!walnut_wall_now(w, &days, &secs)) return;
    i32 fd = f_open(RTC_PATH, "w");
    if (fd < 0) return;
    u8 hdr[21];
    hdr[0] = 'W'; hdr[1] = 'R'; hdr[2] = 'T'; hdr[3] = '3';   /* v3: [17..20] = offset applied (RTC - wall) */
    memcpy(hdr + 4, &days, 4); memcpy(hdr + 8, &secs, 4);
    memcpy(hdr + 12, w->gb.rtc_real.bytes, 5);
    {   /* record the offset actually applied, so a changed seed rebases exactly once.
         * Time-of-day only: the absolute day count is year*366+yday (~740k days), so a
         * 32-bit (rtc - wall) overflows and used to reset the clock to 00:00:00 on boot.
         * The saved day count carries the days; this only rebases the time of day. */
        i32 off = (i32)(walnut_rtc_total_s(w->gb.rtc_real.bytes) % 86400u) - (i32)secs;
        memcpy(hdr + 17, &off, 4);
    }
    state_write_all(fd, hdr, sizeof hdr);
    f_close(fd);
}

static void walnut_rtc_restore(Walnut *w) {
    u8 hdr[21];
    i32 fd = f_open(RTC_PATH, "r");
    if (fd >= 0) {
        int ok = state_read_exact(fd, hdr, sizeof hdr) && hdr[0] == 'W' && hdr[1] == 'R' && hdr[2] == 'T' && (hdr[3] == '1' || hdr[3] == '2' || hdr[3] == '3');
        f_close(fd);
        if (ok) {
            u32 then_days, then_secs, now_days, now_secs;
            memcpy(&then_days, hdr + 4, 4); memcpy(&then_secs, hdr + 8, 4);
            if (walnut_wall_now(w, &now_days, &now_secs)) {
                long long elapsed = (long long)(now_days - then_days) * 86400 + (long long)now_secs - (long long)then_secs;
                if (elapsed >= 0 && elapsed <= 30LL * 86400) {
                    i32 stored_off = 0;                     /* v1 wrote no offset; v2 always had -300 */
                    if (hdr[3] == '2') stored_off = -300;
                    else if (hdr[3] == '3') memcpy(&stored_off, hdr + 17, 4);
                    /* v3 files written before the overflow fix hold a garbage offset: ignore
                     * them and seed from the wall clock below (heals on first boot). */
                    if (stored_off > 86400 || stored_off < -86400) goto bad_file;
                    long long tt = (long long)walnut_rtc_total_s(hdr + 12) + elapsed
                                 + (RTC_SEED_OFFSET_S - stored_off);
                    if (tt < 0) tt = 0;
                    if (tt > (long long)0x1FFFF * 86400LL) tt = (long long)0x1FFFF * 86400LL;
                    u32 tot = (u32)tt;
                    walnut_rtc_set_total(w, tot);
                    w->rtc_anchor_total = tot;
                    w->rtc_anchor_tick = lv_tick_get();
                    w->rtc_sync_ms = w->rtc_anchor_tick;
                    return;
                }
            }
        }
    }
bad_file:
    if (!walnut_rtc_sync(w)) {   /* first boot / unreadable persist file: seed from wall */
        struct tm noon;
        memset(&noon, 0, sizeof noon);
        noon.tm_hour = 12; noon.tm_mday = 1; noon.tm_year = 126;
        gb_set_rtc(&w->gb, &noon);
    }
}

static void walnut_status(Walnut *w, const char *s) {
    mcopy(w->t_status, s, sizeof w->t_status);
    if (w->l_status) lv_label_set_text(w->l_status, w->t_status);
}

/* ---- buttons ------------------------------------------------------------------ */

/* a pill of arbitrary height (mk_pill is fixed at 52 px); label centred for the height */
static lv_obj_t *walnut_pill(lv_obj_t *parent, i32 x, i32 y, i32 wid, i32 hei, u32 col, const void *font, const char *text, lv_obj_t **lab, void (*cb)(lv_event_t *), void *ud) {
    lv_obj_t *b = mk_box(parent, x, y, wid, hei, 18, col);
    /* centre the label vertically: FT_BTN is 28 px, FT_SMALL is 18 px tall */
    lv_obj_t *l = mk_text(b, 0, (hei - (font == FT_SMALL ? 18 : 28)) / 2, wid, font, C_WHITE, ALIGN_CENTER, text);
    if (lab) *lab = l;
    lv_obj_add_event_cb(b, cb, 0, ud);
    return b;
}

static void walnut_btn_colors(u8 bit, u32 *normal, u32 *press) {
    if (bit == JOYPAD_A || bit == JOYPAD_B) { *normal = C_GBC_AB; *press = C_GBC_AB_P; }
    else if (bit == JOYPAD_SELECT || bit == JOYPAD_START) { *normal = C_GBC_SYS; *press = C_GBC_SYS_P; }
    else { *normal = C_GBC_DPAD; *press = C_GBC_DPAD_P; }
}

static void walnut_button(lv_event_t *e) {
    Walnut *w = (Walnut *)lv_event_get_user_data(e);
    lv_obj_t *t = lv_event_get_target(e);
    u32 code = lv_event_get_code(e);
    u8 bit = 0;
    lv_obj_t *p = 0;   /* the pill, whether the event targeted the pill or its label child */
    if (t == w->b_left || t == w->l_left) { bit = JOYPAD_LEFT; p = w->b_left; }
    else if (t == w->b_up || t == w->l_up) { bit = JOYPAD_UP; p = w->b_up; }
    else if (t == w->b_down || t == w->l_down) { bit = JOYPAD_DOWN; p = w->b_down; }
    else if (t == w->b_right || t == w->l_right) { bit = JOYPAD_RIGHT; p = w->b_right; }
    else if (t == w->b_b || t == w->l_b) { bit = JOYPAD_B; p = w->b_b; }
    else if (t == w->b_a || t == w->l_a) { bit = JOYPAD_A; p = w->b_a; }
    else if (t == w->b_select || t == w->l_select) { bit = JOYPAD_SELECT; p = w->b_select; }
    else if (t == w->b_start || t == w->l_start) { bit = JOYPAD_START; p = w->b_start; }
    if (!p) return;
    u32 c_norm, c_press;
    walnut_btn_colors(bit, &c_norm, &c_press);
    /* Momentary buttons. Directions were observed latching after release, and a second
     * direction did not cancel the first, so: (a) accept release events targeted at the
     * label child as well as the pill; (b) a fresh PRESSED clears every other button first
     * (single touch point means only one button can physically be held); (c) set bits only
     * on EV_PRESSED - code 2 is treated as a possible PRESSING refresh for the watchdog,
     * never as a press, since its meaning in this fork is unproven. */
    /* direct.joypad is ACTIVE-LOW (the core ORs it straight into IO_JOYP, whose bits are
     * 0 = pressed; reset value 0xFF = nothing pressed). So press CLEARS the bit and release
     * SETS it. (The inverted logic used until now activated buttons on release and latched
     * them - the "sticky D-pad".) held_bits is our own shadow of what we pressed. */
    if (code == EV_PRESSED) {
        set_bg_color(p, c_press);
        w->last_btn_ms = lv_tick_get();
        if (bit && w->started) {
            w->gb.direct.joypad |= w->held_bits;   /* release anything we held (single touch) */
            w->held_bits = 0;
            w->gb.direct.joypad &= (uint8_t)~bit; w->held_bits |= bit;
        }
    } else if (code == 2) {
        w->last_btn_ms = lv_tick_get();   /* possible PRESSING: refresh watchdog only */
    } else if (code == 3 || code == 4 || code == EV_CLICKED) {
        set_bg_color(p, c_norm);
        if (bit && w->started) {
            w->gb.direct.joypad |= bit; w->held_bits &= (uint8_t)~bit;
        }
    }
}

/* Reboot the emulated machine (like a power cycle): persist the battery save first, then
 * re-initialise the core and reload cart RAM from the file. Savestate file is untouched. */
static void walnut_reboot(Walnut *w) {
    if (!w->started) return;
    walnut_save(w);
    if (gb_init(&w->gb, walnut_rom_read, walnut_rom_read16, walnut_rom_read32,
                walnut_cart_ram_read, walnut_cart_ram_write, walnut_error, w) != GB_INIT_NO_ERROR) {
        w->faulted = 1;
        return;
    }
    gb_init_lcd(&w->gb, walnut_draw_line);
    walnut_rtc_restore(w);
    walnut_load_save(w);
    w->held_bits = 0;
    w->faulted = 0;
}

/* ---- emulator menu ----------------------------------------------------------- */

static void walnut_menu_button(lv_event_t *e) {
    Walnut *w = (Walnut *)lv_event_get_user_data(e);
    lv_obj_t *t = lv_event_get_target(e);
    if (lv_event_get_code(e) != EV_CLICKED) return;
    if (t == w->b_menu) {
        lv_obj_set_pos(w->panel, 8, 54);
    } else if (t == w->m_close) {
        lv_obj_set_pos(w->panel, 8, 500);              /* off-screen = hidden (unreachable) */
    } else if (t == w->m_save) {
        walnut_status(w, (w->started && walnut_state_save(w)) ? "State saved" : "Save failed");
    } else if (t == w->m_load) {
        walnut_status(w, (w->started && walnut_state_load(w, 1)) ? "State loaded" : "Load failed");
    } else if (t == w->m_reboot) {
        walnut_reboot(w);
        walnut_status(w, w->faulted ? "Reboot failed" : "Rebooted");
        lv_obj_set_pos(w->panel, 8, 500);
    } else if (t == w->m_autoS) {
        w->opt_autoS = !w->opt_autoS;
        walnut_opt_save(w);
        set_txt(w->l_autoS, w->t_autoS, w->opt_autoS ? "Auto-save: ON" : "Auto-save: OFF");
    } else if (t == w->m_autoL) {
        w->opt_autoL = !w->opt_autoL;
        walnut_opt_save(w);
        set_txt(w->l_autoL, w->t_autoL, w->opt_autoL ? "Auto-load: ON" : "Auto-load: OFF");
    }
}

/* ---- frame timer ---------------------------------------------------------------- */

static void walnut_tick(lv_timer_t *t) {
    Walnut *w = (Walnut *)timer_user_data(t);
    if (!w->started || w->faulted) return;
    if ((u32)(lv_tick_get() - w->rtc_ckpt_ms) >= 30000) {   /* checkpoint RTC+wall (and dirty save RAM) for the next boot */
        walnut_rtc_persist_save(w);
        walnut_save(w);
        w->rtc_ckpt_ms = lv_tick_get();
    }
    {   /* RTC is host-driven: the core must not advance it by emulated cycles (frame
         * skipping would run the clock fast), so its sub-second counter is reset and
         * rtc_real is written from the wall anchor. The latched copy stays the game's own. */
        w->gb.counter.rtc_count = 0;
        u32 now2 = lv_tick_get();
        if ((u32)(now2 - w->rtc_sync_ms) >= 500) {
            if (w->gb.rtc_real.reg.high & 0x40) {   /* halted by the game: re-anchor, never catch up */
                w->rtc_anchor_total = walnut_rtc_total_s(w->gb.rtc_real.bytes);
                w->rtc_anchor_tick = now2;
            } else {
                u32 tot = w->rtc_anchor_total + (now2 - w->rtc_anchor_tick) / 1000u;
                if (tot != walnut_rtc_total_s(w->gb.rtc_real.bytes)) {
                    u8 carry = w->gb.rtc_real.reg.high & 0x80;   /* keep the day-carry bit */
                    u32 days = tot / 86400u, rem = tot % 86400u;
                    w->gb.rtc_real.bytes[0] = (u8)(rem % 60u);
                    w->gb.rtc_real.bytes[1] = (u8)((rem / 60u) % 60u);
                    w->gb.rtc_real.bytes[2] = (u8)(rem / 3600u);
                    w->gb.rtc_real.bytes[3] = (u8)(days & 0xFFu);
                    w->gb.rtc_real.reg.high = (u8)(((days >> 8) & 1u) | carry);
                }
            }
            w->rtc_sync_ms = now2;
        }
    }
    {   /* sticky-button watchdog: only ever clears bits WE set (held_bits shadow). The core
       * resets direct.joypad to 0xFF, which must never be clobbered - zeroing it reads as
       * every button held. A genuine hold refreshes last_btn_ms via PRESSING events. */
        u32 now0 = lv_tick_get();
        if (w->held_bits && (i32)(now0 - w->last_btn_ms) > 1000) {
            w->gb.direct.joypad |= w->held_bits;   /* active-low: setting a bit releases it */
            w->held_bits = 0;
            set_bg_color(w->b_left, C_GBC_DPAD); set_bg_color(w->b_up, C_GBC_DPAD);
            set_bg_color(w->b_down, C_GBC_DPAD); set_bg_color(w->b_right, C_GBC_DPAD);
            set_bg_color(w->b_b, C_GBC_AB); set_bg_color(w->b_a, C_GBC_AB);
            set_bg_color(w->b_select, C_GBC_SYS); set_bg_color(w->b_start, C_GBC_SYS);
        }
    }
    {   /* Frame pacing: wall-clock accumulator at the GB's 59.7275 Hz. Elapsed real
       * time buys core frames (1674 units of 0.01 ms each); run as many as are due, at
       * most 3 per tick, and clamp leftover debt so heavy scenes cannot spiral. The
       * displayed frame is the last one run; slice hashes are reset before each extra
       * frame so invalidation reflects only it. The carried accumulator phase distributes
       * skipped frames evenly instead of in bursts. The fps readout counts core frames.
       * (Replaces the former 30 fps cap + ad-hoc skipping heuristics.) */
        u32 now1 = lv_tick_get();
        w->pace_acc += (now1 - w->last_pace_ms) * 100u;
        w->last_pace_ms = now1;
        const u32 cost = 1674u;
        u32 due = w->pace_acc / cost;
        if (due > 3) due = 3;

        for (u32 n = 0; n < due && !w->faulted; n++) {
            if (n > 0) for (u32 s = 0; s < NSLICE; s++) w->slice_hash[s] = 0;
            w->render_on = (n == due - 1);
            /* frames that are not displayed skip the core's whole BG/window/sprite pipeline,
             * not just the 1.5x blit. The core flips frame_skip_count at VBlank, so set both
             * every frame; window_clear resets at LY 0, so a skipped frame desyncs nothing. */
            w->gb.direct.frame_skip = 1;
            w->gb.display.frame_skip_count = w->render_on;
            gb_run_frame(&w->gb);

            w->pace_acc -= cost;
        }

        if (w->pace_acc > cost * 3u) w->pace_acc = cost * 3u;   /* drop excess debt */
    }
    for (u32 s = 0; s < NSLICE; s++) {
        if (w->img_obj[s] && w->slice_hash[s] != w->slice_hash_last[s]) lv_obj_invalidate(w->img_obj[s]);
        w->slice_hash_last[s] = w->slice_hash[s];
        w->slice_hash[s] = 0;
    }
    if (w->faulted) {
        char b[TXT_MAX], *p = put(b, "Emulator error ");
        p = putn(p, w->fault_code, 1); p = put(p, " @"); p = putn(p, w->fault_addr, 4);
        walnut_status(w, b);
    }
}

/* ---- create / back / destroy ------------------------------------------------------ */

static void *walnut_create(lv_obj_t *root) {
    Walnut *w = (Walnut *)app_malloc(sizeof(Walnut));
    if (!w) return 0;
    memset(w, 0, sizeof(Walnut));

    for (u32 s = 0; s < NSLICE; s++) w->slice_hash_last[s] = 0x9e3779b9u;   /* sentinel: first frame always draws */
    w->last_bank = 0xFFFFFFFFu;
    walnut_opt_load(w);
    w->rom_fd = -1;
    memset(w->fb, 0, FB_BYTES);   /* black until the first frame */

    set_bg_color(root, C_GBC_BODY);   /* Atomic Purple shell */
    w->l_status = mk_text(root, 8, 2, 240, FT_SMALL, C_GBC_TEXT, ALIGN_CENTER, "Starting");
    mk_box(root, 2, 16, 252, 224, 12, C_GBC_BEZEL);   /* screen bezel, behind the slices created next */
    /* twelve horizontal slice widgets over one contiguous cf4 framebuffer, so the tick can
     * invalidate only the slices that changed (firmware alpha-blend redraw is ~half the
     * frame time; unchanged slices cost nothing) */
    for (u32 s = 0; s < NSLICE; s++) {
        w->img[s].hdr = 4u | ((u32)VIEW_W << 10) | ((u32)SLICE_H << 21);  /* cf4 TRUE_COLOR, 240x18 slice */
        w->img[s].data_size = VIEW_W * SLICE_H * 2;
        w->img[s].data = w->fb + s * VIEW_W * SLICE_H * 2;
        w->img[s].pad = 0;
        w->img_obj[s] = lv_img_create(root);
        lv_img_set_src(w->img_obj[s], &w->img[s]);
        lv_obj_set_pos(w->img_obj[s], (SCREEN_W - VIEW_W) / 2, 22 + (i32)s * SLICE_H);
    }

    /* Controls: plus-shaped D-pad left, A/B/Start/Select right (handler unchanged).
     * No Exit pill: the side key leaves the window and EV_DELETE runs walnut_destroy. */
    w->b_up = walnut_pill(root, 32, 242, 64, 46, C_GBC_DPAD, FT_BTN, "^", &w->l_up, walnut_button, w);
    w->b_left = walnut_pill(root, 2, 294, 56, 46, C_GBC_DPAD, FT_BTN, "<", &w->l_left, walnut_button, w);
    w->b_right = walnut_pill(root, 70, 294, 56, 46, C_GBC_DPAD, FT_BTN, ">", &w->l_right, walnut_button, w);
    w->b_down = walnut_pill(root, 32, 346, 64, 46, C_GBC_DPAD, FT_BTN, "v", &w->l_down, walnut_button, w);
    /* right side: A/B are the large pills; Start/Select are small full-width pills below */
    w->b_a = walnut_pill(root, 130, 242, 60, 64, C_GBC_AB, FT_BTN, "A", &w->l_a, walnut_button, w);
    w->b_b = walnut_pill(root, 194, 242, 60, 64, C_GBC_AB, FT_BTN, "B", &w->l_b, walnut_button, w);
    /* Start/Select: same small size, side by side under a gap below A/B */
    w->b_select = walnut_pill(root, 130, 354, 60, 36, C_GBC_SYS, FT_SMALL, "Sel", &w->l_select, walnut_button, w);
    w->b_start = walnut_pill(root, 194, 354, 60, 36, C_GBC_SYS, FT_SMALL, "Start", &w->l_start, walnut_button, w);
    /* Menu: tap the status bar to open (invisible hit box over the status text) */
    w->b_menu = mk_box(root, 8, 2, 240, 20, 0, C_GBC_BODY);
    set_bg_opa(w->b_menu, 0);
    lv_obj_add_event_cb(w->b_menu, walnut_menu_button, 0, w);

    /* emulator menu panel: created last so it stacks on top; parked off-screen until opened */
    w->panel = mk_box(root, 8, 500, 240, 332, 18, C_GBC_BEZEL);
    w->m_save = walnut_pill(w->panel, 8, 8, 224, 46, C_GBC_MENU, FT_BTN, "Save state", 0, walnut_menu_button, w);
    w->m_load = walnut_pill(w->panel, 8, 60, 224, 46, C_GBC_MENU, FT_BTN, "Load state", 0, walnut_menu_button, w);
    w->m_reboot = walnut_pill(w->panel, 8, 112, 224, 46, C_GBC_MENU, FT_BTN, "Reboot emulator", 0, walnut_menu_button, w);
    w->m_autoS = walnut_pill(w->panel, 8, 164, 224, 46, C_GBC_MENU, FT_BTN,
                             w->opt_autoS ? "Auto-save: ON" : "Auto-save: OFF", &w->l_autoS, walnut_menu_button, w);
    w->m_autoL = walnut_pill(w->panel, 8, 216, 224, 46, C_GBC_MENU, FT_BTN,
                             w->opt_autoL ? "Auto-load: ON" : "Auto-load: OFF", &w->l_autoL, walnut_menu_button, w);
    w->m_close = walnut_pill(w->panel, 8, 268, 224, 46, C_GBC_MENU, FT_BTN, "Close", 0, walnut_menu_button, w);
    set_txt(w->l_autoS, w->t_autoS, w->opt_autoS ? "Auto-save: ON" : "Auto-save: OFF");
    set_txt(w->l_autoL, w->t_autoL, w->opt_autoL ? "Auto-load: ON" : "Auto-load: OFF");
    walnut_status(w, "Loading ROM");

    w->rom_fd = f_open(ROM_PATH, "r");
    if (w->rom_fd < 0) {
        walnut_status(w, "No ROM: put walnut.gb in /user");
        w->timer = lv_timer_create(walnut_tick, 250, w);
        return w;
    }
    enum gb_init_error_e err = gb_init(&w->gb, walnut_rom_read, walnut_rom_read16, walnut_rom_read32,
                                       walnut_cart_ram_read, walnut_cart_ram_write, walnut_error, w);
    if (err != GB_INIT_NO_ERROR) {
        walnut_status(w, "ROM init failed");
        w->timer = lv_timer_create(walnut_tick, 250, w);
        return w;
    }
    gb_init_lcd(&w->gb, walnut_draw_line);
    walnut_rtc_restore(w);   /* persisted RTC advanced by real elapsed time (or wall seed) */
    w->rtc_sync_ms = lv_tick_get();
    w->rtc_ckpt_ms = w->rtc_sync_ms;
    if (w->gb.mbc == 2) w->cart_ram_size = 512;             /* MBC2: 512 x 4-bit RAM */
    else if (w->gb.cart_ram) w->cart_ram_size = (u32)w->gb.num_ram_banks * 0x2000u;
    if (w->cart_ram_size) {
        w->cart_ram = (u8 *)app_malloc(w->cart_ram_size);
        if (w->cart_ram) walnut_load_save(w);
        else w->cart_ram_size = 0;
    }
    w->started = 1;
    w->last_btn_ms = lv_tick_get();
    if (w->opt_autoL && walnut_state_load(w, 0)) walnut_status(w, "State loaded");
    walnut_status(w, "Running");
    w->timer = lv_timer_create(walnut_tick, 8, w);   /* 8 ms tick (2 ms measured slower: LVGL handler overhead at 500 wakeups/s) */
    return w;
}

/* The back/right-swipe gesture is always consumed (1 = handled, the hub stays), so an
 * accidental sideways swipe never exits the emulator. Leaving the app is the watch's side
 * key: the hub's key policy sends it to the watch face, the window is deleted, and
 * EV_DELETE calls walnut_destroy, which saves. No in-app exit control is needed. */
static int walnut_back(void *st) {
    (void)st;
    return 1;
}

static void walnut_destroy(void *st) {
    Walnut *w = (Walnut *)st;
    if (w->timer) lv_timer_del(w->timer);
    if (w->started) {
        walnut_rtc_persist_save(w);
        if (w->opt_autoS) walnut_state_save(w);
        walnut_save(w);
    }
    if (w->rom_fd >= 0) f_close(w->rom_fd);
    if (w->cart_ram) app_free(w->cart_ram);
    app_free(w);
}

APP_EXPORT(walnut, "Walnut-CGB", 0, walnut_create, walnut_back, walnut_destroy);

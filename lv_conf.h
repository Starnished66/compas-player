#ifndef LV_CONF_H
#define LV_CONF_H

#include <stdint.h>

/* Set to 1 to enable configuration content */
#define LV_CONF_SKIP 0

/* Color depth: 16-bit (RGB565) is standard for many MIPS LCD screens */
#define LV_COLOR_DEPTH 16

/* Skip style searches for properties absent from an object's styles. */
#define LV_OBJ_STYLE_CACHE 1

/* Shape Arabic/Persian letters and detect each label's reading direction.
 * AUTO keeps Latin text left-to-right without mirroring container layouts. */
#define LV_USE_BIDI 1
#define LV_BIDI_BASE_DIR_DEF LV_BASE_DIR_AUTO
#define LV_USE_ARABIC_PERSIAN_CHARS 1

/* LVGL's own built-in default is 33ms (~30fps) -- a software-imposed cap
 * unrelated to any real panel/hardware limit (the fbdev double-buffer pan
 * mechanism this device uses has no inherent 30fps ceiling). Real-hardware
 * testing showed navigation animations reading choppy at the default, and
 * community testing on this same device reported successfully driving it
 * up to 40-60fps, so raise the ceiling here -- actual throughput is still
 * bounded by how fast the software renderer can push pixels on this CPU
 * (no GPU), this just stops LVGL from artificially waiting past that. */
#define LV_DEF_REFR_PERIOD 16

/* lv_obj_scroll.c's own overscroll-snap-back animation duration, clamped
 * between these two (distance-scaled via lv_anim_speed_clamped) -- LVGL's
 * built-in defaults are 200-400ms. Real-hardware feedback on the list
 * submenus (Settings rows, etc.) was that the snap-back after an overscroll
 * bounce read as sluggish/laggy at those defaults; halving both keeps the
 * same distance-based scaling and an animated (not instant) snap, just
 * snappier. Paired with lv_indev_scroll.c's own ELASTIC_SLOWNESS_FACTOR
 * (hand-tuned directly in that vendored file -- LVGL exposes no config
 * override for it) for the "way overshot" half of the same bug report. */
uint32_t gui_anim_ms(uint32_t base_ms); /* src/ui/appearance/gui_theme.c */
#define SCROLL_ANIM_TIME_MIN gui_anim_ms(100) /* Settings > Display > Animation Speed */
#define SCROLL_ANIM_TIME_MAX gui_anim_ms(200)

/* Stock switches, sliders, rollers, and dropdowns still wear LVGL's default
 * theme, which grows a pressed control and fades its state colors over
 * 80 ms. On this software renderer that reads as a late response to the
 * touch, so pressed and checked states apply on the same frame. */
#define LV_THEME_DEFAULT_GROW 0
#define LV_THEME_DEFAULT_TRANSITION_TIME 0

/* The accent picker's hue bar is one seven-stop gradient (red, yellow,
 * green, cyan, blue, magenta, red). LVGL's default allows two stops. */
#define LV_GRADIENT_MAX_STOPS 8

/* Memory management: Use standard C library functions */
#define LV_USE_STDLIB_MALLOC  LV_STDLIB_CLIB
#define LV_USE_STDLIB_STRING  LV_STDLIB_CLIB
#define LV_USE_STDLIB_SPRINTF LV_STDLIB_CLIB

/* A failed LVGL assert aborts (SIGABRT, logged by the crash handler in src/app/main.c)
 * instead of freezing the UI in LVGL's default while(1). */
#define LV_ASSERT_HANDLER_INCLUDE <stdlib.h>
#define LV_ASSERT_HANDLER abort();

/* UI bitmap fonts are loaded from assets at startup by src/ui/text/fonts/ui_fonts.c.
 * Keep the LVGL-generated bitmap tables out of the executable while
 * preserving their public symbol names through mutable descriptors declared
 * below. */
#define LV_FONT_MONTSERRAT_12 0
#define LV_FONT_MONTSERRAT_14 0
#define LV_FONT_MONTSERRAT_16 0
#define LV_FONT_MONTSERRAT_18 0
#define LV_FONT_MONTSERRAT_20 0
#define LV_FONT_MONTSERRAT_22 0
#define LV_FONT_MONTSERRAT_24 0
#define LV_FONT_MONTSERRAT_26 0
#define LV_FONT_MONTSERRAT_28 0
#define LV_FONT_MONTSERRAT_30 0
#define LV_FONT_MONTSERRAT_32 0
#define LV_FONT_MONTSERRAT_34 0
#define LV_FONT_MONTSERRAT_40 0
#define LV_FONT_UNSCII_16 0

/* LV_FONT_DECLARE uses const, while these runtime-loaded descriptor slots
 * must be writable. */
#define LV_FONT_CUSTOM_DECLARE \
    extern lv_font_t lv_font_montserrat_12; \
    extern lv_font_t lv_font_montserrat_14; \
    extern lv_font_t lv_font_montserrat_16; \
    extern lv_font_t lv_font_montserrat_18; \
    extern lv_font_t lv_font_montserrat_20; \
    extern lv_font_t lv_font_montserrat_22; \
    extern lv_font_t lv_font_montserrat_24; \
    extern lv_font_t lv_font_montserrat_26; \
    extern lv_font_t lv_font_montserrat_28; \
    extern lv_font_t lv_font_montserrat_30; \
    extern lv_font_t lv_font_montserrat_32; \
    extern lv_font_t lv_font_montserrat_34; \
    extern lv_font_t lv_font_montserrat_40; \
    extern lv_font_t lv_font_unscii_16;

/* Every label in this codebase that never sets an
 * explicit text_font style (roughly half of them: dialogs, toasts, misc
 * settings/about text, ...) silently inherited that undersized 14px font
 * (real-device feedback: "system wide font is too small"). Point it at 16,
 * the smallest size this app deliberately chooses elsewhere, so unstyled
 * text is at least as big as our own smallest intentional choice rather
 * than smaller than all of them.
 *
 * All UI Montserrat sizes are generated (see
 * lvgl/scripts/built_in_font/built_in_font_gen.py and the vendored
 * Montserrat-Medium.ttf/FontAwesome woff it uses) with the Latin-1
 * Supplement range (0xA0-0xFF) added on top of LVGL's stock 0x20-0x7F
 * ASCII-only subset -- the stock bitmap fonts simply have no glyph data
 * for accented Latin characters at all (confirmed by reading each font's
 * own generation-command comment at the top of its .c file), which is why
 * Spanish/French/German/etc. text with accents was rendering blank glyphs
 * everywhere, not just in this default. */
#define LV_FONT_DEFAULT &lv_font_montserrat_16

/* Real Japanese/CJK text rendering was attempted here via a cross-compiled
 * FreeType rendering /usr/resource/fonts/default.otf as a fallback behind
 * Montserrat (LVGL's own bundled lv_font_simsun_16_cjk is only an
 * ~1000-glyph demo subset, not real coverage). Reverted: two live-device
 * boot attempts with it wired in both hung at the boot logo, most likely
 * because gui_init()'s auto-resume path can call into the CJK-fallback
 * lookup synchronously before the first frame renders, and there's no way
 * to get crash/hang diagnostics off this device to root-cause it further
 * right now. Left disabled -- see src/fallback_font.c for the retry: same
 * underlying font, but via LVGL's own lighter tiny_ttf renderer (below)
 * instead of FreeType, and genuinely deferred until after the first frame
 * renders this time (see fallback_font_load_deferred()'s own comment),
 * rather than reachable from any synchronous boot-path call. */
#define LV_USE_FREETYPE 0

/* See src/fallback_font.c -- default.otf (the stock firmware's own pan-
 * script font, confirmed to cover Cyrillic and Japanese kana/kanji) uses
 * CFF outlines, which this lighter TTF-only renderer can't read directly;
 * fallback_font.c's own comment covers the offline conversion this actually
 * loads instead. FILE_SUPPORT is needed since the font is loaded from disk
 * at runtime (via LVGL's own posix FS driver, same "S:" drive-letter
 * convention assets.c already uses), not baked into the binary as a C
 * array -- a 9.6MB array is not something this build wants to carry
 * unconditionally for every user, most of whom never see non-Latin titles. */
#define LV_USE_TINY_TTF 1
#if LV_USE_TINY_TTF
  #define LV_TINY_TTF_FILE_SUPPORT 1
  /* 9.5 moved tiny_ttf from one global 128-entry glyph cache to a per-font
   * cache of this many entries. 128 thrashes as soon as Settings > Display
   * > Font loads a custom SD-card .ttf (several sizes share distinct glyph
   * working sets on a scrolling list). 512 still fits comfortably in this
   * device's ~19MB available RAM -- see the Makefile's runtime-fixes
   * comment. */
  #define LV_TINY_TTF_CACHE_GLYPH_CNT 512
#endif

/* Real UI assets (theme2 PNGs from the stock firmware) are loaded from
 * disk at runtime rather than pre-baked into C arrays, so we need a PNG
 * decoder and a filesystem driver LVGL can address by drive letter. */
#define LV_USE_LODEPNG 1
#define LV_USE_FS_POSIX 1
#define LV_FS_POSIX_LETTER 'S'
#define LV_FS_POSIX_PATH ""
#define LV_FS_POSIX_CACHE_SIZE 0

/* Remote Control screen (gui_network.c): renders the device's own address
 * as a QR code so a phone can connect without typing it. */
#define LV_USE_QRCODE 1

/* LVGL's general-purpose image cache (decoded bitmaps, keyed by source
 * path) is compiled out entirely below this being 0 (confirmed by reading
 * lv_image_decoder.c/lv_image_cache.c: the whole cache lookup/store path is
 * `#if LV_CACHE_DEF_SIZE > 0`) -- meaning every single image draw call
 * re-runs the full PNG decode (open file, zlib inflate, pixel-format
 * convert) from scratch, even for an unchanged image drawn every frame.
 * Real-device profiling of the quick-drawer drag (dragging pull_down/bg.png,
 * 480x800 RGBA -> ~1.1MB decoded at this build's RGB565+alpha) showed
 * single-frame render times of 65-360ms; re-decoding that same ~1.1MB image
 * from a freshly-inflated PNG on every ~16ms drag tick, on a CPU with no
 * hardware zlib/PNG acceleration, is consistent with exactly that cost.
 * This device only has ~55MB RAM total (~19MB "available" per `free -m`),
 * so keep this modest -- just enough to hold what's on screen at once (the
 * drawer's background plus its handful of small icon PNGs), not a
 * everything-ever-shown cache. */
#define LV_CACHE_DEF_SIZE (4 * 1024 * 1024)

/* Image headers (width, height, format and the decoder that read them) of file
 * images, keyed by path. Without it every lv_image_set_src(path) opens the
 * file and runs the decoders' header probes again, and the list rows set a
 * file image (row icons, quality badges, the placeholder's source) every time
 * they are bound. The cost is the path string and a ~40 byte header per entry,
 * so 32 entries are about 4 KiB; the decoded pixels are still cached by
 * LV_CACHE_DEF_SIZE above, not here. */
#define LV_IMAGE_HEADER_CACHE_DEF_CNT 32

/* Loads a file .bin image whole (into the LV_CACHE_DEF_SIZE cache) instead of
 * reading it a line at a time. The software renderer cannot scale or rotate a
 * line-at-a-time image, so without this a scaled .bin file draws nothing:
 * plugin list and grid icons, EPUB covers and book pictures. */
#define LV_BIN_DECODER_RAM_LOAD 1

/* Embedded album art (FLAC METADATA_BLOCK_PICTURE / MP3 ID3v2 APIC) is most
 * often JPEG, decoded straight from the in-memory bytes metadata.c already
 * extracted -- LVGL's tjpgd decoder can only read "from data" via a
 * memory-backed filesystem, hence LV_USE_FS_MEMFS alongside it (confirmed
 * by reading lv_tjpgd.c's decoder_open: it wraps the buffer with
 * lv_fs_make_path_from_buffer() and opens that as if it were a real file). */
#define LV_USE_TJPGD 1
#define LV_USE_FS_MEMFS 1
#define LV_FS_MEMFS_LETTER 'M'

/* Screen-transition slides animate lv_screen_load_anim()'s real screen
 * objects by default, which on a GPU-less target means fully re-rendering
 * both the outgoing and incoming screen's whole widget tree on every single
 * animation frame -- the actual cause of choppy/tearing-prone navigation
 * found during real-hardware testing, not just a refresh-rate issue.
 * Snapshotting each screen ONCE into a static bitmap and sliding those two
 * bitmaps instead (see gui.c's screen_transition_slide()) turns "N frames x
 * 2 full re-renders" into "2 renders + N cheap bitmap blits". */
#define LV_USE_SNAPSHOT 1

/* Player layouts: named widgets (lv_obj_set_name / lv_obj_find_by_name) let
 * the C binder wire up a layout by role, and LV_USE_XML enables the XML
 * engine vendored under third_party/lv_xml (LVGL 9.5 dropped it; see
 * docs/reference/PLAYER_LAYOUTS.md). The vendored sources read this macro themselves,
 * LVGL 9.5's own headers ignore it. The observer (subjects) is on by
 * default in 9.5; the XML engine requires it. */
#define LV_USE_OBJ_NAME 1
#define LV_USE_XML 1

/* Platform-specific driver settings */
#ifdef HOST_BUILD
  /* Host Simulation Settings (Arch Linux PC) */
  #define LV_USE_SDL 1
  #define LV_SDL_INCLUDE_PATH <SDL2/SDL.h>
  #define LV_USE_LINUX_FBDEV 0
  #define LV_USE_EVDEV 0
#else
  /* Target Build Settings (HiBy OS hardware) */
  #define LV_USE_SDL 0
  #define LV_USE_LINUX_FBDEV 1
  #define LV_USE_EVDEV 1

  /* This device's /dev/fb0 is double-buffered via panning (virtual height =
   * 2x the panel's real height; the visible half is selected by yoffset),
   * but LVGL's stock fbdev driver has no concept of that -- it always
   * lv_memcpy()s straight into whatever half happens to be on screen right
   * now, tearing constantly during animation. Patched lv_linux_fbdev.c
   * (search "pan_double_buffer") to instead render each frame into the
   * *other* half and flip via FBIOPAN_DISPLAY once it's complete, which
   * needs these two settings: DIRECT render mode (so LVGL always renders
   * into one persistent, caller-supplied buffer rather than an internal
   * scratch buffer it copies from) and BUFFER_COUNT=2 (one buffer per
   * physical half). See the driver for the fallback when the display
   * doesn't actually support this.
   *
   * Real-device incident: a large (480x480) directly-set raw image (album
   * cover art, see set_cover_art() in gui.c) renders as severe, reproducible
   * visual corruption -- confirmed NOT a data bug (a raw dump of the
   * decoded buffer straight from memory is correct every time, on this
   * exact target hardware) via FOUR separate ruled-out theories: LVGL's
   * image cache serving stale tiles, a missing lv_image_header_t.magic
   * value, a dirty-region-computation bug specific to a single large widget
   * update, and (tested by temporarily switching this define to
   * LV_DISPLAY_RENDER_MODE_PARTIAL, bypassing the pan_double_buffer patch
   * entirely in favor of LVGL's stock scratch-buffer-plus-memcpy flush)
   * the custom DIRECT-mode fbdev patch itself -- corruption was
   * byte-for-byte identical under PARTIAL mode too, so it is NOT specific
   * to this driver patch. Reverted back to DIRECT since PARTIAL bought
   * nothing but reintroduced tearing risk. The bug lives somewhere between
   * a provably-correct source buffer and the screen -- most likely in
   * LVGL's own software image-decode/blit path (lv_bin_decoder.c's
   * variable-image "use directly" path and/or lv_draw_sw_img.c) -- not yet
   * root-caused. See local/notes/development/TESTING.md / project history for the full investigation
   * before adding a fifth theory to this list. */
  #define LV_LINUX_FBDEV_RENDER_MODE LV_DISPLAY_RENDER_MODE_DIRECT
  #define LV_LINUX_FBDEV_BUFFER_COUNT 2
  /* Pan-flip double buffering aliases the two physical /dev/fb0 pages as
   * LVGL's DIRECT-mode draw buffers (see patches/lvgl/lvgl_fbdev_compositor.patch).
   * That path needs mmap; 9.5 made this a separate switch (default 1 without
   * Kconfig, but set it explicitly so a future Kconfig default cannot
   * silently fall back to memcpy flush and tearing). */
  #define LV_LINUX_FBDEV_MMAP 1
#endif

/* Squircle corners double the corner profiles in use (inner and outer
 * borders, shadows); a larger cache keeps them from being rebuilt. */
#define LV_DRAW_SW_CIRCLE_CACHE_SIZE 8

#endif /* LV_CONF_H */

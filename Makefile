# Makefile for compas_player

.DEFAULT_GOAL := all

# Board selector -- `make target BOARD=r3proii` (default r1 if unset). Gates
# BOARD_DEFINE (-DBOARD_R1 / -DBOARD_R3PROII, consumed by src/core/
# board_config.h) and suffixes every output binary/object directory below so
# switching boards can never silently relink stale objects built with the
# OTHER board's defines -- Make has no flag-change tracking of its own, only
# file-mtime tracking, so two boards sharing one build_target/ would be a
# real, silent-corruption hazard without this.
BOARD ?= r1
ifeq ($(filter $(BOARD),r1 r3proii r3ii_2025 tempotec_v1),)
$(error Unknown BOARD '$(BOARD)' -- expected r1, r3proii, r3ii_2025, or tempotec_v1)
endif
BOARD_DEFINE = -DBOARD_$(shell echo $(BOARD) | tr a-z A-Z)

# Object directories -- same r1-stays-bare reasoning as HOST_BIN/TARGET_BIN
# below. Every build_target/ or build_host/ path elsewhere in this file is
# written through these two variables, never the literal string, so a board
# switch can't accidentally reuse the other board's stale .o files.
ifeq ($(BOARD),r1)
BUILD_TARGET_DIR = build_target
BUILD_HOST_DIR = build_host
else
BUILD_TARGET_DIR = build_target_$(BOARD)
BUILD_HOST_DIR = build_host_$(BOARD)
endif

# Compile-flag toggles that change -D defines (UI_PERF_TRACE, UI_GESTURE_TRACE,
# UI_HITBOX_DEBUG, TEST_BUILD_TAG) get their own object directories too, for the
# same reason as BOARD above: Make cannot see a changed -D flag, so `make target
# UI_PERF_TRACE=1` followed by plain `make target` would silently relink the
# trace-compiled objects into a "release" binary. Output binary names stay
# unchanged -- they are always relinked from whichever object dir is selected.
# `make clean` removes these via its build_target_* / build_host_* globs.
BUILD_VARIANT_EMPTY :=
BUILD_VARIANT_SPACE := $(BUILD_VARIANT_EMPTY) $(BUILD_VARIANT_EMPTY)
BUILD_VARIANT =
ifneq ($(UI_PERF_TRACE),)
BUILD_VARIANT += _trace
endif
ifneq ($(UI_GESTURE_TRACE),)
BUILD_VARIANT += _gesture
endif
ifneq ($(UI_HITBOX_DEBUG),)
BUILD_VARIANT += _hitbox
endif
ifneq ($(TEST_BUILD_TAG),)
BUILD_VARIANT += _tag_$(shell printf '%s' '$(TEST_BUILD_TAG)' | tr -c 'A-Za-z0-9_.\n-' _)
endif
BUILD_VARIANT := $(subst $(BUILD_VARIANT_SPACE),,$(BUILD_VARIANT))
BUILD_TARGET_DIR := $(BUILD_TARGET_DIR)$(BUILD_VARIANT)
BUILD_HOST_DIR := $(BUILD_HOST_DIR)$(BUILD_VARIANT)

# Target executables -- r1 keeps the unsuffixed names used by the release
# scripts, while other boards get a distinct suffix so a non-r1 build can
# never be mistaken for or silently overwrite an r1 one.
ifeq ($(BOARD),r1)
HOST_BIN = compas_player_host
TARGET_BIN = compas_player_target
else
HOST_BIN = compas_player_host_$(BOARD)
TARGET_BIN = compas_player_target_$(BOARD)
endif

# Compiler and Linker configuration
CC = gcc
CXX = g++
CROSS_CC = mipsel-linux-musl-gcc
CROSS_CXX = mipsel-linux-musl-g++
CROSS_STRIP = mipsel-linux-musl-strip
# X1600 targets advertise MIPS32r2. Keep the existing o32/FP32 register
# contract explicit and disable FP contraction while GCC uses the target ISA.
# Pass TARGET_CPU_FLAGS=-march=mips1 to rebuild against the old baseline for A/B.
# R1/R3 Pro II combined loaders use the pinned CPU flags in their build script;
# that script derives strip from CROSS_CC rather than using CROSS_STRIP.
TARGET_CPU_FLAGS ?= -march=mips32r2 -mabi=32 -mfp32 -mno-odd-spreg -ffp-contract=off
# Keep the checkout's absolute path out of every target binary (assert/__FILE__ strings and, in
# the unstripped files, debug info). GCC 11 in the musl cross toolchain implements
# -ffile-prefix-map (debug info, __FILE__ and __BASE_FILE__ together); it changes no code
# generation. `override` keeps it on when TARGET_CPU_FLAGS is replaced on the command line.
TARGET_PATH_FLAGS = -ffile-prefix-map=$(CURDIR)=.
override TARGET_CPU_FLAGS += $(TARGET_PATH_FLAGS)

# Dependency directory names
LVGL_DIR = lvgl
DR_LIBS_DIR = dr_libs
TINYALSA_DIR = tinyalsa
TINYALSA_NATIVE_DSD_PATCH = patches/audio/tinyalsa/tinyalsa_native_dsd.patch
TINYALSA_NATIVE_DSD_STAMP = $(TINYALSA_DIR)/.compas_native_dsd
$(TINYALSA_NATIVE_DSD_STAMP): $(TINYALSA_NATIVE_DSD_PATCH) $(TINYALSA_DIR)/include/tinyalsa/pcm.h $(TINYALSA_DIR)/src/pcm.c scripts/tools/patches/apply-tracked-patch.sh
	$(VENDOR_PATCH_APPLY) $(TINYALSA_DIR) $(TINYALSA_NATIVE_DSD_PATCH)
	@touch $@
TINYALSA_XRUNS_PATCH = patches/audio/tinyalsa/tinyalsa_xruns.patch
TINYALSA_XRUNS_STAMP = $(TINYALSA_DIR)/.compas_xruns
$(TINYALSA_XRUNS_STAMP): $(TINYALSA_XRUNS_PATCH) $(TINYALSA_NATIVE_DSD_STAMP) scripts/tools/patches/apply-tracked-patch.sh
	$(VENDOR_PATCH_APPLY) $(TINYALSA_DIR) $(TINYALSA_XRUNS_PATCH)
	@touch $@
FAAD2_DIR = faad2
ALAC_DIR = alac
OPUS_DIR = opus
OGG_DIR = libogg
OPUSFILE_DIR = opusfile
WAVPACK_DIR = third_party/libwavpack
SNDFILE_DIR = third_party/libsndfile
MBEDTLS_DIR = mbedtls
CJSON_DIR = cJSON
DBUS_DIR = dbus
LIBEXECINFO_DIR = libexecinfo
LUA_DIR = lua
# stb_vorbis (public domain, github.com/nothings/stb) -- a single 192KB file
# rather than a whole cloned tree like every other dependency above, so it's
# just committed directly here instead of getting its own bootstrap-clone
# block (which would need to sparse-clone one file out of the much larger,
# otherwise-unrelated stb monorepo for no real benefit over committing it).
STB_VORBIS_DIR = stb_vorbis
# Standard WavPack and CAF parsers/codecs, statically built for musl targets.
ifeq ($(wildcard $(WAVPACK_DIR)),)
$(info Cloning libwavpack 5.6.0...)
$(shell git clone --depth 1 -b 5.6.0 https://github.com/dbry/WavPack.git $(WAVPACK_DIR))
endif
ifeq ($(wildcard $(SNDFILE_DIR)),)
$(info Cloning libsndfile 1.2.2...)
$(shell git clone --depth 1 -b 1.2.2 https://github.com/libsndfile/libsndfile.git $(SNDFILE_DIR))
endif

# Classic IJG libjpeg v9f (see LICENSE.md -- IJG/BSD-style/zlib terms), used
# as a progressive-JPEG decode fallback and for baseline AVRCP cover export.
# Cloned from libjpeg-turbo's own "ijg" mirror -- the official, canonical
# source for unmodified historical IJG releases, not a random fork.
JPEG_DIR = jpeg

# tinfl (MIT, standalone genuinely incremental raw-DEFLATE decompressor extracted from miniz)
# Vendored specifically for the memory-bounded streaming PNG decode path (cover_decode.c).
# - miniz_tinfl.c is the actual implementation.
# - miniz_tinfl.h, miniz_common.h, miniz_tdef.h, miniz_zip.h, miniz.h are headers only.
# - miniz_tinfl.c includes the umbrella miniz.h, which unconditionally includes miniz_tdef.h
#   and miniz_zip.h for declarations, so these headers must be present for compilation.
# - miniz_tdef.c, miniz_zip.c, miniz.c are deliberately NOT fetched or added, as this integration
#   never calls compression/archive-API functions (those would be dead code).
# - The MINIZ_NO_* defines strip out the compression/archive-writing declarations at the
#   preprocessor level.
TINFL_DIR = tinfl
TINFL_SRCS = $(TINFL_DIR)/miniz_tinfl.c


# Self-bootstrap: clone dependencies if they don't exist yet before evaluating variables
ifeq ($(wildcard $(LVGL_DIR)),)
$(info Cloning LVGL v9.5.0...)
$(shell git clone --depth 1 -b v9.5.0 https://github.com/lvgl/lvgl.git)
endif

# This project's own LVGL checkout (gitignored -- real upstream source,
# not ours to redistribute) carries four categories of local
# customization that upstream v9.5.0 does not have, all needed for a
# clean GitHub clone to both LINK and BEHAVE like this developer's tree
# (see local/notes/development/ISSUES.md's "clean GitHub clones cannot link the transition
# compositor" entry -- fixing only the first category still leaves a
# clean-cloned build behaviorally different, which is exactly the mistake
# that entry warns against):
#
#   1. fbdev compositor (patches/lvgl/lvgl_fbdev_compositor.patch): six
#      functions (lv_linux_fbdev_get_active_page/get_inactive_page/
#      get_stride/begin_external_composition/present_external_page/
#      end_external_composition) that transition_compositor.c and
#      gui_navigation.c call to drive pan-flip transition animations
#      directly against the two physical framebuffer pages. Missing
#      entirely from upstream -- a clean clone fails to link with
#      "undefined reference to `lv_linux_fbdev_get_active_page'" (and the
#      other five) the moment either caller is linked in.
#   2. runtime fixes (patches/lvgl/lvgl_runtime_fixes.patch): a null-parent guard
#      in layout invalidation prevents the 9.5 splash-to-UI crash when
#      unhiding the parentless top layer; plus genuine upstream
#      bugs/limitations and renderer costs this app hit in practice --
#      lv_tiny_ttf_create() still leaks an open font-file handle on two
#      error paths (stbtt_InitFont failure and out-of-memory allocating
#      the lv_font_t); 9.5 dropped the old global lv_tiny_ttf_init() cache
#      (caches are now per-font) so the 9.1 128->512 global bump lives in
#      lv_conf.h as LV_TINY_TTF_CACHE_GLYPH_CNT 512 instead -- needed the
#      moment Settings > Display > Font applies a custom SD card .ttf,
#      when app_font_16/20/22/28/lyrics (fallback_font.c) become runtime-
#      rasterized tiny_ttf instances (a scrolling list cycling through
#      more distinct glyphs than a 128-entry cache evicts and re-rasterizes
#      on nearly every frame; real-device report: "selecting an SD card
#      font lags the device, scroll lists become slow");
#      src/misc/cache/class/lv_cache_lru_rb.c's drop_all_cb() still
#      destroys the cache's red-black tree without reinitializing it, so
#      any cache use after a full clear (e.g. a settings change that
#      invalidates cached UI bitmaps) operated on a destroyed tree;
#      tjpgdcnf.h's JD_USE_SCALE is still the upstream default of 0,
#      disabling TJpgDec's own output downscaling that this app's album-art
#      path uses to decode cover JPEGs at the largest 2^n that still covers
#      the target, then cover-fit, instead of full-size-then-software-resize
#      (see local/notes/development/ISSUES.md's Albums-screen overheat/OOM entry); tjpgd.c's
#      jd_mcu_output is also still missing ChaN's 1/2 and 1/4 MCU averaging
#      and 1/8 DC RGB path, so scale!=0 was unusable until restored here
#      (BGR order, matching this copy's full-MCU loop); lodepng.c's
#      decodeGeneric() still sizes the buffer it unfilters a PNG's native-
#      depth scanlines into as a hardcoded 4 bytes/pixel (an ARGB8888-
#      shaped stride), but postProcessScanlines() writes that buffer at the
#      PNG's own native bpp -- any source with more than 32 bits per pixel
#      (16-bit-per-channel RGBA is 64bpp) overflowed that buffer by exactly
#      the difference, corrupting the heap. Real-device report: decoding a
#      stock 16-bit RGBA icon (copied in from an R3 Pro II firmware dump
#      for the in-progress port) silently corrupted the heap, surfacing
#      later as a segfault inside an unrelated free() call and a reboot-on-
#      crash loop. Fixed by sizing that buffer's stride to the larger of
#      the native row width and the ARGB8888 row width.
#      Opaque RGB565 nearest scaling copies a proven interior without an
#      alpha tile; the original renderer preserves edge blending and every
#      unsupported descriptor. This shares the existing centered sampler.
#   3. evdev pointer frames and external-session input discard
#      (patches/lvgl/lvgl_evdev_frames.patch): return at each complete pointer
#      SYN_REPORT with continue_reading set, so queued press and release stay
#      separate samples; expose the driver's parser-owned queue discard for
#      the emulator handoff while keypad reads keep their existing behavior.
#   4. generated fonts (patches/lvgl_generated_fonts/, copied in whole
#      rather than diffed): ten Montserrat .c files regenerated with an
#      expanded lv_font_conv codepoint range (Latin-1 Supplement +
#      Latin Extended-A + typographic punctuation added to upstream's
#      bare ASCII range -- each font file's own header comment records
#      the exact lv_font_conv invocation) so real-world artist/album
#      metadata with accented characters (a Spanish name, Latin Extended-A
#      characters like "a" with a macron, ...) or curly quotes/en-dashes
#      renders correctly instead of showing tofu boxes or nothing at all.
#      Originally only the four "Small" Font Size tier sizes (16/20/22/28,
#      see fallback_font.c's get_montserrat_font_for_px()) were regenerated
#      -- a real-device bug report ("Spanish accents/Latin Extended-A
#      characters not rendered by the default font") traced this to the
#      Medium/BlindMF tiers' six sizes (24/26/30/32/34/40, lv_conf.h's own
#      comment on LV_FONT_MONTSERRAT_24 etc.) still being pristine upstream
#      LVGL fonts with the stock bare-ASCII-plus-degree-sign range (`-r
#      0x20-0x7F,0xB0,0x2022`, confirmed by reading their own pre-patch
#      header comments) -- regenerated the same way to close the gap
#      regardless of which Font Size tier is active. These are
#      machine-generated hex-array files with no stable diff context
#      (every glyph/kerning table shifts on any range change), so unlike
#      the three patches above they are tracked and restored as whole-file
#      copies rather than a text diff -- diffing them would be both far
#      larger than the files themselves and fragile to patch fuzz.
#
# LVGL_PINNED_COMMIT is v9.5.0's tag commit (the tag object peels to this
# -- `git ls-remote https://github.com/lvgl/lvgl.git refs/tags/
# v9.5.0^{}`), checked before touching anything so none of the four
# categories above can silently apply to a different LVGL revision and
# produce a corrupted tree.
#
# All three patches and the generated-font copies are applied/verified by one real stamp-file TARGET
# (LVGL_PATCH_STAMP below, wired as a NORMAL prerequisite -- not
# order-only -- on every object pattern rule that compiles either LVGL or
# this app's own sources). Two independent reasons neither the stamp nor
# the normal-prerequisite choice can be relaxed: (1) app code needs the
# patched lv_linux_fbdev.h visible at ITS OWN compile time too, not just
# LVGL's -- without real prototypes, an implicit declaration of a
# pointer-returning function is undefined behavior on the mipsel target,
# not just a warning; (2) this project has no per-file #include
# dependency tracking (no -MMD/.d generation anywhere in this Makefile),
# so if a future revision of any of the four categories changes what
# callers see, only a NORMAL prerequisite forces every object --
# including ones some earlier build already compiled and cached -- to be
# reconsidered against the new stamp timestamp; an order-only prerequisite
# only guarantees the stamp exists before a first build, not that
# already-built objects get rebuilt when it changes later, silently
# reintroducing stale-ABI object files.
#
# This is a real stamp-file target rather than another parse-time
# $(shell ...) block like the clones above because a parse-time $(shell
# git clone ...) call's exit status is never checked by Make -- a failed
# clone would silently fall through to a confusing "missing symbols for
# half of LVGL" failure much further downstream. A real target's recipe
# can fail loudly and stop the build exactly where the real problem is,
# which matters more here than for the plain clones above because this
# step has far more ways to fail on its own (wrong LVGL revision, a patch
# doesn't apply, a partially-patched tree, a patch updated since last
# applied, a generated font file that matches neither pristine nor the
# tracked golden copy) than a plain clone does.
LVGL_PATCH := patches/lvgl/lvgl_fbdev_compositor.patch
LVGL_RUNTIME_FIXES_PATCH := patches/lvgl/lvgl_runtime_fixes.patch
LVGL_UI_PERF_TRACE_PATCH := patches/lvgl/lvgl_ui_perf_trace.patch
LVGL_SCROLL_BLIT_PATCH := patches/lvgl/lvgl_scroll_blit.patch
LVGL_STYLE_REDRAW_PATCH := patches/lvgl/lvgl_style_redraw.patch
LVGL_MARQUEE_REDRAW_PATCH := patches/lvgl/lvgl_marquee_redraw.patch
LVGL_BLUR_WALK_SKIP_PATCH := patches/lvgl/lvgl_blur_walk_skip.patch
LVGL_OPAQUE_LAYER_CULL_PATCH := patches/lvgl/lvgl_opaque_layer_cull.patch
LVGL_ANIM_IDLE_PAUSE_PATCH := patches/lvgl/lvgl_anim_idle_pause.patch
LVGL_BAR_INDICATOR_CLIP_PATCH := patches/lvgl/lvgl_bar_indicator_clip.patch
LVGL_INVALIDATION_HOOK_PATCH := patches/lvgl/lvgl_invalidation_hook.patch
LVGL_TEXTAREA_ARABIC_PATCH := patches/lvgl/lvgl_textarea_arabic_canonical.patch
LVGL_BIDI_LTR_FASTPATH_PATCH := patches/lvgl/lvgl_bidi_ltr_fastpath.patch
LVGL_BINFONT_SAFETY_PATCH := patches/lvgl/lvgl_binfont_safety.patch
LVGL_BINFONT_LOADER := $(LVGL_DIR)/src/font/binfont_loader/lv_binfont_loader.c
LVGL_FS_CORE := $(LVGL_DIR)/src/misc/lv_fs.c
# LV_BIN_DECODER_RAM_LOAD (lv_conf.h) reads indexed .bin pixels into a buffer
# sized from the header; upstream read the file's whole remainder into it.
LVGL_BIN_DECODER_SAFETY_PATCH := patches/lvgl/lvgl_bin_decoder_safety.patch
LVGL_BIN_DECODER := $(LVGL_DIR)/src/libs/bin_decoder/lv_bin_decoder.c
LVGL_EVDEV_FRAMES_PATCH := patches/lvgl/lvgl_evdev_frames.patch
# Continuous ("squircle") corners for rounded rects, enabled from main.c;
# full circles and pills stay circular.
LVGL_SQUIRCLE_CORNERS_PATCH := patches/lvgl/lvgl_squircle_corners.patch
LVGL_EVDEV_C := $(LVGL_DIR)/src/drivers/evdev/lv_evdev.c
LVGL_GENERATED_FONTS_DIR := patches/lvgl_generated_fonts
LVGL_GENERATED_FONTS := lv_font_montserrat_12.c lv_font_montserrat_14.c lv_font_montserrat_16.c lv_font_montserrat_18.c lv_font_montserrat_20.c lv_font_montserrat_22.c lv_font_montserrat_24.c lv_font_montserrat_26.c lv_font_montserrat_28.c lv_font_montserrat_30.c lv_font_montserrat_32.c lv_font_montserrat_34.c lv_font_montserrat_40.c
LVGL_PINNED_COMMIT := 85aa60d18b3d5e5588d7b247abf90198f07c8a63
LVGL_FBDEV_C := $(LVGL_DIR)/src/drivers/display/fb/lv_linux_fbdev.c
LVGL_FBDEV_H := $(LVGL_DIR)/src/drivers/display/fb/lv_linux_fbdev.h
LVGL_TINY_TTF := $(LVGL_DIR)/src/libs/tiny_ttf/lv_tiny_ttf.c
LVGL_TJPGDCNF := $(LVGL_DIR)/src/libs/tjpgd/tjpgdcnf.h
LVGL_LRU_RB := $(LVGL_DIR)/src/misc/cache/class/lv_cache_lru_rb.c
LVGL_LODEPNG := $(LVGL_DIR)/src/libs/lodepng/lodepng.c
LVGL_OBJ_POS := $(LVGL_DIR)/src/core/lv_obj_pos.c
LVGL_DRAW_IMAGE := $(LVGL_DIR)/src/draw/lv_draw_image.c
LVGL_SW_TRANSFORM := $(LVGL_DIR)/src/draw/sw/lv_draw_sw_transform.c
LVGL_FONT_TARGETS := $(LVGL_GENERATED_FONTS:%=$(LVGL_DIR)/src/font/%)
LVGL_FONT_GOLDEN := $(LVGL_GENERATED_FONTS:%=$(LVGL_GENERATED_FONTS_DIR)/%)
LVGL_PATCH_STAMP := $(LVGL_DIR)/.lvgl_fbdev_patch_applied
# "Already applied?" for each of the three patches is decided by `patch --dry-run
# --reverse` against the CURRENT patch file (see the stamp recipe below)
# -- an exact byte-for-byte check of real file content against exactly
# what the corresponding patch produces, not a heuristic. That one check already means
# a revised patch against an already-patched tree is correctly detected
# as needing re-evaluation (the old content won't reverse-apply cleanly
# against the new patch text) rather than being waved through because a
# function name happened to still be present. `--force --fuzz=0` on every
# invocation is deliberate, not decoration: `patch`'s own default
# heuristics silently defeat this exact-match guarantee otherwise --
# `-t`/`--batch` INCREASES auto-detection of "this looks reversed, flip
# it" per near GNU patch's own manual, which was caught live during
# testing giving a false "already applied" verdict on a tree where only
# one of two files actually had the change; and any nonzero --fuzz lets a
# hunk land at the wrong offset with reduced context confidence instead
# of failing outright. LVGL_FBDEV_SYMBOLS below is only a cheap secondary
# sanity check run once, right after a fresh forward-apply of the fbdev
# patch specifically, checked against BOTH files (a declaration in the
# header with no matching definition in the .c file is exactly how the
# original undefined-reference bug could resurface despite looking
# "patched"). The generated-font files use a different, simpler check
# (see the recipe) since they are whole-file copies, not diffs.
LVGL_FBDEV_SYMBOLS := lv_linux_fbdev_get_active_page lv_linux_fbdev_get_inactive_page \
                      lv_linux_fbdev_get_stride lv_linux_fbdev_begin_external_composition \
                      lv_linux_fbdev_present_external_page lv_linux_fbdev_end_external_composition

# dr_flac (single-header FLAC decoder, used on both host and target)
ifeq ($(wildcard $(DR_LIBS_DIR)),)
$(info Cloning dr_libs (dr_flac)...)
$(shell git clone --depth 1 https://github.com/mackron/dr_libs.git)
# dr_libs is a fresh upstream clone (gitignored, not tracked), so vendored
# fixes to it must be reapplied here rather than committed. This patch bounds
# dr_wav's metadata chunk seek so a crafted WAV/AIFC chunk size cannot spin
# drwav__seek_forward forever. FLAC packing has its own tracked stamp below.
# Applied right after the clone (pristine tree, so it always applies cleanly);
# a loud warning rather than a silent build if upstream ever drifts.
$(info Hardening dr_libs metadata parser...)
DR_LIBS_PATCH_RESULT := $(shell patch -p1 --forward --fuzz=0 -i patches/audio/dr/dr_libs_metadata_hardening.patch >/dev/null 2>&1 && echo ok || echo FAILED)
ifneq ($(DR_LIBS_PATCH_RESULT),ok)
$(warning dr_libs hardening patch did not apply -- WAV/AIFF metadata fixes are NOT in effect; check patches/audio/dr/dr_libs_metadata_hardening.patch against upstream dr_libs)
endif
endif

# tinyalsa (minimal ALSA userspace library, used on target only for audio output)
ifeq ($(wildcard $(TINYALSA_DIR)),)
$(info Cloning tinyalsa...)
$(shell git clone --depth 1 https://github.com/tinyalsa/tinyalsa.git)
endif

# FAAD2 (AAC decoder, GPLv2 -- see LICENSE and README before assuming this
# is fine for a derived project of yours)
ifeq ($(wildcard $(FAAD2_DIR)),)
$(info Cloning FAAD2...)
$(shell git clone --depth 1 https://github.com/knik0/faad2.git)
endif

# ALAC (Apple Lossless decoder, Apache 2.0 -- Apple's own reference decoder,
# mirrored by mikebrady)
ifeq ($(wildcard $(ALAC_DIR)),)
$(info Cloning ALAC...)
$(shell git clone --depth 1 https://github.com/mikebrady/alac.git)
endif

# Xiph's Opus stack: libopus handles the codec, libogg the container, and
# libopusfile handles headers, packet buffering, trimming and PCM seeking.
ifeq ($(wildcard $(OPUS_DIR)),)
$(info Cloning libopus v1.5.2...)
$(shell git clone --depth 1 -b v1.5.2 https://github.com/xiph/opus.git)
endif

ifeq ($(wildcard $(OGG_DIR)),)
$(info Cloning libogg v1.3.5...)
$(shell git clone --depth 1 -b v1.3.5 https://github.com/xiph/ogg.git $(OGG_DIR))
endif
ifeq ($(wildcard $(OPUSFILE_DIR)),)
$(info Cloning libopusfile v0.12...)
$(shell git clone --depth 1 -b v0.12 https://github.com/xiph/opusfile.git $(OPUSFILE_DIR))
endif

# Classic IJG libjpeg v9f -- decoder-only, progressive-JPEG cover art fallback
# only (see JPEG_DIR's own comment above and cover_decode.c's dispatch logic).
# tjpgd stays the unchanged, unconditional path for every baseline JPEG.
ifeq ($(wildcard $(JPEG_DIR)),)
$(info Cloning IJG libjpeg v9f...)
$(shell git clone --depth 1 -b jpeg-9f https://github.com/libjpeg-turbo/ijg.git $(JPEG_DIR))
endif

# mbedTLS (Apache 2.0 -- TLS for network streaming, subsonic_client.c). The
# real R1 firmware has no usable CA bundle (/etc/ssl/certs is empty) and its
# own libcurl/OpenSSL .so's are glibc-built and unreachable from a static
# musl binary anyway (musl's dlopen() refuses to run at all from a static
# executable -- confirmed against the real device; that's also why AAC
# ended up statically linking FAAD2 instead of dlopen()ing libfdk-aac.so.2),
# so this is vendored and cross-compiled the same way as every other
# dependency here rather than relying on anything already on the device.
ifeq ($(wildcard $(MBEDTLS_DIR)),)
$(info Cloning mbedTLS v3.6.7...)
$(shell git clone --depth 1 -b v3.6.2 https://github.com/Mbed-TLS/mbedtls.git)
endif

# cJSON (MIT, single .c/.h pair) -- both Subsonic (?f=json) and Jellyfin
# APIs speak JSON, so this avoids needing an XML parser at all.
ifeq ($(wildcard $(CJSON_DIR)),)
$(info Cloning cJSON...)
$(shell git clone --depth 1 https://github.com/DaveGamble/cJSON.git)
endif

# libdbus (AFL-2.1/GPL-2+ dual-licensed) -- target only, for the AVRCP
# transport-button service (bt_media_player.c): registers this app as a
# BlueZ org.bluez.MediaPlayer1 so a connected Bluetooth accessory's own
# play/pause/next/previous buttons control playback, which needs a real
# D-Bus service (responding to incoming method calls) rather than the
# one-shot `bluetoothctl`/`dbus-send`/`bluealsactl` invocations everything
# else in bluetooth_control.c uses -- no CLI tool can host a service object.
#
# Vendored and cross-compiled from source rather than dynamically linking
# against the device's own /usr/lib/libdbus-1.so.3 (confirmed present):
# that .so is built against the device's real glibc 2.22 (Ingenic vendor
# SDK, 2017), while this whole project targets mipsel-linux-musl -- musl
# and glibc are not ABI-compatible, and (per the mbedTLS comment above)
# dlopen() from a static musl binary doesn't work on this device anyway.
# Assembling a compatible glibc sysroot to link against the real .so
# properly was explored and abandoned as its own substantial, uncertain
# side project; vendoring is the same architecture every other dependency
# here already uses for exactly this class of problem (FAAD2 instead of
# dlopen()ing the device's own libfdk-aac.so.2).
#
# dbus/dbus-arch-deps.h and dbus/config.h are normally generated by
# libdbus's own CMake build from configure-time type/feature detection,
# which this project doesn't run -- see dbus_vendor_config/ (hand-written
# replacements, with their own comments on each value) and the DBUS_SRCS/
# DBUS_CFLAGS below (which exclude Windows-only sources, the dbus-daemon
# itself, service-activation spawning, and the nonce-tcp transport this
# app never uses -- confirmed via a real link+run test on the actual
# device before wiring this into the main build).
ifeq ($(wildcard $(DBUS_DIR)),)
$(info Cloning libdbus 1.16.2...)
$(shell git clone --depth 1 -b dbus-1.16.2 https://gitlab.freedesktop.org/dbus/dbus.git $(DBUS_DIR))
endif

# A modern, BSD-licensed clone of the backtrace facility found in GNU libc.
# This library is primarily intended for porting Linux code to BSD platforms
# and other systems that don't have built-in backtrace support -- needed here
# because the target's musl libc (unlike host glibc) ships no <execinfo.h>/
# backtrace() at all, and main.c's SIGSEGV handler calls backtrace()/
# backtrace_symbols_fd() unconditionally on both builds.
ifeq ($(wildcard $(LIBEXECINFO_DIR)),)
$(info Cloning libexecinfo...)
$(shell git clone --depth 1 https://github.com/fam007e/libexecinfo.git $(LIBEXECINFO_DIR))
endif
# getreturnaddr()/getframeaddr() (used by execinfo.c's backtrace()) aren't
# committed as a .c file upstream -- their own Makefile generates
# stacktraverse.c from gen.py at build time (one __builtin_return_address(N)/
# __builtin_frame_address(N) case per depth, since those GCC builtins only
# accept compile-time-constant N), so this does the same thing here.
ifeq ($(wildcard $(LIBEXECINFO_DIR)/stacktraverse.c),)
$(info Generating libexecinfo/stacktraverse.c...)
$(shell python3 $(LIBEXECINFO_DIR)/gen.py --max-depth 128 --output $(LIBEXECINFO_DIR)/stacktraverse.c >/dev/null)
endif

# Lua (MIT) -- the plugin scripting engine (src/plugins/manager/):
# each file under the SD card's .plugins/ folder gets its own lua_State,
# with a small C API table (plugin.*) exposed for registering Home-screen
# tiles and driving playback, so third-party plugins are plain text .lua
# files rather than compiled code. Vendored as the official source tarball
# (library sources only -- LUA_SRCS below excludes lua.c/luac.c, the
# standalone interpreter/compiler CLI mains, since this is an embedded
# library build) rather than a system package, matching every other
# dependency here targeting mipsel-linux-musl.
ifeq ($(wildcard $(LUA_DIR)),)
$(info Fetching Lua 5.5.1 source...)
$(shell curl -fsSL -o /tmp/lua-5.5.1.tar.gz https://www.lua.org/ftp/lua-5.5.1.tar.gz && tar -xzf /tmp/lua-5.5.1.tar.gz -C /tmp && mv /tmp/lua-5.5.1 $(LUA_DIR) && rm /tmp/lua-5.5.1.tar.gz)
endif

# Compile flags
# -DLV_CONF_INCLUDE_SIMPLE=1 is required to include lv_conf.h as "lv_conf.h"
# Project headers use explicit relative includes across feature directories.
# The category include roots remain for generated fixtures and external consumers.
# -MMD -MP: real-device/real-build bug report -- this project had NO
# per-file #include dependency tracking at all (see LVGL_PATCH_STAMP's own
# comment further up, which documents the one narrow case someone already
# got bitten by and hand-worked-around). Concretely: changing a widely-
# included header (e.g. screen_builders.h's STATUS_BAR_CLEARANCE) and
# rebuilding reported success, but every .c file that only #includes that
# header -- without itself having changed -- kept its stale, pre-change
# object file, since Make's default dependency is just "object newer than
# its own .c", with no idea a header it read also matters. The fix silently
# never reached most of the app (built fine, wrong binary) until a full
# `make clean` was manually forced. -MMD makes each compile emit a matching
# .d file listing every header that translation unit actually included;
# -MP adds a phony target for each of those headers too, so a header being
# DELETED (not just edited) doesn't leave a dangling prerequisite that
# breaks the build outright. The -include of build_target/build_host's own
# *.d files near the bottom of this Makefile is what actually feeds these
# back in on the next invocation -- this flag alone does nothing without
# that companion include.
# -fwrapv: define signed integer overflow as two's-complement wraparound
# instead of undefined behavior. The vendored single-header media decoders
# (stb_vorbis, dr_flac, ...) assemble little-endian integers with expressions
# like `byte << 24` that technically overflow a signed int; they are correct on
# the target but are UB by the letter of the standard, which a future optimizer
# could exploit. This makes that whole class defined for every file we build,
# at negligible cost, rather than patching each vendored decoder.
CFLAGS = -O3 -g -Wall -fwrapv -MMD -MP -I. -Isrc/audio -Isrc/network -Isrc/library -Isrc/hardware -Isrc/ui -Isrc/ui/player -Isrc/ui/library -Isrc/core -Isrc/plugins -Isrc/plugins/bindings -I$(LVGL_DIR) -I$(DR_LIBS_DIR) -I$(FAAD2_DIR)/include -I$(ALAC_DIR)/codec -I$(MBEDTLS_DIR)/include -I$(CJSON_DIR) -I$(OPUS_DIR)/include -I$(OPUSFILE_DIR)/include -Ilibogg_vendor_config -I$(OGG_DIR)/include -I$(LUA_DIR)/src -I$(STB_VORBIS_DIR) -Ijpeg_vendor_config -I$(JPEG_DIR) -DLV_CONF_INCLUDE_SIMPLE=1
CFLAGS += -I$(WAVPACK_DIR)/include -I$(SNDFILE_DIR)/include
CXXFLAGS = $(filter-out -Wall,$(CFLAGS)) -std=c++11
HOST_CFLAGS = $(CFLAGS) -DHOST_BUILD=1 $(BOARD_DEFINE) $(UI_PERF_TRACE_DEFINE) $(shell sdl2-config --cflags) -I$(TINFL_DIR) -DMINIZ_NO_DEFLATE_APIS -DMINIZ_NO_ARCHIVE_APIS
HOST_CXXFLAGS = $(CXXFLAGS) -DHOST_BUILD=1 $(BOARD_DEFINE) $(UI_PERF_TRACE_DEFINE) $(shell sdl2-config --cflags) -I$(TINFL_DIR) -DMINIZ_NO_DEFLATE_APIS -DMINIZ_NO_ARCHIVE_APIS
# Optional: `make target TEST_BUILD_TAG=test25_avrcp` -- replaces the release
# label in About with a conspicuous test-build identity, so a binary running
# on the device can be identified without checking timestamps or hashes.
ifneq ($(TEST_BUILD_TAG),)
TEST_BUILD_TAG_DEFINE = -DTEST_BUILD_TAG=\"$(TEST_BUILD_TAG)\"
endif

# Human-facing version shown by About and plugin.get_app_info(). CI sets this
# to its release/artifact title (for example "Weekly Beta 2026-09-02"). Keep
# it separate from BUILD_STAMP: the bootloader parses that fixed-width stamp
# to compare internal and SD-card builds, whereas this label may contain spaces
# and must match the GitHub release name exactly. The single quotes keep the
# entire C string define one shell argument even when RELEASE_LABEL has spaces.
ifneq ($(RELEASE_LABEL),)
RELEASE_LABEL_DEFINE = -DAPP_RELEASE_LABEL='"$(RELEASE_LABEL)"'
endif
# A release label must be one the player's updater compares ("vX.Y.Z", "Compas vX.Y.Z" or
# "Weekly Beta YYYY-MM-DD") and, for versions, carry the full vX.Y.Z that Compás Tools reads.
RELEASE_LABEL_NUMBER = (0|[1-9][0-9]*)
RELEASE_LABEL_PATTERN = ^((Compas )?v$(RELEASE_LABEL_NUMBER)\.$(RELEASE_LABEL_NUMBER)\.$(RELEASE_LABEL_NUMBER)|Weekly Beta [0-9]{4}-[0-9]{2}-[0-9]{2})$$
ifneq ($(RELEASE_LABEL),)
ifneq ($(shell printf '%s' '$(RELEASE_LABEL)' | grep -Ec '$(RELEASE_LABEL_PATTERN)'),1)
$(error RELEASE_LABEL '$(RELEASE_LABEL)' must be vX.Y.Z or "Weekly Beta YYYY-MM-DD")
endif
endif

# Optional low-overhead timing diagnostics for real-device UI profiling.
# Kept out of normal/release builds unless explicitly requested with
# `make target UI_PERF_TRACE=1`.
ifneq ($(UI_PERF_TRACE),)
UI_PERF_TRACE_DEFINE = -DUI_PERF_TRACE=1
endif

ifneq ($(UI_GESTURE_TRACE),)
UI_GESTURE_TRACE_DEFINE = -DUI_GESTURE_TRACE=1
endif

# Outlines the player screen's transport-row icons (mode/prev/play/next/more)
# in distinct colors at their real click hit-test boundary -- including
# lv_obj_set_ext_click_area()'s invisible padding, not just each icon's own
# drawn size -- so a real-device hitbox/overlap question can be answered by
# looking at the screen instead of reasoning about flex-gap math. Kept out
# of normal/release builds unless explicitly requested with
# `make target UI_HITBOX_DEBUG=1`.
ifneq ($(UI_HITBOX_DEBUG),)
UI_HITBOX_DEBUG_DEFINE = -DUI_HITBOX_DEBUG=1
endif

# Always defined (no flag needed) for the machine-facing build identifier used
# by plugin.get_app_info() and the bootloader version comparison. Re-evaluated
# on every `make target` invocation, so it reflects when this binary was built,
# not when the Makefile was last edited.
BUILD_STAMP_DEFINE = -DBUILD_STAMP=\"$(shell date +%Y-%m-%d_%H:%M)\"

# -I$(LIBEXECINFO_DIR) precedes the rest so its execinfo.h is what main.c's
# #include <execinfo.h> resolves to on target: musl (unlike host's glibc)
# ships no execinfo.h/backtrace() of its own, which is what main.c's SIGSEGV
# handler needs. Host build doesn't need this -- glibc already provides it.
TARGET_CFLAGS = $(CFLAGS) -I$(LIBEXECINFO_DIR) -I$(LVGL_DIR)/src -I$(TINYALSA_DIR)/include -Idbus_vendor_config -I$(DBUS_DIR) $(BOARD_DEFINE) $(TEST_BUILD_TAG_DEFINE) $(RELEASE_LABEL_DEFINE) $(UI_PERF_TRACE_DEFINE) $(UI_GESTURE_TRACE_DEFINE) $(UI_HITBOX_DEBUG_DEFINE) $(BUILD_STAMP_DEFINE) -I$(TINFL_DIR) -DMINIZ_NO_DEFLATE_APIS -DMINIZ_NO_ARCHIVE_APIS
# Compile target translation units into per-function/data sections so the
# target linker's existing --gc-sections can discard unused library code.
# Override with TARGET_CODE_SECTION_FLAGS= for staged linker-GC comparisons.
TARGET_CODE_SECTION_FLAGS ?= -ffunction-sections -fdata-sections
TARGET_CFLAGS += $(TARGET_CPU_FLAGS) $(TARGET_CODE_SECTION_FLAGS)
TARGET_CXXFLAGS = $(CXXFLAGS) -I$(LIBEXECINFO_DIR) -I$(LVGL_DIR)/src -I$(TINYALSA_DIR)/include -Idbus_vendor_config -I$(DBUS_DIR) $(BOARD_DEFINE) $(TEST_BUILD_TAG_DEFINE) $(RELEASE_LABEL_DEFINE) $(UI_PERF_TRACE_DEFINE) $(UI_GESTURE_TRACE_DEFINE) $(UI_HITBOX_DEBUG_DEFINE) $(BUILD_STAMP_DEFINE) -I$(TINFL_DIR) -DMINIZ_NO_DEFLATE_APIS -DMINIZ_NO_ARCHIVE_APIS $(TARGET_CPU_FLAGS)
TARGET_CXXFLAGS += $(TARGET_CODE_SECTION_FLAGS)
TINYALSA_CFLAGS = -O3 -g -Wall -I$(TINYALSA_DIR)/include -I$(TINYALSA_DIR)/src
# DBUS_COMPILATION/DBUS_STATIC_BUILD: libdbus's own headers gate some
# declarations on these (matching how its own build always defines them
# for an in-tree build). _GNU_SOURCE: several of libdbus's own sysdeps
# files need this for `environ`, getresuid()/getresgid(), and SO_PEERCRED
# (struct ucred) -- confirmed live via mipsel-linux-musl-gcc failing
# without it on exactly those symbols.
DBUS_CFLAGS = -O2 -Wall -D_GNU_SOURCE -DDBUS_COMPILATION -DDBUS_STATIC_BUILD -Idbus_vendor_config -I$(DBUS_DIR)
# Matches FAAD2's own CMakeLists's non-fixed-point build config
FAAD2_DEFINES = -DHAVE_INTTYPES_H=1 -DHAVE_MEMCPY=1 -DHAVE_STRING_H=1 -DHAVE_STRINGS_H=1 \
                -DHAVE_SYS_STAT_H=1 -DHAVE_SYS_TYPES_H=1 -DHAVE_LRINTF=1 -DAPPLY_DRC -DPACKAGE_VERSION=\"2.11.2\"
FAAD2_CFLAGS = -O3 -g -Wall -I$(FAAD2_DIR)/include -I$(FAAD2_DIR)/libfaad $(FAAD2_DEFINES)
# EndianPortable.c (vendored, unmodified) only auto-detects little-endian for
# __i386__/__x86_64__/Win32 -- mipsel is little-endian too but isn't in that
# list, so without this define it silently skips byte-swapping the ALAC
# magic cookie's sampleRate field on the target build (confirmed on real
# hardware: sample_rate came out as 1152122880 instead of 44100, exactly the
# byte-reversed value). Defining it here is a no-op on host (x86_64 already
# self-detects) and the actual fix on target.
ALAC_DEFINES = -DTARGET_RT_LITTLE_ENDIAN=1
ALAC_CFLAGS = -O3 -g -Wall -I$(ALAC_DIR)/codec $(ALAC_DEFINES)
ALAC_CXXFLAGS = -O3 -g -I$(ALAC_DIR)/codec -std=c++11 $(ALAC_DEFINES)
# The device uses libopus fixed-point decoding. Keep the
# float API available for libopusfile; host simulation uses floating point.
# VAR_ARRAYS selects thread-safe C99 scratch allocation without RTCD/SIMD.
OPUS_DEFINES = -DOPUS_BUILD -DVAR_ARRAYS -DHAVE_LRINTF=1 -DHAVE_LRINT=1
OPUS_CFLAGS = -O3 -g -Wall -MMD -MP -I$(OPUS_DIR)/include -I$(OPUS_DIR)/celt -I$(OPUS_DIR)/silk -I$(OPUS_DIR)/silk/float $(OPUS_DEFINES)
TARGET_OPUS_CFLAGS = $(filter-out -I$(OPUS_DIR)/silk/float,$(OPUS_CFLAGS)) -I$(OPUS_DIR)/silk/fixed -DFIXED_POINT=1
.PHONY: FORCE_OPUS_CONFIG
FORCE_OPUS_CONFIG:
$(BUILD_TARGET_DIR)/.opus_config: FORCE_OPUS_CONFIG
	@mkdir -p $(dir $@)
	@printf '%s\n' '$(TARGET_OPUS_CFLAGS)' > $@.tmp
	@cmp -s $@.tmp $@ && rm $@.tmp || mv $@.tmp $@
# Core file APIs only; HTTP support is handled by the player.
OPUSFILE_ALLOC_FLAGS = -Dmalloc=compas_opusfile_malloc -Dcalloc=compas_opusfile_calloc -Drealloc=compas_opusfile_realloc -Dfree=compas_opusfile_free
OGG_CFLAGS = -O3 -g -Wall -MMD -MP -Ilibogg_vendor_config -I$(OGG_DIR)/include $(OPUSFILE_ALLOC_FLAGS)
OPUSFILE_CFLAGS = -O3 -g -Wall -MMD -MP -DOP_HAVE_LRINTF=1 -I$(OPUSFILE_DIR)/include -I$(OPUS_DIR)/include -Ilibogg_vendor_config -I$(OGG_DIR)/include $(OPUSFILE_ALLOC_FLAGS)
OPUSFILE_PATCH_STAMP = $(OPUSFILE_DIR)/.compas_allocation_safety
$(OPUSFILE_PATCH_STAMP): patches/audio/opusfile/opusfile_allocation_safety.patch $(OPUSFILE_DIR)/src/opusfile.c
	@if patch -p1 -d $(OPUSFILE_DIR) --force --fuzz=0 --dry-run --reverse < $< >/dev/null 2>&1; then \
	  :; \
	elif patch -p1 -d $(OPUSFILE_DIR) --force --fuzz=0 --dry-run < $< >/dev/null 2>&1; then \
	  patch -p1 -d $(OPUSFILE_DIR) --force --fuzz=0 < $<; \
	else \
	  echo "libopusfile allocation-safety patch does not match the checkout" >&2; exit 1; \
	fi
	@touch $@

# Warning fixes for the gitignored codec/container checkouts. The same
# reverse-then-forward dry-run as the allocation patch above, fuzz 0, so a
# second build does not apply twice and a drifted tree fails loudly.
# libopusfile's warning patch is ordered after the allocation patch.
VENDOR_PATCH_APPLY = scripts/tools/patches/apply-tracked-patch.sh
DR_FLAC_PATCH = patches/audio/dr/dr_flac_cuesheet_packing.patch
DR_FLAC_STAMP = $(DR_LIBS_DIR)/.compas_cuesheet_packing
$(DR_FLAC_STAMP): $(DR_FLAC_PATCH) $(DR_LIBS_DIR)/dr_flac.h
	$(VENDOR_PATCH_APPLY) $(DR_LIBS_DIR) $(DR_FLAC_PATCH)
	@touch $@
DR_FLAC_USERS = $(patsubst src/%.c,%.o,$(wildcard src/audio/engine/*.c))
$(addprefix $(BUILD_HOST_DIR)/,$(DR_FLAC_USERS)) $(addprefix $(BUILD_TARGET_DIR)/,$(DR_FLAC_USERS)): $(DR_FLAC_STAMP)
ALAC_WARNING_PATCH = patches/audio/alac/alac_fourcc.patch
ALAC_BOUNDS_PATCH = patches/audio/alac/alac_frame_bounds.patch
ALAC_WARNING_STAMP = $(ALAC_DIR)/.compas_warning_fixes
$(ALAC_WARNING_STAMP): $(ALAC_WARNING_PATCH) $(ALAC_BOUNDS_PATCH) $(ALAC_DIR)/codec/ALACAudioTypes.h
	$(VENDOR_PATCH_APPLY) $(ALAC_DIR) $(ALAC_WARNING_PATCH)
	$(VENDOR_PATCH_APPLY) $(ALAC_DIR) $(ALAC_BOUNDS_PATCH)
	@touch $@
FAAD2_WARNING_PATCH = patches/audio/faad2/faad2_ps_dec_init.patch
FAAD2_WARNING_STAMP = $(FAAD2_DIR)/.compas_warning_fixes
$(FAAD2_WARNING_STAMP): $(FAAD2_WARNING_PATCH) $(FAAD2_DIR)/libfaad/ps_dec.c
	$(VENDOR_PATCH_APPLY) $(FAAD2_DIR) $(FAAD2_WARNING_PATCH)
	@touch $@
OPUS_WARNING_PATCH = patches/audio/opus/opus_warning_fixes.patch
OPUS_WARNING_STAMP = $(OPUS_DIR)/.compas_warning_fixes
$(OPUS_WARNING_STAMP): $(OPUS_WARNING_PATCH) $(OPUS_DIR)/src/repacketizer.c $(OPUS_DIR)/silk/enc_API.c $(OPUS_DIR)/silk/HP_variable_cutoff.c $(OPUS_DIR)/silk/fixed/main_FIX.h $(OPUS_DIR)/silk/float/main_FLP.h
	$(VENDOR_PATCH_APPLY) $(OPUS_DIR) $(OPUS_WARNING_PATCH)
	@touch $@
OPUSFILE_WARN_PATCH = patches/audio/opusfile/opusfile_maybe_uninitialized.patch
OPUSFILE_WARN_STAMP = $(OPUSFILE_DIR)/.compas_warning_fixes
$(OPUSFILE_WARN_STAMP): $(OPUSFILE_WARN_PATCH) $(OPUSFILE_PATCH_STAMP) $(OPUSFILE_DIR)/src/opusfile.c
	$(VENDOR_PATCH_APPLY) $(OPUSFILE_DIR) $(OPUSFILE_WARN_PATCH)
	@touch $@
WAVPACK_CMAKE_PATCH = patches/audio/libwavpack/libwavpack_cmake_310.patch
WAVPACK_CMAKE_STAMP = $(WAVPACK_DIR)/.compas_warning_fixes
$(WAVPACK_CMAKE_STAMP): $(WAVPACK_CMAKE_PATCH) $(WAVPACK_DIR)/CMakeLists.txt
	$(VENDOR_PATCH_APPLY) $(WAVPACK_DIR) $(WAVPACK_CMAKE_PATCH)
	@touch $@
SNDFILE_CMAKE_PATCH = patches/audio/libsndfile/libsndfile_cmake_310.patch
SNDFILE_CMAKE_STAMP = $(SNDFILE_DIR)/.compas_warning_fixes
$(SNDFILE_CMAKE_STAMP): $(SNDFILE_CMAKE_PATCH) $(SNDFILE_DIR)/CMakeLists.txt
	$(VENDOR_PATCH_APPLY) $(SNDFILE_DIR) $(SNDFILE_CMAKE_PATCH)
	@touch $@

# Rebuild both libraries when allocation/configuration flags change.
.PHONY: FORCE_OPUSFILE_CONFIG
FORCE_OPUSFILE_CONFIG:
$(BUILD_HOST_DIR)/.opusfile_config $(BUILD_TARGET_DIR)/.opusfile_config: FORCE_OPUSFILE_CONFIG
	@mkdir -p $(dir $@)
	@printf '%s\n' '$(OGG_CFLAGS) $(OPUSFILE_CFLAGS)' > $@.tmp
	@cmp -s $@.tmp $@ && rm $@.tmp || mv $@.tmp $@
# jpeg_vendor_config holds a hand-written jconfig.h (no configure/autotools
# step is run, matching every other vendored library in this Makefile) --
# jmorecfg.h itself needs no platform customization and is used unmodified
# straight from $(JPEG_DIR). -I order matters: jpeg_vendor_config first so
# its jconfig.h is found before anything else on the path could shadow it.
JPEG_CFLAGS = -O2 -g -Wall -Ijpeg_vendor_config -I$(JPEG_DIR)
# No configure step (luaconf.h auto-detects a POSIX/Linux target off the
# compiler's own predefined __linux__/__unix__ macros, which musl's cross
# compiler still defines for a Linux target -- same as every other
# no-configure dependency in this Makefile). No LUA_USE_DLOPEN: package
# C-module loading needs dlopen(), which doesn't work from a static musl
# binary anyway (see the mbedTLS comment above); loadlib.c's own fallback
# stub handles that absence cleanly, and plugins load as plain .lua text
# via luaL_loadfile(), never as compiled C modules.
LUA_CFLAGS = -O2 -g -Wall -I$(LUA_DIR)/src

# Link flags
HOST_LDFLAGS = $(shell sdl2-config --libs) -lpthread -lm
# The linker script groups the audio code so main() can mlock just that range.
AUDIO_CODE_LOCK_LD = src/core/system/runtime/audio_code_lock.ld
TARGET_LDFLAGS = -static -no-pie -lpthread -lm -Wl,--gc-sections -Wl,-T,$(AUDIO_CODE_LOCK_LD)

# Record target CPU flags in the board-specific object directory. The FORCE
# prerequisite checks the requested string on every invocation, but only
# changes the stamp timestamp when the flags actually differ; target objects
# then rebuild normally without contaminating host objects.
TARGET_CPU_FLAGS_STAMP = $(BUILD_TARGET_DIR)/.target_cpu_flags
.PHONY: FORCE_TARGET_CPU_FLAGS
FORCE_TARGET_CPU_FLAGS:

$(TARGET_CPU_FLAGS_STAMP): FORCE_TARGET_CPU_FLAGS
	@mkdir -p $(dir $@)
	@printf '%s\n' '$(TARGET_CPU_FLAGS)' > $@.tmp
	@if ! cmp -s $@.tmp $@; then mv $@.tmp $@; else rm -f $@.tmp; fi

# Like CPU flags, target section flags are an input to every target object.
# Record even an empty override consistently so staged builds can switch
# between sectioned and unsectioned objects without a clean build.
TARGET_CODE_SECTION_FLAGS_STAMP = $(BUILD_TARGET_DIR)/.target_code_section_flags
.PHONY: FORCE_TARGET_CODE_SECTION_FLAGS
FORCE_TARGET_CODE_SECTION_FLAGS:

$(TARGET_CODE_SECTION_FLAGS_STAMP): FORCE_TARGET_CODE_SECTION_FLAGS
	@mkdir -p $(dir $@)
	@printf '%s\n' '$(TARGET_CODE_SECTION_FLAGS)' > $@.tmp
	@if ! cmp -s $@.tmp $@; then mv $@.tmp $@; else rm -f $@.tmp; fi

# Source files -- organized under src/ by category: audio/ (playback engine +
# format decoders/demuxers), network/ (wifi/bluetooth/dlna/remote-control/
# streaming), library/ (metadata/file browsing/playlists), hardware/ (device
# control), ui/ (gui/screens/assets/fonts), core/ (settings, subprocess,
# misc). app/main.c contains the application entry point.
CFLAGS += -Isonic
CFLAGS += $(EXTRA_CFLAGS)

APP_SRCS = src/app/main.c src/ui/application/gui.c src/ui/library/library_selection_snapshot.c src/ui/library/library_az_index.c src/ui/network/subsonic/gui_subsonic.c src/ui/network/subsonic/gui_subsonic_settings.c src/ui/network/subsonic/gui_subsonic_download.c src/ui/network/subsonic/gui_subsonic_connect.c src/ui/network/subsonic/gui_subsonic_actions.c src/ui/network/subsonic/gui_subsonic_browse.c src/ui/network/subsonic/gui_subsonic_sync.c src/ui/network/subsonic/gui_subsonic_views.c src/ui/network/subsonic/gui_subsonic_menu.c src/ui/network/subsonic/gui_subsonic_sections.c src/ui/network/subsonic/gui_subsonic_genres.c src/ui/network/subsonic/gui_subsonic_covers.c src/ui/network/subsonic/gui_subsonic_album.c src/ui/network/subsonic/gui_subsonic_album_cover.c src/ui/network/subsonic/gui_subsonic_cover_flow.c src/ui/settings/gui_settings.c src/ui/settings/gui_settings_music.c src/ui/settings/gui_settings_display.c src/ui/settings/gui_settings_power.c src/ui/settings/gui_settings_system.c src/ui/network/gui_network.c src/ui/appearance/gui_theme.c src/ui/shell/gui_notifications.c src/ui/library/browse/gui_library.c src/ui/library/browse/gui_library_files.c src/ui/library/browse/gui_library_now_playing.c src/ui/library/browse/gui_library_collections.c src/ui/library/browse/gui_favorite_albums.c src/ui/library/browse/gui_library_sd.c src/ui/library/browse/gui_library_usb_drive.c src/ui/library/browse/gui_library_artist.c src/ui/library/browse/gui_library_browse.c src/ui/library/browse/gui_all_songs_rating.c src/ui/library/browse/gui_album_rating.c src/ui/library/browse/gui_rating_lifecycle.c src/ui/library/browse/gui_library_group_songs.c src/ui/library/browse/gui_group_songs_rows.c src/ui/library/browse/gui_group_songs_edit.c src/ui/library/browse/gui_library_scan.c src/ui/player/screen/gui_queue.c src/ui/player/screen/gui_player.c src/ui/player/screen/gui_track_info.c src/ui/plugins/gui_plugins.c src/ui/shell/gui_shell.c src/ui/shell/gui_navigation.c src/ui/library/collections/gui_books.c src/ui/library/browse/gui_file_manager.c src/ui/library/browse/gui_image_view.c src/ui/text/rendering/gui_text_input.c src/ui/player/screen/gui_lyrics.c src/ui/shell/gui_reload.c src/audio/engine/audio.c src/audio/engine/audio_dr_impl.c src/audio/engine/audio_decoder_open.c src/audio/engine/audio_decoder_io.c src/audio/engine/audio_readahead.c src/audio/engine/audio_waveform.c src/audio/engine/audio_mp3_index.c src/audio/engine/audio_output_sink.c src/audio/engine/audio_volume.c src/library/browser/files/file_browser.c src/library/browser/files/file_browser_index.c src/library/browser/files/file_ops.c src/hardware/input/hw_buttons.c src/hardware/input/button_mapping.c src/hardware/input/input_device_utils.c src/library/metadata/parsing/metadata.c src/library/metadata/parsing/metadata_id3.c src/library/metadata/parsing/metadata_xiph_mp4.c src/library/metadata/parsing/metadata_iff.c src/library/metadata/scan/library_walk.c src/library/metadata/db/metadata_db.c src/core/persistence/settings.c src/core/ui/display/startup_splash.c src/core/system/lifecycle/screenshot.c src/core/system/runtime/app_version.c src/audio/decoders/aiff/aiff_decoder.c src/audio/decoders/dsd/dsd_filter.c src/audio/decoders/dsd/dsd_decoder.c src/audio/readers/sacd/sacd_reader.c src/audio/decoders/dst/dst_decoder.c src/library/sacd/sacd_iso.c src/audio/decoders/aac/aac_decoder.c src/audio/demux/mp4/mp4_demux.c src/audio/demux/caf/caf_demux.c src/audio/demux/ape/ape_demux.c src/audio/decoders/ape/ape_decoder.c src/audio/decoders/ape/ape_ffmpeg_core.c src/audio/effects/biquad_cookbook.c src/audio/effects/peq.c src/audio/effects/mseb.c src/audio/effects/soundstage.c src/audio/effects/soundstage_dsp.c src/audio/effects/soundstage_room.c src/audio/effects/soundstage_tail.c src/audio/effects/soundstage_run.c src/audio/timing/audio_tempo.c src/ui/assets/assets.c src/ui/widgets/builders/screen_builders.c src/ui/assets/cover_card_preview.c src/hardware/power/battery.c src/network/wifi/wifi_status.c src/network/security/ca_bundle.c src/network/http/client/http_conn.c src/network/http/client/http_client.c src/network/download/download.c src/core/files/file_integrity.c src/network/http/stream/http_stream.c src/network/http/stream/http_stream_file.c src/network/services/subsonic_client.c src/library/artwork/decode/cover_decode.c src/library/artwork/cache/image_thumb.c src/library/text/lyrics/lyrics.c src/audio/decoders/asf/asf_demux.c src/audio/decoders/wma/wma_decoder.c src/audio/decoders/wma/wma_setup.c src/audio/decoders/wma/wma_block.c src/audio/decoders/wma/wma_imdct.c src/audio/decoders/ogg/ogg_probe.c src/audio/decoders/ogg/opus_decoder.c src/audio/decoders/ogg/opusfile_alloc.c src/audio/decoders/wavpack/wavpack_decoder.c src/audio/decoders/caf/caf_decoder.c src/audio/decoders/vorbis/vorbis_decoder.c src/library/parsers/cue/cue_parser.c src/ui/text/rendering/fallback_font.c src/ui/text/rendering/gui_text_view.c \
src/core/process/subprocess.c src/network/wifi/wifi_control.c src/network/wifi/wifi_dhcp.c src/network/bluetooth/control/bluetooth_control.c src/network/bluetooth/control/bt_codec_policy.c src/network/bluetooth/control/bt_devices.c src/network/bluetooth/control/bt_control_daemon.c src/network/bluetooth/control/bt_output_watch.c src/network/bluetooth/control/bt_transport_info.c src/network/bluetooth/control/bt_source_volume.c src/network/bluetooth/control/bt_debug_capture.c src/network/bluetooth/control/bt_dac_info.c src/network/hiby/hiby_sys_server.c src/hardware/indicators/backlight.c src/network/remote/import/remote_import_files.c src/network/airplay/airplay_control.c src/network/airplay/airplay_bridge.c src/network/airplay/airplay_metadata.c src/hardware/device/headphone_status.c src/hardware/device/device_config.c src/hardware/indicators/led_control.c src/hardware/power/charge_limiter.c src/hardware/power/pmic_reg.c src/hardware/power/charge_boot.c src/core/system/lifecycle/idle_shutdown.c src/hardware/power/power_suspend.c src/core/text/text_reader.c src/hardware/usb/usb_mode_control.c src/hardware/usb/wireless_adb.c src/hardware/usb/usb_dac_bridge.c src/hardware/usb/usb_audio_output.c src/core/updates/firmware_update.c src/core/updates/player_update.c src/core/system/lifecycle/reboot_handoff.c src/library/playlists/playlist_files.c src/library/playlists/rating_writer.c src/network/firmware/firmware_ota.c src/network/store/plugins/plugin_store.c src/network/store/plugins/plugin_store_catalog.c src/network/store/plugins/plugin_store_card.c src/network/store/plugins/plugin_store_workers.c src/network/store/plugins/plugin_store_preview.c src/network/store/plugins/store_common.c src/network/store/catalog/emulator_store.c src/core/device/emulator_registry.c src/core/time/timezone_data.c src/core/time/timezone_apply.c src/core/device/hostname_apply.c src/network/services/dlna_control.c src/network/remote/control/remote_control.c src/network/remote/discovery/remote_control_discovery.c src/network/store/catalog/catalog_source_cache.c src/network/remote/discovery/remote_control_mdns.c src/plugins/manager/plugin_manager.c
APP_SRCS += src/core/persistence/native_audio_settings.c src/ui/settings/gui_native_audio.c src/ui/settings/gui_play_through.c
APP_SRCS += src/ui/assets/gui_image_dsc.c
APP_SRCS += src/plugins/manager/plugin_layout.c
APP_SRCS += src/plugins/manager/plugin_events.c
APP_SRCS += src/plugins/manager/plugin_list_screens.c
APP_SRCS += src/plugins/manager/plugin_registries.c
APP_SRCS += src/library/metadata/db/album_rating.c src/library/metadata/db/metadata_db_browse.c src/library/metadata/db/metadata_db_catalog.c src/library/metadata/db/metadata_db_library_lists.c
APP_SRCS += src/plugins/bindings/ui/plugin_ui_bindings.c
APP_SRCS += src/plugins/bindings/audio/plugin_playback_bindings.c
APP_SRCS += src/plugins/bindings/audio/plugin_soundstage_bindings.c
APP_SRCS += src/plugins/bindings/io/plugin_file_bindings.c
APP_SRCS += src/plugins/bindings/io/plugin_system_bindings.c
APP_SRCS += src/plugins/manager/plugin_scan.c
APP_SRCS += src/network/http/stream/icy_metadata.c
APP_SRCS += src/plugins/manager/plugin_call.c
APP_SRCS += src/ui/settings/setup/gui_setup.c src/ui/settings/setup/gui_setup_plugins.c src/ui/appearance/brand_marks.c src/core/time/timezone_location.c
APP_SRCS += src/ui/settings/gui_about_info.c
APP_SRCS += src/ui/plugins/gui_plugin_library.c
APP_SRCS += src/ui/application/gui_screen_off_memory.c
APP_SRCS += src/ui/application/gui_screen_power.c src/ui/application/gui_control_poll.c
APP_SRCS += src/ui/settings/controls/gui_external_controls.c
APP_SRCS += src/ui/plugins/manage/gui_plugin_order_editor.c
APP_SRCS += src/ui/player/settings/gui_equalizer.c
APP_SRCS += src/ui/home/gui_home.c src/ui/home/home_background.c
APP_SRCS += src/ui/widgets/builders/screen_builders_header.c src/ui/widgets/builders/screen_builders_rows.c src/ui/widgets/builders/screen_builders_menus.c src/ui/widgets/builders/screen_builders_overlays.c src/ui/widgets/builders/screen_builders_setting_slider.c src/ui/widgets/builders/screen_builders_fill_slider.c
APP_SRCS += src/network/radio/aic_radio.c src/network/radio/aic_radio_policy.c
APP_SRCS += src/ui/updates/gui_updates.c
APP_SRCS += src/ui/updates/gui_update_notify.c
APP_SRCS += src/ui/appearance/gui_accent.c src/ui/appearance/gui_color_picker.c
APP_SRCS += src/ui/widgets/controls/star_rating.c src/ui/widgets/controls/star_rating_icons.c src/ui/widgets/controls/gui_rating_popup.c
APP_SRCS += src/ui/appearance/fonts/gui_custom_font.c src/ui/widgets/lists/compact_list.c
APP_SRCS += src/ui/settings/display/gui_display_timing_settings.c src/ui/settings/controls/gui_time_settings.c src/library/metadata/isolation/metadata_isolation.c
APP_SRCS += src/ui/settings/input/gui_button_mapping.c src/ui/settings/controls/gui_volume_settings.c src/ui/settings/controls/gui_shell_settings.c src/ui/settings/controls/gui_setting_switches.c
APP_SRCS += src/ui/shell/gui_shell_drawer.c
APP_SRCS += src/ui/shell/gui_shell_drawer_build.c
APP_SRCS += src/ui/shell/gui_shell_drawer_motion.c
APP_SRCS += src/ui/shell/gui_shell_topbar.c
APP_SRCS += src/ui/shell/gui_shell_topbar_layout.c
APP_SRCS += src/ui/shell/gui_shell_bluetooth.c
APP_SRCS += src/ui/shell/gui_shell_bt_dac_session.c src/ui/shell/gui_shell_usb_dac_session.c
APP_SRCS += src/ui/shell/gui_shell_wifi.c
APP_SRCS += src/ui/shell/gui_shell_gestures.c
APP_SRCS += src/ui/shell/gui_shell_swipes.c
APP_SRCS += src/ui/player/lyrics/player_inline_lyrics.c src/library/artwork/decode/library_album_art_decode.c src/library/artwork/decode/library_artist_art.c src/plugins/bindings/ui/plugin_info_bindings.c src/plugins/bindings/library/plugin_library_bindings.c
APP_SRCS += src/library/artwork/albumart/albumart_info.c
APP_SRCS += src/core/persistence/settings_registry.c src/core/persistence/settings_reg_audio.c src/core/persistence/settings_reg_device.c
APP_SRCS += src/network/remote/control/remote_plugins.c src/network/remote/control/remote_plugin_store.c src/ui/plugins/manage/gui_remote_plugins.c src/ui/plugins/manage/gui_remote_plugin_images.c
APP_SRCS += src/network/remote/control/remote_settings.c src/network/remote/control/remote_settings_json.c src/ui/settings/controls/gui_remote_settings.c
APP_SRCS += src/network/remote/control/remote_control_state.c src/network/remote/control/remote_http.c src/network/remote/control/remote_catalog.c src/network/remote/control/remote_library.c src/network/remote/control/remote_playlists.c src/network/remote/control/remote_reply.c
APP_SRCS += src/ui/settings/power/gui_power_hub.c src/ui/player/transport/player_seek_input.c src/plugins/bindings/audio/plugin_equalizer_bindings.c
APP_SRCS += src/plugins/bindings/io/plugin_http_bindings.c src/plugins/lua/plugin_lua_runtime.c
APP_SRCS += src/library/metadata/scan/library_scan.c src/ui/player/artwork/player_artwork_jobs.c src/ui/player/artwork/player_stream_cover.c src/ui/player/artwork/player_artwork_cache.c
APP_SRCS += src/plugins/bindings/ui/plugin_text_view_bindings.c src/ui/player/queue/player_queue_storage.c
APP_SRCS += src/plugins/bindings/io/plugin_archive_bindings.c
APP_SRCS += src/ui/library/library_thumbnails.c src/ui/library/library_thumbnails_cache.c src/ui/library/library_thumbnails_lazy.c src/ui/library/library_thumbnails_warmer.c src/ui/library/library_thumbnails_warm_artists.c src/ui/library/library_thumbnails_prewarm.c src/ui/library/library_thumbnail_placeholder.c
APP_SRCS += src/ui/library/library_search.c
APP_SRCS += src/network/bluetooth/headset/headset.c src/network/bluetooth/headset/transport.c src/network/bluetooth/galaxy/galaxy.c src/network/bluetooth/airpods/airpods.c src/plugins/bindings/io/plugin_headset_bindings.c
APP_SRCS += src/ui/network/gui_network_wifi.c src/ui/network/gui_network_wifi_screen.c src/ui/network/gui_network_bt.c src/ui/network/gui_network_pairing.c src/ui/network/gui_network_receivers.c src/ui/network/gui_network_bt_dac.c src/ui/network/gui_network_dac_screen.c src/ui/network/gui_network_usb_dac.c src/ui/network/gui_network_usb.c src/ui/network/gui_network_services.c src/ui/network/gui_network_choice.c
APP_SRCS += src/ui/player/queue/player_queue_model.c src/ui/player/queue/player_queue_resume.c src/ui/player/queue/resume_crash_guard.c src/ui/player/queue/player_queue_controller.c src/ui/player/queue/player_queue_remote.c
APP_SRCS += src/ui/player/transport/player_playback.c src/ui/player/screen/gui_player_metadata.c src/ui/player/screen/gui_player_track_source.c src/ui/player/screen/gui_player_more_menu.c src/ui/player/layout/player_count_row.c
APP_SRCS += src/ui/library/browse/gui_folder_actions.c src/ui/library/playlists/gui_playlists.c src/ui/library/playlists/gui_playlist_target.c
APP_SRCS += src/ui/player/lyrics/lyrics_layout.c src/ui/effects/transition_compositor.c src/ui/effects/frosted_glass.c src/ui/effects/dithered_gradient.c src/ui/effects/artwork_scrim.c src/ui/input/hw_volume_coalesce.c src/ui/library/browse/gui_list_reorder.c src/ui/library/browse/gui_album_header.c src/ui/library/browse/gui_album_probe.c src/ui/library/browse/gui_album_facts.c src/ui/library/browse/gui_album_cover.c src/ui/library/browse/gui_album_view.c
APP_SRCS += src/ui/plugins/plugin_control_dashboard.c
APP_SRCS += src/ui/plugins/plugin_status.c
APP_SRCS += src/ui/library/browse/gui_artist_data.c src/ui/library/browse/gui_artist_page.c src/ui/library/browse/gui_page_durations.c src/ui/library/browse/gui_library_async.c src/ui/widgets/builders/gui_play_bar.c
APP_SRCS += src/library/metadata/durations/duration_cache.c src/library/metadata/durations/duration_cache_merge.c src/library/metadata/durations/duration_cache_file.c src/library/metadata/durations/duration_lookup.c src/library/metadata/durations/duration_prune.c
APP_SRCS += src/ui/diagnostics/ui_frame_trace.c src/ui/diagnostics/ui_draw_trace.c src/ui/diagnostics/ui_blit_verify.c src/ui/widgets/lists/scroll_blit.c src/ui/diagnostics/ui_snapshot_prefetch.c
APP_SRCS += src/core/ui/display/ui_wake.c src/core/themes/ui_customization.c src/library/artwork/cache/cover_raster_cache.c src/library/workers/track_metadata_worker.c src/library/artwork/prefetch/player_cover_prefetch.c
APP_SRCS += src/core/updates/firmware_image.c
APP_SRCS += src/core/system/logging/boot_trace.c
APP_SRCS += src/core/device/app_registry.c src/core/device/app_approval.c src/core/process/app_session.c
APP_SRCS += src/plugins/storage/plugin_reserved_dirs.c src/plugins/bindings/io/plugin_apps_bindings.c src/ui/plugins/apps/gui_apps.c
APP_SRCS += src/core/updates/player_install.c src/bootloader/scan/scanner.c src/bootloader/selector/ui/controller/selector_request.c src/bootloader/install/internal_storage.c
APP_SRCS += src/ui/text/fonts/ui_fonts.c
APP_SRCS += src/core/storage/sd_fsck.c src/core/storage/sd_fsck_run.c src/core/storage/usb_drive.c src/core/storage/storage_roots.c
APP_SRCS += src/plugins/json/plugin_json.c src/plugins/storage/plugin_storage.c src/plugins/lifecycle/plugin_disabled_list.c
APP_SRCS += src/ui/plugins/manage/gui_plugin_manage.c src/ui/plugins/manage/gui_plugin_store.c src/ui/plugins/emulators/gui_emulators.c src/core/process/audio_route_env.c src/ui/plugins/external_session_audio.c src/ui/plugins/emulators/gui_emulator_store.c src/ui/settings/lock/gui_lock_screen.c
APP_SRCS += src/core/themes/theme_file.c src/ui/appearance/gui_themes.c
APP_SRCS += src/core/themes/theme_file_values.c src/network/http/url/http_url.c
APP_SRCS += src/library/remote/remote_track.c
APP_SRCS += src/library/playlists/queue_resume.c
APP_SRCS += src/audio/probe/track_probe.c
APP_SRCS += src/library/tagcache/core/tagcache_storage.c src/library/tagcache/core/tagcache_numeric.c src/library/tagcache/core/tagcache_scan.c
APP_SRCS += src/library/tagcache/core/tagcache_commit.c src/library/tagcache/core/tagcache_snapshot.c src/library/tagcache/reader/tagcache_reader.c
APP_SRCS += src/library/metadata/scan/library_scan_tags.c src/library/artwork/albumart/albumart.c src/library/tagcache/core/tagcache.c src/library/browser/paths/path_cache.c src/library/remote/remote_state.c src/library/remote/subsonic/subsonic_saved_servers.c src/library/remote/subsonic/subsonic_cache.c src/library/remote/subsonic/subsonic_refresh.c src/library/remote/subsonic/subsonic_covers.c src/library/artwork/coordinator/artwork_coordinator.c
APP_SRCS += src/library/artwork/coordinator/artwork_memory.c src/library/artwork/coordinator/artwork_failure_cache.c
APP_SRCS += src/core/device/device_info.c src/core/text/utf8_util.c src/core/system/runtime/app_clock.c src/core/system/logging/db_log.c src/core/system/logging/crash_log_sync.c src/core/persistence/boot_marker.c src/core/text/zip_reader.c src/core/ui/web/html_blocks.c
APP_SRCS += src/ui/library/library_az_table.c
APP_SRCS += src/ui/input/gesture_detector.c src/ui/input/touch_feel.c
APP_SRCS += src/ui/text/i18n/i18n.c src/ui/text/i18n/i18n_catalog.c $(wildcard src/ui/text/i18n/i18n_catalog_*.c)
APP_SRCS += src/ui/player/layout/player_layouts.c src/ui/player/layout/player_layout_builtin.c src/ui/player/layout/layout_crash_guard.c
APP_SRCS += src/ui/player/transport/player_volume_popup.c src/ui/player/transport/player_transport_images.c src/ui/player/artwork/player_artwork_pixels.c
APP_SRCS += src/ui/player/transport/player_seekbar.c src/audio/visualization/waveform.c
APP_SRCS += src/ui/player/artwork/player_cover_fade.c src/ui/player/artwork/player_backdrop.c src/ui/player/artwork/player_cover.c src/ui/player/artwork/player_lyrics_backdrop.c src/ui/player/lyrics/player_timeline_labels.c
APP_SRCS += src/network/bluetooth/control/bt_ssc_policy.c src/core/persistence/bt_ssc_settings.c src/network/bluetooth/control/bt_rc_trust.c src/core/persistence/bt_rc_trust_settings.c
APP_SRCS += src/network/bluetooth/reconnect/bluetooth_reconnect.c src/network/bluetooth/media/bt_cover_art.c
APP_SRCS += $(wildcard src/ui/widgets/cover_flow/*.c)
APP_SRCS += src/ui/network/subsonic/gui_subsonic_artist.c src/ui/network/subsonic/gui_subsonic_artist_summary.c
APP_CXX_SRCS = src/audio/decoders/alac/alac_decoder.cpp
LVGL_SRCS = $(sort $(shell find $(LVGL_DIR)/src -type f -name '*.c'))
# LVGL 9.5 dropped the XML engine; v9.4.0's is vendored (see
# licenses/vendor/lv_xml-NOTICE.md). The expat *_impl/*_ns files are #included by
# xmltok.c, so they are not compiled on their own (lv_xml_test.c, which needs
# LV_USE_TEST, is not part of the vendored copy).
LV_XML_DIR = third_party/lv_xml
LV_XML_SRCS = $(sort $(filter-out %/lv_xml_test.c %/xmltok_impl.c %/xmltok_ns.c, \
                $(shell find $(LV_XML_DIR)/src -type f -name '*.c')))
# The vendored sources include LVGL internals by 9.4 relative paths
# ("../../misc/lv_types.h", "../../../lvgl.h", "../../lv_conf_internal.h").
# Files the shims under third_party/lv_xml/src do not provide resolve through
# this directory: two levels below lvgl/src, so those paths land on the real
# 9.5 headers without editing upstream files.
LV_XML_INC = -I$(LVGL_DIR)/src/others/translation
LV_XML_CFLAGS = -Os $(LV_XML_INC)
# The one application file that includes the vendored XML headers needs the
# same include directory.
$(BUILD_HOST_DIR)/ui/player/layout/player_layouts.o: HOST_CFLAGS += $(LV_XML_INC)
$(BUILD_TARGET_DIR)/ui/player/layout/player_layouts.o: TARGET_CFLAGS += $(LV_XML_INC)
TINYALSA_SRCS = $(sort $(shell find $(TINYALSA_DIR)/src -type f -name '*.c'))
FAAD2_SRCS = $(sort $(shell find $(FAAD2_DIR)/libfaad -type f -name '*.c'))
# Decoder-only ALAC sources (the repo also ships an encoder we don't need)
ALAC_C_SRCS = $(ALAC_DIR)/codec/ag_dec.c $(ALAC_DIR)/codec/dp_dec.c $(ALAC_DIR)/codec/matrix_dec.c \
              $(ALAC_DIR)/codec/ALACBitUtilities.c $(ALAC_DIR)/codec/EndianPortable.c
ALAC_CXX_SRCS = $(ALAC_DIR)/codec/ALACDecoder.cpp
# Use Xiph's source manifests so fixed/float codec builds stay consistent.
include $(OPUS_DIR)/opus_sources.mk
include $(OPUS_DIR)/celt_sources.mk
include $(OPUS_DIR)/silk_sources.mk
OPUS_BASE_SRCS = $(addprefix $(OPUS_DIR)/,$(OPUS_SOURCES) $(OPUS_SOURCES_FLOAT) $(CELT_SOURCES) $(SILK_SOURCES))
OPUS_SRCS = $(OPUS_BASE_SRCS) $(addprefix $(OPUS_DIR)/,$(SILK_SOURCES_FLOAT))
TARGET_OPUS_SRCS = $(OPUS_BASE_SRCS) $(addprefix $(OPUS_DIR)/,$(SILK_SOURCES_FIXED))
OGG_SRCS = $(OGG_DIR)/src/bitwise.c $(OGG_DIR)/src/framing.c
OPUSFILE_SRCS = $(addprefix $(OPUSFILE_DIR)/src/,info.c internal.c opusfile.c stream.c)
MBEDTLS_SRCS = $(sort $(shell find $(MBEDTLS_DIR)/library -type f -name '*.c'))
CJSON_SRCS = $(CJSON_DIR)/cJSON.c
# stb_vorbis.c is its own complete translation unit (the real implementation,
# compiled exactly once here); stb_vorbis.h is a header-only shim other .c
# files include instead -- see that file's own comment.
STB_VORBIS_SRCS = $(STB_VORBIS_DIR)/stb_vorbis.c
# IJG library sources for JPEG decode and encode -- no cjpeg/djpeg/jpegtran
# front ends,
# no rd*/wr*.c non-JPEG format converters (BMP/GIF/PPM/Targa, cjpeg/djpeg's
# own file-format glue, unused here), no jmemansi.c/jmemname.c/jmemdos.c/
# jmemmac.c (temp-file-backed allocators -- jmemnobs.c is the ONLY one
# linked in: a JPEG decode must never spill to SD-card storage). v9 unified
# progressive Huffman decoding into jdhuff.c itself (no separate jdphuff.c
# exists in this release) and replaced the old fixed 1/2/1/4/1/8-only IDCT
# reduction scheme with jddctmgr.c's own flexible arbitrary-ratio DCT
# scaling (no separate jidctred.c exists either) -- confirmed directly
# against this checkout's real file list, not assumed from older IJG
# versions. jdarith.c decodes arithmetic-coded covers (SOF9/SOF10).
# jidctfst.c/jidctflt.c and jquant1.c/jquant2.c are still required at LINK
# time even though this app only ever selects JDCT_ISLOW (jidctint.c) and
# JCS_RGB/JCS_CMYK (no quantization) at runtime: jddctmgr.c/jdmaster.c/
# jdtrans.c reference jpeg_idct_ifast/jpeg_idct_float/jinit_1pass_quantizer/
# jinit_2pass_quantizer unconditionally as C symbols regardless of which
# runtime branch actually executes -- confirmed via a real link failure, not
# guessed. This matches how every real IJG decoder-
# build links these decoder and encoder files; cjpeg itself also needs the
# excluded front ends and image-format converters.
JPEG_SRCS = $(addprefix $(JPEG_DIR)/, jcapimin.c jcapistd.c jcarith.c jccoefct.c jccolor.c \
              jcdctmgr.c jchuff.c jcinit.c jcmainct.c jcmarker.c jcmaster.c jcparam.c \
              jcprepct.c jcsample.c jdapimin.c jdapistd.c jdatasrc.c jdcoefct.c jdcolor.c \
              jddctmgr.c jdhuff.c jdinput.c jdmainct.c jdmarker.c jdmaster.c jdmerge.c \
              jdpostct.c jdsample.c jdtrans.c jdarith.c jaricom.c jcomapi.c jerror.c jmemmgr.c jmemnobs.c \
              jutils.c jidctint.c jidctfst.c jidctflt.c jfdctint.c jfdctfst.c jfdctflt.c jquant1.c jquant2.c)
# Library sources only (verified against this checkout's own doc/readme.html
# file list) -- excludes lua.c/luac.c, the standalone interpreter/compiler
# CLI mains, since this is an embedded library build.
LUA_SRCS = $(addprefix $(LUA_DIR)/src/, lapi.c lcode.c lctype.c ldebug.c ldo.c ldump.c lfunc.c lgc.c \
             llex.c lmem.c lobject.c lopcodes.c lparser.c lstate.c lstring.c ltable.c ltm.c lundump.c \
             lvm.c lzio.c lauxlib.c lbaselib.c lcorolib.c ldblib.c liolib.c lmathlib.c loadlib.c \
             loslib.c lstrlib.c ltablib.c lutf8lib.c linit.c)
# Excludes (all confirmed via a real link+run test on the actual device
# before wiring this in): Windows/WinCE sources (irrelevant, this is
# Linux-only), dbus-server*.c (DBusServer is for LISTENING for incoming
# connections -- what dbus-daemon itself does; this app is purely a
# CLIENT of the already-running system bus, registering an object on an
# existing connection, never accepting one), dbus-spawn-unix.c (service
# activation -- this app never launches a D-Bus service on demand),
# dbus-test*.c (libdbus's own test harness), dbus-uuidgen.c (the
# `dbus-uuidgen` command-line tool's own main(), not library code),
# dbus-pollable-set-epoll.c (using the plain poll()-based variant instead,
# see dbus_vendor_config/config.h -- one less file, no scale need for
# epoll's advantage over poll() for this app's handful of fds),
# dbus-message-util.c (fuzzing/test helper, not needed at runtime).
DBUS_SRCS = $(filter-out %-win.c %-win32.c %wince-glue.c $(DBUS_DIR)/dbus/dbus-server%.c \
              $(DBUS_DIR)/dbus/dbus-spawn-unix.c $(DBUS_DIR)/dbus/dbus-test%.c \
              $(DBUS_DIR)/dbus/dbus-uuidgen.c $(DBUS_DIR)/dbus/dbus-pollable-set-epoll.c \
              $(DBUS_DIR)/dbus/dbus-message-util.c, \
              $(sort $(shell find $(DBUS_DIR)/dbus -maxdepth 1 -name '*.c')))
# bt_media_player.c (AVRCP transport-button service, see the DBUS_DIR
# section above) needs libdbus, so it's target-only -- not part of
# APP_SRCS (shared with the host simulator build, which has no Bluetooth
# stack to talk to anyway). Its call sites in gui.c/bt_control_daemon.c
# are guarded with #ifndef HOST_BUILD for the same reason audio.c's own
# Bluetooth-output code is.
TARGET_ONLY_APP_SRCS = src/network/bluetooth/media/bt_dac_transport.c src/network/bluetooth/media/bt_media_player.c src/network/bluetooth/media/bt_remote_control.c src/network/bluetooth/control/bt_adapter_query.c src/network/bluetooth/control/bt_pairing_agent.c src/network/bluetooth/control/bt_pairing_prompt.c src/network/bluetooth/control/bt_dbus_util.c src/network/bluetooth/control/bt_link_key_watch.c src/audio/output/audio_output.c src/audio/output/usb_dsd_output.c
TARGET_ONLY_APP_SRCS += src/core/math/fast_lrintf.c src/core/system/runtime/code_lock.c
# Target-only (see TARGET_CFLAGS's own comment on why): provides
# backtrace()/backtrace_symbols_fd() for main.c's SIGSEGV handler on musl,
# which has no execinfo.h/backtrace() of its own.
LIBEXECINFO_SRCS = $(LIBEXECINFO_DIR)/execinfo.c $(LIBEXECINFO_DIR)/stacktraverse.c

# Object files
HOST_OBJS = $(BUILD_HOST_DIR)/sonic/sonic.o $(APP_SRCS:src/%.c=$(BUILD_HOST_DIR)/%.o) $(APP_CXX_SRCS:src/%.cpp=$(BUILD_HOST_DIR)/%.o) \
            $(LVGL_SRCS:$(LVGL_DIR)/%.c=$(BUILD_HOST_DIR)/lvgl/%.o) $(LV_XML_SRCS:$(LV_XML_DIR)/%.c=$(BUILD_HOST_DIR)/lv_xml/%.o) $(FAAD2_SRCS:$(FAAD2_DIR)/libfaad/%.c=$(BUILD_HOST_DIR)/faad2/%.o) \
            $(ALAC_C_SRCS:$(ALAC_DIR)/codec/%.c=$(BUILD_HOST_DIR)/alac/%.o) $(ALAC_CXX_SRCS:$(ALAC_DIR)/codec/%.cpp=$(BUILD_HOST_DIR)/alac/%.o) \
            $(MBEDTLS_SRCS:$(MBEDTLS_DIR)/library/%.c=$(BUILD_HOST_DIR)/mbedtls/%.o) $(CJSON_SRCS:$(CJSON_DIR)/%.c=$(BUILD_HOST_DIR)/cjson/%.o) \
            $(OPUS_SRCS:$(OPUS_DIR)/%.c=$(BUILD_HOST_DIR)/opus/%.o) \
            $(OGG_SRCS:$(OGG_DIR)/src/%.c=$(BUILD_HOST_DIR)/libogg/%.o) \
            $(OPUSFILE_SRCS:$(OPUSFILE_DIR)/src/%.c=$(BUILD_HOST_DIR)/opusfile/%.o) \
            $(STB_VORBIS_SRCS:$(STB_VORBIS_DIR)/%.c=$(BUILD_HOST_DIR)/stb_vorbis/%.o) \
            $(LUA_SRCS:$(LUA_DIR)/src/%.c=$(BUILD_HOST_DIR)/lua/%.o) \
            $(JPEG_SRCS:$(JPEG_DIR)/%.c=$(BUILD_HOST_DIR)/jpeg/%.o) \
            $(TINFL_SRCS:$(TINFL_DIR)/%.c=$(BUILD_HOST_DIR)/tinfl/%.o)
TARGET_OBJS = $(BUILD_TARGET_DIR)/sonic/sonic.o $(APP_SRCS:src/%.c=$(BUILD_TARGET_DIR)/%.o) $(APP_CXX_SRCS:src/%.cpp=$(BUILD_TARGET_DIR)/%.o) \
              $(TARGET_ONLY_APP_SRCS:src/%.c=$(BUILD_TARGET_DIR)/%.o) \
              $(LVGL_SRCS:$(LVGL_DIR)/%.c=$(BUILD_TARGET_DIR)/lvgl/%.o) $(LV_XML_SRCS:$(LV_XML_DIR)/%.c=$(BUILD_TARGET_DIR)/lv_xml/%.o) $(TINYALSA_SRCS:$(TINYALSA_DIR)/%.c=$(BUILD_TARGET_DIR)/tinyalsa/%.o) \
              $(FAAD2_SRCS:$(FAAD2_DIR)/libfaad/%.c=$(BUILD_TARGET_DIR)/faad2/%.o) \
              $(ALAC_C_SRCS:$(ALAC_DIR)/codec/%.c=$(BUILD_TARGET_DIR)/alac/%.o) $(ALAC_CXX_SRCS:$(ALAC_DIR)/codec/%.cpp=$(BUILD_TARGET_DIR)/alac/%.o) \
              $(MBEDTLS_SRCS:$(MBEDTLS_DIR)/library/%.c=$(BUILD_TARGET_DIR)/mbedtls/%.o) $(CJSON_SRCS:$(CJSON_DIR)/%.c=$(BUILD_TARGET_DIR)/cjson/%.o) \
              $(DBUS_SRCS:$(DBUS_DIR)/dbus/%.c=$(BUILD_TARGET_DIR)/dbus/%.o) \
              $(TARGET_OPUS_SRCS:$(OPUS_DIR)/%.c=$(BUILD_TARGET_DIR)/opus/%.o) \
            $(OGG_SRCS:$(OGG_DIR)/src/%.c=$(BUILD_TARGET_DIR)/libogg/%.o) \
            $(OPUSFILE_SRCS:$(OPUSFILE_DIR)/src/%.c=$(BUILD_TARGET_DIR)/opusfile/%.o) \
              $(STB_VORBIS_SRCS:$(STB_VORBIS_DIR)/%.c=$(BUILD_TARGET_DIR)/stb_vorbis/%.o) \
              $(LUA_SRCS:$(LUA_DIR)/src/%.c=$(BUILD_TARGET_DIR)/lua/%.o) \
              $(LIBEXECINFO_SRCS:$(LIBEXECINFO_DIR)/%.c=$(BUILD_TARGET_DIR)/libexecinfo/%.o) \
              $(JPEG_SRCS:$(JPEG_DIR)/%.c=$(BUILD_TARGET_DIR)/jpeg/%.o) \
              $(TINFL_SRCS:$(TINFL_DIR)/%.c=$(BUILD_TARGET_DIR)/tinfl/%.o)

# Make flag changes invalidate every target object, including vendor rules
# whose compiler flags are assembled separately from TARGET_CFLAGS.
$(TARGET_OBJS): $(TARGET_CODE_SECTION_FLAGS_STAMP)

# Use upstream configuration for these libraries, including libsndfile's
# built-in CAF/ALAC support. No firmware shared libraries are loaded.
AUDIO_VENDOR_OPTIONS = -DCMAKE_POLICY_VERSION_MINIMUM=3.5 -DBUILD_SHARED_LIBS=OFF -DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Release
WAVPACK_OPTIONS = $(AUDIO_VENDOR_OPTIONS) -DWAVPACK_ENABLE_ASM=OFF -DWAVPACK_ENABLE_DSD=ON -DWAVPACK_ENABLE_LIBCRYPTO=OFF -DWAVPACK_BUILD_PROGRAMS=OFF -DWAVPACK_BUILD_DOCS=OFF
SNDFILE_OPTIONS = $(AUDIO_VENDOR_OPTIONS) -DENABLE_EXTERNAL_LIBS=OFF -DENABLE_MPEG=OFF -DBUILD_PROGRAMS=OFF -DBUILD_EXAMPLES=OFF
HOST_AUDIO_LIBS = $(BUILD_HOST_DIR)/libwavpack/libwavpack.a $(BUILD_HOST_DIR)/libsndfile/libsndfile.a
TARGET_AUDIO_LIBS = $(BUILD_TARGET_DIR)/libwavpack/libwavpack.a $(BUILD_TARGET_DIR)/libsndfile/libsndfile.a

.PHONY: FORCE_AUDIO_VENDOR_CONFIG
FORCE_AUDIO_VENDOR_CONFIG:
$(BUILD_HOST_DIR)/.audio_vendor_config: FORCE_AUDIO_VENDOR_CONFIG
	@mkdir -p $(dir $@)
	@printf '%s\n' '$(CC) $(WAVPACK_OPTIONS) $(SNDFILE_OPTIONS)' > $@.tmp
	@cmp -s $@.tmp $@ && rm $@.tmp || mv $@.tmp $@
$(BUILD_TARGET_DIR)/.audio_vendor_config: FORCE_AUDIO_VENDOR_CONFIG
	@mkdir -p $(dir $@)
	@printf '%s\n' '$(CROSS_CC) $(TARGET_CPU_FLAGS) $(TARGET_CODE_SECTION_FLAGS) $(WAVPACK_OPTIONS) $(SNDFILE_OPTIONS)' > $@.tmp
	@cmp -s $@.tmp $@ && rm $@.tmp || mv $@.tmp $@

$(BUILD_HOST_DIR)/libwavpack/libwavpack.a: $(BUILD_HOST_DIR)/.audio_vendor_config $(WAVPACK_DIR)/CMakeLists.txt $(WAVPACK_CMAKE_STAMP)
	cmake -S $(WAVPACK_DIR) -B $(dir $@) $(WAVPACK_OPTIONS) -DCMAKE_C_COMPILER=$(CC)
	+cmake --build $(dir $@) --target wavpack
$(BUILD_HOST_DIR)/libsndfile/libsndfile.a: $(BUILD_HOST_DIR)/.audio_vendor_config $(SNDFILE_DIR)/CMakeLists.txt $(SNDFILE_CMAKE_STAMP)
	cmake -S $(SNDFILE_DIR) -B $(dir $@) $(SNDFILE_OPTIONS) -DCMAKE_C_COMPILER=$(CC)
	+cmake --build $(dir $@) --target sndfile
$(BUILD_TARGET_DIR)/libwavpack/libwavpack.a: $(BUILD_TARGET_DIR)/.audio_vendor_config $(WAVPACK_DIR)/CMakeLists.txt $(WAVPACK_CMAKE_STAMP)
	cmake -S $(WAVPACK_DIR) -B $(dir $@) $(WAVPACK_OPTIONS) -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=mipsel -DCMAKE_C_COMPILER=$(CROSS_CC) -DCMAKE_C_FLAGS='$(TARGET_CPU_FLAGS) $(TARGET_CODE_SECTION_FLAGS)'
	+cmake --build $(dir $@) --target wavpack
$(BUILD_TARGET_DIR)/libsndfile/libsndfile.a: $(BUILD_TARGET_DIR)/.audio_vendor_config $(SNDFILE_DIR)/CMakeLists.txt $(SNDFILE_CMAKE_STAMP)
	cmake -S $(SNDFILE_DIR) -B $(dir $@) $(SNDFILE_OPTIONS) -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=mipsel -DCMAKE_C_COMPILER=$(CROSS_CC) -DCMAKE_C_FLAGS='$(TARGET_CPU_FLAGS) $(TARGET_CODE_SECTION_FLAGS)'
	+cmake --build $(dir $@) --target sndfile

# BOARD_SCREEN_WIDTH is 480 on r1/r3proii and 320 on r3ii_2025. The
# standalone R3II 2025 loader has no Rockbox row, so it also drops that
# banner array.
ifeq ($(BOARD),r3ii_2025)
SELECTOR_LOGO_SRCS = src/bootloader/selector/assets/logos/selector_logos.c \
	src/bootloader/selector/assets/logos/selector_logos_wordmark_320.c
SELECTOR_ICON_SRCS = src/bootloader/selector/assets/icons/selector_icons.c \
	src/bootloader/selector/assets/icons/selector_icons_utilities_320.c \
	src/bootloader/selector/assets/icons/selector_icons_nav.c \
	src/bootloader/selector/assets/icons/selector_icons_tools.c
else ifeq ($(BOARD),tempotec_v1)
SELECTOR_LOGO_SRCS = src/bootloader/selector/assets/logos/selector_logos.c \
	src/bootloader/selector/assets/logos/selector_logos_wordmark_320.c \
	src/bootloader/selector/assets/logos/selector_logos_rockbox_320.c
SELECTOR_ICON_SRCS = src/bootloader/selector/assets/icons/selector_icons.c \
	src/bootloader/selector/assets/icons/selector_icons_utilities_320.c \
	src/bootloader/selector/assets/icons/selector_icons_nav.c \
	src/bootloader/selector/assets/icons/selector_icons_tools.c
else
SELECTOR_LOGO_SRCS = src/bootloader/selector/assets/logos/selector_logos.c \
	src/bootloader/selector/assets/logos/selector_logos_wordmark_480.c \
	src/bootloader/selector/assets/logos/selector_logos_rockbox_480.c
SELECTOR_ICON_SRCS = src/bootloader/selector/assets/icons/selector_icons.c \
	src/bootloader/selector/assets/icons/selector_icons_utilities_480.c \
	src/bootloader/selector/assets/icons/selector_icons_nav.c \
	src/bootloader/selector/assets/icons/selector_icons_tools.c
endif
# The output binaries share one name across variants, so a variant switch must
# also force a relink even though the (separate) object dirs look up to date.
# Each binary has a stamp holding the variant it was last linked for; it is
# rewritten only when the variant differs, so an unchanged build never relinks.
HOST_VARIANT_STAMP = .$(HOST_BIN).variant
TARGET_VARIANT_STAMP = .$(TARGET_BIN).variant
$(HOST_VARIANT_STAMP) $(TARGET_VARIANT_STAMP): FORCE_VARIANT
	@test "$$(cat $@ 2>/dev/null)" = '$(BUILD_VARIANT)' || printf '%s\n' '$(BUILD_VARIANT)' > $@
.PHONY: FORCE_VARIANT
FORCE_VARIANT:

.PHONY: all host target release bootloader clean FORCE_VERSION

# Default target builds the host player.
all: host

# Build for host (Arch Linux PC)
host: $(HOST_BIN)

$(HOST_BIN): $(HOST_OBJS) $(HOST_AUDIO_LIBS) $(HOST_VARIANT_STAMP)
	$(CXX) -o $@ $(HOST_OBJS) $(HOST_AUDIO_LIBS) $(HOST_LDFLAGS)
	@echo "Host build complete: Run './$(HOST_BIN)' to start the simulator."

# See LVGL_PATCH's own comment further up for why this exists. Depends on
# the two fbdev source files themselves (so editing/reverting either one
# by hand invalidates the stamp via a normal newer-than-target check) and
# on the tracked patch file (so a future change to the patch itself also
# invalidates it), not just on $(LVGL_DIR) existing.
$(LVGL_PATCH_STAMP): $(LVGL_FBDEV_C) $(LVGL_FBDEV_H) $(LVGL_PATCH) \
                     $(LVGL_TINY_TTF) $(LVGL_TJPGDCNF) $(LVGL_LRU_RB) $(LVGL_LODEPNG) $(LVGL_OBJ_POS) $(LVGL_DRAW_IMAGE) $(LVGL_SW_TRANSFORM) $(LVGL_RUNTIME_FIXES_PATCH) $(LVGL_UI_PERF_TRACE_PATCH) $(LVGL_SCROLL_BLIT_PATCH) $(LVGL_STYLE_REDRAW_PATCH) $(LVGL_MARQUEE_REDRAW_PATCH) $(LVGL_BLUR_WALK_SKIP_PATCH) $(LVGL_OPAQUE_LAYER_CULL_PATCH) $(LVGL_ANIM_IDLE_PAUSE_PATCH) $(LVGL_BAR_INDICATOR_CLIP_PATCH) $(LVGL_INVALIDATION_HOOK_PATCH) \
                     $(LVGL_EVDEV_C) $(LVGL_EVDEV_FRAMES_PATCH) $(LVGL_TEXTAREA_ARABIC_PATCH) $(LVGL_BIDI_LTR_FASTPATH_PATCH) \
                     $(LVGL_BINFONT_LOADER) $(LVGL_FS_CORE) $(LVGL_BINFONT_SAFETY_PATCH) \
                     $(LVGL_BIN_DECODER) $(LVGL_BIN_DECODER_SAFETY_PATCH) $(LVGL_SQUIRCLE_CORNERS_PATCH) scripts/tools/patches/apply-tracked-patch.sh \
                     $(LVGL_FONT_TARGETS) $(LVGL_FONT_GOLDEN)
	@set -e; \
	actual_commit=$$(git -C $(LVGL_DIR) rev-parse HEAD 2>/dev/null || echo ""); \
	if [ "$$actual_commit" != "$(LVGL_PINNED_COMMIT)" ]; then \
	  echo "ERROR: $(LVGL_DIR) is at commit '$$actual_commit', not the pinned LVGL v9.5.0 commit $(LVGL_PINNED_COMMIT)."; \
	  echo "       This repo's LVGL patches/golden files are only known to apply cleanly to that exact revision."; \
	  echo "       Remove $(LVGL_DIR) and re-run make to re-clone the pinned tag, or update"; \
	  echo "       LVGL_PINNED_COMMIT and the patches/golden files together if intentionally bumping LVGL."; \
	  exit 1; \
	fi; \
	if patch -p1 -d $(LVGL_DIR) --force --fuzz=0 --dry-run --reverse < $(LVGL_PATCH) >/dev/null 2>&1; then \
	  echo "LVGL fbdev compositor patch already applied in $(LVGL_DIR) and matches $(LVGL_PATCH) exactly, skipping."; \
	elif patch -p1 -d $(LVGL_DIR) --force --fuzz=0 --dry-run < $(LVGL_PATCH) >/dev/null 2>&1; then \
	  echo "Applying $(LVGL_PATCH) to $(LVGL_DIR)..."; \
	  patch -p1 -d $(LVGL_DIR) --force --fuzz=0 < $(LVGL_PATCH) || { \
	    echo "ERROR: $(LVGL_PATCH) failed to apply to $(LVGL_DIR) even though a dry run just succeeded --"; \
	    echo "       investigate before building (disk full, read-only checkout, concurrent modification)."; \
	    exit 1; \
	  }; \
	  present=0; total=$$(echo $(LVGL_FBDEV_SYMBOLS) | wc -w); \
	  for sym in $(LVGL_FBDEV_SYMBOLS); do \
	    grep -q "$$sym" $(LVGL_FBDEV_H) && grep -q "$$sym" $(LVGL_FBDEV_C) && present=$$((present + 1)); \
	  done; \
	  if [ "$$present" -ne "$$total" ]; then \
	    echo "ERROR: patch applied but only $$present/$$total compositor symbols have both a declaration"; \
	    echo "       (in $(LVGL_FBDEV_H)) and a definition (in $(LVGL_FBDEV_C)) afterward."; \
	    exit 1; \
	  fi; \
	  echo "LVGL fbdev compositor patch applied successfully."; \
	else \
	  echo "ERROR: $(LVGL_DIR) matches the pinned commit $(LVGL_PINNED_COMMIT) but its fbdev driver files are"; \
	  echo "       neither a pristine match for $(LVGL_PATCH) nor an exact match for its already-applied"; \
	  echo "       result -- partially patched, hand-modified, or patched against a since-updated"; \
	  echo "       $(LVGL_PATCH). Remove $(LVGL_DIR) and re-run make to start from a clean pinned checkout."; \
	  exit 1; \
	fi; \
	if patch -p1 -d $(LVGL_DIR) --force --fuzz=0 --dry-run --reverse < $(LVGL_RUNTIME_FIXES_PATCH) >/dev/null 2>&1; then \
	  echo "LVGL runtime-fixes patch already applied in $(LVGL_DIR) and matches $(LVGL_RUNTIME_FIXES_PATCH) exactly, skipping."; \
	elif patch -p1 -d $(LVGL_DIR) --force --fuzz=0 --dry-run < $(LVGL_RUNTIME_FIXES_PATCH) >/dev/null 2>&1; then \
	  echo "Applying $(LVGL_RUNTIME_FIXES_PATCH) to $(LVGL_DIR)..."; \
	  patch -p1 -d $(LVGL_DIR) --force --fuzz=0 < $(LVGL_RUNTIME_FIXES_PATCH) || { \
	    echo "ERROR: $(LVGL_RUNTIME_FIXES_PATCH) failed to apply to $(LVGL_DIR) even though a dry run just succeeded --"; \
	    echo "       investigate before building (disk full, read-only checkout, concurrent modification)."; \
	    exit 1; \
	  }; \
	  echo "LVGL runtime-fixes patch applied successfully."; \
	else \
	  echo "ERROR: $(LVGL_DIR) matches the pinned commit $(LVGL_PINNED_COMMIT) but layout/tiny_ttf/tjpgd/lru-rb/lodepng are"; \
	  echo "       neither a pristine match for $(LVGL_RUNTIME_FIXES_PATCH) nor an exact match for its"; \
	  echo "       already-applied result. Remove $(LVGL_DIR) and re-run make to start from a clean checkout."; \
	  exit 1; \
	fi; \
	if patch -p1 -d $(LVGL_DIR) --force --fuzz=0 --dry-run --reverse < $(LVGL_EVDEV_FRAMES_PATCH) >/dev/null 2>&1; then \
	  echo "LVGL evdev frame patch already applied in $(LVGL_DIR) and matches $(LVGL_EVDEV_FRAMES_PATCH) exactly, skipping."; \
	elif patch -p1 -d $(LVGL_DIR) --force --fuzz=0 --dry-run < $(LVGL_EVDEV_FRAMES_PATCH) >/dev/null 2>&1; then \
	  echo "Applying $(LVGL_EVDEV_FRAMES_PATCH) to $(LVGL_DIR)..."; \
	  patch -p1 -d $(LVGL_DIR) --force --fuzz=0 < $(LVGL_EVDEV_FRAMES_PATCH) || { \
	    echo "ERROR: $(LVGL_EVDEV_FRAMES_PATCH) failed to apply to $(LVGL_DIR) even though a dry run just succeeded --"; \
	    echo "       investigate before building (disk full, read-only checkout, concurrent modification)."; \
	    exit 1; \
	  }; \
	  echo "LVGL evdev frame patch applied successfully."; \
	else \
	  echo "ERROR: $(LVGL_DIR) matches the pinned commit $(LVGL_PINNED_COMMIT) but evdev driver file is"; \
	  echo "       neither a pristine match for $(LVGL_EVDEV_FRAMES_PATCH) nor an exact match for its"; \
	  echo "       already-applied result -- hand-modified or patched against a since-updated $(LVGL_EVDEV_FRAMES_PATCH)."; \
	  echo "       Remove $(LVGL_DIR) and re-run make to start from a clean pinned checkout."; \
	  exit 1; \
	fi; \
	scripts/tools/patches/apply-tracked-patch.sh $(LVGL_DIR) $(LVGL_BINFONT_SAFETY_PATCH); \
	scripts/tools/patches/apply-tracked-patch.sh $(LVGL_DIR) $(LVGL_BIN_DECODER_SAFETY_PATCH); \
	scripts/tools/patches/apply-tracked-patch.sh $(LVGL_DIR) $(LVGL_TEXTAREA_ARABIC_PATCH); \
	scripts/tools/patches/apply-tracked-patch.sh $(LVGL_DIR) $(LVGL_BIDI_LTR_FASTPATH_PATCH); \
	scripts/tools/patches/apply-tracked-patch.sh $(LVGL_DIR) $(LVGL_UI_PERF_TRACE_PATCH); \
	scripts/tools/patches/apply-tracked-patch.sh $(LVGL_DIR) $(LVGL_SCROLL_BLIT_PATCH); \
	scripts/tools/patches/apply-tracked-patch.sh $(LVGL_DIR) $(LVGL_STYLE_REDRAW_PATCH); \
	scripts/tools/patches/apply-tracked-patch.sh $(LVGL_DIR) $(LVGL_MARQUEE_REDRAW_PATCH); \
	scripts/tools/patches/apply-tracked-patch.sh $(LVGL_DIR) $(LVGL_BLUR_WALK_SKIP_PATCH); \
	scripts/tools/patches/apply-tracked-patch.sh $(LVGL_DIR) $(LVGL_OPAQUE_LAYER_CULL_PATCH); \
	scripts/tools/patches/apply-tracked-patch.sh $(LVGL_DIR) $(LVGL_ANIM_IDLE_PAUSE_PATCH); \
	scripts/tools/patches/apply-tracked-patch.sh $(LVGL_DIR) $(LVGL_BAR_INDICATOR_CLIP_PATCH); \
	scripts/tools/patches/apply-tracked-patch.sh $(LVGL_DIR) $(LVGL_INVALIDATION_HOOK_PATCH); \
	scripts/tools/patches/apply-tracked-patch.sh $(LVGL_DIR) $(LVGL_SQUIRCLE_CORNERS_PATCH); \
	for f in $(LVGL_GENERATED_FONTS); do \
	  target=$(LVGL_DIR)/src/font/$$f; golden=$(LVGL_GENERATED_FONTS_DIR)/$$f; \
	  if cmp -s "$$target" "$$golden"; then \
	    echo "LVGL generated font $$f already matches $$golden, skipping."; \
	  elif git -C $(LVGL_DIR) diff --quiet -- src/font/$$f 2>/dev/null; then \
	    echo "Installing $$golden over $$target..."; \
	    cp "$$golden" "$$target"; \
	  else \
	    echo "ERROR: $$target matches neither the pristine pinned-commit content nor $$golden --"; \
	    echo "       hand-modified or generated from a different source. Remove $(LVGL_DIR) and re-run"; \
	    echo "       make to start from a clean pinned checkout."; \
	    exit 1; \
	  fi; \
	done; \
	touch $@

# The Remote Control web app is edited under src/network/webapp/; the header
# that embeds it is regenerated whenever one of those sources changes.
src/network/remote/control/remote_control_webapp.h: src/network/webapp/index.html src/network/webapp/app.css \
		src/network/webapp/app.js scripts/generators/webapp/generate_remote_webapp.py
	python3 scripts/generators/webapp/generate_remote_webapp.py

$(BUILD_HOST_DIR)/%.o: src/%.c $(LVGL_PATCH_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(HOST_CFLAGS) -c $< -o $@

$(BUILD_HOST_DIR)/%.o: src/%.cpp $(LVGL_PATCH_STAMP) $(ALAC_WARNING_STAMP)
	@mkdir -p $(dir $@)
	$(CXX) $(HOST_CXXFLAGS) -c $< -o $@

$(BUILD_HOST_DIR)/lvgl/%.o: $(LVGL_DIR)/%.c $(LVGL_PATCH_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(HOST_CFLAGS) -c $< -o $@

$(BUILD_HOST_DIR)/lv_xml/%.o: $(LV_XML_DIR)/%.c $(LVGL_PATCH_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(HOST_CFLAGS) $(LV_XML_CFLAGS) -c $< -o $@

$(BUILD_HOST_DIR)/faad2/%.o: $(FAAD2_DIR)/libfaad/%.c $(FAAD2_WARNING_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(FAAD2_CFLAGS) -c $< -o $@

$(BUILD_HOST_DIR)/alac/%.o: $(ALAC_DIR)/codec/%.c $(ALAC_WARNING_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(ALAC_CFLAGS) -c $< -o $@

$(BUILD_HOST_DIR)/alac/%.o: $(ALAC_DIR)/codec/%.cpp $(ALAC_WARNING_STAMP)
	@mkdir -p $(dir $@)
	$(CXX) $(ALAC_CXXFLAGS) -c $< -o $@

# mbedTLS 3.6.2 assumes aggregate union initialization clears every member.
# GCC 15+ needs this compatibility flag; older compilers reject it.
HOST_MBEDTLS_ZERO_UNIONS := $(shell printf 'int x;' | $(CC) -x c -c -o /dev/null -fzero-init-padding-bits=unions - 2>/dev/null && printf '%s' '-fzero-init-padding-bits=unions')

HOST_MBEDTLS_FLAGS_STAMP = $(BUILD_HOST_DIR)/.mbedtls_union_flags
.PHONY: FORCE_HOST_MBEDTLS_FLAGS
FORCE_HOST_MBEDTLS_FLAGS:
$(HOST_MBEDTLS_FLAGS_STAMP): FORCE_HOST_MBEDTLS_FLAGS
	@mkdir -p $(dir $@)
	@printf '%s\n' '$(HOST_MBEDTLS_ZERO_UNIONS)' > $@.tmp
	@if ! cmp -s $@.tmp $@; then mv $@.tmp $@; else rm -f $@.tmp; fi

$(BUILD_HOST_DIR)/mbedtls/%.o: $(MBEDTLS_DIR)/library/%.c $(HOST_MBEDTLS_FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(HOST_CFLAGS) $(HOST_MBEDTLS_ZERO_UNIONS) -c $< -o $@

$(BUILD_HOST_DIR)/cjson/%.o: $(CJSON_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(HOST_CFLAGS) -c $< -o $@

$(BUILD_HOST_DIR)/stb_vorbis/%.o: $(STB_VORBIS_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(HOST_CFLAGS) -c $< -o $@

$(BUILD_HOST_DIR)/opus/%.o: $(OPUS_DIR)/%.c $(OPUS_WARNING_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(OPUS_CFLAGS) -c $< -o $@

$(BUILD_HOST_DIR)/libogg/%.o: $(OGG_DIR)/src/%.c libogg_vendor_config/ogg/config_types.h $(BUILD_HOST_DIR)/.opusfile_config
	@mkdir -p $(dir $@)
	$(CC) $(OGG_CFLAGS) -c $< -o $@

$(BUILD_HOST_DIR)/opusfile/%.o: $(OPUSFILE_DIR)/src/%.c libogg_vendor_config/ogg/config_types.h $(BUILD_HOST_DIR)/.opusfile_config $(OPUSFILE_PATCH_STAMP) $(OPUSFILE_WARN_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(OPUSFILE_CFLAGS) -c $< -o $@

$(BUILD_HOST_DIR)/tinfl/%.o: $(TINFL_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(HOST_CFLAGS) -c $< -o $@

$(BUILD_HOST_DIR)/jpeg/%.o: $(JPEG_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(JPEG_CFLAGS) -c $< -o $@

$(BUILD_HOST_DIR)/lua/%.o: $(LUA_DIR)/src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(LUA_CFLAGS) -DHOST_BUILD=1 -c $< -o $@

# Build for target (MIPS HiBy Device)
target: $(TARGET_BIN)

# Release build: `make release BOARD=r1 RELEASE_LABEL=v1.3.1`. Refuses to finish unless the
# program carries the label, so a published image can never say "Development Build".
release:
	@test -n '$(RELEASE_LABEL)' || { echo 'make release needs RELEASE_LABEL=vX.Y.Z' >&2; exit 1; }
	$(MAKE) target BOARD=$(BOARD) RELEASE_LABEL='$(RELEASE_LABEL)'
	@! grep -aq 'Development Build' $(TARGET_BIN) || { echo '$(TARGET_BIN) still says Development Build' >&2; exit 1; }
	@case '$(RELEASE_LABEL)' in v*|'Compas v'*) \
	    want=$$(printf '%s' '$(RELEASE_LABEL)' | sed 's/^Compas //'); \
	    found=$$(grep -ao 'v[0-9][0-9]*\.[0-9][0-9]*\.[0-9][0-9]*' $(TARGET_BIN) | sort -u); \
	    test "$$found" = "$$want" || { echo "$(TARGET_BIN) carries '$$found', not $$want" >&2; exit 1; };; esac
	@echo '$(TARGET_BIN) is labelled $(RELEASE_LABEL)'

$(TARGET_BIN): $(TARGET_OBJS) $(TARGET_CPU_FLAGS_STAMP) $(TARGET_AUDIO_LIBS) $(TARGET_VARIANT_STAMP) $(AUDIO_CODE_LOCK_LD) Makefile
	$(CROSS_CXX) $(TARGET_CPU_FLAGS) -o $(BUILD_TARGET_DIR)/$(TARGET_BIN)_unstripped $(TARGET_OBJS) $(TARGET_AUDIO_LIBS) $(TARGET_LDFLAGS)
	$(CROSS_STRIP) -s -o $@ $(BUILD_TARGET_DIR)/$(TARGET_BIN)_unstripped
	@echo "Target build complete: File ready at '$(TARGET_BIN)'"

# Board bootloader output. R1 and R3 Pro II use the combined Compás/Rockbox
# selector by default; R3II 2025 keeps the standalone Compás loader.
# The standalone loader is its own tiny static binary, not linked against LVGL/the main
# TARGET_OBJS: subprocess.c and tjpgd.c (for the boot splash -- see fb_draw.c's
# own doc comment) are pulled in directly (both already dependency-free) rather
# than reusing TARGET_OBJS's build rule, so this never accidentally drags in
# the rest of the player/LVGL.
# Same r1-stays-bare reasoning as HOST_BIN/TARGET_BIN (below the BOARD
# selector block near the top of this file) -- without this, `make
# bootloader BOARD=r3proii` would silently overwrite the R1 bootloader
# sitting in the working directory, since (unlike the player binary and its
# object directory) this target's own output name was never suffixed.
ifeq ($(BOARD),r1)
BOOTLOADER_BIN = compas_loader
else
BOOTLOADER_BIN = compas_loader_$(BOARD)
endif
BOOTLOADER_SRCS = src/hardware/power/charge_boot.c src/hardware/power/pmic_reg.c src/hardware/power/battery.c \
                  src/bootloader/selector/ui/controller/selector_controller.c src/bootloader/selector/ui/controller/selector_input.c \
                  src/bootloader/selector/ui/render/selector_ui.c src/bootloader/selector/ui/render/selector_paint.c \
                  src/bootloader/selector/ui/controller/selector_request.c \
                  $(SELECTOR_LOGO_SRCS) $(SELECTOR_ICON_SRCS) \
                  src/core/storage/sd_fsck.c src/core/storage/sd_fsck_run.c \
                  src/bootloader/app/main.c src/bootloader/display/fb_draw.c src/bootloader/startup/boot_tuning.c \
                  src/core/ui/display/startup_splash.c src/core/ui/web/glyph5x7.c \
                  src/bootloader/install/internal_storage.c \
                  src/core/system/lifecycle/reboot_handoff.c \
                  src/core/updates/player_install.c $(MBEDTLS_DIR)/library/sha256.c $(MBEDTLS_DIR)/library/platform_util.c \
                  src/bootloader/scan/scanner.c src/bootloader/install/installer.c src/bootloader/storage/sd_ready.c \
                  src/bootloader/storage/sd_ready_real.c \
                  src/core/process/subprocess.c src/core/system/logging/boot_trace.c \
                  lvgl/src/libs/tjpgd/tjpgd.c
# -ffunction-sections/-fdata-sections + -Wl,--gc-sections: standard, safe
# combination that lets the linker drop unused functions/data at the
# granularity of individual symbols instead of whole .o files, which keeps
# the statically linked mount helpers and JPEG decoder small.
BOOTLOADER_CFLAGS = -O2 -Wall -I. -Isrc/bootloader -Isrc/core -I$(MBEDTLS_DIR)/include -DCOMPAS_LOADER_BUILD $(BOARD_DEFINE) -ffunction-sections -fdata-sections

ifeq ($(filter $(BOARD),r1 r3proii),$(BOARD))
bootloader:
	CROSS_CC="$(CROSS_CC)" bash scripts/build/bootloader/build_rockbox_bootloader.sh "$(BOARD)"
	@test -s "build/rockbox-bootloader/$(BOARD)/compas_rockbox_bootloader"
	@set -e; tmp="$(BOOTLOADER_BIN).tmp"; trap 'rm -f "$$tmp"' EXIT; cp "build/rockbox-bootloader/$(BOARD)/compas_rockbox_bootloader" "$$tmp"; chmod 0755 "$$tmp"; mv -f "$$tmp" "$(BOOTLOADER_BIN)"
	@echo "Combined Compás/Rockbox bootloader ready: $(BOOTLOADER_BIN)"
else
bootloader: $(TARGET_CPU_FLAGS_STAMP)
	@mkdir -p $(BUILD_TARGET_DIR)
	$(CROSS_CC) $(TARGET_CPU_FLAGS) $(BOOTLOADER_CFLAGS) -static -no-pie $(BOOTLOADER_SRCS) -o $(BUILD_TARGET_DIR)/$(BOOTLOADER_BIN)_unstripped -Wl,--gc-sections -lpthread -lm
	$(CROSS_STRIP) -s -o $(BOOTLOADER_BIN) $(BUILD_TARGET_DIR)/$(BOOTLOADER_BIN)_unstripped
	@echo "Standalone Compás bootloader ready: $(BOOTLOADER_BIN)"
endif

# Explicit alias for rebuilding the combined R1/R3 Pro II selector.
.PHONY: rockbox-bootloader
rockbox-bootloader:
	CROSS_CC="$(CROSS_CC)" bash scripts/build/bootloader/build_rockbox_bootloader.sh "$(BOARD)"

$(BUILD_TARGET_DIR)/%.o: src/%.c $(LVGL_PATCH_STAMP) $(TARGET_CPU_FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CROSS_CC) $(TARGET_CFLAGS) -c $< -o $@

# A release-label or build-stamp change is a Make variable change, not a source
# timestamp change. Rebuild this tiny unit every invocation so incremental
# builds cannot retain an earlier release identity; it also guarantees the
# bootloader scanner always has one current BUILD_STAMP to find.
FORCE_VERSION:

$(BUILD_TARGET_DIR)/core/system/runtime/app_version.o: src/core/system/runtime/app_version.c $(LVGL_PATCH_STAMP) $(TARGET_CPU_FLAGS_STAMP) FORCE_VERSION
	@mkdir -p $(dir $@)
	$(CROSS_CC) $(TARGET_CFLAGS) -c $< -o $@

$(BUILD_TARGET_DIR)/%.o: src/%.cpp $(LVGL_PATCH_STAMP) $(ALAC_WARNING_STAMP) $(TARGET_CPU_FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CROSS_CXX) $(TARGET_CXXFLAGS) -c $< -o $@

$(BUILD_TARGET_DIR)/lvgl/%.o: $(LVGL_DIR)/%.c $(LVGL_PATCH_STAMP) $(TARGET_CPU_FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CROSS_CC) $(TARGET_CFLAGS) -c $< -o $@

$(BUILD_TARGET_DIR)/lv_xml/%.o: $(LV_XML_DIR)/%.c $(LVGL_PATCH_STAMP) $(TARGET_CPU_FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CROSS_CC) $(TARGET_CFLAGS) $(LV_XML_CFLAGS) -c $< -o $@

$(BUILD_TARGET_DIR)/tinyalsa/%.o: $(TINYALSA_DIR)/%.c $(TINYALSA_NATIVE_DSD_STAMP) $(TINYALSA_XRUNS_STAMP) $(TARGET_CPU_FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CROSS_CC) $(TINYALSA_CFLAGS) $(TARGET_CPU_FLAGS) $(TARGET_CODE_SECTION_FLAGS) -c $< -o $@

$(BUILD_TARGET_DIR)/audio/output/audio_output.o: $(TINYALSA_XRUNS_STAMP)

$(BUILD_TARGET_DIR)/audio/output/usb_dsd_output.o: src/audio/output/usb_dsd_output.c $(TINYALSA_NATIVE_DSD_STAMP) $(TARGET_CPU_FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CROSS_CC) $(TARGET_CFLAGS) -c $< -o $@

$(BUILD_TARGET_DIR)/faad2/%.o: $(FAAD2_DIR)/libfaad/%.c $(FAAD2_WARNING_STAMP) $(TARGET_CPU_FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CROSS_CC) $(FAAD2_CFLAGS) $(TARGET_CPU_FLAGS) $(TARGET_CODE_SECTION_FLAGS) -c $< -o $@

$(BUILD_TARGET_DIR)/alac/%.o: $(ALAC_DIR)/codec/%.c $(ALAC_WARNING_STAMP) $(TARGET_CPU_FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CROSS_CC) $(ALAC_CFLAGS) $(TARGET_CPU_FLAGS) $(TARGET_CODE_SECTION_FLAGS) -c $< -o $@

$(BUILD_TARGET_DIR)/alac/%.o: $(ALAC_DIR)/codec/%.cpp $(ALAC_WARNING_STAMP) $(TARGET_CPU_FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CROSS_CXX) $(ALAC_CXXFLAGS) $(TARGET_CPU_FLAGS) $(TARGET_CODE_SECTION_FLAGS) -c $< -o $@

$(BUILD_TARGET_DIR)/mbedtls/%.o: $(MBEDTLS_DIR)/library/%.c $(TARGET_CPU_FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CROSS_CC) $(TARGET_CFLAGS) -c $< -o $@

$(BUILD_TARGET_DIR)/cjson/%.o: $(CJSON_DIR)/%.c $(TARGET_CPU_FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CROSS_CC) $(TARGET_CFLAGS) -c $< -o $@

$(BUILD_TARGET_DIR)/stb_vorbis/%.o: $(STB_VORBIS_DIR)/%.c $(TARGET_CPU_FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CROSS_CC) $(TARGET_CFLAGS) -c $< -o $@

$(BUILD_TARGET_DIR)/dbus/%.o: $(DBUS_DIR)/dbus/%.c $(TARGET_CPU_FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CROSS_CC) $(DBUS_CFLAGS) $(TARGET_CPU_FLAGS) $(TARGET_CODE_SECTION_FLAGS) -c $< -o $@

$(BUILD_TARGET_DIR)/opus/%.o: $(OPUS_DIR)/%.c $(OPUS_WARNING_STAMP) $(TARGET_CPU_FLAGS_STAMP) $(BUILD_TARGET_DIR)/.opus_config
	@mkdir -p $(dir $@)
	$(CROSS_CC) $(TARGET_OPUS_CFLAGS) $(TARGET_CPU_FLAGS) $(TARGET_CODE_SECTION_FLAGS) -c $< -o $@

$(BUILD_TARGET_DIR)/libogg/%.o: $(OGG_DIR)/src/%.c libogg_vendor_config/ogg/config_types.h $(TARGET_CPU_FLAGS_STAMP) $(BUILD_TARGET_DIR)/.opusfile_config
	@mkdir -p $(dir $@)
	$(CROSS_CC) $(OGG_CFLAGS) $(TARGET_CPU_FLAGS) $(TARGET_CODE_SECTION_FLAGS) -c $< -o $@

$(BUILD_TARGET_DIR)/opusfile/%.o: $(OPUSFILE_DIR)/src/%.c libogg_vendor_config/ogg/config_types.h $(TARGET_CPU_FLAGS_STAMP) $(BUILD_TARGET_DIR)/.opusfile_config $(OPUSFILE_PATCH_STAMP) $(OPUSFILE_WARN_STAMP)
	@mkdir -p $(dir $@)
	$(CROSS_CC) $(OPUSFILE_CFLAGS) $(TARGET_CPU_FLAGS) $(TARGET_CODE_SECTION_FLAGS) -c $< -o $@

$(BUILD_TARGET_DIR)/tinfl/%.o: $(TINFL_DIR)/%.c $(TARGET_CPU_FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CROSS_CC) $(TARGET_CFLAGS) -c $< -o $@

$(BUILD_TARGET_DIR)/jpeg/%.o: $(JPEG_DIR)/%.c $(TARGET_CPU_FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CROSS_CC) $(JPEG_CFLAGS) $(TARGET_CPU_FLAGS) $(TARGET_CODE_SECTION_FLAGS) -c $< -o $@

$(BUILD_TARGET_DIR)/lua/%.o: $(LUA_DIR)/src/%.c $(TARGET_CPU_FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CROSS_CC) $(LUA_CFLAGS) $(TARGET_CPU_FLAGS) $(TARGET_CODE_SECTION_FLAGS) -c $< -o $@

$(BUILD_TARGET_DIR)/libexecinfo/%.o: $(LIBEXECINFO_DIR)/%.c $(TARGET_CPU_FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CROSS_CC) $(TARGET_CPU_FLAGS) $(TARGET_CODE_SECTION_FLAGS) -O2 -g -Wall -Wno-frame-address -I$(LIBEXECINFO_DIR) -c $< -o $@

clean:
	rm -rf build_host build_host_* build_target build_target_* build/rockbox-bootloader \
	    compas_player_host compas_player_host_* compas_player_target compas_player_target_* \
	    compas_loader compas_loader_* .compas_player_*.variant

# Companion to -MMD -MP in CFLAGS above (see that comment for the real-
# device/real-build incident this exists to prevent) -- pulls in every
# already-generated .d file for whichever single board this invocation is
# actually building (BUILD_TARGET_DIR/BUILD_HOST_DIR are already resolved
# to that board's own suffixed directory by this point), so Make sees each
# object's real header dependencies, not just its own .c file. `-include`
# (not `include`) so a completely fresh checkout -- no .d files generated
# yet -- doesn't fail the very first build attempting to read files that
# don't exist; find's own 2>/dev/null covers the same case for when the
# directory itself doesn't exist yet either. Must stay at the end of the
# file: every .d this generates references targets/variables (BUILD_
# TARGET_DIR, BUILD_HOST_DIR) that need to already be fully resolved.

-include $(shell find $(BUILD_TARGET_DIR) $(BUILD_HOST_DIR) -path '$(BUILD_TARGET_DIR)/tmp' -prune -o -type f -name '*.d' -print 2>/dev/null)

$(BUILD_HOST_DIR)/sonic/%.o: sonic/%.c
	@mkdir -p $(dir $@)
	$(CC) $(HOST_CFLAGS) -c $< -o $@

$(BUILD_TARGET_DIR)/sonic/%.o: sonic/%.c $(TARGET_CPU_FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CROSS_CC) $(TARGET_CFLAGS) -c $< -o $@

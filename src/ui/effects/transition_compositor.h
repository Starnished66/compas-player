#ifndef TRANSITION_COMPOSITOR_H
#define TRANSITION_COMPOSITOR_H

#include "lvgl.h"

/* Direct RGB565 slide compositor writing scanlines into the inactive fbdev page
 * when pan-based double buffering is active; callers fall back to LVGL otherwise.
 * Source frames must be full-screen opaque RGB565 including persistent bars. */

/* Starts direct-framebuffer compositing for a horizontal slide transition.
 * from/to must be full-screen opaque RGB565 copies (never live aliases of the
 * framebuffer, since pages ping-pong every frame). to_offset is the incoming
 * frame's +/-width offset; reveal keeps it fixed at (0, 0). On success, takes
 * fbdev page ownership and disables LVGL invalidation until _end() is called.
 * Returns false (no state changed) if unavailable, active, or buffers mismatch. Vertical mode uses
 * +/-screen height for to_offset and frame offsets, horizontal +/-width. */
bool transition_compositor_begin_ex(const lv_draw_buf_t * from, const lv_draw_buf_t * to,
                                    int32_t to_offset, bool vertical, bool reveal);

/* True if this display could potentially use the compositor at all (pan-
 * based double buffering active) -- doesn't guarantee a later
 * transition_compositor_begin_ex() call will actually succeed (buffer shape is
 * still checked there), but is cheap and stable enough to call earlier, so
 * gui.c can decide whether its transition source buffers need to be owned
 * copies (see transition_compositor_begin_ex()'s own comment on why a live
 * alias isn't safe here) before it has them in hand yet. */
bool transition_compositor_available(void);

/* Composes and presents one frame at offset v (outgoing at v, incoming at
 * v + to_offset or pinned at origin in reveal mode), rewriting every row.
 * Returns false if no session is active or presentation fails; a failure tears
 * down the session and restores LVGL invalidation internally. Callers must
 * abort and revert navigation state on false rather than committing. */
bool transition_compositor_frame(int32_t v);
/* Pure full-screen RGB565 slide/reveal composition primitive. Frames may
 * have independent padded strides. `v` is clamped to +/-height (vertical)
 * or +/-width (horizontal); every destination pixel is rewritten. */
bool transition_compositor_compose_rgb565(uint8_t * dst, uint32_t dst_stride,
                                          const uint8_t * from, uint32_t from_stride,
                                          const uint8_t * to, uint32_t to_stride,
                                          int32_t width, int32_t height, int32_t v,
                                          int32_t to_offset, bool vertical, bool reveal);

/* Vertical overlay compositor for the quick drawer. overlay may be opaque
 * RGB565 or unpremultiplied ARGB8888 (blended over the saved RGB565 base);
 * padded strides are validated against 2- or 4-byte pixels. Set reuse_saved_base
 * when closing so the open drawer is not captured as its own underlay.
 * fixed_top_rows refreshes from the live display on every begin. */
bool transition_compositor_begin_vertical_overlay(const lv_draw_buf_t * overlay,
                                                  int32_t fixed_top_rows,
                                                  bool reuse_saved_base);
bool transition_compositor_vertical_overlay_frame(int32_t y);

/* Direct bottom-sheet animation. `sheet` is a borrowed, straight-alpha
 * ARGB8888 snapshot with screen width and height no greater than screen
 * height. The stationary background is captured from the active page. */
bool transition_compositor_begin_bottom_sheet(const lv_draw_buf_t * sheet);
bool transition_compositor_bottom_sheet_frame(int32_t y);
/* Pure cached bottom-sheet compositor. `sheet_rgb565` contains the opaque
 * color conversion; spans identify each row's longest fully opaque run. */
bool transition_compositor_compose_bottom_sheet_rgb565(uint8_t * dst, uint32_t dst_stride,
                                                        const uint8_t * base, uint32_t base_stride,
                                                        const uint8_t * sheet_argb8888, uint32_t sheet_stride,
                                                        const uint8_t * sheet_rgb565, uint32_t rgb565_stride,
                                                        const int32_t * span_start, const int32_t * span_end,
                                                        int32_t width, int32_t height,
                                                        int32_t sheet_height, int32_t y);

/* Vertical reveal compositor for drawer expansion. base and expanded are
 * complete opaque RGB565 screen frames, independently owned and kept alive
 * until transition_compositor_end(). The output uses base everywhere,
 * reveals rows from expanded downward, and moves the expanded controls strip
 * from controls_top - rows_height to controls_top in sync with the reveal.
 * fixed_top_rows are copied from the active physical page into an owned base
 * before composition so persistent topbar changes remain current. */
bool transition_compositor_begin_vertical_reveal(const lv_draw_buf_t * base,
                                                 const lv_draw_buf_t * expanded,
                                                 int32_t rows_top, int32_t rows_height,
                                                 int32_t controls_top, int32_t controls_height,
                                                 int32_t fixed_top_rows);
bool transition_compositor_vertical_reveal_frame(int32_t revealed);

/* Pure RGB565 composition primitive used by the direct reveal path. Honors
 * independent row strides and clamps `revealed` to [0, rows_height]. */
bool transition_compositor_compose_vertical_reveal_rgb565(uint8_t * dst, uint32_t dst_stride,
                                                           const uint8_t * base, uint32_t base_stride,
                                                           const uint8_t * expanded, uint32_t expanded_stride,
                                                           int32_t width, int32_t height,
                                                           int32_t rows_top, int32_t rows_height,
                                                           int32_t controls_top, int32_t controls_height,
                                                           int32_t revealed);
/* Testable production primitive used by the ARGB8888 vertical path. Blends
 * straight-alpha BGRA rows over RGB565 while honoring independent strides. */
void transition_compositor_blend_argb8888_over_rgb565(uint8_t * dst, uint32_t dst_stride,
                                                       const uint8_t * src, uint32_t src_stride,
                                                       int32_t width, int32_t height);

bool transition_compositor_frame_is_opaque(const lv_draw_buf_t * frame);
/* Turns an ARGB8888 frame whose pixels are all opaque into RGB565 in place. False leaves it unusable as RGB565. */
bool transition_compositor_pack_opaque(lv_draw_buf_t * frame);
/* Releases the retained drawer underlay once the drawer is fully closed. */
void transition_compositor_discard_vertical_base(void);

/* Re-enables LVGL invalidation, ends the fbdev driver's external-
 * composition session (synchronizing LVGL's own next render target with
 * the physically-visible page -- see lv_linux_fbdev_end_external_
 * composition()), and invalidates the active screen plus both persistent
 * layers (lv_layer_top()/lv_layer_sys()) so the very next
 * lv_timer_handler() tick redraws everything normally -- self-healing
 * whatever else may have changed (status bar clock, etc.) while
 * invalidation was off, on top of the transition's own already-correct
 * final on-screen frame. No-op if no compositor session is active. */
void transition_compositor_end(void);

/* True while a compositor session is active (between a successful begin()
 * and its matching end()) -- gui.c checks this to decide whether a given
 * transition's per-frame position update should go through
 * transition_compositor_frame() instead of the plain lv_obj_set_x() pair. */
bool transition_compositor_is_active(void);

#endif /* TRANSITION_COMPOSITOR_H */

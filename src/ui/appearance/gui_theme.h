#pragma once
#include <lvgl/lvgl.h>
#include "../../core/system/runtime/board_config.h"
#include <stdint.h>
#include <stdbool.h>

#define ACCENT_PALETTE_COUNT 16
/* Native defaults only: live surfaces/text continue to use mutable styles
 * so plugin palettes (including light themes) remain authoritative.
 * KDE Breeze Dark (Plasma 6): View background and alternate, Button
 * background, Normal and Inactive text. Pressed is the text mixed 12.5% over
 * a row; border is Breeze's frame, the text mixed 20% over a card. */
#define GUI_COLOR_SCREEN 0x141618
#define GUI_COLOR_ROW GUI_COLOR_SCREEN
#define GUI_COLOR_PANEL 0x292C30
#define GUI_COLOR_PRESSED 0x393B3D
#define GUI_COLOR_PRIMARY 0xFCFCFC
#define GUI_COLOR_SECONDARY 0xA1A9B1
#define GUI_COLOR_BORDER 0x535659
#define GUI_ROW_GAP 0
/* Frameless Breeze views reach the page edges. */
#define GUI_LIST_SIDE_MARGIN 0
/* Kirigami largeSpacing (doubled for this screen): page edge to content that is not a frameless list. */
#define PAGE_CONTENT_INSET BOARD_SCALE_PX(16)
#define GUI_TEXT_INSET PAGE_CONTENT_INSET
#define GUI_ROW_HEIGHT BOARD_SCALE_PX(96)
/* Compatibility names for call sites that need to express row content, not
 * a separate ordinary-row density. Font/content minimums may still expand. */
#define GUI_SETTINGS_ROW_HEIGHT GUI_ROW_HEIGHT
#define GUI_MUSIC_ROW_HEIGHT GUI_ROW_HEIGHT
/* Shared native-painted track thickness -- every slider except Player's
 * own progress_slider, which stays at a hardcoded 440x12 to match its
 * fixed-size progress_bg.png/progress.png art (gui_player.c's own comment
 * at that call site explains why; confirmed via the real asset files,
 * both exactly 440x12 -- LVGL doesn't stretch a bg_image to fit). */
#define SLIDER_TRACK_HEIGHT BOARD_SCALE_PX(12)
/* Knob diameter is track height plus pad on both sides -- lv_slider.c's
 * position_knob() ignores LV_PART_KNOB width/height. Breeze at 2x density:
 * a 40px handle over a 12px groove, with a 2px outline.
 * (Both scale together with SLIDER_TRACK_HEIGHT so the knob keeps the same
 * proportional relationship to the track on narrower boards.) */
#define SLIDER_KNOB_SIZE BOARD_SCALE_PX(40)
#define SLIDER_KNOB_BORDER_WIDTH BOARD_SCALE_PX(2)
#define SLIDER_KNOB_PAD ((SLIDER_KNOB_SIZE - SLIDER_TRACK_HEIGHT) / 2)

typedef enum {
    GUI_FONT_ROLE_TITLE,
    GUI_FONT_ROLE_ROW,
    GUI_FONT_ROLE_BODY,
    GUI_FONT_ROLE_SUBTEXT,
    GUI_FONT_ROLE_STATUS
} gui_font_role_t;

extern const uint32_t accent_palette[ACCENT_PALETTE_COUNT];


void gui_theme_init(void);
/* For gui_reload.c's in-process UI reload -- see its own comment in
 * gui_theme.c for why this must never call fallback_font_init_early(). */
void gui_theme_reload_styles(void);
lv_style_t * gui_theme_accent_style(void);
lv_style_t * gui_theme_accent_knob_style(void);
lv_style_t * gui_theme_accent_outline_style(void);
lv_style_t * gui_theme_muted_text_style(void);
/* Accent recolor for Breeze title-bar icons while "Tint title bar icons" is
 * on; an empty style otherwise. Saves and applies the setting. */
lv_style_t * gui_theme_titlebar_tint_style(void);
void gui_theme_set_titlebar_tint(bool on);
const lv_font_t * gui_theme_font(gui_font_role_t role);
/* The accent in use: the saved pick, or the playing cover's color while
 * "Match album art" is on and a cover is showing. */
lv_color_t accent_lv_color(void);
/* The accent for highlighted lyrics: accent_lv_color(), or the saved pick
 * when "Lyrics follow album art" is off. */
lv_color_t gui_theme_lyrics_accent(void);
uint32_t gui_theme_accent_rgb(void);
/* Scales a UI animation duration by the user's Animation Speed setting.
 * Never returns 0 for a nonzero base, so lv_anim always completes. */
uint32_t gui_anim_ms(uint32_t base_ms);
/* True when Animation Speed is Off. */
bool gui_anims_off(void);
/* Saves rgb as the user's accent and turns "Match album art" off. */
void gui_theme_apply_accent(uint32_t rgb);
void gui_theme_set_accent_dynamic(bool on);
/* The player reports each applied cover's color; valid is false while no
 * cover art is showing. Never saved. */
void gui_theme_set_cover_accent(bool valid, uint32_t rgb);
bool gui_theme_cover_accent(uint32_t * out_rgb);
void gui_theme_update_surface_contrast(void);

/* KDE Breeze foregrounds (Breeze Dark and Breeze Light "Normal" and
 * "Inactive" text) for surfaces whose background the theme does not paint,
 * such as the Now Playing artwork backdrop. */
#define GUI_BREEZE_TEXT_ON_DARK   0xFCFCFC
#define GUI_BREEZE_MUTED_ON_DARK  0xA1A9B1
#define GUI_BREEZE_TEXT_ON_LIGHT  0x232629
#define GUI_BREEZE_MUTED_ON_LIGHT 0x707D8A
/* Low-battery warning red, as in the status bar. */
#define GUI_COLOR_BATTERY_WARNING 0xFF4040
/* Breeze "Negative" text, for destructive actions on either theme. */
#define GUI_BREEZE_NEGATIVE       0xDA4453
/* WCAG 2 thresholds: body text, and secondary or large text. */
#define GUI_CONTRAST_TEXT  4.5f
#define GUI_CONTRAST_MUTED 3.0f
/* WCAG 2 contrast ratio between two colors, 1.0 to 21.0. */
float gui_theme_contrast_ratio(lv_color_t a, lv_color_t b);
/* True when light text reads better than dark text on bg. */
bool gui_theme_prefers_light_text(lv_color_t bg);
/* True for a color closer to black than white, e.g. dark text. */
bool gui_theme_color_is_dark(lv_color_t color);

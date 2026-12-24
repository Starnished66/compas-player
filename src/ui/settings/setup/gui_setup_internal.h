#pragma once

/* Shared by gui_setup.c and gui_setup_widgets.c. */

#include "gui_setup.h"
#include "../../appearance/gui_theme.h"
#include <lvgl/lvgl.h>
#include <stdbool.h>
#include <stdint.h>

/* Keep persisted IDs stable; new steps are appended. Display order is
 * separate because Theme and Layout sit between Plugins and Scan. */
enum {
    STEP_WELCOME = 0, STEP_LANGUAGE = 1, STEP_TIMEZONE = 2, STEP_WIFI = 3,
    STEP_PLUGINS = 4, STEP_SCAN = 5, STEP_COMPLETE = 6, STEP_LAYOUT = 7, STEP_GESTURES = 8,
    STEP_THEME = 9
};

/* Quick Setup is always KDE Breeze Dark, whatever theme is active: the
 * native palette, one grouped surface per step with a Breeze frame outline,
 * and the accent kept for the primary action, progress and selection. */
#define SETUP_BG      lv_color_hex(GUI_COLOR_SCREEN)
#define SETUP_SURFACE lv_color_hex(GUI_COLOR_ROW)
#define SETUP_TEXT    lv_color_hex(GUI_COLOR_PRIMARY)
#define SETUP_MUTED   lv_color_hex(GUI_COLOR_SECONDARY)
#define SETUP_RADIUS  BOARD_SCALE_PX(12)
#define SETUP_FRAME_W BOARD_SCALE_PX(2)

/* A step heading with its badge: a Breeze button-like square holding a
 * monochrome glyph, the title beside it. */
typedef enum { BADGE_GLYPH, BADGE_TILES, BADGE_DISC } setup_badge_t;

extern lv_obj_t * setup_content;
extern lv_obj_t * setup_body;
extern int setup_step;
extern lv_obj_t * setup_welcome_wordmark;

/* In gui_setup.c. */
int setup_step_position(int value);
void setup_no_scrollbar(lv_obj_t * obj);
lv_obj_t * setup_label(lv_obj_t * parent, const char * text, gui_font_role_t role, lv_color_t color,
                       int32_t width);
lv_color_t setup_frame(void);
lv_color_t setup_pressed(void);
lv_color_t setup_on_accent(void);
lv_obj_t * setup_button(lv_obj_t * parent, const char * text, bool primary, lv_event_cb_t cb);
lv_obj_t * setup_group(lv_obj_t * parent);
void setup_skip_cb(lv_event_t * e);
void setup_back_cb(lv_event_t * e);
void setup_style_plugin_selection(lv_obj_t * row, const char * id);
void setup_suggested_plugin_cb(lv_event_t * e);
void setup_suggested_checkbox_cb(lv_event_t * e);

/* In gui_setup_widgets.c. */
void setup_add_badge_title(lv_obj_t * parent, setup_badge_t kind, const char * glyph, const char * title);
lv_obj_t * setup_card(lv_obj_t * parent);
void setup_add_page_title(lv_obj_t * parent, const char * title, const char * detail);
void setup_add_header(void);
void setup_add_progress(void);
lv_obj_t * setup_brand_image(lv_obj_t * parent, const lv_image_dsc_t * src, lv_color_t color);
void setup_add_brand_wordmark(lv_obj_t * parent);
void setup_add_journey(void);
lv_obj_t * setup_suggested_plugin(lv_obj_t * parent, const char * name, const char * description,
                                  const char * id, bool equalizer);
lv_obj_t * setup_plain_container(lv_obj_t * parent, lv_flex_flow_t flow);

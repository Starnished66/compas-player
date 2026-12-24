#pragma once

/* Shared by gui_navigation.c and gui_navigation_slide.c. */

#include "gui_navigation.h"
#include <lvgl/lvgl.h>
#include <stdbool.h>

extern lv_obj_t * back_target_cache_screen;
extern lv_draw_buf_t * player_transition_cache_buf;
extern lv_draw_buf_t * back_target_cache_buf;
extern bool back_target_cache_dirty;
extern bool slide_transition_active;
extern slide_transition_ctx_t * fixed_back_ctx;
extern slide_transition_ctx_t * fixed_transition_start_ctx;

/* In gui_navigation.c. */
void nav_blend_persistent_bars(lv_draw_buf_t * base, lv_obj_t * target_screen);
lv_draw_buf_t * nav_build_flattened_frame(lv_obj_t * target_screen);
lv_draw_buf_t * nav_get_static_snapshot(lv_obj_t * scr);
void back_target_cache_schedule(void);
void nav_sync_home_indicator(lv_obj_t * screen);

/* In gui_navigation_slide.c. */
void screen_transition_slide_ex(lv_obj_t * to_scr, bool forward, bool vertical, bool reveal);

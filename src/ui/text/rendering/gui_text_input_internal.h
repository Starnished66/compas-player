#pragma once

/* Shared by gui_text_input.c and gui_text_input_variants.c. */

#include "gui_text_input.h"
#include <lvgl/lvgl.h>
#include <stdbool.h>

extern lv_obj_t * text_entry_textarea;
extern lv_obj_t * text_entry_keypad_group;
extern lv_obj_t * text_entry_qwerty_kb;
extern lv_obj_t * text_entry_variant_overlay;
extern lv_obj_t * text_entry_variant_panel;
extern lv_obj_t * text_entry_variant_buttons[8];
extern bool text_entry_variant_swallow_release;
extern bool text_entry_shift;

/* In gui_text_input.c. */
bool text_entry_is_uppercase(void);
void text_entry_finalize_pending(void);
lv_keyboard_mode_t text_entry_qwerty_page(void);
void text_entry_qwerty_show(lv_keyboard_mode_t page);

/* In gui_text_input_variants.c. */
void text_entry_variant_close(void);
void text_entry_variant_set_owner(lv_obj_t * owner);
void text_entry_qwerty_long_press_cb(lv_event_t * e);
void text_entry_variant_cancel_event_cb(lv_event_t * e);
void text_entry_variant_release_cb(lv_event_t * e);
void text_entry_build_variant_popover(lv_obj_t * parent, const lv_font_t * font);

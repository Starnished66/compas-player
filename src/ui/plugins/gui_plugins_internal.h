#pragma once

/* Shared by gui_plugins.c and gui_plugin_lists.c. */

#include <lvgl/lvgl.h>
#include "gui_plugins.h"

extern lv_obj_t * plugin_list_screens[PLUGIN_LIST_SCREEN_POOL_SIZE];
extern lv_obj_t * plugin_list_title_labels[PLUGIN_LIST_SCREEN_POOL_SIZE];
extern lv_obj_t * plugin_list_lists[PLUGIN_LIST_SCREEN_POOL_SIZE];
extern int plugin_list_selected_indices[PLUGIN_LIST_SCREEN_POOL_SIZE];

/* In gui_plugins.c. */
void plugin_list_apply_selection(int slot, int selected_index);

/* In gui_plugin_lists.c. */
void configure_plugin_screen_title(lv_obj_t * label);
void add_plugin_empty_state(lv_obj_t * list, const char * message);
void configure_plugin_row_label(lv_obj_t * row, lv_obj_t * label, int32_t width, bool wrap);

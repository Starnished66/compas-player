#pragma once

/* Shared by gui_plugin_store.c and gui_plugin_store_picker.c. */

#include "gui_plugin_store.h"
#include "../../../network/store/plugins/plugin_store.h"
#include "../../widgets/builders/screen_builders.h"
#include <lvgl/lvgl.h>
#include <stdbool.h>

extern lv_obj_t * store_list;
extern plugin_store_result_t * store_rows;
extern size_t store_row_count;
extern bool store_picker_mode;
extern bool store_picker_pending;
extern lv_obj_t * store_picker_origin;
extern bool (*store_picker_is_selected)(const char * id);
extern void (*store_picker_toggle)(const char * id, const char * name);
extern gui_popup_t store_picker_popup;
extern lv_obj_t * store_picker_list;

/* In gui_plugin_store.c. */
bool store_origin_on_top(lv_obj_t * o);
void store_clear_picker_request(void);
const char * store_row_status(const plugin_store_result_t * row, char * out, size_t cap);
void store_row_clicked_cb(lv_event_t * e);
void store_picker_row_clicked_cb(lv_event_t * e);

/* In gui_plugin_store_picker.c. */
void store_add_plugin_row(int index);
void store_populate_picker_popup(bool preserve_scroll);
void store_show_picker_popup(void);
void store_resolve_pending_picker(void);

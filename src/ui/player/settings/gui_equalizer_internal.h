#pragma once

/* Shared by gui_equalizer.c and gui_equalizer_profiles.c. */

#include "gui_equalizer.h"
#include "../../widgets/builders/screen_builders.h"
#include <lvgl/lvgl.h>
#include <stdbool.h>

extern lv_event_cb_t eq_profiles_download_cb;
extern bool (*eq_profiles_download_available)(void);
extern lv_obj_t * eq_profiles_screen;
extern char eq_current_profile_name[256];
extern lv_obj_t * eq_profiles_title_label;
extern lv_obj_t * eq_profiles_edit_btn;
extern gui_popup_t eq_profile_delete_popup;
extern gui_popup_t eq_save_choice_popup;

/* In gui_equalizer.c. */
void eq_profile_display_name(const char * name, char * out, size_t size);
void eq_set_current_profile_from_path(const char * path);
void eq_refresh_all_widgets(void);

/* In gui_equalizer_profiles.c. */
void eq_profiles_free_paths(void);
void eq_build_profile_delete_popup(void);
lv_obj_t * eq_build_profiles_screen(void);
void eq_load_profile_btn_cb(lv_event_t * e);
void eq_build_save_choice_popup(void);
void eq_save_profile_btn_cb(lv_event_t * e);

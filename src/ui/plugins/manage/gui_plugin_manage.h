#ifndef GUI_PLUGIN_MANAGE_H
#define GUI_PLUGIN_MANAGE_H

#include <lvgl/lvgl.h>

/* Settings -> System -> Plugins screen: lists all *.lua files in <SD>/.plugins/ with immediate-persist toggles
 * and a "Refresh plugins" action. Leaving the screen coalesces any toggle changes into one UI/plugin reload;
 * "Refresh plugins" triggers that reload immediately to pick up newly added files. */
lv_obj_t * gui_plugin_manage_build_screen(void);
lv_obj_t * gui_plugin_manage_get_screen(void);

/* Builds/tears down this module's one screen -- called alongside
 * gui_settings_init()/gui_settings_teardown() (gui.c, gui_reload.c), same
 * lifecycle as every other settings sub-screen. */
void gui_plugin_manage_init(void);
void gui_plugin_manage_teardown(void);

/* Numeric scroll state only; never exposes an LVGL object across reload. */
int32_t gui_plugin_manage_scroll_y(void);
void gui_plugin_manage_restore_scroll_y(int32_t scroll_y);

/* Applies pending toggle changes once the screen has left the navigation
 * stack without an unload event. Called from the main poll. */
void gui_plugin_manage_poll(void);

/* Reached from the "Plugins" row on Settings -> System. */
void gui_plugin_manage_row_cb(lv_event_t * e);

#endif /* GUI_PLUGIN_MANAGE_H */

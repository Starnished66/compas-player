#ifndef GUI_LYRICS_H
#define GUI_LYRICS_H
#include <stdbool.h>
#include "lvgl/lvgl.h"
#include "../../../network/services/subsonic_client.h"

void gui_lyrics_init(void);
/* Deletes everything this module owns so gui_reload.c's in-process UI
 * reload can call gui_lyrics_init() again from a clean slate. */
void gui_lyrics_teardown(void);
/* True only while the lyrics pane is visible on the active screen. */
bool gui_lyrics_is_visible(void);
/* Includes released scroll momentum, rebound, and automatic line following. */
bool gui_lyrics_is_scrolling(void);

void gui_lyrics_poll_load(void);
void gui_lyrics_load_track(int index, const char * path);
void gui_lyrics_load_subsonic(int index, const subsonic_server_t * server,
                             const char * song_id, const char * artist, const char * title);
/* Precomputes or updates line geometry without changing list visibility,
 * parenting, scroll position, or row-pool state. */
void gui_lyrics_prepare_layout(void);

/* Look of the embedded pane, from the player layout's roles. Colors apply to
 * every embedded pane where has_normal / has_active is set; align and
 * on_empty_tap only to a pane placed by gui_lyrics_show_embedded_area().
 * The struct is copied. NULL restores the defaults. */
typedef struct {
    bool has_normal;
    lv_color_t normal;
    bool has_active;
    lv_color_t active;
    bool has_align;
    lv_text_align_t align;
    bool active_marker; /* Accent rule beside the current embedded lyric. */
    void (*on_empty_tap)(void);
} gui_lyrics_look_t;
void gui_lyrics_set_look(const gui_lyrics_look_t * look);
/* Same as gui_lyrics_prepare_layout() for an embedded pane `width` pixels wide. */
void gui_lyrics_prepare_layout_for_width(int32_t width);
/* Like gui_lyrics_show_embedded() for the exact rectangle x, y, w, h of parent
 * (a layout's own lyrics area). */
void gui_lyrics_show_embedded_area(lv_obj_t * parent, int32_t x, int32_t y, int32_t w, int32_t h);
/* Borrows parent for content only; no navigation or player chrome changes.
 * Caller must hide before deleting parent (including player teardown). */
void gui_lyrics_show_embedded(lv_obj_t * parent, int32_t top, int32_t height);
/* Prepares the same full-width or layout-area pane hidden before motion. */
void gui_lyrics_prepare_embedded(lv_obj_t * parent, int32_t x, int32_t y,
                                int32_t width, int32_t height, bool area_mode);
void gui_lyrics_hide_embedded(void);
void lyrics_font_size_settings_row_cb(lv_event_t * e);

bool gui_lyrics_has_background_work(void);
void gui_lyrics_cancel_background_work(void);
void gui_lyrics_refresh_layout(void);

#endif

#ifndef GUI_PLAYER_INTERNAL_H
#define GUI_PLAYER_INTERNAL_H

/* Declarations shared between the gui_player*.c files and the artwork code in
 * ../artwork/. Nothing else includes this header; public API stays in
 * gui_player.h. Grows as gui_player.c is split. */

#include <stdbool.h>
#include <lvgl/lvgl.h>
#include "../../network/subsonic/gui_subsonic.h"
#include "../../../audio/engine/audio.h"
#include "../artwork/player_artwork_jobs.h"
#include "../../../library/metadata/parsing/metadata.h"
#include "../../../library/remote/remote_track.h"
#include "../lyrics/player_inline_lyrics.h"

/* Used by the queue code in ../queue/. */
void request_track_metadata(int index, bool notify, bool probe, bool audio_tags);
void player_show_empty_queue(void);

/* Used by the queue controller and remote queue in ../queue/. */
void player_set_song_count(int index, int total);
void playback_intent_bump(void);
void player_playback_generation_reset(void);

/* Used by the playback controller in ../transport/player_playback.c. */
bool seed_track_metadata(int index, track_metadata_t * out_meta);
void prepare_track_metadata(int index, bool notify, bool probe, bool audio_tags,
                            bool submit_request);
void clear_selection_metadata_seed(void);
void request_track_audio_metadata(int index);

/* Display-label and progress owner in gui_player.c, used by the metadata
 * pipeline in gui_player_metadata.c. */
extern lv_obj_t * song_count_label;
lv_obj_t * gui_player_rating_control(void);
extern lv_obj_t * progress_slider;
void player_set_track_display_text(const char * title, const char * artist, const char * album);
void player_set_format_badge_text(const char * text);
void player_progress_display_reset(void);
void player_progress_display_set_deferred(double position, double duration_seconds);
double player_progress_deferred_duration(void);
void player_track_change_timeline_play(void);

/* Cover decode launchers in gui_player.c, used for artwork dispatch. */
void cover_decode_request_snapshot_frost(cover_decode_request_t * req);
void launch_cover_decode_req(cover_decode_request_t r);
void launch_cover_decode_from_track(int for_index, const char * track_path, const char * artist,
                                    const char * album, const char * album_artist);
void launch_cover_decode_from_url(int for_index, const char * url, bool verify_tls);
void launch_cover_decode_from_subsonic(int for_index, const subsonic_server_t * server, const char * cover_id,
                                       bool allow_net);

/* Metadata pipeline in gui_player_metadata.c, used by gui_player.c. */
void player_metadata_request_current_for_init(void);
void player_metadata_invalidate_queue(void);
void player_metadata_invalidate_ui(void);
void player_reset_now_playing_extras(void);
void show_now_playing_rating(int stars);
void maybe_prefetch_next_cover(void);
void player_next_cover_prefetch_reset(void);

/* Track-source helpers in gui_player_track_source.c. */
typedef struct {
    const subsonic_stream_song_meta_t * subsonic; /* borrowed, NULL if none */
    bool is_subsonic;
    remote_track_meta_t remote;                   /* valid only when is_remote */
    bool is_remote;                               /* a registered entry matched */
} track_source_t;

bool is_http_url(const char * path);
const char * info_path_hint(const char * path);
audio_codec_t info_codec_from_hint(const char * hint);
void info_container_from_hint(const char * hint, char out[16]);
const subsonic_stream_song_meta_t * subsonic_meta_for_path(int index, const char * path);
void track_source_resolve(int index, const char * path, track_source_t * out);
void replaygain_for_mode(int mode, const track_metadata_t * meta, bool * out_has_gain,
                         double * out_gain_db, bool * out_has_peak, double * out_peak);
void player_track_source_set_cached_format(const audio_current_format_info_t * format);

/* Count/badge row geometry in ../layout/player_count_row.c. The widgets stay
 * owned by gui_player.c. */
extern lv_obj_t * quality_pill;
extern lv_obj_t * format_badge_label;
void player_count_row_capture(lv_obj_t * count, lv_obj_t * pill, lv_obj_t * badge);
void player_count_row_refresh(void);
void player_count_row_reset(void);

/* More menu and delete-song popup in gui_player_more_menu.c. */
void build_delete_song_popup(void);
void more_icon_event_cb(lv_event_t * e);
void player_more_menu_teardown(void);
bool player_delete_song_popup_is_visible(void);
bool player_more_menu_is_visible(void);

/* Backdrop and cover widgets owned by gui_player.c, read live by
 * ../artwork/player_backdrop.c and player_cover.c. They are cleared with the
 * rest of the widget globals on teardown and layout rebuild, so the artwork
 * code never holds a copy. */
extern lv_obj_t * player_overlay_panel;
extern lv_obj_t * player_background_img;
extern lv_obj_t * cover_card;
extern lv_obj_t * cover_img;

/* Layout state owned by gui_player.c, read by the cover fit in
 * ../artwork/player_cover.c. */
extern bool player_layout_builtin;
extern lv_obj_t * player_cover_thumbnail;

typedef struct {
    lv_obj_t * img;
    const char * normal_path;
    const char * pressed_path;
} player_transport_btn_ctx_t;

typedef struct {
    lv_obj_t * cover_card;
    lv_obj_t * cover_img;
    lv_obj_t * title;
    lv_obj_t * play;
    lv_obj_t * progress;
    lv_obj_t * overlay;
    lv_obj_t * background;
    lv_obj_t * artist;
    lv_obj_t * album;
    lv_obj_t * fav_circle;
    lv_obj_t * fav_icon;
    lv_obj_t * pill;
    lv_obj_t * badge;
    lv_obj_t * pos;
    lv_obj_t * dur;
    lv_obj_t * count;
    lv_obj_t * order;
    lv_obj_t * prev;
    lv_obj_t * next;
    lv_obj_t * more;
    lv_obj_t * dismiss;
    lv_obj_t * volume;
    lv_obj_t * lyrics_area;
    lv_obj_t * lyrics_backdrop;
    lv_obj_t * lyrics_dim;
    lv_obj_t * lyrics_active;
    lv_obj_t * lyrics_toggle;
    lv_obj_t * cover_thumbnail;
    lv_obj_t * play_circle;
    lv_obj_t * transport_color;
    lv_obj_t * cover_fade;
    bool layout_has_overlay;
    player_transport_btn_ctx_t * prev_ctx, * next_ctx;
} player_roles_t;

extern lv_obj_t * player_screen;
extern lv_obj_t * player_order_icon;
extern lv_obj_t * player_rating_control;
extern bool player_rating_hidden;
extern bool player_waveform_seekbar;
extern lv_obj_t * player_pos_label;
extern lv_obj_t * player_dur_label;
extern lv_obj_t * player_layout_root;
extern lv_anim_timeline_t * player_timeline_track_change;
extern lv_anim_timeline_t * player_timeline_screen_enter;
extern lv_obj_t * player_play_circle;
extern bool player_artist_standin;
extern bool player_album_standin;

extern lv_obj_t * player_dismiss_btn;
extern lv_obj_t * artist_label;
extern lv_obj_t * album_label;
extern lv_obj_t * song_title_label;
extern lv_obj_t * favorite_circle;
extern lv_obj_t * play_btn;
extern lv_obj_t * prev_btn;
extern lv_obj_t * next_btn;

/* In gui_player.c. */
uint32_t player_timeline_play(lv_anim_timeline_t * timeline, lv_anim_completed_cb_t completed_cb,
                              bool * completion_attached, bool * runner_available);
void player_order_icon_event_cb(lv_event_t * e);
void player_transport_btn_press_event_cb(lv_event_t * e);
void player_transport_btn_ctx_delete_cb(lv_event_t * e);
void player_debug_transport_btn_cb(lv_event_t * e);
lv_obj_t * player_hit_rect(lv_obj_t * scr, int32_t x, int32_t y, int32_t w, int32_t h, lv_event_cb_t cb,
                           lv_color_t debug_color);
lv_obj_t * player_add_transport_hit_target(lv_obj_t * scr, int32_t center_x, int32_t width, int32_t top_y,
                                           int32_t bottom_y_exclusive, lv_event_cb_t cb,
                                           lv_color_t debug_color);
void player_forward_press(lv_obj_t * hit, lv_obj_t * icon);
void player_progress_slider_event_cb(lv_event_t * e);
lv_obj_t * player_create_hidden_label(lv_obj_t * parent);
void player_now_playing_group_click_cb(lv_event_t * e);

/* In gui_player_layout.c. */
player_inline_lyrics_view_t player_inline_view_for_bind(lv_obj_t * screen, lv_obj_t * cover_fade,
                                                        lv_obj_t * lyrics_area,
                                                        lv_anim_timeline_t * lyrics_open,
                                                        lv_anim_timeline_t * lyrics_close,
                                                        bool backdrop_contains_cover);
bool player_find_roles(lv_obj_t * scr, player_roles_t * r);
void player_publish_roles(lv_obj_t * scr, player_roles_t * r);
void player_apply_dismiss_opa(lv_obj_t * dismiss);
void player_bind_lyrics_look(lv_obj_t * scr, const player_roles_t * r);
void player_style_custom_layout(lv_obj_t * scr, const player_roles_t * r);
void player_bind_progress(lv_obj_t * scr, const player_roles_t * r);
void player_bind_transport_hits(lv_obj_t * scr, const player_roles_t * r);
void player_bind_lyrics_pane(lv_obj_t * scr, const player_roles_t * r, player_inline_lyrics_view_t * view);
void player_bind_rating(const player_roles_t * r);

#endif /* GUI_PLAYER_INTERNAL_H */

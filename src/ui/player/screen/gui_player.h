#pragma once
#include <lvgl/lvgl.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "../../../library/metadata/parsing/metadata.h"
#include "../../../core/persistence/settings.h"
#include "../../../audio/engine/audio.h"

typedef struct tagcache_snapshot metadata_db_snapshot_t;
typedef struct file_browser_index file_browser_index_t;


void gui_player_init(uint32_t screen_width, uint32_t screen_height);
/* Rebuilds only the player's widgets for a layout/size change. Returns false
 * without changing the UI while playback work, a popup, or an animation is
 * active; callers may retry the latest requested dimensions later. */
bool gui_player_rebuild_layout(uint32_t screen_width, uint32_t screen_height);
/* Deletes every screen/popup this module owns (including gui_track_info's,
 * via gui_track_info_teardown()) so gui_reload.c's in-process UI reload can
 * call gui_player_init() again from a clean slate. */
void gui_player_teardown(void);
/* Thread-safe: forget remembered "no cover" tracks after a library publication. */
void gui_player_invalidate_cover_negatives(void);
/* Quiesces player cover decoding while the generated artwork cache is being
 * rebuilt. Completion re-reads the playing track's cover. */
void gui_player_begin_cover_reload(void);
void gui_player_finish_cover_reload(void);
void gui_player_cancel_cover_reload(void);
/* Thread-safe: no player cover decode (which may write cache files) is running. */
bool gui_player_cover_decode_idle(void);
void gui_player_refresh_static_assets(void);
void gui_player_refresh_frosted_background(void);
/* Text and icon styles for everything drawn on the Now Playing backdrop (the
 * player and the quick drawer's player card). They keep the theme's text
 * colors while those contrast with the backdrop, else take Breeze's. */
lv_style_t * gui_player_backdrop_text_style(bool muted);
lv_style_t * gui_player_backdrop_icon_style(void);
void gui_player_update_backdrop_contrast(void);
void sync_player_topbar_visibility(lv_obj_t * screen);
void gui_player_poll_track_metadata(void);
void gui_player_poll_stream_metadata(void);
/* Supplies the exact visible list row for the next matching manual track
 * selection. The player copies display fields only; audio tags stay fresh. */
void gui_player_seed_selection_song(const char * path, const track_metadata_t * metadata);
/* Run optional artwork-cache pressure checks and idle maintenance from the
 * slower system housekeeping timer. */
void gui_player_service_artwork_cache(void);
void poll_cover_decode(void);
void gui_player_update_progress(void);
bool gui_player_sync_popup_pause(void);
void gui_format_time(double seconds, char * buf, size_t buf_size);
void show_volume_popup(int32_t percent);
void poll_volume_popup_timeout(void);
void refresh_play_btn_icon(void);
/* Recolored btn_play/btn_pause (white disc, accent-colored glyph). Falls
 * back to the stock path if decode failed. Shared by the player transport
 * row and the quick-drawer copy. */
const void * gui_player_play_btn_image_src(bool is_playing);
void refresh_format_badge(void);
void set_play_button_state(bool is_playing);
void hide_more_menu_popup(void);
bool gui_player_boot_prompt_blocked(void);

void configure_native_slider_rail(lv_obj_t * slider);
void cycle_play_mode(void);
void gui_player_set_play_mode(int mode);
void resolve_replaygain(const track_metadata_t * meta, bool * out_has_gain, double * out_gain_db, bool * out_has_peak, double * out_peak);

void favorite_icon_event_cb(lv_event_t * e);
/* Playback state semantic accessors and operations */
int gui_player_get_playlist_index(void);
bool gui_player_has_active_track(void);
/* Stop playback before an external process takes the audio device, retaining
 * the current queue position for an explicit Play action afterward. */
void gui_player_stop_for_external_session(void);
/* Frees the player's rebuildable caches before an external process runs; they
 * refill on use. */
void gui_player_release_memory_for_external_session(void);
void gui_player_release_memory_for_screen_off(void);
void gui_player_screen_off_release_wake(void);
/* Defer visual refresh work while the lyrics pane is moving. */
bool gui_player_lyrics_animation_in_progress(void);
const char * gui_player_get_current_track_path(void);
const char * gui_player_get_track_path_at(int index);
/* Resolve Subsonic stream identity by exact URL after validating the current
 * playlist slot; this remains valid when queue edits move stream entries. */
bool gui_player_get_subsonic_track_identity(int track_index, const char * path,
                                            char * title, size_t title_size,
                                            char * artist, size_t artist_size,
                                            char * album, size_t album_size);
int gui_player_get_queued_count(void);
void gui_player_queue_add(const char * path);
void gui_player_queue_add_many(const char * const * paths, int count);
/* Same atomic batch insertion, with success reported to bounded bulk-action
 * callers. The existing void API keeps its behavior for current callers. */
bool gui_player_queue_try_add_many(const char * const * paths, int count);
/* Same, without the "Added N songs" toast (plugin.queue_add). */
bool gui_player_queue_try_add_many_quiet(const char * const * paths, int count);
/* Bounded variant. Includes caller-owned staging bytes and estimated peak
 * queue storage in the admission check; failure leaves the queue unchanged. */
bool gui_player_queue_try_add_many_bounded(const char * const * paths, int count,
                                           size_t staging_bytes, size_t memory_limit);
void gui_player_queue_play_next(const char * path);
/* Indices in a snapshot identify occurrences, not paths. A revision makes
 * stale UI actions fail rather than acting on a different occurrence. */
uint64_t gui_player_queue_revision(void);
/* Explicit playback selection epoch; unlike audio generation/queue revision,
 * natural gapless advancement does not change this value. */
uint64_t gui_player_playback_intent_epoch(void);
bool gui_player_queue_snapshot(int ** order, int * count, int * current, uint64_t * revision);
void gui_player_sync_remote_queue(void);
bool gui_player_remote_queue_remove(int offset, uint64_t revision);
bool gui_player_remote_queue_clear(uint64_t revision);
/* Remote Control actions by displayed queue index; each
 * returns false and changes nothing when the revision is stale. */
bool gui_player_remote_queue_move(int from_offset, int to_offset, uint64_t revision);
bool gui_player_remote_queue_play(int offset, uint64_t revision);
/* Plays a file with its folder as the queue, like a Files tap. */
bool gui_player_play_folder_track(const char * track_path);
/* Installs a retained Files directory index as the current playlist. Takes
 * ownership of index on every return path. */
bool gui_player_play_folder_index(file_browser_index_t * index, unsigned playable_count,
                                  int play_mode);
/* Reloads the now-playing rating after a Remote Control edit. */
void gui_player_refresh_rating(void);
void gui_player_open_rating_popup(const char * path);
int gui_player_rating_path(const char * path);
void gui_player_set_rating_path(const char * path, int stars);
bool gui_player_queue_edit(uint64_t revision, int from, int to);
bool gui_player_queue_select(uint64_t revision, int index);
bool gui_player_queue_clear_all(void);
/* Reorder the current queue into its displayed order and select one row.
 * Lazy ranks and explicit path pointers are moved, not copied. */
bool gui_player_queue_restart_displayed(int selected_index);
bool gui_player_queue_save_as(const char * name);
bool gui_player_queue_save_as_poll(bool *done, bool *ok);
void gui_player_queue_checkpoint(void);
void gui_player_queue_checkpoint_urgent(void);
void gui_player_queue_poll_urgent(void);
bool gui_player_queue_write_busy(void);
bool gui_player_queue_checkpoint_failed(void);
/* Request the final checkpoint and poll until durable; never joins an active writer. */
bool gui_player_queue_flush(void);
void gui_player_queue_flush_cancel(void);
void gui_player_step_manual(int direction);
/* Time skipping applies only to manual transport within this directory. */
void gui_player_set_transport_skip(const char * directory, int seconds);
/* Apply physical seek steps in either direction, reusing touch seeking's
 * bounds and playback-generation guard. First resets the held target. */
void gui_player_hw_seek_steps(int direction, int step_count, bool is_first);
lv_obj_t * gui_player_get_screen(void);
/* Shows or hides the rating star, its disc and touch area in every layout
 * (rebuilds the Player screen when it exists). Rating stays in the song menu. */
void gui_player_set_rating_visible(bool visible);
bool gui_player_rating_visible(void);
/* Returns a malloc'd copy (caller frees) of the currently decoded RGB565
 * cover for `for_index`, square *out_edge x *out_edge, or NULL. Keeping
 * ownership inside gui_player avoids exposing a mutable buffer that is freed
 * and replaced on track changes. */
uint8_t * gui_player_copy_cover_rgb565(int for_index, int * out_edge);
/* The frosted (blurred, darkened) copy of the current cover, or NULL when
 * none has been produced -- flat layout mode, or no cover decoded yet. */
const lv_image_dsc_t * gui_player_get_current_reflection_dsc(void);
bool gui_player_is_seeking(void);
bool gui_player_volume_control_hit_test(lv_point_t point);

/* Never NULL: "" for an index with no path. */
const char * playlist_path_at(int index) __attribute__((returns_nonnull));
void free_playlist(void);
void on_file_selected(char ** new_playlist, int count, int selected_index);
void on_file_selected_stay(char ** new_playlist, int count, int selected_index);
void on_file_selected_at(char ** new_playlist, int count, int selected_index, double start_seconds);
void on_file_selected_lazy_all_songs(int selected_index);
void on_file_selected_lazy_all_songs_reverse(int selected_index);
void on_file_selected_lazy_recently_added(int selected_index);
void on_file_browser_selected(char ** new_playlist, int count, int selected_index);
struct file_browser_index;
void on_file_browser_index_selected(struct file_browser_index * index, unsigned playable_count,
                                    unsigned selected_playable);
void on_track_auto_advanced(int index);
void play_track_at(int index);
void play_track_at_from(int index, double start_seconds);
/* Records play-count only after the requested decoder is active. */
bool gui_player_local_playback_allowed(void);
bool gui_player_transport_button(int direction); /* -1 previous, 0 play/pause, 1 next */
void toggle_play_pause(void);
/* Pauses when the user's volume reaches zero and resumes that pause when it goes up. */
void gui_player_volume_pause_sync(int32_t percent);
/* The output went away: turning the volume up must not resume into nothing. */
void gui_player_volume_pause_cancel(void);
int compute_manual_step_index(int index, int direction);
void arm_next_track_for_audio(int current_index);

/* Applies a crossfade on/off change from either entry point (the Settings
 * switch or the quick drawer tile). Enabling it also re-enables gapless,
 * which crossfade depends on -- see the definition's own comment. */
void gui_player_set_crossfade_enabled(bool enabled);

/* Applies a gapless on/off change from either entry point (the Settings
 * switch or the quick drawer tile). Disabling it also disables crossfade,
 * which depends on it -- see the definition's own comment. */
void gui_player_set_gapless_enabled(bool enabled);
void gui_player_set_replaygain_mode(int mode);
void commit_auto_advance(void);

void queue_add_song(const char * path);

void clear_player_source(void);
void set_player_source_file_browser(const char * dir, int row);
void set_player_source_all_songs(int selected_index);
void set_player_source_recently_added(int selected_index);
struct group_song_entry_s;
typedef struct group_song_entry_s group_song_entry_t;
void set_player_source_group_songs_direct(const group_song_entry_t * entries, int count, const char * title, int selected_index);

bool gui_player_has_background_work(void);
void gui_player_cancel_background_work(void);


int compute_auto_advance_index(int index);
void reset_decoder_failure_tracking(void);
extern bool user_seeking;
extern bool deferred_resume_pending;
extern double deferred_resume_position;
extern lv_obj_t * volume_slider;
bool build_saved_resume_playlist(char *** out_playlist, int * out_count, int * out_index);
bool build_sd_card_resume_playlist(char *** out_playlist, int * out_count, int * out_index, double * out_position);
bool gui_player_restore_sd_queue(bool is_boot);
/* Effective boot resume mode: Car Mode overrides the normal resume setting. */
int gui_player_boot_resume_mode(void);
void gui_player_notify_sd_unmounted_immediate(void);
void gui_player_notify_sd_mounted(void);
void gui_player_handle_sd_unmount(void);
/* A USB drive mounted at root went away: stops and clears the queue when its track played from there. */
void gui_player_handle_storage_removed(const char * root);
bool install_saved_resume_playlist(char ** resume_playlist, int resume_count);
void prepare_deferred_resume(int index, double start_seconds);


int32_t gui_player_get_volume_percent(void);
void gui_player_set_volume_percent(int32_t percent);
/* Remember volume changes in the active mode without changing audio output. */
void gui_player_remember_volume_percent(int32_t percent);
/* Switch volume profiles and persist Car Mode's enabled state. */
void gui_player_set_car_mode_enabled(bool enabled);
bool gui_player_volume_is_being_adjusted(void);
const char * gui_player_get_now_playing_title(void);
const char * gui_player_get_now_playing_folder(void);
const char * gui_player_get_now_playing_album(void);
const char * gui_player_get_now_playing_genre(void);
int gui_player_get_now_playing_track_number(void);


void gui_player_handle_auto_advance(void);
void gui_player_handle_track_finished(void);
/* Called after every natural move to the next song, whichever path saw it. */
void gui_player_set_next_track_hook(void (*hook)(void));
void gui_player_run_next_track_hook(void);
void gui_player_handle_playback_error_ex(audio_error_t err, uint64_t err_generation);
void gui_player_poll_confirmed_playback(void);
/* Reconcile current/next waveform jobs independently of display refresh. */
void gui_player_poll_waveform(void);

void gui_player_sync_topbar_visibility(lv_obj_t * screen);
/* Shift the back button up into the status bar's place when the bar is hidden. */
void gui_player_apply_dismiss_topbar(bool topbar_hidden);
void gui_player_refresh_font_geometry(void);
lv_obj_t * gui_player_get_dismiss_btn(void);
/* UI-thread accessor; optional generation identifies pixel replacements. */
const lv_image_dsc_t * gui_player_get_current_cover_dsc(uint64_t * generation);

/* Takes ownership of the title ranks and the tap-time snapshot; rejects a stale generation. */
void on_file_selected_lazy_ranks(int *ranks, int count, int selected_index,
                                 metadata_db_snapshot_t *snapshot, int32_t generation);

/* Now-playing metadata cached for plugin.get_now_playing() (gui_player_metadata.c). */
#define PLUGIN_NOW_PLAYING_TEXT_MAX 128
extern char plugin_now_playing_title[PLUGIN_NOW_PLAYING_TEXT_MAX];
extern char plugin_now_playing_artist[PLUGIN_NOW_PLAYING_TEXT_MAX];
extern char plugin_now_playing_album[PLUGIN_NOW_PLAYING_TEXT_MAX];
extern double plugin_now_playing_duration;
extern bool plugin_now_playing_loaded;

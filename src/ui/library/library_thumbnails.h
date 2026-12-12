#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <lvgl/lvgl.h>
#include "../../library/artwork/decode/library_artwork_internal.h"
#include "../../library/metadata/db/metadata_db.h"

typedef enum {
    LIBRARY_THUMB_LIST_ALBUMS,
    LIBRARY_THUMB_LIST_ARTIST_ALBUMS,
    LIBRARY_THUMB_LIST_ARTISTS,
    LIBRARY_THUMB_LIST_ALBUM_ARTISTS,
    LIBRARY_THUMB_LIST_ALL_SONGS,
    LIBRARY_THUMB_LIST_RECENTLY_ADDED,
    LIBRARY_THUMB_LIST_FILES_SEARCH,
    LIBRARY_THUMB_LIST_GROUP_SONGS_SEARCH,
    LIBRARY_THUMB_LIST_GENRE_GROUPS,
    LIBRARY_THUMB_LIST_GENRE_ALBUMS,
    LIBRARY_THUMB_LIST_GROUP_SONGS_CUSTOM,
    LIBRARY_THUMB_LIST_GLOBAL_SEARCH,
    LIBRARY_THUMB_LIST_FILE_BROWSER /* keeps the browser's own row decorator */
} library_thumbnail_list_role_t;

typedef enum {
    LIBRARY_THUMB_POLICY_LAZY,
    LIBRARY_THUMB_POLICY_WARMUP_RETRY
} library_thumbnail_policy_t;

typedef struct {
    thumbnail_key_kind_t key_kind;
    metadata_db_group_kind_t artist_group_kind;
} library_thumbnail_context_t;

typedef enum {
    LIBRARY_THUMB_COVER_ALL,
    LIBRARY_THUMB_COVER_ALBUM
} library_thumbnail_cover_scope_t;

typedef struct {
    library_thumbnail_cover_scope_t scope;
    int64_t target_song_id;
    /* LIBRARY_THUMB_COVER_ALBUM: the album whose cached cover failures the worker forgets before
     * it reloads (copied at start; NULL leaves the failure cache alone). */
    const char *album;
    const char *album_artist;
} library_thumbnail_cover_request_t;

typedef struct {
    bool lazy_active;
    bool warmup_active;
    bool cover_active;
    bool cover_done;
    bool cover_cancelled;
    int cover_done_count;
    int cover_total_count;
    int cover_error_count;
    int decoded_cache_entries; /* Diagnostics only; zero without UI_PERF_TRACE. */
} library_thumbnail_status_t;

typedef bool (*library_thumbnail_policy_cb_t)(library_thumbnail_policy_t policy);
typedef library_thumbnail_context_t (*library_thumbnail_genre_context_cb_t)(void);
typedef bool (*library_thumbnail_detach_group_cb_t)(const lv_image_dsc_t *descriptor);
typedef void (*library_thumbnail_refresh_group_cb_t)(void);
typedef void (*library_thumbnail_show_busy_cb_t)(library_thumbnail_cover_scope_t scope);

/* All public methods and callbacks run on the LVGL thread unless explicitly
 * noted; the policy callback is the exception: the warmer thread also calls it,
 * so it must be thread-safe. Callbacks are synchronous. List/screen/overlay pointers are borrowed
 * and must be registered before use. forget_list() is safe after deletion:
 * it compares pointer identities only and never dereferences the object. */
void library_thumbnails_init(bool artist_images_enabled,
                             library_thumbnail_policy_cb_t policy,
                             library_thumbnail_genre_context_cb_t genre_context,
                             library_thumbnail_detach_group_cb_t detach_group,
                             library_thumbnail_refresh_group_cb_t refresh_group);
void library_thumbnails_bind_list(lv_obj_t *screen, lv_obj_t *list,
                                  library_thumbnail_list_role_t role);
void library_thumbnails_forget_list(lv_obj_t *list);
void library_thumbnails_decorate_group_row(lv_obj_t *list, lv_obj_t *row,
                                           lv_obj_t *image, int logical_index,
                                           int pool_slot, int64_t song_id,
                                           uint64_t artwork_key);
/* Writes row `logical_index`'s file path to `out`; false when it has none. Called only when a
 * decode has to be queued, never for a row whose cover is cached. */
typedef bool (*library_thumbnail_path_cb_t)(void *ctx, int logical_index, char *out, size_t size);
/* A file row's cover, for a list that decorates its own rows: `song_id` is the library song, or 0
 * for a file outside the library, whose cover is then decoded from the path `path_cb` gives. */
void library_thumbnails_decorate_file_row(lv_obj_t *list, lv_obj_t *row, lv_obj_t *image,
                                          int logical_index, int64_t song_id, uint64_t artwork_key,
                                          library_thumbnail_path_cb_t path_cb, void *path_ctx);
/* Like the group-row decorator, for a lone cover image that is not a list row
 * (the album page's hero): picture, placeholder and queueing only. The row's
 * padding is not touched, and nothing is written that already holds the value. */
void library_thumbnails_decorate_cover_image(lv_obj_t *list, lv_obj_t *row, lv_obj_t *image,
                                             int64_t song_id, uint64_t artwork_key);
/* Main loop, after a worker published: make the hand-off poll run now. */
/* One row's leading image: `cover`, or the placeholder when NULL (see the definition). */
void library_thumbnails_show_row_image(lv_obj_t *list, lv_obj_t *row, lv_obj_t *image, const lv_image_dsc_t *cover);
void library_thumbnails_dispatch_ready(void);
/* A visible-row decode is running or queued. */
bool library_thumbnails_busy(void);
/* Grows whenever a thumbnail (or a confirmed lack of one) lands in the cache. */
uint32_t library_thumbnails_commit_count(void);
/* Copies a cached album thumbnail (ALBUM_THUMBNAIL_PX square RGB565) for a page
 * that draws its own tiles. False when it is not cached yet, or *out_no_art
 * when the album is known to have no cover. */
bool library_thumbnails_copy_artist_photo(uint64_t key, uint16_t * dst, bool * no_art);
void library_thumbnails_request_artist_photo(lv_obj_t * list, int64_t song_id, uint64_t key,
                                             metadata_db_group_kind_t kind, const char * name);
bool library_thumbnails_copy_album(uint64_t artwork_key, uint16_t *dst, bool *out_no_art);
/* Asks the shared pipeline to decode an album's thumbnail for `list` (the
 * visible, bound list); a no-op when cached, queued or the list is not shown. */
void library_thumbnails_request_album(lv_obj_t *list, int64_t song_id, uint64_t artwork_key);
/* Music-menu press on Artists / Album Artists: start decoding the thumbnails of `rows` rows from
 * `first_row` (the first row the list will show when it opens) on a background thread, so most are in the cache when the list is built. A no-op when
 * the cache already holds them, other artwork work is running, or artist images are off.
 * _collect() (the tap, just before the list is built) commits what has been staged by then. */
void library_thumbnails_prewarm_artists(bool album_artists, int first_row, int rows);
/* Stops a running or waiting prewarm without waiting for it (a drag, a cancelled press). */
void library_thumbnails_prewarm_cancel(void);
void library_thumbnails_prewarm_collect(void);
void library_thumbnails_begin_view(lv_obj_t *list);
void library_thumbnails_end_view(lv_obj_t *list);
void library_thumbnails_resume_screen(lv_obj_t *screen);
void library_thumbnails_group_rows_rebuilt(lv_obj_t *list);
void library_thumbnails_start_warmup(void);
void library_thumbnails_retry_warmup(void);
void library_thumbnails_cancel_warmup(void);
void library_thumbnails_invalidate_storage(void);
void library_thumbnails_note_album_page_open(void);
bool library_thumbnails_start_cover_reload(const library_thumbnail_cover_request_t *request,
                                           library_thumbnail_show_busy_cb_t show_busy);
/* Cancel then join without publishing the normal cover result. */
void library_thumbnails_cancel_cover_reload(void);
/* Abort-only join used before UI deletion; does not commit or refresh. */
void library_thumbnails_join_cover_abort(void);
/* Normal completion: caller first clears library_rescan_active; this joins,
 * consumes the handoff, and refreshes registered lists. */
void library_thumbnails_finish_cover_reload(void);
void library_thumbnails_get_status(library_thumbnail_status_t *out);
void library_thumbnails_set_artist_images_enabled(bool enabled);
void library_thumbnails_invalidate_album(uint64_t album_key);
void library_thumbnails_invalidate_publication_view(void);
void library_thumbnails_invalidate_publication(bool clear_all, bool invalidate_artists);
void library_thumbnails_resize_alias_cache(void);
void library_thumbnails_clear_cache(void);
/* Invalidates/cancels thumbnail work, joins the lazy decoder and ordinary
 * warmer, discards (does not commit) preload, and retains cache contents.
 * Cover-runner abort/finish joins are explicit. Cache clearing is separate. */
void library_thumbnails_quiesce(void);
void library_thumbnails_release_memory(void);

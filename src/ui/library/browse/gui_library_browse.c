#include "../../settings/gui_settings.h"
/* The Music lists: All Songs, Recently Added, Artists, Albums, Album Artist and Genres, with the album and genre loaders. */
#include "../../text/i18n/i18n.h"
#include "gui_library_internal.h"
#include "../../shell/gui_notifications.h"
#include "gui_album_header.h"
#include "gui_album_view.h"
#include "gui_library.h"
#include "../../network/subsonic/gui_subsonic.h"
#include "../../widgets/builders/gui_play_bar.h"
#include "gui_artist_data.h"
#include "gui_artist_page.h"
#include "../../../core/process/worker_thread.h"
#include "../library_selection_snapshot.h"
#include "../library_thumbnails.h"
#include "../../assets/assets.h"
#include "../../../library/tagcache/core/tagcache.h"
#include "../../../core/ui/display/ui_wake.h"
#include "gui_library_async.h"
#include <limits.h>
#include <stdatomic.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

uint64_t album_load_generation;

/* Row fill shared by All Songs and Recently Added; offset is the page's first
 * rank in the source's order, and rows are cached for selection only when the
 * DB generation held still across the page query. */
static void fill_song_page_rows(compact_list_page_row_t out_rows[], const song_row_t * rows, int n,
                                int offset, selection_snapshot_source_t source,
                                bool cacheable, int32_t generation) {
    for (int i = 0; i < n; i++) {
        memset(&out_rows[i], 0, sizeof(out_rows[i]));
        fill_song_page_visual(&out_rows[i], &rows[i]);
        if (cacheable)
            library_selection_snapshot_store(&rows[i], source, offset + i, generation);
    }
}

bool all_songs_title_reversed(void) {
    return current_settings.all_songs_sort_mode == 0 && current_settings.all_songs_sort_reverse;
}

static int title_fetch_page(int offset, int count, compact_list_page_row_t out_rows[], bool reverse) {
    int total = (int)metadata_db_get_song_count();
    if (offset < 0 || offset >= total || count <= 0) return 0;
    if (count > total - offset) count = total - offset;
    int first = title_order_index(reverse ? offset + count - 1 : offset, total, reverse);
    int32_t generation_before = 0, generation_after = 0;
    bool cacheable = metadata_db_try_get_generation(&generation_before);
    song_row_t *rows = malloc(sizeof(*rows) * (size_t)count);
    int n = rows ? metadata_db_get_songs_filtered_page(NULL, NULL, NULL, NULL, NULL, first, count, rows) : 0;
    if (cacheable)
        cacheable = metadata_db_try_get_generation(&generation_after) && generation_before == generation_after;
    if (reverse && n != count) n = 0;
    for (int i = 0; i < n; i++) {
        int rank = title_order_index(offset + i, total, reverse);
        fill_song_page_rows(&out_rows[i], &rows[reverse ? n - 1 - i : i], 1, rank,
                            SELECTION_SNAPSHOT_ALL_SONGS, cacheable, generation_before);
    }
    free(rows);
    return n;
}

int all_songs_fetch_page(void *ctx, int offset, int count, compact_list_page_row_t out_rows[]) {
    int rated = all_songs_rating_fetch_page(ctx, offset, count, out_rows);
    return rated >= 0 ? rated : title_fetch_page(offset, count, out_rows, all_songs_title_reversed());
}

int songs_title_fetch_page(void *ctx, int offset, int count, compact_list_page_row_t out_rows[]) {
    (void)ctx;
    return title_fetch_page(offset, count, out_rows, false);
}

/* A tapped All Songs row as a position in the title order. */
static int all_songs_song_index(int display_index) {
    if (library_search_showing_results(SEARCH_BINDING_ALL_SONGS))
        return search_remap_index(SEARCH_BINDING_ALL_SONGS, display_index);
    return all_songs_rating_active() ? all_songs_rating_rank_at(display_index, NULL) :
        title_order_index(display_index, (int)metadata_db_get_song_count(), all_songs_title_reversed());
}

/* Resolves one All-Songs display position to a real path -- for the
 * long-press context menu, which needs a path directly (unlike the click
 * handler, which goes through play_track_at_from() -> playlist_path_at()'s
 * own resolution instead). false if display_index is out of range (e.g.
 * raced a rescan shrinking the library between the tap and this lookup --
 * same stale-reference tolerance as playlist_path_at()'s own comment). */
static bool all_songs_resolve_path_at(int display_index, char * out, size_t out_size) {
    song_row_t row;
    if (metadata_db_get_songs_filtered_page(NULL, NULL, NULL, NULL, NULL, display_index, 1, &row) != 1) return false;
    snprintf(out, out_size, "%s", row.path);
    return true;
}

static void all_songs_row_click_cb(int display_index) {
    if (library_rescan_active) return;
    if (!library_search_showing_results(SEARCH_BINDING_ALL_SONGS) && all_songs_rating_active()) {
        int pos;
        if (all_songs_rating_rank_at(display_index, &pos) >= 0) all_songs_rating_play(pos);
        return;
    }
    display_index = all_songs_song_index(display_index);
    if (display_index < 0) return;
    library_selection_snapshot_seed(SELECTION_SNAPSHOT_ALL_SONGS, display_index, 0, NULL);
    if (all_songs_title_reversed())
        on_file_selected_lazy_all_songs_reverse(title_order_index(display_index,
            (int)metadata_db_get_song_count(), true));
    else {
        set_player_source_all_songs(display_index);
        on_file_selected_lazy_all_songs(display_index);
    }
}

static void all_songs_row_long_press_cb(int display_index) {
    if (library_rescan_active) return;
    display_index = all_songs_song_index(display_index);
    if (display_index < 0) return;
    char path[600];
    if (all_songs_resolve_path_at(display_index, path, sizeof(path))) open_song_context_menu(path);
}

songs_bar_t all_songs_bar, recent_bar;

static void all_songs_sort_cb(lv_event_t *e) {
    (void)e;
    gui_settings_open_sorting(GUI_LIBRARY_SORT_ALL_SONGS);
}

/* Builds the "All songs" screen with a paged provider
 * (compact_list_set_paged_provider()) so items are loaded incrementally
 * on scroll rather than materializing the full library in memory. */
lv_obj_t * build_all_songs_screen(void) {
    lv_obj_t *title;
    lv_obj_t * scr = build_compact_list_screen(TR("All songs"), generic_back_cb, NULL, 0, all_songs_row_click_cb,
                                                all_songs_row_long_press_cb, &all_songs_list, &title,
                                                LIST_ROW_WIDTH_WIDE, true, gui_theme_accent_style());
    lv_obj_t *sort = build_top_right_icon_button(scr, asset_path("breeze_rows/library_sorting.png"), all_songs_sort_cb);
    lv_obj_set_name(sort, "all_songs_sort_btn");
    lv_obj_align(sort, LV_ALIGN_TOP_RIGHT, -HEADER_BUTTON_WIDTH,
                 STATUS_BAR_CLEARANCE + (TITLE_ROW_HEIGHT - HEADER_BUTTON_WIDTH) / 2);
    reserve_title_width_before(title, sort);
    compact_list_set_row_height(all_songs_list, MUSIC_LIST_ROW_HEIGHT);
    all_songs_rearm();
    library_thumbnails_bind_list(scr, all_songs_list, LIBRARY_THUMB_LIST_ALL_SONGS);
    songs_play_bar_refresh(all_songs_list, &all_songs_bar, PLAY_ALL_SOURCE_ALL_SONGS);
    finalize_screen_navigation(scr);
    return scr;
}

/* Recently Added uses paged compact_list (like All Songs) because it covers
 * the entire library ordered by first_seen DESC, rowid DESC; no search or A-Z
 * index is attached to recency order. */
void format_song_identity(const song_row_t * row, char * out, size_t size) {
    char title[128], subtitle[256];
    gui_library_format_song_identity(row, title, sizeof(title), subtitle, sizeof(subtitle));
    snprintf(out, size, "%s\n%s", title, subtitle);
}

int recently_added_fetch_page(void * ctx, int offset, int count, compact_list_page_row_t out_rows[]) {
    (void) ctx;
    if (count <= 0) return 0;
    int32_t generation_before = 0, generation_after = 0;
    bool cacheable = metadata_db_try_get_generation(&generation_before);
    song_row_t * rows = malloc(sizeof(song_row_t) * (size_t) count);
    int n = rows ? metadata_db_get_songs_page_by_recency(offset, count, rows) : 0;
    if (cacheable)
        cacheable = metadata_db_try_get_generation(&generation_after) && generation_before == generation_after;
    fill_song_page_rows(out_rows, rows, n, offset, SELECTION_SNAPSHOT_RECENTLY_ADDED,
                        cacheable, generation_before);
    free(rows);
    return n;
}

/* Same role as all_songs_resolve_path_at() above, against the recency order. */
static bool recently_added_resolve_path_at(int display_index, char * out, size_t out_size) {
    song_row_t row;
    if (metadata_db_get_songs_page_by_recency(display_index, 1, &row) != 1) return false;
    snprintf(out, out_size, "%s", row.path);
    return true;
}

/* A tapped Recently Added row as a position in the recency order. */
static int recently_added_song_index(int display_index) {
    if (library_search_showing_results(SEARCH_BINDING_RECENTLY_ADDED))
        return search_remap_index(SEARCH_BINDING_RECENTLY_ADDED, display_index);
    return display_index;
}

static void recently_added_row_click_cb(int display_index) {
    if (library_rescan_active) return;
    display_index = recently_added_song_index(display_index);
    if (display_index < 0) return;
    /* on_file_selected_lazy_recently_added() builds the queue lazily,
     * identity-mapped into the DB's own first_seen-DESC order (the same
     * display order this screen's paged provider uses) -- see its own
     * comment. Tap-to-play here is DB-driven end to end, same as All Songs. */
    library_selection_snapshot_seed(SELECTION_SNAPSHOT_RECENTLY_ADDED, display_index, 0, NULL);
    set_player_source_recently_added(display_index);
    on_file_selected_lazy_recently_added(display_index);
}

static void recently_added_row_long_press_cb(int display_index) {
    if (library_rescan_active) return;
    display_index = recently_added_song_index(display_index);
    if (display_index < 0) return;
    char path[600];
    if (recently_added_resolve_path_at(display_index, path, sizeof(path))) open_song_context_menu(path);
}

lv_obj_t * build_recently_added_screen(void) {
    lv_obj_t * scr = build_compact_list_screen(TR("Recently added"), generic_back_cb, NULL, 0, recently_added_row_click_cb,
                                                recently_added_row_long_press_cb, &recently_added_list, NULL,
                                                LIST_ROW_WIDTH_WIDE, true, gui_theme_accent_style());
    compact_list_set_row_height(recently_added_list, MUSIC_LIST_ROW_HEIGHT);
    compact_list_set_paged_provider(recently_added_list, recently_added_fetch_page, NULL,
                                     (int) metadata_db_get_song_count());
    library_thumbnails_bind_list(scr, recently_added_list, LIBRARY_THUMB_LIST_RECENTLY_ADDED);
    songs_play_bar_refresh(recently_added_list, &recent_bar, PLAY_ALL_SOURCE_RECENTLY_ADDED);
    finalize_screen_navigation(scr);
    return scr;
}

void all_songs_tile_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    nav_push(all_songs_screen);
}

/* All Songs / Recently Added: the same two starts over the whole library. */
static void songs_bar_start(lv_event_t * e, int source, bool shuffle) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED || library_rescan_active) return;
    gui_player_seed_selection_song(NULL, NULL);
    playlist_start_source = source;
    playlist_start_selected(shuffle);
}
static void all_songs_play_cb(lv_event_t * e) { songs_bar_start(e, PLAY_ALL_SOURCE_ALL_SONGS, false); }
static void all_songs_shuffle_cb(lv_event_t * e) { songs_bar_start(e, PLAY_ALL_SOURCE_ALL_SONGS, true); }
static void recent_play_cb(lv_event_t * e) { songs_bar_start(e, PLAY_ALL_SOURCE_RECENTLY_ADDED, false); }
static void recent_shuffle_cb(lv_event_t * e) { songs_bar_start(e, PLAY_ALL_SOURCE_RECENTLY_ADDED, true); }

/* (Re)builds the bar when the library's track count changed; no bar for an empty library. */
void songs_play_bar_refresh(lv_obj_t * list, songs_bar_t * bar, int source) {
    if (!list) return;
    int64_t tracks = metadata_db_get_song_count();
    if (bar->obj && bar->tracks == tracks) return;
    if (bar->obj) {
        compact_list_set_paged_header(list, NULL, 0);
        lv_obj_delete(bar->obj);
        bar->obj = NULL;
    }
    bar->tracks = tracks;
    if (tracks <= 0) return;
    bool all = source == PLAY_ALL_SOURCE_ALL_SONGS;
    bar->obj = gui_album_view_play_bar_build(list, LIST_ROW_WIDTH_WIDE, tracks,
        all ? all_songs_play_cb : recent_play_cb, all ? all_songs_shuffle_cb : recent_shuffle_cb);
    lv_obj_update_layout(bar->obj);
    compact_list_set_paged_header(list, bar->obj, lv_obj_get_height(bar->obj));
}

/* Recolour live and cached rating headers as well as the long-lived Play labels. */
void gui_library_accent_changed(void) {
    compact_list_recolor_section_ratings();
    if (all_songs_bar.obj) gui_play_bar_restyle(all_songs_bar.obj);
    if (recent_bar.obj) gui_play_bar_restyle(recent_bar.obj);
}

static void set_album_cover_key(compact_list_page_row_t * out, const group_row_t * row, const song_row_t * representative) {
    if (row->album_artist[0]) {
        albumart_info_t info = {0};
        snprintf(info.albumartist, sizeof(info.albumartist), "%s", row->album_artist);
        snprintf(info.album, sizeof(info.album), "%s", row->name);
        out->artwork_key = albumart_thumbnail_key(&info);
    } else if (representative) {
        out->artwork_key = song_album_thumbnail_key(representative);
    }
}

/* Cover key for an album row: by (album artist, album) when the album artist
 * is known, else from the representative song's own tags. */
void fill_album_cover_key(compact_list_page_row_t * out, const group_row_t * row) {
    song_row_t representative;
    bool have = !row->album_artist[0] && metadata_db_get_song_by_id(row->first_song_id, &representative);
    set_album_cover_key(out, row, have ? &representative : NULL);
}

/* Albums-list row: subtitle "album artist · year" (year from the representative
 * song) and cover key, reading that song once. */
void fill_album_row_details(compact_list_page_row_t * out, const group_row_t * row) {
    song_row_t representative;
    bool have = metadata_db_get_song_by_id(row->first_song_id, &representative);
    gui_artist_page_album_artist_year(out->subtitle, sizeof(out->subtitle), row->album_artist,
                                      have ? representative.tags.release_year : 0);
    set_album_cover_key(out, row, have ? &representative : NULL);
}

/* Unfiltered (NULL filter, "every album in the library") -- uses metadata_
 * db_get_albums_page_filtered() rather than metadata_db_get_groups_page(
 * METADATA_DB_GROUP_ALBUM, ...), since the latter groups by album name
 * alone (the exact bug this session fixed) and this screen must show the
 * corrected (album, album_artist) grouping. */
int albums_fetch_page(void * ctx, int offset, int count, compact_list_page_row_t out_rows[]) {
    (void) ctx;
    int rated = albums_rating_fetch_page(ctx, offset, count, out_rows);
    if (rated >= 0) return rated;
    if (rated == -2) return 0; /* stale canonical snapshot; let its poller rebuild it */
    group_row_t * rows = malloc(sizeof(group_row_t) * (size_t) count);
    int n = rows ? metadata_db_get_albums_page_sorted(NULL, effective_album_sort(), offset, count, rows) : 0;
    for (int i = 0; i < n; i++) {
        snprintf(out_rows[i].label, sizeof(out_rows[i].label), "%s", rows[i].name);
        out_rows[i].identity = rows[i].first_song_id;
        fill_album_row_details(&out_rows[i], &rows[i]);
        snprintf(out_rows[i].trailing_asset, sizeof(out_rows[i].trailing_asset),
                 "%s", "navigation/more.png");
    }
    free(rows);
    return n;
}

#define PRESS_RESOLVED_TTL_MS 3000
static struct {
    bool valid;
    int source, index;
    group_row_t group;
    uint32_t tick;
} press_resolved;

void press_resolved_set(int source, int index, const group_row_t * group) {
    press_resolved.valid = true;
    press_resolved.source = source;
    press_resolved.index = index;
    press_resolved.group = *group;
    press_resolved.tick = lv_tick_get();
}

void press_resolved_clear(void) { press_resolved.valid = false; }

/* True and `out` filled when the press of this very row resolved it a moment ago. */
bool press_resolved_take(int source, int index, group_row_t * out) {
    bool ok = press_resolved.valid && press_resolved.source == source && press_resolved.index == index &&
              lv_tick_elaps(press_resolved.tick) <= PRESS_RESOLVED_TTL_MS && !library_rescan_active;
    press_resolved.valid = false;
    if (ok) *out = press_resolved.group;
    return ok;
}

static void artist_row_click_cb(int index) {
    if (library_rescan_active) return;
    group_row_t group;
    if (!press_resolved_take(PRESS_SRC_ARTISTS, index, &group)) {
        int resolved = search_remap_index(SEARCH_BINDING_ARTISTS, index);
        if (metadata_db_get_groups_page(METADATA_DB_GROUP_ARTIST, resolved, 1, &group) != 1) return;
    }
    artist_open_song_hint = group.song_count;
    show_artist_albums(group.name, METADATA_DB_GROUP_ARTIST);
}

/* A touch on an artist row starts the aggregate the artist page needs. The page
 * asks for the same artist, sort and generation, which keeps this job; a touch
 * that does not become a tap cancels it (nothing is shown from it meanwhile). */
static void artist_prefetch_press(int index, bool pressed, int binding, metadata_db_group_kind_t kind,
                                  int press_source) {
    press_resolved_clear();
    if (!pressed) { gui_artist_data_close(); return; }
    if (library_rescan_active) return;
    group_row_t group;
    if (metadata_db_get_groups_page(kind, search_remap_index(binding, index), 1, &group) != 1) return;
    press_resolved_set(press_source, index, &group);
    gui_artist_data_open(kind, group.name, effective_group_album_sort(kind));
}

static void artist_row_press_cb(int index, bool pressed) {
    artist_prefetch_press(index, pressed, SEARCH_BINDING_ARTISTS, METADATA_DB_GROUP_ARTIST, PRESS_SRC_ARTISTS);
}

/* artist_filter scopes an album to one credited artist, for the Artists
 * drill-down where a track tagged "A;B" puts the album under both. The album
 * group's own song_count covers the whole album, so a filtered listing has to
 * count its own rows or it would promise tracks it will not show. Album
 * Artists and the plain Albums list pass NULL and keep the whole album. */
group_song_entry_t * load_album_entries_filtered(const char * name, const char * album_artist,
                                                 int song_count, const char * artist_filter,
                                                 int * out_count, const atomic_bool * cancel) {
    *out_count = 0;
    int32_t generation_before = 0;
    bool snapshot_generation_valid = metadata_db_try_get_generation(&generation_before);
    if (artist_filter && artist_filter[0]) {
        int64_t filtered = metadata_db_count_songs_filtered(NULL, artist_filter, album_artist, name, NULL);
        song_count = filtered > 0 && filtered <= INT_MAX ? (int) filtered : 0;
    }
    if (song_count <= 0) return NULL;
    song_row_t * songs = calloc((size_t) song_count, sizeof(*songs));
    group_song_entry_t * entries = calloc((size_t) song_count, sizeof(*entries));
    if (!songs || !entries) { free(songs); free(entries); return NULL; }
    int n = 0;
    while (n < song_count) {
        if (cancel && atomic_load_explicit(cancel, memory_order_relaxed)) break;
        int want = song_count - n;
        if (want > 64) want = 64;
        int got = (artist_filter && artist_filter[0])
                      ? metadata_db_get_songs_filtered_page(NULL, artist_filter, album_artist, name, NULL,
                                                            n, want, songs + n)
                      : metadata_db_get_album_songs(name, album_artist, n, songs + n, want);
        if (got <= 0) break;
        n += got;
        if (got < want) break;
    }
    if (n <= 0 || (cancel && atomic_load_explicit(cancel, memory_order_relaxed))) {
        free(songs);
        free_group_song_entries(entries, song_count);
        return NULL;
    }
    int32_t generation_after = 0;
    if (!snapshot_generation_valid || !metadata_db_try_get_generation(&generation_after) ||
        generation_before != generation_after)
        snapshot_generation_valid = false;
    qsort(songs, (size_t)n, sizeof(*songs), cmp_song_disc_track);
    if (snapshot_generation_valid) {
        int snapshot_count = n < GROUP_SONGS_PAGE_SIZE ? n : GROUP_SONGS_PAGE_SIZE;
        for (int i = 0; i < snapshot_count; i++)
            library_selection_snapshot_store(&songs[i], SELECTION_SNAPSHOT_GROUP, -1, generation_before);
    }
    bool multi_disc = album_songs_are_multi_disc(songs, n);
    for (int i = 0; i < n; i++) {
        char title[384];
        format_music_submenu_identity(&songs[i], title, sizeof(title));
        entries[i].path = strdup(songs[i].path);
        entries[i].title = strdup(title);
        entries[i].song_id = songs[i].id;
        entries[i].artwork_key = song_album_thumbnail_key(&songs[i]);
        if (!entries[i].path || !entries[i].title) {
            free(songs);
            free_group_song_entries(entries, song_count);
            return NULL;
        }
    }
    set_album_disc_headers(songs, n, multi_disc, entries);
    gui_album_header_record(songs, n, album_artist, name);
    free(songs);
    *out_count = n;
    return entries;
}

/* The artist whose album list is on screen, when that list is a plain artist
 * rather than an album artist. NULL elsewhere, so only the Artists path
 * scopes an album to one contributor. */

#define ALBUM_PREFETCH_TTL_MS 3000
album_load_request_t * album_load_job, * album_load_pending;
static pthread_t album_load_thread;
lv_timer_t * album_load_timer;
atomic_int album_orphans; /* given-up album reads still running, see gui_library_async.h */

static void free_album_load_request(album_load_request_t * request) {
    if (!request) return;
    free_group_song_entries(request->entries, request->count);
    free(request);
}

/* Tracks of an album as the Albums list counts them (0 when it is not listed). */
int album_group_song_count(const char * name, const char * album_artist) {
    group_row_t group;
    return metadata_db_resolve_album_group(name, album_artist, &group) ? group.song_count : 0;
}

static void * album_load_worker(void * arg) {
    album_load_request_t * request = arg;
    worker_lower_priority(WORKER_NICE_BACKGROUND);
    int song_count = request->group.song_count;
    if (request->refresh && !request->artist_filter[0])
        song_count = album_group_song_count(request->group.name, request->group.album_artist);
    request->entries = load_album_entries_filtered(request->group.name, request->group.album_artist,
        song_count, request->artist_filter, &request->count, &request->cancel);
    atomic_store_explicit(&request->done, true, memory_order_release);
    if (library_async_worker_done(&request->fin, &album_orphans)) free_album_load_request(request); /* the owner gave it up */
    ui_wake_notify(); /* populate the page on the next loop pass, not the next 25 ms poll */
    return NULL;
}

/* Gives up a running read without waiting for it: the worker (a card read cannot be
 * interrupted) frees the request when it ends, and nothing it produces is looked at. */
static void album_load_abandon(album_load_request_t * request) {
    atomic_store_explicit(&request->cancel, true, memory_order_relaxed);
    pthread_detach(album_load_thread);
    if (library_async_abandon(&request->fin, &album_orphans)) free_album_load_request(request);
}

static bool start_album_load(album_load_request_t * request) {
    if (pthread_create(&album_load_thread, NULL, album_load_worker, request) != 0) return false;
    album_load_job = request;
    return true;
}

static void album_load_poll(lv_timer_t * timer) {
    if (album_load_job && album_load_job->prefetch) {
        /* Not tapped (yet): keep a finished read for the tap, drop it once it
         * was cancelled or has waited too long. */
        if (lv_tick_elaps(album_load_job->prefetch_tick) > ALBUM_PREFETCH_TTL_MS)
            atomic_store_explicit(&album_load_job->cancel, true, memory_order_relaxed);
        if (!atomic_load_explicit(&album_load_job->cancel, memory_order_relaxed) ||
            !atomic_load_explicit(&album_load_job->done, memory_order_acquire)) return;
        pthread_join(album_load_thread, NULL);
        free_album_load_request(album_load_job);
        album_load_job = NULL;
    }
    if (album_load_job && atomic_load_explicit(&album_load_job->done, memory_order_acquire)) {
        /* Do not modify the destination while a transition shows its frozen
         * loading snapshot. Back navigation is allowed throughout the read. */
        if (gui_navigation_transition_in_progress()) return;
        pthread_join(album_load_thread, NULL);
        album_load_request_t * request = album_load_job;
        album_load_job = NULL;
        bool current = request->generation == album_load_generation &&
            library_screen_in_navigation(group_songs_screen) &&
            group_songs_refresh_source == GROUP_SONGS_REFRESH_ALBUM &&
            !atomic_load_explicit(&request->cancel, memory_order_relaxed);
        if (current && request->refresh) {
            /* Read from the published catalog, so a cover reload or a scan that has not
             * published yet does not make it stale; a publication brings its own refresh. */
            if (request->catalog_generation == tagcache_generation()) {
                group_song_entry_t * entries = request->entries;
                int count = request->count;
                request->entries = NULL;
                request->count = 0;
                group_songs_replace_refreshed_entries(entries, entries ? count : 0);
                gui_navigation_invalidate_back_snapshot(group_songs_screen);
            }
        } else if (current) {
            bool valid = request->catalog_generation == tagcache_generation() && !library_rescan_active;
            if (valid && request->entries) {
                set_group_songs_entries_owned(request->entries, request->count);
                request->entries = NULL;
                request->count = 0;
            }
            populate_group_songs_rows();
            gui_navigation_invalidate_back_snapshot(group_songs_screen);
            if (lv_screen_active() == group_songs_screen) {
                if (!valid) show_info_toast(TR("Library changed. Open the album again."));
                else if (!group_songs_count) show_error_toast(TR("Cannot load album tracks"));
                else if (request->autoplay_mode >= 0)
                    (void) play_current_group((play_mode_t) request->autoplay_mode);
            }
        }
        free_album_load_request(request);
    }
    if (!album_load_job && album_load_pending) {
        album_load_request_t * request = album_load_pending;
        album_load_pending = NULL;
        lv_timer_set_period(timer, POLL_FAST_MS);
        if (request->generation != album_load_generation ||
            !library_screen_in_navigation(group_songs_screen)) {
            free_album_load_request(request);
        } else if (library_async_kind_saturated(&album_orphans)) {
            album_load_pending = request; /* two stalled reads: it starts when one ends */
            lv_timer_set_period(timer, POLL_SATURATED_MS); /* a worker exit wakes the loop anyway */
        } else if (!start_album_load(request)) {
            free_album_load_request(request);
            show_error_toast(TR("Cannot load album tracks"));
            if (lv_screen_active() == group_songs_screen) populate_group_songs_rows();
        }
    }
    if (!album_load_job && !album_load_pending) {
        lv_timer_set_period(timer, POLL_FAST_MS);
        lv_timer_pause(timer);
    }
}

void cancel_album_load(void) {
    cancel_genre_load();
    cancel_artist_songs_load();
    ++album_load_generation;
    if (album_load_job) {
        album_load_abandon(album_load_job);
        album_load_job = NULL;
    }
    free_album_load_request(album_load_pending);
    album_load_pending = NULL;
    if (album_load_timer) lv_timer_delete(album_load_timer);
    album_load_timer = NULL;
    /* Teardown, reload and shutdown only: let the reads we gave up end (bounded) before
     * the library they read from is replaced. */
    library_async_wait_orphans(orphan_wait_deadline());
}

/* The read a touch of this album started, taken over by the tap. NULL when
 * there is none, it was dropped, or it belongs to another album or catalog. */
static album_load_request_t * album_prefetch_adopt(const group_row_t * group, const char * artist_filter) {
    album_load_request_t * request = album_load_job;
    if (!request || !request->prefetch || atomic_load_explicit(&request->cancel, memory_order_relaxed) ||
        request->catalog_generation != tagcache_generation() || library_rescan_active ||
        strcmp(request->group.name, group->name) != 0 ||
        strcmp(request->group.album_artist, group->album_artist) != 0 ||
        strcmp(request->artist_filter, artist_filter ? artist_filter : "") != 0)
        return NULL;
    request->prefetch = false;
    return request;
}

void album_prefetch_cancel(void) {
    if (!album_load_job || !album_load_job->prefetch) return;
    atomic_store_explicit(&album_load_job->cancel, true, memory_order_relaxed);
    if (album_load_timer) lv_timer_resume(album_load_timer); /* reaps it without blocking the touch */
}

/* A finger went down on this album: read its tracks now, so a tap finds them in
 * (or on their way). Never while another album read is running. */
void album_prefetch_start(const group_row_t * group, const char * artist_filter) {
    if (library_rescan_active || album_load_job || album_load_pending || library_async_kind_saturated(&album_orphans)) return;
    album_load_request_t * request = calloc(1, sizeof(*request));
    if (!request) return;
    request->group = *group;
    request->autoplay_mode = -1;
    snprintf(request->artist_filter, sizeof(request->artist_filter), "%s", artist_filter ? artist_filter : "");
    request->catalog_generation = tagcache_generation();
    request->generation = UINT64_MAX; /* never the generation of a shown page */
    request->prefetch = true;
    request->prefetch_tick = lv_tick_get();
    atomic_init(&request->cancel, false);
    atomic_init(&request->done, false);
    if (!album_load_timer) album_load_timer = lv_timer_create(album_load_poll, 25, NULL);
    if (!album_load_timer || !start_album_load(request)) { free(request); return; }
    lv_timer_resume(album_load_timer);
}

/* Runs `request` as the album read, or keeps it as the one pending request (the latest wins).
 * A read in flight for another album is given up rather than waited for. On false the request
 * is freed. */
static bool album_load_submit(album_load_request_t * request) {
    if (album_load_job && album_load_job != request && !library_async_kind_has_orphan(&album_orphans)) {
        /* Another album's read (a cancelled touch) is still going: give it up instead of waiting
         * for it. If one was given up already and is still stalled, this tap waits as the latest
         * pending request, so the reads in flight stay at one given up plus one active. */
        album_load_abandon(album_load_job);
        album_load_job = NULL;
    }
    if (!album_load_job && !library_async_kind_saturated(&album_orphans) && !start_album_load(request)) {
        free(request);
        return false;
    }
    if (album_load_job != request) {
        if (album_load_job) atomic_store_explicit(&album_load_job->cancel, true, memory_order_relaxed);
        free_album_load_request(album_load_pending);
        album_load_pending = request;
    }
    return true;
}

/* Reads the album page already shown again (after a targeted metadata publish) and replaces its
 * rows in place when it lands: no screen is pushed, and a result for a page that has since
 * changed or left is dropped. False when the read could not be started (nothing is pending). */
bool album_refresh_in_place_start(const char * name, const char * album_artist, const char * artist_filter) {
    /* A read that opens an album page is not displaced by a refresh (its follow-up Play would be
     * lost): the caller reads in place, as it always did, while one is in flight. */
    if ((album_load_job && !album_load_job->prefetch && !album_load_job->refresh) ||
        (album_load_pending && !album_load_pending->refresh))
        return false;
    album_load_request_t * request = calloc(1, sizeof(*request));
    if (!request) return false;
    snprintf(request->group.name, sizeof(request->group.name), "%s", name);
    snprintf(request->group.album_artist, sizeof(request->group.album_artist), "%s", album_artist);
    request->autoplay_mode = -1;
    request->refresh = true;
    snprintf(request->artist_filter, sizeof(request->artist_filter), "%s", artist_filter ? artist_filter : "");
    request->catalog_generation = tagcache_generation();
    request->generation = album_load_generation;
    atomic_init(&request->cancel, false);
    atomic_init(&request->done, false);
    if (!album_load_timer) album_load_timer = lv_timer_create(album_load_poll, 25, NULL);
    if (!album_load_timer) { free(request); return false; }
    if (!album_load_submit(request)) return false;
    lv_timer_resume(album_load_timer);
    return true;
}

/* `built_now` (optional) is set when the page was built from tracks that were already in, so no
 * load is pending that a caller could attach a follow-up action (Play, Shuffle) to. */
bool show_album_group_ex(const group_row_t * group, const char * artist_filter, bool * built_now) {
    if (built_now) *built_now = false;
    album_load_request_t * request = album_prefetch_adopt(group, artist_filter);
    if (request && atomic_load_explicit(&request->done, memory_order_acquire)) {
        /* The tracks are already in: build the page once, with them. */
        pthread_join(album_load_thread, NULL);
        album_load_job = NULL;
        if (request->entries && request->count > 0) {
            group_songs_loading = false;
            /* The page takes the entries over, no copy of them is made. */
            group_song_entry_t * entries = request->entries;
            int count = request->count;
            request->entries = NULL;
            request->count = 0;
            show_music_group_songs_impl(group->name, group->album_artist, artist_filter, entries, count, true);
            free_album_load_request(request);
            if (album_load_timer) lv_timer_resume(album_load_timer); /* it pauses itself when idle */
            if (built_now) *built_now = true;
            return true;
        }
        free_album_load_request(request);
        request = NULL;
    }
    if (request) {
        /* Still reading: the usual loading page follows, the read just began earlier. */
        album_load_job = request;
    } else {
        request = calloc(1, sizeof(*request)); /* with two stalled reads it waits as the pending request */
        if (!request) return false;
        request->group = *group;
        request->autoplay_mode = -1;
        snprintf(request->artist_filter, sizeof(request->artist_filter), "%s", artist_filter ? artist_filter : "");
        request->catalog_generation = tagcache_generation();
        atomic_init(&request->cancel, false);
        atomic_init(&request->done, false);
    }
    if (!album_load_timer) album_load_timer = lv_timer_create(album_load_poll, 25, NULL);
    if (!album_load_timer) { free(request); return false; }
    if (!album_load_submit(request)) return false;
    group_songs_loading = true;
    show_music_group_songs_impl(group->name, group->album_artist, artist_filter, NULL, 0, false);
    group_songs_loading = false;
    request->generation = album_load_generation;
    lv_timer_resume(album_load_timer);
    return true;
}

bool show_album_group_filtered(const group_row_t * group, const char * artist_filter) {
    return show_album_group_ex(group, artist_filter, NULL);
}

bool show_album_group(const group_row_t * group) {
    return show_album_group_filtered(group, NULL);
}

/* Shared library screens may already be below Now Playing. Once the target
 * has loaded successfully, return to its original slot instead of keeping
 * a second copy and the intervening player entries in the Back history. */
static void collapse_now_playing_library_return(lv_obj_t * target) {
    if (!target || lv_screen_active() != target) return;
    int depth = gui_navigation_get_depth();
    for (int i = 0; i < depth - 1; i++) {
        if (gui_navigation_get_screen_at(i) != target) continue;
        while (gui_navigation_get_depth() > i + 1)
            nav_remove_stack_slot(gui_navigation_get_depth() - 1);
        return;
    }
}

/* The artist group named `name`, resolved by exact name. */
static bool resolve_artist_group(const char * name, group_row_t * artist) {
    int64_t offset = metadata_db_get_group_offset(METADATA_DB_GROUP_ARTIST, name, NULL);
    if (offset < 0 || offset > INT_MAX ||
        metadata_db_get_groups_page(METADATA_DB_GROUP_ARTIST, (int) offset, 1, artist) != 1)
        return false;
    return tagcache_cmp_ascii(artist->name, name) == 0;
}

static bool open_artist_by_name(const char * name) {
    group_row_t artist;
    if (!name[0] || !resolve_artist_group(name, &artist)) return false;
    artist_open_song_hint = artist.song_count;
    show_artist_albums(artist.name, METADATA_DB_GROUP_ARTIST);
    collapse_now_playing_library_return(artist_albums_screen);
    return true;
}

/* A song with several artists: the owner picks which one to open. */
static lv_obj_t * artist_choice_popup;
static lv_obj_t * artist_choice_backdrop;
static char artist_choice_names[TAGCACHE_ARTIST_SPLIT_MAX][TAGCACHE_TAG_MAX];
static int artist_choice_count;

void artist_choice_close(void) {
    if (artist_choice_backdrop) gui_popup_backdrop_hide(artist_choice_backdrop);
    if (artist_choice_popup) lv_obj_delete(artist_choice_popup);
    if (artist_choice_backdrop) lv_obj_delete(artist_choice_backdrop);
    artist_choice_popup = NULL;
    artist_choice_backdrop = NULL;
}

static void artist_choice_backdrop_cb(lv_event_t * e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) artist_choice_close();
}

static void artist_choice_action_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    int index = (int)(intptr_t) lv_event_get_user_data(e);
    artist_choice_close();
    if (index < 0 || index >= artist_choice_count) return;
    if (library_rescan_active || gui_library_navigation_blocked() ||
        !open_artist_by_name(artist_choice_names[index]))
        show_info_toast(TR("Artist unavailable"));
}

/* Opens the song's artist, or a chooser when several of its artists exist as groups. */
static bool open_now_playing_artist(const char * raw_artist) {
    char names[TAGCACHE_ARTIST_SPLIT_MAX][TAGCACHE_TAG_MAX];
    int found = tagcache_artist_names(raw_artist, names, TAGCACHE_ARTIST_SPLIT_MAX);
    int count = 0;
    group_row_t group;
    for (int i = 0; i < found; i++)
        if (resolve_artist_group(names[i], &group))
            memcpy(artist_choice_names[count++], names[i], sizeof(artist_choice_names[0]));
    if (count == 0) return false;
    if (count == 1) return open_artist_by_name(artist_choice_names[0]);
    artist_choice_close();
    artist_choice_count = count;
    menu_popup_row_t rows[TAGCACHE_ARTIST_SPLIT_MAX + 1];
    for (int i = 0; i < count; i++)
        rows[i] = (menu_popup_row_t){ artist_choice_names[i], artist_choice_action_cb, false, false, (void *)(intptr_t) i };
    rows[count] = (menu_popup_row_t){ TR("Cancel"), artist_choice_action_cb, false, true, (void *)(intptr_t) -1 };
    artist_choice_popup = build_menu_popup(rows, count + 1, artist_choice_backdrop_cb, &artist_choice_backdrop);
    gui_popup_backdrop_show(artist_choice_backdrop);
    lv_obj_remove_flag(artist_choice_popup, LV_OBJ_FLAG_HIDDEN);
    return true;
}

bool gui_library_open_now_playing_group(const char * path, bool album) {
    if (path && (!strncasecmp(path, "http://", 7) || !strncasecmp(path, "https://", 8)))
        return gui_subsonic_open_song_group(path, album);
    if (!path || !path[0] || library_rescan_active || gui_library_navigation_blocked()) return false;

    /* A local tagcache path is the membership guard. This keeps provider,
     * radio, and Subsonic metadata from accidentally opening a local group
     * that happens to share the same display name. The indexed path lookup
     * and following group lookup stay bounded; no library-wide song list is
     * materialized on the UI thread. */
    song_row_t song;
    if (!metadata_db_get_song_by_path(path, &song)) return false;

    if (!album) return open_now_playing_artist(song.tags.artist);

    if (!song.tags.album[0]) return false;
    /* The scanner normalizes missing ALBUMARTIST to ARTIST; keep that same
     * effective identity for older cache rows as well. This remains distinct
     * from song.tags.artist when an album artist is explicitly present. */
    const char * album_artist = song.tags.album_artist[0]
        ? song.tags.album_artist : song.tags.artist;
    int64_t offset = metadata_db_get_group_offset(METADATA_DB_GROUP_ALBUM,
                                                   song.tags.album, album_artist);
    /* Rows written by the current scanner use ARTIST when ALBUMARTIST is
     * absent. Older tagcache generations can still have an empty album-artist
     * key, so allow that exact legacy pair if the normalized identity misses. */
    const char * group_album_artist = album_artist;
    if (offset < 0 && !song.tags.album_artist[0]) {
        offset = metadata_db_get_group_offset(METADATA_DB_GROUP_ALBUM,
                                              song.tags.album, "");
        group_album_artist = "";
    }
    group_row_t group;
    if (offset < 0 || offset > INT_MAX ||
        metadata_db_get_groups_page(METADATA_DB_GROUP_ALBUM, (int) offset, 1, &group) != 1)
        return false;
    /* Guard against an offset resolving to a different same-titled album
     * if the database changed between the path and group lookups. */
    if (tagcache_cmp_ascii(group.name, song.tags.album) != 0 ||
        tagcache_cmp_ascii(group.album_artist, group_album_artist) != 0) return false;
    if (!show_album_group(&group)) return false;
    collapse_now_playing_library_return(group_songs_screen);
    return true;
}

static void album_row_click_cb(int index) {
    if (library_rescan_active) return;
    /* Resolve this specific (album, album_artist) pair at its current
     * display position via a single-row offset lookup (same pattern as All
     * Songs' own row-click resolution) -- disambiguated by album_artist too,
     * so two different artists sharing an album title never collide. */
    group_row_t group;
    if (!press_resolved_take(PRESS_SRC_ALBUMS, index, &group) && !resolve_album_display_row(index, &group)) return;
    (void) show_album_group(&group);
}

/* An album by identity, as tapping it in the Albums list does (Cover Flow); nothing if it is gone. */
void gui_library_open_album(const char * name, const char * album_artist) {
    group_row_t group;
    if (library_rescan_active || !metadata_db_resolve_album_group(name, album_artist, &group)) return;
    (void) show_album_group(&group);
}

static void album_row_press_cb(int index, bool pressed) {
    press_resolved_clear();
    if (!pressed) { album_prefetch_cancel(); return; }
    group_row_t group;
    if (library_rescan_active || !resolve_album_display_row(index, &group)) return;
    press_resolved_set(PRESS_SRC_ALBUMS, index, &group);
    album_prefetch_start(&group, NULL);
}

/* Builds the Artists screen using a paged provider
 * (compact_list_set_paged_provider()) to load artist groups incrementally. */
lv_obj_t * build_artists_screen(void) {
    lv_obj_t * scr = build_compact_list_screen(TR("Artists"), generic_back_cb, NULL, 0, artist_row_click_cb,
                                                artist_collection_long_press_cb, &artists_list, NULL,
                                                LIST_ROW_WIDTH_WIDE, true, gui_theme_accent_style());
    compact_list_set_row_height(artists_list, MUSIC_LIST_ROW_HEIGHT);
    int artist_count = 0, album_artist_count = 0, album_count = 0;
    metadata_db_get_group_counts(&artist_count, &album_artist_count, &album_count);
    library_thumbnails_resize_alias_cache();
    compact_list_set_paged_provider(artists_list, artists_fetch_page, NULL, artist_count);
    library_thumbnails_bind_list(scr, artists_list, LIBRARY_THUMB_LIST_ARTISTS);
    compact_list_set_trailing_click(artists_list, artist_collection_long_press_cb);
    compact_list_set_press_cb(artists_list, artist_row_press_cb);
    finalize_screen_navigation(scr);
    return scr;
}

static void albums_sort_cb(lv_event_t * e) {
    (void)e;
    gui_settings_open_sorting(GUI_LIBRARY_SORT_ALBUMS);
}

lv_obj_t * build_albums_screen(void) {
    lv_obj_t * title;
    lv_obj_t * scr = build_compact_list_screen(TR("Albums"), generic_back_cb, NULL, 0, album_row_click_cb,
                                                album_row_long_press_cb, &albums_list, &title,
                                                LIST_ROW_WIDTH_WIDE, true, gui_theme_accent_style());
    lv_obj_t * sort = build_top_right_icon_button(scr, asset_path("breeze_rows/library_sorting.png"), albums_sort_cb);
    lv_obj_align(sort, LV_ALIGN_TOP_RIGHT, -HEADER_BUTTON_WIDTH,
                 STATUS_BAR_CLEARANCE + (TITLE_ROW_HEIGHT - HEADER_BUTTON_WIDTH) / 2);
    reserve_title_width_before(title, sort);
    compact_list_set_row_height(albums_list, MUSIC_LIST_ROW_HEIGHT);
    int artist_count = 0, album_artist_count = 0, album_count = 0;
    metadata_db_get_group_counts(&artist_count, &album_artist_count, &album_count);
    /* Cache invalidation belongs to the operation that replaces the library
     * (refresh_library_screens_after_reload(), SD reinsertion, UI reload),
     * done once there. Clearing here repeated it and, mid-rebuild, redrew
     * lists that were not rebuilt yet. */
    /* Decorator before the paged provider so the first (now synchronous)
     * window fill already has the thumbnail pad_left and cover slot; names
     * then lay out to the right of the art instead of under it. */
    library_thumbnails_bind_list(scr, albums_list, LIBRARY_THUMB_LIST_ALBUMS);
    compact_list_set_trailing_click(albums_list, album_row_long_press_cb);
    compact_list_set_press_cb(albums_list, album_row_press_cb);
    compact_list_set_paged_provider(albums_list, albums_fetch_page, NULL, album_count);
    if (albums_rating_mode()) albums_rating_start();
    finalize_screen_navigation(scr);
    return scr;
}

static void album_artist_row_click_cb(int index) {
    if (library_rescan_active) return;
    group_row_t group;
    if (!press_resolved_take(PRESS_SRC_ALBUM_ARTISTS, index, &group)) {
        int resolved = search_remap_index(SEARCH_BINDING_ALBUM_ARTIST, index);
        if (metadata_db_get_groups_page(METADATA_DB_GROUP_ALBUM_ARTIST, resolved, 1, &group) != 1) return;
    }
    artist_open_song_hint = group.song_count;
    show_artist_albums(group.name, METADATA_DB_GROUP_ALBUM_ARTIST);
}

static void album_artist_row_press_cb(int index, bool pressed) {
    artist_prefetch_press(index, pressed, SEARCH_BINDING_ALBUM_ARTIST, METADATA_DB_GROUP_ALBUM_ARTIST,
                          PRESS_SRC_ALBUM_ARTISTS);
}

lv_obj_t * build_album_artist_screen(void) {
    lv_obj_t * scr = build_compact_list_screen(TR("Album artist"), generic_back_cb, NULL, 0, album_artist_row_click_cb,
                                                album_artist_collection_long_press_cb, &album_artist_list, NULL,
                                                LIST_ROW_WIDTH_WIDE, true, gui_theme_accent_style());
    compact_list_set_row_height(album_artist_list, MUSIC_LIST_ROW_HEIGHT);
    int artist_count = 0, album_artist_count = 0, album_count = 0;
    metadata_db_get_group_counts(&artist_count, &album_artist_count, &album_count);
    library_thumbnails_resize_alias_cache();
    compact_list_set_paged_provider(album_artist_list, album_artists_fetch_page, NULL, album_artist_count);
    library_thumbnails_bind_list(scr, album_artist_list, LIBRARY_THUMB_LIST_ALBUM_ARTISTS);
    compact_list_set_trailing_click(album_artist_list, album_artist_collection_long_press_cb);
    compact_list_set_press_cb(album_artist_list, album_artist_row_press_cb);
    finalize_screen_navigation(scr);
    return scr;
}

/* Unlike Favorites/Most Played above, Recently Added is not built through
 * show_group_songs() -- it's the whole library just reordered, potentially
 * far larger than either of those two's own small deliberately-capped
 * result sets, so it needs recently_added_screen's own paged compact_list
 * (build_recently_added_screen()) instead. Same "prebuilt screen, just
 * nav_push it" shape as open_queue_screen(). */
void open_recently_added_screen(void) {
    compact_list_set_paged_provider(recently_added_list, recently_added_fetch_page, NULL,
        (int) metadata_db_get_song_count());
    songs_play_bar_refresh(recently_added_list, &recent_bar, PLAY_ALL_SOURCE_RECENTLY_ADDED);
    nav_push(recently_added_screen);
}

/* Paged Artists/Album Artist -- see build_artists_screen()'s own comment.
 * offset is a position in the DB's own name-sorted order (ORDER BY artist/
 * album_artist COLLATE NOCASE) -- a row tapped here (artist_row_click_cb()/
 * album_artist_row_click_cb() below) re-resolves that same offset via
 * metadata_db_get_groups_page() itself to get the tapped name, rather than
 * caching anything from this page fetch. */
static int group_fetch_page(metadata_db_group_kind_t kind, int offset, int count,
                            compact_list_page_row_t out_rows[]) {
    group_row_t * rows = malloc(sizeof(group_row_t) * (size_t) count);
    int n = rows ? metadata_db_get_groups_page(kind, offset, count, rows) : 0;
    for (int i = 0; i < n; i++) {
        snprintf(out_rows[i].label, sizeof(out_rows[i].label), "%s", rows[i].name);
        out_rows[i].identity = rows[i].first_song_id;
        out_rows[i].artwork_key = albumart_artist_thumbnail_key(rows[i].name);
        snprintf(out_rows[i].artwork_name, sizeof(out_rows[i].artwork_name), "%s", rows[i].name);
        snprintf(out_rows[i].trailing_asset, sizeof(out_rows[i].trailing_asset),
                 "%s", "navigation/more.png");
    }
    free(rows);
    return n;
}

int artists_fetch_page(void * ctx, int offset, int count, compact_list_page_row_t out_rows[]) {
    (void) ctx;
    return group_fetch_page(METADATA_DB_GROUP_ARTIST, offset, count, out_rows);
}

int album_artists_fetch_page(void * ctx, int offset, int count, compact_list_page_row_t out_rows[]) {
    (void) ctx;
    return group_fetch_page(METADATA_DB_GROUP_ALBUM_ARTIST, offset, count, out_rows);
}

void album_load_bump_generation(void) {
    ++album_load_generation;
}

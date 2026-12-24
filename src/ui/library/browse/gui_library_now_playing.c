/* Which row of each library list shows the playing song. The rows come from
 * the database on a worker, so a track change never waits for it. */
#include "gui_library_internal.h"

#include "gui_library.h"
#include "../library_search.h"
#include "../../network/subsonic/gui_subsonic.h"
#include "../../player/screen/gui_player.h"
#include "../../../core/ui/display/ui_wake.h"
#include "../../../library/metadata/db/metadata_db.h"

#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

pthread_mutex_t now_playing_lookup_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t now_playing_lookup_cond = PTHREAD_COND_INITIALIZER;
static pthread_once_t now_playing_lookup_once = PTHREAD_ONCE_INIT;
static now_playing_lookup_request_t now_playing_lookup_request;
static now_playing_lookup_result_t now_playing_lookup_result;
now_playing_lookup_result_t now_playing_lookup_applied_result;
static uint64_t now_playing_lookup_generation;
static uint64_t now_playing_lookup_lifetime;
static bool now_playing_lookup_pending;
static bool now_playing_lookup_result_ready;
static bool now_playing_lookup_result_valid;
bool now_playing_lookup_applied_valid;
static bool now_playing_lookup_worker_started;
static bool library_ui_live;

static void * now_playing_lookup_worker(void * unused) {
    (void) unused;
    for (;;) {
        now_playing_lookup_request_t request;
        pthread_mutex_lock(&now_playing_lookup_mutex);
        while (!now_playing_lookup_pending)
            pthread_cond_wait(&now_playing_lookup_cond, &now_playing_lookup_mutex);
        request = now_playing_lookup_request;
        now_playing_lookup_pending = false;
        pthread_mutex_unlock(&now_playing_lookup_mutex);

        now_playing_lookup_result_t result = { .request = request,
            .artist_row = -1, .album_row = -1, .album_sorted_row = -1,
            .album_artist_row = -1, .all_songs_row = -1,
            .recently_added_row = -1, .artist_albums_row = -1,
            .effective_album_sort = METADATA_DB_ALBUM_SORT_NAME };
        int32_t revision_before = metadata_db_get_generation();
        result.request.library_revision = revision_before;
        song_row_t song;
        if (request.path[0] && metadata_db_get_song_by_path(request.path, &song)) {
            int64_t value = 0;
            if (metadata_db_try_artist_row(song.tags.artist, &value) && value >= 0 && value <= INT_MAX)
                result.artist_row = (int) value;
            value = metadata_db_get_group_offset(METADATA_DB_GROUP_ALBUM,
                                                  song.tags.album, song.tags.album_artist);
            if (value >= 0 && value <= INT_MAX) {
                result.album_row = (int) value;
                result.effective_album_sort = metadata_db_album_sort_available(request.album_sort)
                    ? request.album_sort : (metadata_db_album_sort_t)(request.album_sort & METADATA_DB_ALBUM_SORT_REVERSE);
                result.album_sorted_row = metadata_db_album_canonical_to_sorted(
                    result.effective_album_sort, result.album_row);
            }
            value = metadata_db_get_group_offset(METADATA_DB_GROUP_ALBUM_ARTIST,
                                                  song.tags.album_artist, NULL);
            if (value >= 0 && value <= INT_MAX) result.album_artist_row = (int) value;
            value = metadata_db_get_song_title_offset(request.path);
            if (value >= 0 && value <= INT_MAX) result.all_songs_row = (int) value;
            value = metadata_db_get_song_recency_offset(request.path);
            if (value >= 0 && value <= INT_MAX) result.recently_added_row = (int) value;
            if (request.artist_albums_name[0]) {
                value = metadata_db_get_album_for_group_sorted_offset(request.artist_albums_kind,
                                                                       request.artist_albums_name,
                                                                       request.artist_albums_sort,
                                                                       song.tags.album,
                                                                       song.tags.album_artist);
                if (value >= 0 && value < INT_MAX) result.artist_albums_row = (int) value + 1;
            }
        }
        result.library_revision = metadata_db_get_generation();
        bool revision_consistent = revision_before == result.library_revision;

        pthread_mutex_lock(&now_playing_lookup_mutex);
        if (request.generation == now_playing_lookup_generation &&
            request.lifetime == now_playing_lookup_lifetime) {
            now_playing_lookup_result = result;
            now_playing_lookup_result_ready = true;
            now_playing_lookup_result_valid = revision_consistent;
        }
        pthread_mutex_unlock(&now_playing_lookup_mutex);
        ui_wake_notify();
    }
    return NULL;
}

static void start_now_playing_lookup_worker(void) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, now_playing_lookup_worker, NULL) == 0) {
        pthread_detach(thread);
        now_playing_lookup_worker_started = true;
    }
}

void request_now_playing_indicator_lookup(void) {
    pthread_once(&now_playing_lookup_once, start_now_playing_lookup_worker);
    int32_t revision = -1;
    (void) metadata_db_try_get_generation(&revision);
    pthread_mutex_lock(&now_playing_lookup_mutex);
    now_playing_lookup_generation++;
    now_playing_lookup_request.generation = now_playing_lookup_generation;
    now_playing_lookup_request.lifetime = now_playing_lookup_lifetime;
    snprintf(now_playing_lookup_request.path, sizeof(now_playing_lookup_request.path), "%s", now_playing_path);
    now_playing_lookup_request.album_sort = requested_album_sort();
    now_playing_lookup_request.library_revision = revision;
    metadata_db_group_kind_t artist_albums_kind;
    artist_albums_snapshot(&artist_albums_kind, now_playing_lookup_request.artist_albums_name,
                           sizeof(now_playing_lookup_request.artist_albums_name), NULL);
    now_playing_lookup_request.artist_albums_kind = artist_albums_kind;
    now_playing_lookup_request.artist_albums_sort = requested_group_album_sort(artist_albums_kind);
    now_playing_lookup_pending = now_playing_lookup_worker_started;
    now_playing_lookup_result_ready = false;
    now_playing_lookup_result_valid = false;
    pthread_cond_signal(&now_playing_lookup_cond);
    pthread_mutex_unlock(&now_playing_lookup_mutex);
}

/* Starts or ends a life of the library lists. A lookup asked for in an
 * earlier life never lands. */
void now_playing_lookup_set_live(bool live) {
    pthread_mutex_lock(&now_playing_lookup_mutex);
    library_ui_live = live;
    now_playing_lookup_lifetime++;
    now_playing_lookup_generation++;
    now_playing_lookup_pending = false;
    now_playing_lookup_result_ready = false;
    now_playing_lookup_result_valid = false;
    now_playing_lookup_applied_valid = false;
    pthread_mutex_unlock(&now_playing_lookup_mutex);
}

/* The list row that shows the playing item: its row among search results
 * while searching (-1 if not among them), otherwise row plus the rows
 * above the items (none in the lists today). */
static int now_playing_list_row(search_binding_id_t binding_id, int row, int prefix) {
    if (library_search_is_active(binding_id)) return library_search_find_filtered_row(binding_id, row);
    return row >= 0 ? row + prefix : -1;
}

static void apply_now_playing_indicator_result(const now_playing_lookup_result_t * result) {
    if (!result || strcmp(result->request.path, now_playing_path) != 0) return;
    int artist_row = result->artist_row;
    int album_row = result->album_row;
    int album_sorted_row = result->album_sorted_row;
    int album_artist_row = result->album_artist_row;
    int all_songs_row = result->all_songs_row;
    if (!library_search_showing_results(SEARCH_BINDING_ALL_SONGS))
        all_songs_row = all_songs_rating_active() ? all_songs_rating_display_row(all_songs_row) :
            title_order_index(all_songs_row, (int)metadata_db_get_song_count(), all_songs_title_reversed());
    int recently_added_row = result->recently_added_row;
    if (artists_list) compact_list_set_now_playing(artists_list, now_playing_list_row(SEARCH_BINDING_ARTISTS, artist_row, 0));
    if (albums_list) {
        int display_row = library_search_showing_results(SEARCH_BINDING_ALBUMS)
            ? library_search_find_filtered_row(SEARCH_BINDING_ALBUMS, album_row)
            : albums_rating_active() ? albums_rating_display_row(album_row) : album_sorted_row;
        compact_list_set_now_playing(albums_list, display_row);
    }
    if (album_artist_list)
        compact_list_set_now_playing(album_artist_list,
                                     now_playing_list_row(SEARCH_BINDING_ALBUM_ARTIST, album_artist_row, 0));
    /* All Songs and Recently Added carry their Play / Shuffle bar as a list header, not as a row. */
    if (all_songs_list)
        compact_list_set_now_playing(all_songs_list, now_playing_list_row(SEARCH_BINDING_ALL_SONGS, all_songs_row, 0));
    if (recently_added_list)
        compact_list_set_now_playing(recently_added_list,
                                     now_playing_list_row(SEARCH_BINDING_RECENTLY_ADDED, recently_added_row, 0));

    refresh_group_songs_now_playing_indicator(); /* group_songs isn't compact_list-based -- see its own comment */
    char current_artist_albums_name[128];
    metadata_db_group_kind_t current_artist_albums_kind;
    int current_artist_albums_group_count;
    artist_albums_snapshot(&current_artist_albums_kind, current_artist_albums_name,
                           sizeof(current_artist_albums_name), &current_artist_albums_group_count);
    bool same_artist_album_view = result->request.artist_albums_kind == current_artist_albums_kind &&
        strcmp(result->request.artist_albums_name, current_artist_albums_name) == 0;
    if (artist_albums_list)
        compact_list_set_now_playing(artist_albums_list,
            same_artist_album_view && result->artist_albums_row > 0 &&
            result->artist_albums_row <= current_artist_albums_group_count
                ? result->artist_albums_row - 1 : -1);
}

void refresh_now_playing_indicators(void) {
    request_now_playing_indicator_lookup();
    /* These rows are already in memory, so keep their marker responsive while
     * the database-only lookup runs. */
    refresh_group_songs_now_playing_indicator();
    refresh_artist_albums_now_playing_indicator();
    gui_subsonic_refresh_now_playing();
}

void gui_library_poll_now_playing_indicators(void) {
    now_playing_lookup_result_t result;
    bool result_valid = false;
    pthread_mutex_lock(&now_playing_lookup_mutex);
    bool candidate = library_ui_live && now_playing_lookup_result_ready &&
        now_playing_lookup_result.request.generation == now_playing_lookup_generation &&
        now_playing_lookup_result.request.lifetime == now_playing_lookup_lifetime;
    pthread_mutex_unlock(&now_playing_lookup_mutex);
    if (!candidate) return;

    /* Keep the completed result queued while a rebuild owns the DB lock. The
     * try getter is bounded; the next UI poll can consume it after publication. */
    int32_t current_revision;
    if (!metadata_db_try_get_generation(&current_revision)) return;

    pthread_mutex_lock(&now_playing_lookup_mutex);
    bool ready = library_ui_live && now_playing_lookup_result_ready &&
        now_playing_lookup_result.request.generation == now_playing_lookup_generation &&
        now_playing_lookup_result.request.lifetime == now_playing_lookup_lifetime;
    if (ready) {
        result = now_playing_lookup_result;
        result_valid = now_playing_lookup_result_valid;
        now_playing_lookup_result_ready = false;
    }
    pthread_mutex_unlock(&now_playing_lookup_mutex);
    if (ready && strcmp(result.request.path, now_playing_path) != 0) {
        request_now_playing_indicator_lookup();
        return;
    }
    if (ready && result.request.album_sort != requested_album_sort()) {
        request_now_playing_indicator_lookup();
        return;
    }
    if (ready && result.request.artist_albums_sort !=
                 requested_group_album_sort(result.request.artist_albums_kind)) {
        request_now_playing_indicator_lookup();
        return;
    }
    if (ready && (!result_valid || result.library_revision != current_revision ||
                  result.request.library_revision != result.library_revision)) {
        request_now_playing_indicator_lookup();
        return;
    }
    if (ready) {
        apply_now_playing_indicator_result(&result);
        pthread_mutex_lock(&now_playing_lookup_mutex);
        now_playing_lookup_applied_result = result;
        now_playing_lookup_applied_valid = true;
        pthread_mutex_unlock(&now_playing_lookup_mutex);
    }
}

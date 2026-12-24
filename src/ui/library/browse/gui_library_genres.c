/* The Genres list, and the songs, albums and artists of one genre. */
#include "../../text/i18n/i18n.h"
#include "gui_library_internal.h"
#include "../../../core/process/worker_thread.h"
#include "../../assets/assets.h"
#include "../../../library/tagcache/core/tagcache.h"
#include "../../../core/ui/display/ui_wake.h"
#include "gui_library_async.h"
#include <string.h>

typedef struct {
    char genre[METADATA_DB_TEXT_MAX];
    int view;
    char artist[128];
} genre_browse_query_t;

typedef struct {
    pthread_t thread;
    atomic_bool done;
    uint64_t request;
    int count, albums;
    bool all;
    genre_browse_query_t query;
} genre_count_job_t;

static int genre_groups_count(const genre_browse_query_t * query, bool albums_of_artist);
static void genre_groups_count_land(const genre_count_job_t *job);

typedef struct {
    genre_count_job_t *job;
    uint64_t request;
    bool pending;
    genre_browse_query_t query;
} genre_count_task_t;

static genre_count_task_t genre_count_tasks[2];
static int genre_display_count;
static lv_timer_t *genre_count_timer;

static void *genre_count_worker(void *data) {
    genre_count_job_t *job = data;
    worker_lower_priority(WORKER_NICE_BACKGROUND);
    job->count = job->all ? metadata_db_get_genre_count() : genre_groups_count(&job->query, false);
    if (!job->all && job->query.artist[0]) job->albums = genre_groups_count(&job->query, true);
    atomic_store_explicit(&job->done, true, memory_order_release);
    ui_wake_notify();
    return NULL;
}

static void genre_count_launch(genre_count_task_t *task, bool all) {
    if (task->job || !task->pending) return;
    genre_count_job_t *job = calloc(1, sizeof(*job));
    if (!job) return;
    job->request = task->request; job->query = task->query; job->all = all;
    atomic_init(&job->done, false);
    if (pthread_create(&job->thread, NULL, genre_count_worker, job) != 0) { free(job); return; }
    task->pending = false;
    task->job = job;
}

static int genres_fetch_page(void * ctx, int offset, int count, compact_list_page_row_t out_rows[]);

static void genre_count_poll(lv_timer_t *timer) {
    bool active = false;
    for (int i = 0; i < 2; i++) {
        genre_count_task_t *task = &genre_count_tasks[i];
        genre_count_job_t *job = task->job;
        if (job && atomic_load_explicit(&job->done, memory_order_acquire)) {
            pthread_join(job->thread, NULL);
            if (job->request == task->request) {
                if (job->all) {
                    genre_display_count = job->count;
                    rearm_library_list(genres_list, genres_fetch_page, job->count);
                } else genre_groups_count_land(job);
            }
            free(job); task->job = NULL;
        }
        genre_count_launch(task, i == 0);
        active |= task->job != NULL || task->pending;
    }
    if (!active) lv_timer_pause(timer);
}

static void genre_count_schedule(int index, const genre_browse_query_t *query) {
    genre_count_task_t *task = &genre_count_tasks[index];
    if (query) task->query = *query;
    task->request++; task->pending = true;
    if (!genre_count_timer) genre_count_timer = lv_timer_create(genre_count_poll, 25, NULL);
    if (!genre_count_timer) return;
    genre_count_launch(task, index == 0);
    lv_timer_resume(genre_count_timer);
}

void gui_library_genre_count_refresh(void) { genre_count_schedule(0, NULL); }

static int count_genres_from_database(void) {
    if (!genre_count_tasks[0].job && !genre_count_tasks[0].pending)
        genre_count_schedule(0, NULL);
    return genre_display_count;
}

static int genres_fetch_page(void * ctx, int offset, int count, compact_list_page_row_t out_rows[]) {
    (void) ctx;
    group_row_t * rows = malloc(sizeof(group_row_t) * (size_t) count);
    if (!rows) return 0;
    int n = metadata_db_get_groups_page(METADATA_DB_GROUP_GENRE, offset, count, rows);
    for (int i = 0; i < n; i++) {
        const char * name = rows[i].genre_name[0] ? rows[i].genre_name : rows[i].name;
        snprintf(out_rows[i].label, sizeof(out_rows[i].label), "%s", name);
        snprintf(out_rows[i].subtitle, sizeof(out_rows[i].subtitle), TR_N("%d song", "%d songs", rows[i].song_count),
                 rows[i].song_count);
        out_rows[i].identity = rows[i].first_song_id;
    }
    free(rows);
    return n;
}

#define GENRE_SONGS_CAP 4000

/* The songs of a genre as page entries, read in one pass over the song list
 * (see metadata_db_walk_genre_songs()). Runs on the genre-load worker, or on the
 * UI thread for the rare in-place refresh after a database change. */
typedef struct {
    group_song_entry_t * entries;
    int count, capacity;
    bool failed;
    const atomic_bool * cancel; /* set when the result is no longer wanted */
} genre_collect_t;

static bool genre_collect_song(const song_row_t * song, void * user) {
    genre_collect_t * collect = user;
    if (collect->cancel && atomic_load_explicit(collect->cancel, memory_order_relaxed)) return false;
    if (collect->count == collect->capacity) {
        int capacity = collect->capacity ? collect->capacity * 2 : 256;
        if (capacity > GENRE_SONGS_CAP) capacity = GENRE_SONGS_CAP;
        if (capacity <= collect->count) return false;
        group_song_entry_t * grown = realloc(collect->entries, sizeof(*grown) * (size_t) capacity);
        if (!grown) { collect->failed = true; return false; }
        memset(grown + collect->capacity, 0, sizeof(*grown) * (size_t) (capacity - collect->capacity));
        collect->entries = grown;
        collect->capacity = capacity;
    }
    group_song_entry_t * entry = &collect->entries[collect->count];
    char title[384];
    format_music_submenu_identity(song, title, sizeof(title));
    entry->path = strdup(song->path);
    entry->title = strdup(title);
    entry->song_id = song->id;
    entry->artwork_key = song_album_thumbnail_key(song);
    entry->disc_number = song->tags.disc_number > 0 ? song->tags.disc_number : 1;
    entry->show_disc_header = false;
    collect->count++; /* counted before the check so a half-built entry is freed with the rest */
    if (!entry->path || !entry->title) { collect->failed = true; return false; }
    return true;
}

/* NULL (and *out_count 0) when the genre has no songs, memory ran out, or the
 * database changed while it was read. */
static group_song_entry_t * load_genre_entries(const char * genre, int * out_count, const atomic_bool * cancel) {
    *out_count = 0;
    genre_collect_t collect = { .cancel = cancel };
    bool walked = metadata_db_walk_genre_songs(genre, GENRE_SONGS_CAP, genre_collect_song, &collect, cancel, NULL);
    if (!walked || collect.failed || collect.count <= 0) {
        free_group_song_entries(collect.entries, collect.count);
        return NULL;
    }
    if (collect.count < collect.capacity) {
        group_song_entry_t * shrunk = realloc(collect.entries, sizeof(*shrunk) * (size_t) collect.count);
        if (shrunk) collect.entries = shrunk;
    }
    *out_count = collect.count;
    return collect.entries;
}

static void show_genre_songs_loaded(const char * genre_name, group_song_entry_t * entries, int count,
                                    bool push_screen) {
    group_songs_refresh_source = GROUP_SONGS_REFRESH_GENRE;
    snprintf(group_songs_refresh_genre, sizeof(group_songs_refresh_genre), "%s", genre_name);
    show_group_songs_take_ownership(genre_name, entries, count, push_screen);
}

/* In-place refresh after a database change: same screen, read right here. */
bool show_genre_songs_internal(bool push_screen, const char * genre_name) {
    if (!genre_name || !genre_name[0]) return false;
    /* Database refresh passes the saved genre buffer back into this function. */
    char genre[sizeof(group_songs_refresh_genre)];
    snprintf(genre, sizeof(genre), "%s", genre_name);
    int count = 0;
    group_song_entry_t * entries = load_genre_entries(genre, &count, NULL);
    if (!entries) return false;
    show_genre_songs_loaded(genre, entries, count, push_screen);
    return true;
}

#define LANDING_WAIT_MAX_MS 5000

static bool landing_modal_open(void) {
    return gui_popup_visible_count() > 0 || gui_library_navigation_blocked() ||
           lv_screen_active() == gui_busy_get_screen() ||
           library_collection_menu_visible();
}

landing_verdict_t landing_verdict(lv_obj_t * origin, bool * waiting, uint32_t * since) {
    if (lv_screen_active() != origin || landing_modal_open()) return LANDING_DROP;
    if (!landing_pointer_busy()) return LANDING_PUSH;
    if (!*waiting) { *waiting = true; *since = lv_tick_get(); }
    return lv_tick_elaps(*since) > LANDING_WAIT_MAX_MS ? LANDING_DROP : LANDING_WAIT;
}

/* A tap on a genre reads its songs on a worker and pushes the screen when they
 * are in, instead of scanning the whole song list on the UI thread (about
 * 130 ms) before anything could move. As before, the screen appears only once
 * the songs are loaded, and nothing appears for a genre with none. One read at
 * a time, the last tap wins; only the completion timer touches the LVGL tree. */
typedef struct {
    char genre[METADATA_DB_TEXT_MAX];
    uint64_t generation;
    int32_t catalog_generation;
    lv_obj_t * origin;   /* the screen the tap came from: the push is only valid while it is shown */
    bool left;           /* the origin screen was left since the tap */
    atomic_bool cancel, done;
    group_song_entry_t * entries;
    int count;
    /* Started by a touch, before the tap: reads the songs and pushes nothing
     * until a tap on the same genre adopts it (prefetch cleared). Dropped (left
     * set) by a scroll, a lost press, a TTL or leaving the screen. */
    bool prefetch;
    uint32_t prefetch_tick;
    bool landing_waiting;   /* the songs are in but a touch or a menu holds the push back */
    uint32_t landing_since;
    atomic_int fin;         /* worker/owner handoff, see gui_library_async.h */
} genre_load_request_t;
#define GENRE_PREFETCH_TTL_MS 3000
static genre_load_request_t * genre_load_job;
static pthread_t genre_load_thread;
static lv_timer_t * genre_load_timer;
static uint64_t genre_load_generation;
static atomic_int genre_orphans; /* given-up genre reads still running */
/* The latest tap that arrived while a given-up read and a stalled active one already exist:
 * it starts when the active read ends. */
static char genre_load_pending[METADATA_DB_TEXT_MAX];
static lv_obj_t * genre_load_pending_origin;
static bool genre_load_launch(const char * genre_name);

static void free_genre_load_request(genre_load_request_t * request) {
    if (!request) return;
    free_group_song_entries(request->entries, request->count);
    free(request);
}

static void * genre_load_worker(void * arg) {
    genre_load_request_t * request = arg;
    worker_lower_priority(WORKER_NICE_BACKGROUND);
    request->entries = load_genre_entries(request->genre, &request->count, &request->cancel);
    atomic_store_explicit(&request->done, true, memory_order_release);
    if (library_async_worker_done(&request->fin, &genre_orphans)) free_genre_load_request(request); /* the owner gave it up */
    ui_wake_notify();
    return NULL;
}

static bool genre_load_launch(const char * genre_name);
static void genre_origin_unloaded_cb(lv_event_t * e);
static void genre_load_poll(lv_timer_t * timer) {
    if (!genre_load_job && genre_load_pending[0]) {
        /* The tap that found two stalled reads waits here for a slot (the last tap wins). */
        if (library_async_kind_saturated(&genre_orphans)) {
            lv_timer_set_period(timer, POLL_SATURATED_MS);
            return;
        }
        lv_timer_set_period(timer, POLL_FAST_MS);
        char name[METADATA_DB_TEXT_MAX];
        snprintf(name, sizeof(name), "%s", genre_load_pending);
        genre_load_pending[0] = '\0';
        if (genre_load_pending_origin == lv_screen_active()) (void) genre_load_launch(name);
        if (!genre_load_job) lv_timer_pause(timer);
        return;
    }
    if (!genre_load_job) {
        /* Nothing left to wait for (a pending tap whose screen was left, a request given up). */
        lv_timer_set_period(timer, POLL_FAST_MS);
        lv_timer_pause(timer);
        return;
    }
    if (genre_load_job && genre_load_job->prefetch) {
        if (lv_tick_elaps(genre_load_job->prefetch_tick) > GENRE_PREFETCH_TTL_MS) {
            genre_load_job->left = true;
            atomic_store_explicit(&genre_load_job->cancel, true, memory_order_relaxed);
        }
        if (!genre_load_job->left) return; /* waiting for a tap, finished or not */
    }
    if (!atomic_load_explicit(&genre_load_job->done, memory_order_acquire)) return;
    /* Do not push while another slide is running. */
    if (gui_navigation_transition_in_progress()) return;
    bool wanted = genre_load_job->generation == genre_load_generation && genre_load_job->entries &&
        !library_rescan_active && !genre_load_job->left &&
        genre_load_job->catalog_generation == tagcache_generation();
    landing_verdict_t verdict = wanted ? landing_verdict(genre_load_job->origin, &genre_load_job->landing_waiting,
                                                         &genre_load_job->landing_since)
                                       : LANDING_DROP;
    if (verdict == LANDING_WAIT) return; /* the finished read waits for the pointer to be released */
    pthread_join(genre_load_thread, NULL); /* finished: returns at once */
    genre_load_request_t * request = genre_load_job;
    genre_load_job = NULL;
    lv_timer_pause(timer);
    bool current = verdict == LANDING_PUSH;
    if (current) {
        group_song_entry_t * entries = request->entries;
        int count = request->count;
        request->entries = NULL;
        request->count = 0;
        show_genre_songs_loaded(request->genre, entries, count, true);
    }
    free_genre_load_request(request);
    if (genre_load_pending[0]) {
        char name[METADATA_DB_TEXT_MAX];
        snprintf(name, sizeof(name), "%s", genre_load_pending);
        genre_load_pending[0] = '\0';
        if (genre_load_pending_origin == lv_screen_active()) (void) genre_load_launch(name);
    }
}

bool genre_load_busy(void) {
    return genre_load_job && !(genre_load_job->prefetch && atomic_load_explicit(&genre_load_job->done, memory_order_acquire));
}

void genre_load_ready_timer(void) {
    if (genre_load_timer && !lv_timer_get_paused(genre_load_timer) &&
        (genre_load_job ? atomic_load_explicit(&genre_load_job->done, memory_order_acquire)
                        : (genre_load_pending[0] && !library_async_kind_saturated(&genre_orphans))))
        lv_timer_ready(genre_load_timer);
}

/* Leaving the screen the tap came from drops the result, even if the user comes
 * back before it is in. */
static void genre_origin_unloaded_cb(lv_event_t * e) {
    if (genre_load_pending[0] && lv_event_get_target(e) == genre_load_pending_origin) genre_load_pending[0] = '\0';
    if (!genre_load_job || lv_event_get_target(e) != genre_load_job->origin) return;
    genre_load_job->left = true;
    atomic_store_explicit(&genre_load_job->cancel, true, memory_order_relaxed);
}

void cancel_genre_load(void) {
    ++genre_load_generation;
    genre_load_pending[0] = '\0';
    if (genre_load_job) {
        /* Never joined here: the UI thread must not wait for a card read (the restart of a
         * cancelled touch, a new tap). The worker frees the request when it ends. */
        atomic_store_explicit(&genre_load_job->cancel, true, memory_order_relaxed);
        pthread_detach(genre_load_thread);
        if (library_async_abandon(&genre_load_job->fin, &genre_orphans)) free_genre_load_request(genre_load_job);
        genre_load_job = NULL;
    }
    if (genre_load_timer) lv_timer_delete(genre_load_timer);
    genre_load_timer = NULL;
}

static bool start_genre_songs_load(const char * genre_name) {
    if (!genre_name || !genre_name[0]) return false;
    genre_load_request_t * touched = genre_load_job;
    if (touched && touched->prefetch && !touched->left && genre_load_timer &&
        touched->origin == lv_screen_active() && touched->catalog_generation == tagcache_generation() &&
        strcmp(touched->genre, genre_name) == 0) {
        /* The touch already started this read: the tap just lets it push. */
        touched->prefetch = false;
        lv_timer_resume(genre_load_timer);
        lv_timer_ready(genre_load_timer);
        return true;
    }
    if (touched && !touched->prefetch && !touched->left && genre_load_timer && touched->origin == lv_screen_active() &&
        !atomic_load_explicit(&touched->cancel, memory_order_relaxed) &&
        touched->catalog_generation == tagcache_generation() && strcmp(touched->genre, genre_name) == 0)
        return true; /* the same genre is already on its way: a second tap adopts that read */
    if (genre_load_job && !atomic_load_explicit(&genre_load_job->done, memory_order_acquire) &&
        library_async_kind_has_orphan(&genre_orphans)) {
        /* A given-up read is still stalled and so is the active one: keep it, drop its result and
         * start this genre when it ends (the last tap wins) rather than adding a third. */
        ++genre_load_generation;
        genre_load_job->left = true;
        atomic_store_explicit(&genre_load_job->cancel, true, memory_order_relaxed);
        snprintf(genre_load_pending, sizeof(genre_load_pending), "%s", genre_name);
        genre_load_pending_origin = lv_screen_active();
        lv_obj_remove_event_cb(genre_load_pending_origin, genre_origin_unloaded_cb);
        lv_obj_add_event_cb(genre_load_pending_origin, genre_origin_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
        if (genre_load_timer) lv_timer_resume(genre_load_timer);
        return true;
    }
    cancel_genre_load(); /* the last tap wins: a load still running is superseded */
    return genre_load_launch(genre_name);
}

static bool genre_load_launch(const char * genre_name) {
    if (library_async_kind_saturated(&genre_orphans)) {
        /* Two stalled reads already: keep this tap as the pending request, it starts when one ends. */
        if (!genre_load_timer) genre_load_timer = lv_timer_create(genre_load_poll, 25, NULL);
        if (!genre_load_timer) return false;
        snprintf(genre_load_pending, sizeof(genre_load_pending), "%s", genre_name);
        genre_load_pending_origin = lv_screen_active();
        lv_obj_remove_event_cb(genre_load_pending_origin, genre_origin_unloaded_cb);
        lv_obj_add_event_cb(genre_load_pending_origin, genre_origin_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
        lv_timer_resume(genre_load_timer);
        return true;
    }
    genre_load_request_t * request = calloc(1, sizeof(*request));
    if (!request) return false;
    snprintf(request->genre, sizeof(request->genre), "%s", genre_name);
    request->generation = ++genre_load_generation;
    request->catalog_generation = tagcache_generation();
    request->origin = lv_screen_active();
    atomic_init(&request->cancel, false);
    atomic_init(&request->done, false);
    if (!genre_load_timer) genre_load_timer = lv_timer_create(genre_load_poll, 25, NULL);
    if (!genre_load_timer) { free(request); return false; }
    if (pthread_create(&genre_load_thread, NULL, genre_load_worker, request) != 0) {
        free(request);
        return false;
    }
    genre_load_job = request;
    lv_obj_remove_event_cb(request->origin, genre_origin_unloaded_cb);
    lv_obj_add_event_cb(request->origin, genre_origin_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
    lv_timer_resume(genre_load_timer);
    return true;
}

/* ---- Genre browsing by artist or album (issue #191) ----
 *
 * The Genres title-bar settings icon picks how a genre opens: All Songs keeps
 * the flat song list, Artists / Album Artist list the genre's artists and
 * then each artist's albums in that genre, Albums lists the genre's albums.
 * An album opens the normal album screen with all of its tracks. The page
 * providers can run on the compact-list fetch worker, so the current query
 * is read under genre_browse_mutex. */
lv_obj_t * genre_groups_screen = NULL;
lv_obj_t * genre_groups_list = NULL;
lv_obj_t * genre_groups_title_label = NULL;
lv_obj_t * genre_albums_screen = NULL;
lv_obj_t * genre_albums_list = NULL;
lv_obj_t * genre_albums_title_label = NULL;
lv_obj_t * genre_view_screen = NULL;
lv_obj_t * genre_view_options[GENRE_VIEW_COUNT];
static pthread_mutex_t genre_browse_mutex = PTHREAD_MUTEX_INITIALIZER;
static genre_browse_query_t genre_browse_current;

static genre_browse_query_t genre_browse_snapshot(void) {
    pthread_mutex_lock(&genre_browse_mutex);
    genre_browse_query_t query = genre_browse_current;
    pthread_mutex_unlock(&genre_browse_mutex);
    return query;
}

int genre_browse_view(void) {
    return genre_browse_snapshot().view;
}

static metadata_db_group_kind_t genre_view_artist_kind(int view) {
    return view == GENRE_VIEW_ALBUM_ARTISTS ? METADATA_DB_GROUP_ALBUM_ARTIST : METADATA_DB_GROUP_ARTIST;
}

static metadata_db_group_kind_t genre_view_group_kind(int view) {
    return view == GENRE_VIEW_ALBUMS ? METADATA_DB_GROUP_ALBUM : genre_view_artist_kind(view);
}

/* Same row content as Music -> Albums and Music -> Artists. */
static void fill_genre_album_row(compact_list_page_row_t * out, const group_row_t * row) {
    snprintf(out->label, sizeof(out->label), "%s", row->name);
    out->identity = row->first_song_id;
    fill_album_row_details(out, row);
}

static void fill_genre_artist_row(compact_list_page_row_t * out, const group_row_t * row) {
    snprintf(out->label, sizeof(out->label), "%s", row->name);
    snprintf(out->subtitle, sizeof(out->subtitle), TR_N("%d song", "%d songs", row->song_count), row->song_count);
    out->identity = row->first_song_id;
    out->artwork_key = albumart_artist_thumbnail_key(row->name);
    snprintf(out->artwork_name, sizeof(out->artwork_name), "%s", row->name);
}

static int genre_groups_fetch_page(void * ctx, int offset, int count, compact_list_page_row_t out_rows[]) {
    (void) ctx;
    genre_browse_query_t query = genre_browse_snapshot();
    group_row_t * rows = malloc(sizeof(group_row_t) * (size_t) count);
    metadata_db_group_kind_t kind = genre_view_group_kind(query.view);
    int n = rows ? metadata_db_get_genre_groups_page(kind, query.genre, METADATA_DB_GROUP_ARTIST, NULL,
                                                     offset, count, rows, NULL) : 0;
    for (int i = 0; i < n; i++) {
        if (kind == METADATA_DB_GROUP_ALBUM) fill_genre_album_row(&out_rows[i], &rows[i]);
        else fill_genre_artist_row(&out_rows[i], &rows[i]);
    }
    free(rows);
    return n;
}

static int genre_albums_fetch_page(void * ctx, int offset, int count, compact_list_page_row_t out_rows[]) {
    (void) ctx;
    genre_browse_query_t query = genre_browse_snapshot();
    group_row_t * rows = malloc(sizeof(group_row_t) * (size_t) count);
    int n = rows ? metadata_db_get_genre_groups_page(METADATA_DB_GROUP_ALBUM, query.genre,
                                                     genre_view_artist_kind(query.view), query.artist,
                                                     offset, count, rows, NULL) : 0;
    for (int i = 0; i < n; i++) fill_genre_album_row(&out_rows[i], &rows[i]);
    free(rows);
    return n;
}

static int genre_groups_count(const genre_browse_query_t * query, bool albums_of_artist) {
    int total = 0;
    if (albums_of_artist)
        (void) metadata_db_get_genre_groups_page(METADATA_DB_GROUP_ALBUM, query->genre,
                                                 genre_view_artist_kind(query->view), query->artist,
                                                 0, 0, NULL, &total);
    else
        (void) metadata_db_get_genre_groups_page(genre_view_group_kind(query->view), query->genre,
                                                 METADATA_DB_GROUP_ARTIST, NULL, 0, 0, NULL, &total);
    return total;
}

static void genre_groups_count_land(const genre_count_job_t *job) {
    genre_browse_query_t current = genre_browse_snapshot();
    if (job->query.view != current.view || strcmp(job->query.genre, current.genre) ||
        strcmp(job->query.artist, current.artist)) return;
    rearm_library_list(genre_groups_list, genre_groups_fetch_page, job->count);
    if (current.artist[0]) rearm_library_list(genre_albums_list, genre_albums_fetch_page, job->albums);
}

static void genre_groups_count_schedule(const genre_browse_query_t *query) {
    if (query && query->genre[0]) genre_count_schedule(1, query);
}

/* Genre rows carry the scanner's album identity; resolve the real album
 * group (with the legacy empty album-artist key as fallback) so the album
 * screen gets its full track count. */
static void open_genre_album(const group_row_t * row) {
    const char * album_artist = row->album_artist;
    int64_t offset = metadata_db_get_group_offset(METADATA_DB_GROUP_ALBUM, row->name, album_artist);
    if (offset < 0) {
        album_artist = "";
        offset = metadata_db_get_group_offset(METADATA_DB_GROUP_ALBUM, row->name, album_artist);
    }
    group_row_t group;
    if (offset < 0 || offset > INT_MAX ||
        metadata_db_get_groups_page(METADATA_DB_GROUP_ALBUM, (int) offset, 1, &group) != 1) return;
    if (tagcache_cmp_ascii(group.name, row->name) != 0 ||
        tagcache_cmp_ascii(group.album_artist, album_artist) != 0) return;
    (void) show_album_group(&group);
}

static void show_genre_list(lv_obj_t * screen, lv_obj_t * list, lv_obj_t * title_label, const char * title,
                            compact_list_fetch_page_cb_t fetch_page, int total) {
    lv_label_set_text(title_label, title);
    screen_title_fit(title_label);
    compact_list_set_paged_provider(list, fetch_page, NULL, total);
    lv_obj_update_layout(list);
    lv_obj_scroll_to_y(list, 0, LV_ANIM_OFF);
    nav_push(screen);
}

static bool genre_displayed_group(lv_obj_t *list, int index, group_row_t *out) {
    compact_list_page_row_t row;
    if (!compact_list_copy_cached_row(list, index, &row)) return false;
    memset(out, 0, sizeof(*out));
    snprintf(out->name, sizeof(out->name), "%.*s", (int)sizeof(out->name) - 1, row.label);
    snprintf(out->album_artist, sizeof(out->album_artist), "%.*s", (int)sizeof(out->album_artist) - 1, row.subtitle);
    out->first_song_id = row.identity;
    return true;
}

void genre_albums_row_click_cb(int index) {
    if (library_rescan_active) return;
    group_row_t row;
    if (!genre_displayed_group(genre_albums_list, index, &row)) return;
    open_genre_album(&row);
}

void genre_groups_row_click_cb(int index) {
    if (library_rescan_active) return;
    genre_browse_query_t query = genre_browse_snapshot();
    metadata_db_group_kind_t kind = genre_view_group_kind(query.view);
    group_row_t row;
    if (!genre_displayed_group(genre_groups_list, index, &row)) return;
    if (kind == METADATA_DB_GROUP_ALBUM) {
        open_genre_album(&row);
        return;
    }
    pthread_mutex_lock(&genre_browse_mutex);
    snprintf(genre_browse_current.artist, sizeof(genre_browse_current.artist), "%s", row.name);
    query = genre_browse_current;
    pthread_mutex_unlock(&genre_browse_mutex);
    show_genre_list(genre_albums_screen, genre_albums_list, genre_albums_title_label, row.name,
                    genre_albums_fetch_page, 0);
    genre_groups_count_schedule(&query);
}

static void show_genre_groups(const char * genre_name, int view) {
    pthread_mutex_lock(&genre_browse_mutex);
    snprintf(genre_browse_current.genre, sizeof(genre_browse_current.genre), "%s", genre_name);
    genre_browse_current.view = view;
    genre_browse_current.artist[0] = '\0';
    genre_browse_query_t query = genre_browse_current;
    pthread_mutex_unlock(&genre_browse_mutex);
    show_genre_list(genre_groups_screen, genre_groups_list, genre_groups_title_label, genre_name,
                    genre_groups_fetch_page, 0);
    genre_groups_count_schedule(&query);
}

/* Library reloads keep these screens; re-read whatever they show. */
void rearm_genre_browse_lists(void) {
    genre_browse_query_t query = genre_browse_snapshot();
    if (!query.genre[0]) return;
    genre_groups_count_schedule(&query);
}

lv_obj_t * build_genre_browse_screen(lv_obj_t ** out_list, lv_obj_t ** out_title,
                                     compact_list_click_cb_t on_click) {
    lv_obj_t * scr = build_compact_list_screen(TR("Genres"), generic_back_cb, NULL, 0, on_click, NULL,
                                                out_list, out_title, LIST_ROW_WIDTH_WIDE, true,
                                                gui_theme_accent_style());
    compact_list_set_row_height(*out_list, MUSIC_LIST_ROW_HEIGHT);
    library_thumbnails_bind_list(scr, *out_list,
        on_click == genre_groups_row_click_cb ? LIBRARY_THUMB_LIST_GENRE_GROUPS : LIBRARY_THUMB_LIST_GENRE_ALBUMS);
    finalize_screen_navigation(scr);
    return scr;
}

static void refresh_genre_view_options(void) {
    for (int i = 0; i < GENRE_VIEW_COUNT; i++)
        if (genre_view_options[i])
            lv_obj_set_style_border_width(genre_view_options[i],
                                          current_settings.genre_view_mode == i ? BOARD_SCALE_PX(3) : 0, 0);
}

static void genre_view_option_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    int view = (int) (intptr_t) lv_event_get_user_data(e);
    if (view < 0 || view >= GENRE_VIEW_COUNT || current_settings.genre_view_mode == view) return;
    ++genre_load_generation; /* a songs page still loading was asked for under the old view */
    current_settings.genre_view_mode = view;
    settings_save_async(&current_settings);
    refresh_genre_view_options();
}

static lv_obj_t * build_genre_view_screen(void) {
    lv_obj_t * title, * list;
    lv_obj_t * screen = build_subsonic_list_screen(TR("Display"), &title, &list);
    (void) title;
    static const char * labels[GENRE_VIEW_COUNT] = { N_("All songs"), N_("Artists"), N_("Album artist"),
                                                     N_("Albums") };
    for (int i = 0; i < GENRE_VIEW_COUNT; i++) {
        genre_view_options[i] = add_pill_option_row(list, TR(labels[i]), false, genre_view_option_cb,
                                                    (void *) (intptr_t) i);
        lv_obj_add_style(genre_view_options[i], gui_theme_accent_outline_style(), 0);
    }
    refresh_genre_view_options();
    return screen;
}

static void genre_view_open_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    if (!genre_view_screen) genre_view_screen = build_genre_view_screen();
    if (!genre_view_screen) return;
    refresh_genre_view_options();
    nav_push(genre_view_screen);
}

/* A finger on a genre row starts reading its songs (flat Songs view only; the
 * artist and album views open a list instead). */
static void genre_row_press_cb(int index, bool pressed) {
    press_resolved_clear();
    if (!pressed) {
        if (genre_load_job && genre_load_job->prefetch) {
            genre_load_job->left = true;
            atomic_store_explicit(&genre_load_job->cancel, true, memory_order_relaxed);
            if (genre_load_timer) lv_timer_resume(genre_load_timer); /* reaped there, no join in the touch */
        }
        return;
    }
    int view = current_settings.genre_view_mode;
    if (library_rescan_active || genre_load_job || genre_load_pending[0] || library_async_kind_saturated(&genre_orphans) ||
        (view > GENRE_VIEW_SONGS && view < GENRE_VIEW_COUNT)) return;
    group_row_t group;
    if (metadata_db_get_groups_page(METADATA_DB_GROUP_GENRE, index, 1, &group) != 1) return;
    press_resolved_set(PRESS_SRC_GENRES, index, &group);
    const char * genre_name = group.genre_name[0] ? group.genre_name : group.name;
    if (!genre_name[0]) return;
    genre_load_request_t * request = calloc(1, sizeof(*request));
    if (!request) return;
    snprintf(request->genre, sizeof(request->genre), "%s", genre_name);
    request->generation = ++genre_load_generation;
    request->catalog_generation = tagcache_generation();
    request->origin = lv_screen_active();
    request->prefetch = true;
    request->prefetch_tick = lv_tick_get();
    atomic_init(&request->cancel, false);
    atomic_init(&request->done, false);
    if (!genre_load_timer) genre_load_timer = lv_timer_create(genre_load_poll, 25, NULL);
    if (!genre_load_timer || pthread_create(&genre_load_thread, NULL, genre_load_worker, request) != 0) {
        free(request);
        return;
    }
    genre_load_job = request;
    lv_obj_remove_event_cb(request->origin, genre_origin_unloaded_cb);
    lv_obj_add_event_cb(request->origin, genre_origin_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
    lv_timer_resume(genre_load_timer);
}

static void genre_row_click_cb(int index) {
    if (library_rescan_active) return;
    group_row_t group;
    if (!press_resolved_take(PRESS_SRC_GENRES, index, &group) &&
        metadata_db_get_groups_page(METADATA_DB_GROUP_GENRE, index, 1, &group) != 1) return;
    const char * genre_name = group.genre_name[0] ? group.genre_name : group.name;
    if (!genre_name[0]) return;
    int view = current_settings.genre_view_mode;
    if (view > GENRE_VIEW_SONGS && view < GENRE_VIEW_COUNT && genre_groups_screen) {
        show_genre_groups(genre_name, view);
        return;
    }
    (void) start_genre_songs_load(genre_name);
}

lv_obj_t * build_genres_screen(void) {
    lv_obj_t * scr = build_compact_list_screen(TR("Genres"), generic_back_cb, NULL, 0, genre_row_click_cb,
                                                NULL, &genres_list, NULL,
                                                LIST_ROW_WIDTH_WIDE, false, NULL);
    compact_list_set_row_height(genres_list, MUSIC_LIST_ROW_HEIGHT);
    compact_list_set_paged_provider(genres_list, genres_fetch_page, NULL, count_genres_from_database());
    compact_list_set_press_cb(genres_list, genre_row_press_cb);
    build_top_right_icon_button(scr, asset_path("settings/playback.png"), genre_view_open_cb);
    finalize_screen_navigation(scr);
    return scr;
}

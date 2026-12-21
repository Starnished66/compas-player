#ifndef TAGCACHE_H
#define TAGCACHE_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

/* POSIX port of Rockbox's tagcache engine (apps/tagcache.c, GPLv2+).
 * Master records and tag files use the TCH layout; indexed generations carry
 * a versioned master magic and generation-local browse sidecars.
 * Ordinary commits write a complete generation (`database_*.tcd.gN`) and
 * atomically switch `tagcache.gen`; an explicit recovery rebuild leaves the
 * pointer unchanged until a later ordinary update. The previous generation
 * stays loadable until that pointer is replaced. Numeric tags live in the
 * master index. Records and strings are read into caller-owned result storage.
 * Scan mutations use private disk files. This header is the storage engine
 * behind metadata_db: database mutation and ordinary queries go through
 * metadata_db.h, and the few other includers (library scan, remote catalog,
 * library browse and thumbnail code, device info) use it for read-only
 * projections and scan hooks. Query access is serialized by METADATA_DB_GUARD;
 * private generation construction may release that lock under the update guard. */

/* On-card database version (recorded in its index metadata). v10 retains
 * v9's binary layouts but certifies a full read with multi-value tag support.
 * Older stored tags stay v9 until explicitly refreshed. */
#define TAGCACHE_DATABASE_FORMAT 10u

#define TAGCACHE_PATH_MAX 600
#define TAGCACHE_TAG_MAX 128
/* Most artists a single ARTIST tag can be filed under. Splitting stops at the
 * cap rather than growing, so a pathological tag cannot blow up the index
 * build. */
#define TAGCACHE_ARTIST_SPLIT_MAX 8

#define TAGCACHE_GROUP_ARTIST 0
#define TAGCACHE_GROUP_ALBUM_ARTIST 1
#define TAGCACHE_GROUP_ALBUM 2
#define TAGCACHE_ALBUM_SORT_REVERSE 4

#define FLAG_TAGS_INCOMPLETE 0x02000000 /* RAM-only: optional tag read failed */

typedef struct {
    int32_t id; /* 1-based stable slot id; deleted slots are never reused */
    int32_t flags; /* reader status flags, including incomplete optional tags */
    int32_t mtime;
    int32_t size;
    int32_t first_seen;
    int32_t playcount;
    int32_t last_played;
    int32_t rating; /* see song_rating.h, matching Rockbox's rating tag */
    int32_t track_number;
    int32_t disc_number;
    int32_t release_year; /* -1 when absent; 0 for legacy rows not yet rescanned */
    const char * path;
    const char * title;
    const char * artist;
    const char * album;
    const char * album_artist;
    const char * genre;
    /* Storage belongs to this result object.  The tagcache reader fills it
     * before publishing the corresponding pointers above. */
    char path_storage[TAGCACHE_PATH_MAX];
    char title_storage[TAGCACHE_PATH_MAX];
    char artist_storage[TAGCACHE_PATH_MAX];
    char album_storage[TAGCACHE_PATH_MAX];
    char album_artist_storage[TAGCACHE_PATH_MAX];
    char genre_storage[TAGCACHE_PATH_MAX];
} tagcache_song_t;

typedef struct {
    const char * name;
    const char * album_artist; /* album groups only; empty otherwise */
    int song_count;
    int32_t first_song_id;
    char name_storage[TAGCACHE_PATH_MAX];
    char album_artist_storage[TAGCACHE_PATH_MAX];
} tagcache_group_t;

typedef enum {
    TAGCACHE_LOAD_SUCCESS_NORMAL,
    TAGCACHE_LOAD_SUCCESS_FRESH,
    TAGCACHE_LOAD_SUCCESS_RECOVERED,
    TAGCACHE_LOAD_FAILED
} tagcache_load_outcome_t;

typedef struct tagcache_snapshot tagcache_snapshot_t;

bool tagcache_open(const char * dir);
/* tagcache_open() for inspection: an older index layout is read as it is rather
 * than migrated, and nothing is written. The caller must not update. */
bool tagcache_open_read_only(const char * dir);
tagcache_snapshot_t *tagcache_snapshot_open(bool recency);
int tagcache_snapshot_count(const tagcache_snapshot_t *snapshot);
bool tagcache_snapshot_path_at(const tagcache_snapshot_t *snapshot, int rank, char *out, size_t out_size);
void tagcache_snapshot_close(tagcache_snapshot_t *snapshot);
tagcache_snapshot_t *tagcache_snapshot_retain(tagcache_snapshot_t *snapshot);
int tagcache_snapshot_dup_directory_fd(const tagcache_snapshot_t *snapshot);
/* True while the logical database path still names the directory pinned at
 * open time.  Callers use this to cancel work spanning card removal. */
bool tagcache_storage_current(void);
bool tagcache_numeric_write_failed(void);
int tagcache_dup_directory_fd(void);
/* Opens an existing library, or an empty writable database for explicit
 * rebuild when no usable generation can be loaded. */
bool tagcache_open_for_rebuild(const char * dir);
void tagcache_close(void);
/* Returns the outcome of the most recent open, update, or abort.
 * A successful ordinary update without a reload reports NORMAL; a successful
 * recovery rebuild reports RECOVERED. */
tagcache_load_outcome_t tagcache_get_load_outcome(void);

/* Album joining for the generations published by the scan about to begin: an
 * album artist sharing an album and folder with another one shows as "Various
 * Artists". Stored tags and track artists stay raw. republish makes the scan
 * publish even without changes while joining is, or was, in effect. */
void tagcache_set_album_join(bool join, bool republish);
/* True when joining is requested or the loaded generation has joined albums. */
bool tagcache_album_join_active(void);
void tagcache_begin_update_with_lock(void (*unlock)(void), void (*lock)(void));
/* Targeted refresh keeps unseen rows without checking their paths. */
void tagcache_begin_targeted_update_with_lock(void (*unlock)(void), void (*lock)(void));
/* A normal update that judges unseen rows only below folder (a stored path
 * without trailing slash): rows elsewhere are kept without touching the card,
 * like a targeted pass. An empty folder removes nothing. */
void tagcache_begin_folder_update_with_lock(void (*unlock)(void), void (*lock)(void), const char * folder);
/* Removes one path confirmed missing by a targeted refresh. */
bool tagcache_delete_target_path(const char * path);
/* Marks path seen for this pass. Returns true and fills *out when a live
 * row exists whose stored mtime and size both match. */
bool tagcache_lookup(const char * path, int32_t mtime, int32_t size, tagcache_song_t * out);
/* During a scan: the row's file was read and its tags kept as they are. */
bool tagcache_mark_seen(const char * path);
void tagcache_upsert_year_changed(const char * path, int32_t mtime, int32_t size, const char * title,
                                  const char * artist, const char * album, const char * album_artist,
                                  const char * genre, int32_t track_number, int32_t disc_number,
                                  int32_t release_year, bool * out_tags_changed);
/* Commits the pass: rebuilds indexes and persists. A row not seen during a
 * full pass is removed when its file is gone (stat reports ENOENT) or the walk
 * would not deliver it: under database.ignore, the file is a symlink, or a
 * folder below the music root on its path is. Either way its rating and play
 * history go with it. Any other stat or marker error keeps the row unless such
 * a folder link is confirmed,
 * and a targeted (preserve-unseen) pass never removes unseen rows. A rebuild
 * after a failed load rejects an empty result and leaves the generation
 * pointer unchanged. Returns false on rejection or write failure, in which
 * case the committed reader is reopened. */
/* Releases the caller query lock during private generation construction. */
bool tagcache_end_update_with_lock(void (*unlock)(void), void (*lock)(void));
/* Discard staged scan mutations and reopen the committed files. */
void tagcache_abort_update(void);

enum {
    TAGCACHE_FIELD_TITLE = 1u, TAGCACHE_FIELD_ARTIST = 2u,
    TAGCACHE_FIELD_ALBUM = 4u, TAGCACHE_FIELD_ALBUM_ARTIST = 8u,
    TAGCACHE_FIELD_GENRE = 16u, TAGCACHE_FIELD_PATH = 32u,
    TAGCACHE_FIELD_ALL = 63u
};
/* Numeric fields are always returned; requested string fields are populated. */
bool tagcache_song_fields_by_id(int32_t id, unsigned fields, tagcache_song_t *out);
bool tagcache_song_fields_at_title_rank(int32_t rank, unsigned fields, tagcache_song_t *out);
/* The name the title order sorts by: the title tag, or the file name when it is empty.
 * Needs TAGCACHE_FIELD_TITLE and TAGCACHE_FIELD_PATH. */
const char *tagcache_song_display_title(const tagcache_song_t *song);
bool tagcache_song_fields_at_recency_rank(int32_t rank, unsigned fields, tagcache_song_t *out);
int32_t tagcache_live_count(void);
int32_t tagcache_slot_count(void);
bool tagcache_song_by_id(int32_t id, tagcache_song_t * out);
/* Used by Compas Tools' compas-sdtool: true after tagcache_migrate_indexes() rewrote an older index layout. */
bool tagcache_indexes_migrated(void);
/* Older index set loaded on a writable database. tagcache_migrate_indexes()
 * rebuilds it with the lock released (call with it held); false = unchanged. */
bool tagcache_indexes_need_migration(void);
bool tagcache_migrate_indexes(void (*unlock)(void), void (*lock)(void));
/* Used by Compas Tools' compas-sdtool: the song in a raw slot (0-based). */
bool tagcache_song_at_slot(int32_t slot, tagcache_song_t * out);
bool tagcache_song_by_path(const char * path, tagcache_song_t * out);
/* tagcache_song_by_path() with the stored album artist, never the join label. */
bool tagcache_song_by_path_raw(const char * path, tagcache_song_t * out);
bool tagcache_song_at_title_rank(int32_t rank, tagcache_song_t * out);
bool tagcache_song_at_recency_rank(int32_t rank, tagcache_song_t * out);

/* Query results are ranks in the unchanged title or group order. */
typedef struct {
    const char *needle, *artist, *album_artist, *album;
    uint64_t start, count, position;
    int domain;
    bool indexed, exact;
} tagcache_query_t;
#define TAGCACHE_QUERY_SONGS (-1)
#define TAGCACHE_QUERY_TITLES (-2)
void tagcache_query_begin(tagcache_query_t *query, int domain, const char *needle,
                         const char *artist, const char *album_artist, const char *album);
bool tagcache_query_next(tagcache_query_t *query, int32_t *rank);
int32_t tagcache_query_count(tagcache_query_t *query);
void tagcache_query_skip(tagcache_query_t *query, int32_t count);
int tagcache_group_album_count(int kind, const char *name);
int tagcache_group_album_at(int kind, const char *name, int offset);
/* Visits one artist/album-artist page in canonical album order. The callback
 * receives reader-owned group data valid only until it returns. Query mode
 * resolves the posting range once per page; the legacy reader scans groups
 * once. Returns the number visited, or -1 for invalid arguments/query error. */
typedef void (*tagcache_group_album_page_cb_t)(int32_t album_rank,
                                               const tagcache_group_t *album,
                                               void *user_data);
int tagcache_group_album_page(int kind, const char *name, int offset,
                              int max_rows, tagcache_group_album_page_cb_t callback,
                              void *user_data);
int tagcache_group_album_offset(int kind, const char *name, const char *album, const char *album_artist);
bool tagcache_album_group_at_sorted(int sort, int rank, tagcache_group_t *out);
int tagcache_album_group_sorted_offset(int sort, const char *album, const char *album_artist);
/* Inverse lookup for a known canonical album-group rank, including reverse. */
bool tagcache_album_group_sorted_rank(int sort, int canonical_rank, int *sorted_rank_out);
bool tagcache_album_sort_available(int sort);
/* False on the legacy reader, where reaching a far title rank rescans the catalog. */
bool tagcache_title_ranks_indexed(void);

int tagcache_group_count(int kind);
bool tagcache_group_at(int kind, int index, tagcache_group_t * out);
/* Page of 1-based song ids from a pre-sorted group membership list. */
int tagcache_artist_song_ids(const char * artist, int offset, int32_t * out_ids, int max);
int tagcache_album_artist_song_ids(const char * album_artist, int offset, int32_t * out_ids, int max);
int tagcache_album_song_ids(const char * album, const char * album_artist, int offset, int32_t * out_ids, int max);

void tagcache_set_rating(const char * path, int32_t rating);
/* tagcache_set_rating() for a committed row on the card the database was
 * opened from, registering a durable waiter for the numeric update. Only
 * queues: even without the numeric worker it never flushes here. Returns
 * the waiter handle, or 0 when nothing was queued (absent row, changed
 * card, full queue, or all waiter slots busy). Call under the same database
 * lock as every other tagcache mutation, and always pass a nonzero handle
 * to tagcache_numeric_wait_durable(), which releases it. */
int tagcache_set_rating_durable_begin(const char * path, int32_t rating);
/* Waits, without any database lock, until the batch carrying the waiter's
 * update (or a newer value for the same row) reached the master file
 * (true), or that batch failed, was discarded because the card changed, was
 * dropped with the session, or timeout_ms passed (false). Asks the numeric
 * worker to skip its commit delay, or flushes here in degraded mode. */
bool tagcache_numeric_wait_durable(int waiter, int timeout_ms);
void tagcache_add_play(const char * path, int32_t now);
/* Flush queued numeric metadata changes to the current catalog generation. */
bool tagcache_flush_numeric(void);
/* Staging-only overlay for statistics moved from remote-state sidecars onto a scanned row. */
void tagcache_overlay_stats(const char * path, int32_t rating, int32_t playcount, int32_t last_played);
/* Applies a complete numeric tuple to a published row through the durable
 * numeric writer. Does not create a row or alter scan staging. */
bool tagcache_set_stats(const char *path, int32_t rating, int32_t playcount, int32_t last_played);
int32_t tagcache_generation(void);
/* Read under the database guard, like generation. Never reset on reopen. */
uint32_t tagcache_stats_revision(void);
/* 1: legacy raw-title ranks; 2: displayed-title ASCII ranks; 3: Unicode
 * collation; 4: Unicode collation with inverted Spanish punctuation ordering. */
int tagcache_title_order_version(void);
/* Format of the loaded index files. */
int tagcache_index_version(void);

int32_t tagcache_title_rank_of_path(const char * path);
int32_t tagcache_recency_rank_of_path(const char * path);
int tagcache_group_index(int kind, const char * name, const char * album_artist);

int tagcache_cmp_ascii(const char * a, const char * b);

/* First artist name a raw ARTIST tag is filed under. Artists split at ';' and at " / ", not "AC/DC". */
void tagcache_artist_primary(const char * raw_artist, char * out, size_t out_size);
/* Exact bounded artist membership names for a song's raw ARTIST tag. */
int tagcache_artist_names(const char * raw_artist, char out[][TAGCACHE_TAG_MAX], int max_names);
/* Genres: a raw GENRE tag is split at any ; , or / (no name limit and no length clip). fn gets
 * each distinct part as (start, len), not NUL-terminated, and returns false to stop. Returns the
 * parts visited; 0 for an empty tag. */
int tagcache_genre_each(const char * raw_genre, bool (*fn)(const char * start, size_t len, void * user), void * user);
bool tagcache_genre_matches(const char * raw_genre, const char * name);

/* Call after a full tag refresh, before committing. */
void tagcache_complete_tag_upgrade(void);

#endif /* TAGCACHE_H */

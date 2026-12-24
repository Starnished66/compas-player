#include "library_artwork_internal.h"
#include "../support/library_player_art.h"

#include "../albumart/albumart.h"
#include "cover_decode.h"
#include "../../parsers/cue/cue_parser.h"
#include "../../../core/system/logging/db_log.h"
#include "../../metadata/parsing/metadata.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

uint64_t song_album_thumbnail_key(const song_row_t * row) {
    albumart_info_t info = {0};
    albumart_info_from_song_row(row, &info);
    if (info.album[0] && (info.albumartist[0] || info.artist[0]))
        return albumart_thumbnail_key(&info);

    /* Untagged tracks cannot use albumart.c's persistent artist/album name
     * key. Group them by their containing album directory in RAM, skipping a
     * Rockbox-style disc folder when the track is stored one level below it. */
    char directory[sizeof(row->path)];
    snprintf(directory, sizeof(directory), "%s", row->path);
    char * slash = strrchr(directory, '/');
    if (!slash) return albumart_artist_thumbnail_key(row->path);
    *slash = '\0';
    char * base = strrchr(directory, '/');
    base = base ? base + 1 : directory;
    if (albumart_is_disc_folder(base)) {
        slash = strrchr(directory, '/');
        if (slash) *slash = '\0';
    }
    return albumart_artist_thumbnail_key(directory);
}

static bool album_thumbnail_sized_cache_hit(const albumart_info_t * info, char * found, size_t found_size) {
    return albumart_sized_thumb_fresh(info, ALBUM_THUMBNAIL_PX, ALBUM_THUMBNAIL_PX, found, found_size);
}

static bool album_player_cache_hit(const albumart_info_t * info, char * found, size_t found_size) {
    return albumart_generated_cache_fresh(info, ALBUM_PLAYER_CACHE_PX, ALBUM_PLAYER_CACHE_PX,
                                          found, found_size);
}

bool album_thumbnail_sized_cache_hit_with_art_mtime(const albumart_info_t * info, uint32_t art_mtime,
                                                    char * found, size_t found_size) {
    return albumart_sized_thumb_fresh_with_source_mtime(info, ALBUM_THUMBNAIL_PX, ALBUM_THUMBNAIL_PX,
                                                        art_mtime, found, found_size);
}

bool album_player_cache_hit_with_art_mtime(const albumart_info_t * info, uint32_t art_mtime,
                                           char * found, size_t found_size) {
    return albumart_generated_cache_fresh_with_source_mtime(info, ALBUM_PLAYER_CACHE_PX, ALBUM_PLAYER_CACHE_PX,
                                                            art_mtime, found, found_size);
}

bool gui_library_album_cover_cached(int64_t song_id, int size_px, char * out, size_t out_size) {
    if (!out || out_size == 0) return false;
    song_row_t row;
    if (!metadata_db_get_song_by_id(song_id, &row)) {
        return false;
    }
    albumart_info_t info;
    albumart_info_from_song_row(&row, &info);
    bool hit = false;
    if (size_px == ALBUM_THUMBNAIL_PX) hit = album_thumbnail_sized_cache_hit(&info, out, out_size);
    else if (size_px == ALBUM_PLAYER_CACHE_PX) hit = album_player_cache_hit(&info, out, out_size);
    char absolute[PATH_MAX];
    if (hit) hit = realpath(out, absolute) != NULL && strlen(absolute) < out_size;
    if (hit) memcpy(out, absolute, strlen(absolute) + 1);
    return hit;
}

#define ALBUM_ART_METADATA_TIMEOUT_MS 5000

/* Bound on how many other songs from the same album to probe for embedded
 * art once the album's own representative song (first_song_id) has none
 * and no sidecar exists either -- covers rips where only some tracks carry
 * embedded art (e.g. a short intro/interlude or bonus track).
 * Kept small: each probe is a full isolated-process extraction. */
#define ALBUM_ART_SIBLING_FALLBACK_MAX ALBUMART_SIBLING_FALLBACK_MAX

time_t album_source_mtime_with_art_mtime(const song_row_t * song, uint32_t art_mtime) {
    time_t max_mtime = (time_t) art_mtime;
    struct stat st;
    if (song && song->path[0] && stat(song->path, &st) == 0) {
        if (st.st_mtime > max_mtime) max_mtime = st.st_mtime;
        /* Parent folder mtime (detects adding or modifying cover.jpg) */
        char dir[PATH_MAX];
        snprintf(dir, sizeof(dir), "%s", song->path);
        char * slash = strrchr(dir, '/');
        if (slash) {
            *slash = '\0';
            if (stat(dir, &st) == 0 && st.st_mtime > max_mtime) max_mtime = st.st_mtime;
        }
    }
    return max_mtime;
}

time_t album_source_mtime(const song_row_t * song, const albumart_info_t * info) {
    return album_source_mtime_with_art_mtime(song, albumart_source_mtime(info));
}

/* The warmer builds the player-sized cache from the original compressed art
 * while it is already resident for the thumbnail decode.  Keeping this out of the
 * visible thumbnail path prevents scrolling from triggering a second large
 * decode; the player can then open the persistent 480px BMP without any
 * metadata extraction or lazy source decode.
 *
 * When a fresh 480px decode actually runs (warmer, cache miss) and is stored,
 * *out_player_pixels receives those pixels so the caller can derive the thumbnail
 * from them instead of entropy-decoding the same source a second
 * time.  On every skip path (not warmer, cache already present) and every
 * failure, *out_player_pixels is NULL -- caller then does the thumbnail decode
 * itself, same as before.  Caller owns and must free() a non-NULL return. */
/* Set by the warmer body on its own thread: also materialize the 480px
 * player cache while decoding. Independent of the coordinator priority, so
 * an explicit reload can run at thumbnail priority during playback. */
static __thread bool album_art_materialize_player;
/* Set when the last decode on this thread returned a user's own sized
 * thumbnail (a valid cover.<N>x<N> beside the music) instead of writing a
 * generated thumbnail copy. */
static __thread bool album_art_thumb_from_user_file;

static cover_decode_result_t album_thumbnail_maybe_store_player_cache(
        const albumart_info_t * info, const uint8_t * data, uint32_t size,
        artwork_priority_t prio, artwork_cancel_fn cancel_cb, void * user_data,
        uint16_t ** out_player_pixels) {
    if (out_player_pixels) *out_player_pixels = NULL;
    if (!album_art_materialize_player || !info || !data || size == 0)
        return COVER_DECODE_OK;
    char found[PATH_MAX];
    if (album_player_cache_hit(info, found, sizeof(found))) return COVER_DECODE_OK;

    uint16_t * pixels = NULL;
    cover_decode_result_t res = cover_decode_to_rgb565_ex(
        data, size, ALBUM_PLAYER_CACHE_PX, ALBUM_PLAYER_CACHE_PX, prio,
        cancel_cb, user_data, &pixels);
    if (res == COVER_DECODE_OK && pixels &&
        !albumart_store_rgb565(info, ALBUM_PLAYER_CACHE_PX, ALBUM_PLAYER_CACHE_PX, pixels))
        res = COVER_DECODE_FAIL_ALLOC;
    if (res == COVER_DECODE_OK && pixels && out_player_pixels) {
        *out_player_pixels = pixels;
        pixels = NULL;
    }
    free(pixels);
    return res;
}

/* Thumbnail pixels: cover-fit from a just-decoded 480px buffer when the warmer
 * actually produced one, otherwise a single decode at thumbnail size. */
static cover_decode_result_t album_thumbnail_pixels_from_source(
        const uint8_t * data, uint32_t size, const uint16_t * player_pixels,
        artwork_priority_t prio, artwork_cancel_fn cancel_cb, void * user_data,
        uint16_t ** out_pixels) {
    if (player_pixels) {
        *out_pixels = cover_resize_rgb565(player_pixels,
                                          ALBUM_PLAYER_CACHE_PX, ALBUM_PLAYER_CACHE_PX,
                                          ALBUM_THUMBNAIL_PX, ALBUM_THUMBNAIL_PX);
        return *out_pixels ? COVER_DECODE_OK : COVER_DECODE_FAIL_ALLOC;
    }
    return cover_decode_to_rgb565_ex(data, size, ALBUM_THUMBNAIL_PX, ALBUM_THUMBNAIL_PX,
                                     prio, cancel_cb, user_data, out_pixels);
}

/* On-demand fallback for the Playing Now page when the warmer hasn't
 * produced the player-sized cache for this track yet: same source order as
 * album_thumbnail_load_or_decode_ex() (external sidecar, then embedded
 * picture via the bounded/isolated extraction below -- never a plain
 * metadata_read(), which can OOM on a huge APIC/covr tag), decodes and
 * persists the cache, and returns display-sized pixels so the caller has
 * something to show immediately instead of waiting for the warmer.
 *
 * *out_no_art_confirmed is set true only when this track was actually
 * determined to have no art anywhere (safe for the caller to stop asking
 * about it), and left false on every transient failure (coordinator/
 * memory-pressure admission refused, isolated-helper fork/pipe/timeout
 * failure, cancellation) -- a caller keying a negative cache off this must
 * not do so on a transient false, or a passing resource hiccup would
 * permanently hide art that is actually there. */
/* Shared by both sources below: decodes+stores the 480px player cache from
 * BORROWED `data`/`size` (caller still owns and must free it) and, on
 * success, resizes it into *out_pixels for immediate display. Deliberately
 * makes no negative-cache/"no art confirmed" decision of its own -- source
 * selection, input ownership, and confirmation semantics all stay the
 * caller's responsibility, since a permanent failure decoding ONE source
 * must not by itself confirm "no art anywhere" while another source still
 * has a chance (see gui_library_generate_player_cover()'s own comment). */
static cover_decode_result_t generate_player_cover_from_data(
        const albumart_info_t * info, const uint8_t * data, uint32_t size, int edge,
        artwork_cancel_fn cancel_cb, void * user_data, uint16_t ** out_pixels) {
    uint16_t * cache_pixels = NULL;
    cover_decode_result_t res = cover_decode_to_rgb565_ex(
        data, size, ALBUM_PLAYER_CACHE_PX, ALBUM_PLAYER_CACHE_PX,
        ARTWORK_PRIO_PLAYER, cancel_cb, user_data, &cache_pixels);
    if (res == COVER_DECODE_OK && cache_pixels) {
        if (cancel_cb && cancel_cb(user_data)) {
            free(cache_pixels);
            return COVER_DECODE_FAIL_CANCELLED;
        }
        albumart_store_rgb565(info, ALBUM_PLAYER_CACHE_PX, ALBUM_PLAYER_CACHE_PX, cache_pixels);
        if (edge == ALBUM_PLAYER_CACHE_PX) {
            *out_pixels = cache_pixels;
            cache_pixels = NULL;
        } else {
            *out_pixels = cover_resize_rgb565(cache_pixels, ALBUM_PLAYER_CACHE_PX, ALBUM_PLAYER_CACHE_PX,
                                              edge, edge);
        }
        if (!*out_pixels) res = COVER_DECODE_FAIL_ALLOC;
    }
    free(cache_pixels);
    return res;
}

bool gui_library_generate_player_cover(const char * track_path, const char * artist,
                                       const char * album, const char * album_artist, int edge,
                                       artwork_cancel_fn cancel_cb, void * user_data,
                                       uint16_t ** out_pixels, bool * out_no_art_confirmed) {
    *out_pixels = NULL;
    if (out_no_art_confirmed) *out_no_art_confirmed = false;
    if (!track_path || !track_path[0]) return false;

    albumart_info_t info = {0};
    snprintf(info.path, sizeof(info.path), "%s", track_path);
    if (cue_reference_is(track_path) &&
        !cue_reference_audio_path(track_path, info.path, sizeof(info.path))) return false;
    snprintf(info.artist, sizeof(info.artist), "%s", artist ? artist : "");
    snprintf(info.album, sizeof(info.album), "%s", album ? album : "");
    snprintf(info.albumartist, sizeof(info.albumartist), "%s", album_artist ? album_artist : "");

    /* Step 1: try an external sidecar file first. A permanent DECODE failure
     * here (corrupt/oversized/unsupported -- as opposed to merely failing
     * to LOAD, or a transient/cancelled result) falls through to embedded
     * extraction below instead of giving up -- this function used to keep
     * whatever sidecar bytes loaded and never attempt embedded art at all
     * once ALBUMART_LOAD_OK was seen, permanently hiding real embedded art
     * behind one corrupt sidecar file. */
    char found[PATH_MAX];
    if (albumart_search_files(&info, "", found, sizeof(found))) {
        uint8_t * sidecar_data = NULL;
        uint32_t sidecar_size = 0;
        albumart_load_result_t load = albumart_load_file_ex(found, &sidecar_data, &sidecar_size,
                                                             THUMBNAIL_SIDECAR_MAX_BYTES, ARTWORK_PRIO_PLAYER);
        if (load == ALBUMART_LOAD_TEMPORARY) return false; /* transient -- do not confirm "no art" */
        if (load == ALBUMART_LOAD_OK) {
            DB_LOG("ART_PLAYER", "generate_source path=%s source=sidecar", track_path);
            cover_decode_result_t res = generate_player_cover_from_data(
                &info, sidecar_data, sidecar_size, edge, cancel_cb, user_data, out_pixels);
            free(sidecar_data);
            if (res == COVER_DECODE_OK && *out_pixels) return true;
            if (res == COVER_DECODE_FAIL_CANCELLED) return false;
            if (cover_decode_result_is_temporary(res)) return false; /* transient -- do not confirm "no art" */
            /* Permanent sidecar decode failure -- fall through to embedded
             * extraction. Must NOT confirm "no art" here on its own; only
             * the fully-exhausted embedded path below may do that. */
        }
        /* ALBUMART_LOAD_INVALID (missing/unreadable/oversized) also falls
         * through here with no special-casing needed. */
    }

    /* Step 2: embedded picture from the audio file's own tags. Reached when
     * there's no sidecar, the sidecar failed to load, or it loaded but
     * failed to decode permanently. */
    artwork_acquire_result_t admission = artwork_coordinator_acquire(
        ARTWORK_PRIO_PLAYER, ALBUM_ART_METADATA_START_BYTES, 300, cancel_cb, user_data);
    if (admission != ARTWORK_ACQUIRE_OK) return false; /* transient -- coordinator busy/cancelled */
    track_metadata_t meta;
    memset(&meta, 0, sizeof(meta));
    metadata_artwork_result_t artwork_result = metadata_read_artwork_isolated(
        track_path, &meta, ALBUM_ART_METADATA_TIMEOUT_MS, ARTWORK_PRIO_PLAYER);
    artwork_coordinator_release(ARTWORK_PRIO_PLAYER);
    uint8_t * embedded_data = meta.picture_data;
    uint32_t embedded_size = meta.picture_size;
    free(meta.lyrics);
    if (!info.artist[0]) snprintf(info.artist, sizeof(info.artist), "%s", meta.artist);
    if (!info.album[0]) snprintf(info.album, sizeof(info.album), "%s", meta.album);
    if (!info.albumartist[0]) snprintf(info.albumartist, sizeof(info.albumartist), "%s", meta.album_artist);

    if (cancel_cb && cancel_cb(user_data)) {
        free(embedded_data);
        return false;
    }

    if (!embedded_data || embedded_size == 0) {
        free(embedded_data);
        /* Confirmed empty only if the embedded-picture helper actually ran
         * to completion and found nothing (or found something invalid) --
         * not if it merely failed to run (fork/pipe/timeout). Reaching here
         * already means embedded extraction had its chance regardless of
         * whether a sidecar file existed or how it failed. */
        if (out_no_art_confirmed && (artwork_result == METADATA_ARTWORK_NOT_FOUND ||
                                     artwork_result == METADATA_ARTWORK_INVALID ||
                                     artwork_result == METADATA_ARTWORK_TOO_LARGE))
            *out_no_art_confirmed = true;
        return false;
    }

    DB_LOG("ART_PLAYER", "generate_source path=%s source=embedded", track_path);
    cover_decode_result_t res = generate_player_cover_from_data(
        &info, embedded_data, embedded_size, edge, cancel_cb, user_data, out_pixels);
    free(embedded_data);
    if (res != COVER_DECODE_OK && out_no_art_confirmed && cover_decode_result_is_permanent(res))
        *out_no_art_confirmed = true; /* corrupt/oversized source -- won't change until re-tagged */
    return res == COVER_DECODE_OK;
}

/* Outcome of trying one source of art. Only NOT_FOUND may lead to a
 * permanent "no art" record: the other failures are passing. */
typedef enum {
    ART_FOUND,      /* *out_pixels is set */
    ART_NOT_FOUND,  /* the source has no usable picture */
    ART_TEMPORARY,  /* busy, low memory or timeout */
    ART_CANCELLED,  /* cancelled or suspended: record nothing */
} art_result_t;

/* How a load runs, and whether *out_pixels already holds the cached thumbnail
 * and only the player-size cache is missing. */
typedef struct {
    artwork_priority_t prio;
    artwork_cancel_fn cancel_cb;
    void * user_data;
    bool have_thumbnail;
    uint16_t ** out_pixels;
} art_load_t;

static art_result_t art_result_from_decode(cover_decode_result_t res, uint16_t * pixels) {
    if (res == COVER_DECODE_OK && pixels) return ART_FOUND;
    if (res == COVER_DECODE_FAIL_CANCELLED) return ART_CANCELLED;
    return cover_decode_result_is_temporary(res) ? ART_TEMPORARY : ART_NOT_FOUND;
}

/* Makes the thumbnail, and the player cover when wanted, from picture data,
 * and stores them under the album in info. Takes ownership of data. */
static art_result_t art_from_source(art_load_t * load, const albumart_info_t * info, uint8_t * data, uint32_t size) {
    uint16_t * player_pixels = NULL;
    cover_decode_result_t res = album_thumbnail_maybe_store_player_cache(
        info, data, size, load->prio, load->cancel_cb, load->user_data, &player_pixels);
    art_result_t result;
    if (res == COVER_DECODE_FAIL_CANCELLED) {
        if (load->have_thumbnail) {
            free(*load->out_pixels);
            *load->out_pixels = NULL;
        }
        result = ART_CANCELLED;
    } else if (load->have_thumbnail) {
        result = ART_FOUND;
    } else {
        /* When only the player cover failed, the much smaller thumbnail can
         * still fit in memory. */
        res = album_thumbnail_pixels_from_source(data, size, player_pixels, load->prio, load->cancel_cb,
                                                 load->user_data, load->out_pixels);
        result = art_result_from_decode(res, *load->out_pixels);
    }
    free(player_pixels);
    free(data);
    if (result == ART_FOUND && !load->have_thumbnail)
        albumart_store_rgb565(info, ALBUM_THUMBNAIL_PX, ALBUM_THUMBNAIL_PX, *load->out_pixels);
    return result;
}

/* Tries the picture inside an audio file. fill_names completes empty names in
 * info from its tags. */
static art_result_t art_from_embedded(art_load_t * load, albumart_info_t * info, bool fill_names, const char * path) {
    artwork_acquire_result_t admission = artwork_coordinator_acquire(
        load->prio, ALBUM_ART_METADATA_START_BYTES, 300, load->cancel_cb, load->user_data);
    if (admission == ARTWORK_ACQUIRE_CANCELLED || admission == ARTWORK_ACQUIRE_SUSPENDED) return ART_CANCELLED;
    if (admission != ARTWORK_ACQUIRE_OK) return ART_TEMPORARY;

    track_metadata_t meta;
    memset(&meta, 0, sizeof(meta));
    metadata_artwork_result_t metadata_result =
        metadata_read_artwork_isolated(path, &meta, ALBUM_ART_METADATA_TIMEOUT_MS, load->prio);
    artwork_coordinator_release(load->prio);
    free(meta.lyrics);
    if (fill_names) {
        if (!info->artist[0]) snprintf(info->artist, sizeof(info->artist), "%s", meta.artist);
        if (!info->album[0]) snprintf(info->album, sizeof(info->album), "%s", meta.album);
        if (!info->albumartist[0]) snprintf(info->albumartist, sizeof(info->albumartist), "%s", meta.album_artist);
    }
    if (meta.picture_data && meta.picture_size > 0)
        return art_from_source(load, info, meta.picture_data, meta.picture_size);
    free(meta.picture_data);
    if (load->have_thumbnail) return ART_FOUND;
    return metadata_result == METADATA_ARTWORK_TEMPORARY_FAILURE ? ART_TEMPORARY : ART_NOT_FOUND;
}

bool album_thumbnail_load_sized_quick(const song_row_t * song, artwork_priority_t prio,
                                      artwork_cancel_fn cancel_cb, void * user_data, uint16_t ** out_pixels) {
    *out_pixels = NULL;
    if (!song || !song->path[0] || album_art_materialize_player || artwork_failure_cache_has_entry(song->id))
        return false;
    albumart_info_t info;
    albumart_info_from_song_row(song, &info);
    char thumbnail_found[PATH_MAX];
    if (!album_thumbnail_sized_cache_hit(&info, thumbnail_found, sizeof(thumbnail_found))) return false;
    uint8_t * data = NULL;
    uint32_t size = 0;
    if (albumart_load_file_ex(thumbnail_found, &data, &size, THUMBNAIL_SIDECAR_MAX_BYTES, prio) != ALBUMART_LOAD_OK)
        return false;
    cover_decode_result_t res = cover_decode_to_rgb565_ex(data, size, ALBUM_THUMBNAIL_PX, ALBUM_THUMBNAIL_PX,
                                                          prio, cancel_cb, user_data, out_pixels);
    free(data);
    if (res == COVER_DECODE_OK && *out_pixels) return true;
    free(*out_pixels);
    *out_pixels = NULL;
    return false;
}

/* Loads the sized thumbnail. FOUND with load->have_thumbnail set means the
 * player cover still has to be made from the original picture. */
static art_result_t art_from_sized_cache(art_load_t * load, const albumart_info_t * info, const char * path) {
    uint8_t * data = NULL;
    uint32_t size = 0;
    albumart_load_result_t loaded = albumart_load_file_ex(path, &data, &size, THUMBNAIL_SIDECAR_MAX_BYTES, load->prio);
    if (loaded == ALBUMART_LOAD_TEMPORARY) return ART_TEMPORARY;
    art_result_t result = ART_NOT_FOUND;
    if (loaded == ALBUMART_LOAD_OK) {
        cover_decode_result_t res = cover_decode_to_rgb565_ex(data, size, ALBUM_THUMBNAIL_PX, ALBUM_THUMBNAIL_PX,
                                                              load->prio, load->cancel_cb, load->user_data,
                                                              load->out_pixels);
        free(data);
        result = art_result_from_decode(res, *load->out_pixels);
        if (result == ART_FOUND) {
            char player_path[PATH_MAX];
            if (album_art_materialize_player && !album_player_cache_hit(info, player_path, sizeof(player_path))) {
                load->have_thumbnail = true;
                album_art_thumb_from_user_file = !albumart_is_generated_cache_file(path);
            }
        }
    }
    /* A damaged cache file is dropped, but the search also finds user images. */
    if (result == ART_NOT_FOUND && albumart_is_generated_cache_file(path)) unlink(path);
    return result;
}

/* Tries cover.jpg, folder.jpg and the like. */
static art_result_t art_from_sidecar(art_load_t * load, const albumart_info_t * info,
                                     const char * sidecar_path, bool sidecar_checked) {
    char found[PATH_MAX];
    if (sidecar_checked) {
        if (!sidecar_path || !sidecar_path[0]) return ART_NOT_FOUND;
        if (snprintf(found, sizeof(found), "%s", sidecar_path) >= (int) sizeof(found)) return ART_NOT_FOUND;
    } else if (!albumart_search_files(info, "", found, sizeof(found))) {
        return ART_NOT_FOUND;
    }
    uint8_t * data = NULL;
    uint32_t size = 0;
    albumart_load_result_t loaded = albumart_load_file_ex(found, &data, &size, THUMBNAIL_SIDECAR_MAX_BYTES, load->prio);
    if (loaded == ALBUMART_LOAD_TEMPORARY) return load->have_thumbnail ? ART_FOUND : ART_TEMPORARY;
    return loaded == ALBUMART_LOAD_OK ? art_from_source(load, info, data, size) : ART_NOT_FOUND;
}

/* The song asked for may be an intro without a picture while others in its
 * album have one: tries a few of them. */
static art_result_t art_from_siblings(art_load_t * load, albumart_info_t * info, int64_t song_id) {
    if (!info->album[0] || !info->albumartist[0]) return ART_NOT_FOUND;
    song_row_t siblings[ALBUM_ART_SIBLING_FALLBACK_MAX];
    int count = metadata_db_get_album_songs(info->album, info->albumartist, 0,
                                            siblings, ALBUM_ART_SIBLING_FALLBACK_MAX);
    for (int i = 0; i < count; i++) {
        if (siblings[i].id == song_id || !siblings[i].path[0]) continue;
        if (load->cancel_cb && load->cancel_cb(load->user_data)) return ART_CANCELLED;
        art_result_t result = art_from_embedded(load, info, false, siblings[i].path);
        if (result != ART_NOT_FOUND) return result;
    }
    return ART_NOT_FOUND;
}

/* Sized thumbnail, then cover file, then embedded picture, then the album's
 * other songs. What is decoded is stored as
 * MUSIC_ROOT_DIR/.compas/albumart/<artist>-<album>.<N>x<N>.bmp, a small BMP for
 * next time; an album without those tags cannot be stored. Failures are
 * remembered, so they are not tried again on every pass. */
bool album_thumbnail_load_or_decode_with_mtime(const song_row_t * song, artwork_priority_t prio,
                                                       artwork_cancel_fn cancel_cb, void * user_data,
                                                       time_t source_mtime, bool sized_cache_checked,
                                                       const char * sidecar_path, bool sidecar_checked,
                                                       uint16_t ** out_pixels) {
    *out_pixels = NULL;
    if (!song || !song->path[0]) return false;
    albumart_info_t info;
    albumart_info_from_song_row(song, &info);
    artwork_fail_reason_t fail_reason = ARTWORK_FAIL_NONE;
    if (artwork_failure_cache_is_blocked(song->id, source_mtime, &fail_reason)) return false;

    art_load_t load = { prio, cancel_cb, user_data, false, out_pixels };
    album_art_thumb_from_user_file = false;
    char thumbnail[PATH_MAX];
    bool cached = !sized_cache_checked && album_thumbnail_sized_cache_hit(&info, thumbnail, sizeof(thumbnail));
    DB_LOG("ART_LAZY", "song=%lld artist=%s albumartist=%s album=%s key=%016llx cached=%s",
           (long long) song->id, info.artist, info.albumartist, info.album,
           (unsigned long long) albumart_debug_thumbnail_key(&info), cached ? thumbnail : "");

    art_result_t result = cached ? art_from_sized_cache(&load, &info, thumbnail) : ART_NOT_FOUND;
    if (result == ART_NOT_FOUND || load.have_thumbnail) {
        result = art_from_sidecar(&load, &info, sidecar_path, sidecar_checked);
        if (result == ART_NOT_FOUND) result = art_from_embedded(&load, &info, true, song->path);
        if (result == ART_NOT_FOUND) result = load.have_thumbnail ? ART_FOUND : art_from_siblings(&load, &info, song->id);
    }
    if (result == ART_TEMPORARY) artwork_failure_cache_record(song->id, source_mtime, ARTWORK_FAIL_TEMPORARY);
    if (result == ART_NOT_FOUND) artwork_failure_cache_record(song->id, source_mtime, ARTWORK_FAIL_PERMANENT);
    return result == ART_FOUND;
}

bool album_thumbnail_load_or_decode_ex(const song_row_t * song, artwork_priority_t prio,
                                              artwork_cancel_fn cancel_cb, void * user_data,
                                              uint16_t ** out_pixels) {
    if (!song || !song->path[0]) {
        *out_pixels = NULL;
        return false;
    }
    albumart_info_t info;
    albumart_info_from_song_row(song, &info);
    time_t source_mtime = album_source_mtime(song, &info);
    return album_thumbnail_load_or_decode_with_mtime(song, prio, cancel_cb, user_data,
                                                      source_mtime, false, NULL, false, out_pixels);
}

bool album_thumbnail_reload_persisted(const song_row_t * song) {
    albumart_info_t info;
    albumart_info_from_song_row(song, &info);
    if (!info.album[0] || !(info.albumartist[0] || info.artist[0])) return true;
    /* Generated files, or a user's cover.<N>x<N> that this decode actually
     * read successfully; a user file's mere presence proves nothing. */
    char found[PATH_MAX];
    return (album_art_thumb_from_user_file ||
            albumart_generated_cache_fresh(&info, ALBUM_THUMBNAIL_PX, ALBUM_THUMBNAIL_PX,
                                           found, sizeof(found))) &&
           albumart_generated_cache_fresh(&info, ALBUM_PLAYER_CACHE_PX, ALBUM_PLAYER_CACHE_PX,
                                          found, sizeof(found));
}
void album_art_enable_player_cache_materialization(void) {
    album_art_materialize_player = true;
}

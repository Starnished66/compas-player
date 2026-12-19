#ifndef REMOTE_CONTROL_H
#define REMOTE_CONTROL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../../library/remote/remote_collection.h"

/* Phone remote-control server: serves a static Now Playing web page and a JSON
 * API (status polling, playback control, library browsing, playlist creation/addition).
 * Existing API routes are also available under the /api/v1/ prefix; GET
 * /api/v1/capabilities describes the API version and currently available
 * features and supported transports (Wi-Fi HTTP and Bluetooth Classic RFCOMM).
 * Transport support is advertised independently of whether its radio is
 * currently enabled. Playback remains local to the player. Playback and
 * screenshot requests set flags consumed by update_timer_cb. */

/* Starts the HTTP listener thread on REMOTE_CONTROL_PORT. Idempotent. */
void remote_control_start(void);
bool remote_control_is_running(void);
/* True when the server also answers on port 80, so URLs can omit ":8899". */
bool remote_control_serves_default_port(void);

/* Stops the listener thread and its socket. Idempotent. */
void remote_control_stop(void);

/* Replace the shared Wi-Fi/Bluetooth Remote Control PIN with a new random
 * 6-digit PIN, persist it, and clear any PIN lockout. Paired apps must be
 * given the new PIN. Returns false if the system random source is
 * unavailable, leaving the current PIN unchanged. */
bool remote_control_generate_new_pin(void);
/* Copy the current PIN, generating the random 6-digit PIN first if none has
 * been created yet. out_pin is empty only if that generation failed. */
void remote_control_get_pin(char * out_pin, size_t out_pin_size);

/* Stack size for every thread that runs remote_control_handle_stream(). */
#define REMOTE_CONTROL_CLIENT_STACK_SIZE (256u * 1024u)

/* Handles one HTTP request on a connected byte-stream socket (for example an
 * RFCOMM connection). bt_mac is the peer's "AA:BB:CC:DD:EE:FF" on Bluetooth,
 * NULL otherwise. A peer on the trusted list (bt_rc_trust.h) skips the PIN;
 * any other peer needs it exactly like Wi-Fi, and a valid PIN trusts it. The
 * caller retains ownership of fd and must close it. */
void remote_control_handle_stream(int fd, const char * bt_mac);

/* Longest file path the remote folder and favorite requests hand to the UI. */
#define REMOTE_CONTROL_PATH_MAX 1024

typedef enum {
    REMOTE_IMPORT_STOPPED = 0,
    REMOTE_IMPORT_STARTING,
    REMOTE_IMPORT_READY,
    REMOTE_IMPORT_STOPPING,
    REMOTE_IMPORT_ERROR,
} remote_import_state_t;

/* Import-server lifecycle requests are consumed on the UI thread. The
 * network thread only publishes the request and reads/writes its snapshot. */
bool remote_control_consume_import_request(bool *out_start);
void remote_control_set_import_state(remote_import_state_t state, const char *error);
/* UI thread publishes the battery here; the HTTP thread only reads the snapshot.
 * level < 0 means unknown (also the state before the first sample). */
void remote_control_set_battery(int level, bool charging);
void remote_control_get_import_state(remote_import_state_t *state, char *error, size_t error_size);

typedef enum {
    REMOTE_DAC_NONE = 0,
    REMOTE_DAC_BLUETOOTH = 1,
    REMOTE_DAC_USB = 2,
} remote_dac_mode_t;

/* Push a fresh now-playing snapshot for /api/status. Thread-safe snapshot copy.
 * path is the currently-playing file on disk. play_mode is gui.c's play_mode_t
 * cast to int (0=Sequential, 1=Repeat All, 2=Repeat One,
 * 3=Shuffle with repeat, 4=Shuffle once).
 * stars is the player's cached rating for that track. accent_rgb is
 * the effective UI accent copied by the UI-thread caller; the network thread
 * only reads its published snapshot. dac_mode identifies the receiver that
 * owns playback; its cached stream replaces local track state. */
void remote_control_notify_status(bool playing, bool paused, const char * title, const char * artist,
                                   const char * album, const char * path, int position_seconds,
                                   int duration_seconds, float volume, int play_mode, int stars,
                                   uint32_t accent_rgb, remote_dac_mode_t dac_mode);
void remote_control_notify_library_sorting(int albums, int artists, int album_artists);
bool remote_control_consume_library_sorting(int *scope, int *mode);
bool remote_control_consume_collection(remote_collection_play_request_t *request);
void remote_control_finish_collection(bool success, const char *error);

/* Poll from update_timer_cb only. Edge-triggered (cleared once consumed). */
bool remote_control_consume_play_pause(void);
/* POST /api/screenshot; returns once when the UI thread should start capture. */
bool remote_control_consume_screenshot(void);
bool remote_control_consume_next(void);
bool remote_control_consume_prev(void);

/* POST /api/playback/mode without a parameter cycles play mode. With
 * ?mode=N, selects N directly (0=Sequential, 1=Repeat All, 2=Repeat One,
 * 3=Shuffle with repeat, 4=Shuffle once). Both requests are consumed on the UI thread. */
bool remote_control_consume_mode_cycle(void);
bool remote_control_consume_play_mode(int * out_mode);

/* Edge-triggered seek and volume control consumption. out_seconds/out_percent
 * are only written when returning true. percent is 0-100. */
bool remote_control_consume_seek(int * out_seconds);
bool remote_control_consume_volume(int * out_percent);

/* POST /api/playback/queue?index=N -- enqueue one library song by metadata_db id. */
bool remote_control_consume_queue_index(int64_t * out_index, char * out_catalog_revision,
                                         size_t revision_size);
bool remote_control_consume_queue_remove(int * out_offset, uint64_t * out_revision);
bool remote_control_consume_queue_clear(uint64_t * out_revision);
/* Queue requests use displayed indices after HTTP offset normalization.
 * The UI rechecks the published revision before applying. */
bool remote_control_consume_queue_move(int * out_from, int * out_to, uint64_t * out_revision);
bool remote_control_consume_queue_play(int * out_offset, uint64_t * out_revision);
/* POST /api/folders/play: absolute path of a playable file to play with its
 * folder as the queue. */
bool remote_control_consume_folder_play(char * out_path, size_t path_size);
/* A rating or favorites request changed a song; reload its now-playing rating. */
bool remote_control_consume_favorite_changed(void);

/* Snapshot the live playback queue for GET /api/queue. */
bool remote_control_sync_queue(const char * const * paths, int count, int current, int pending, uint64_t revision);

/* Consume requested song id to play. Scope strings (playlist, artist,
 * album_artist, album) narrow the context for building the playback queue. */
bool remote_control_consume_play_index(int64_t * out_index, char * out_playlist, size_t playlist_size,
                                         char * out_artist, size_t artist_size, char * out_album_artist,
                                         size_t album_artist_size, char * out_album, size_t album_size,
                                         char * out_catalog_revision, size_t revision_size);

/* Playlist, favorite, and folder reads and mutations run synchronously on
 * the HTTP thread; queue and playback changes are consumed by the UI thread.
 * docs/REMOTE_CONTROL_API.md is the endpoint reference.
 *
 * Additional endpoints:
 * - GET /api/library/artists and /api/library/album_artists
 * - GET /api/library/genres
 * - GET /api/library/albums?artist=NAME or ?album_artist=NAME
 * - GET /api/library/top_rated_albums (albums rated 3+ stars, with "stars")
 * - GET /api/library (with offset/limit/q and artist/album_artist/album/genre filters)
 * - GET /api/playlists/songs?name=NAME
 * - GET /api/art (optional ?index=N) */

#endif /* REMOTE_CONTROL_H */

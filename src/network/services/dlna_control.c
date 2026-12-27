#include "dlna_control.h"
#include "../../core/process/subprocess.h"
#include "../http/client/http_client.h"
#include "../download/download.h"
#include "../../core/files/file_integrity.h"
#include "../../core/system/logging/debug_log.h"

#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <time.h>

/* Unix domain socket where dmrd expects its playback companion to listen. */
#define DMR_STREAMER_SOCKET_PATH "/data/dmr_streamer"
/* The other direction: dmrd listens here and the companion reports transport
 * state and position on it. */
#define DMR_CONTROL_SOCKET_PATH "/data/dmr_control"
#define CONTROL_OUTBOX 8
#define HEARTBEAT_TICK_MS 100
#define POSITION_EVERY_MS 1000
/* Temporary download directory and file path on the SD card. Uses a dot-prefixed
 * directory so recursive library scans ignore it. */
#ifdef HOST_BUILD
#define DLNA_TEMP_DOWNLOAD_DIR "./music/.dlna_cast"
#else
#define DLNA_TEMP_DOWNLOAD_DIR "/data/mnt/sd_0/.dlna_cast"
#endif
#define DLNA_TEMP_DOWNLOAD_PATH DLNA_TEMP_DOWNLOAD_DIR "/dlna_track.download"

static pthread_mutex_t dlna_mutex = PTHREAD_MUTEX_INITIALIZER;

static atomic_bool running = false;
static int listen_fd = -1;
static pthread_t listener_thread;
static pthread_mutex_t listener_mutex = PTHREAD_MUTEX_INITIALIZER;
static int active_client_fd = -1;

/* Accumulated from set_uri: and set_meta: commands before play@ triggers
 * download. Guarded by dlna_mutex. */
static char pending_uri[2048] = {0};
static char pending_title[256] = {0};
static char pending_artist[256] = {0};
static char pending_album[256] = {0};
static char pending_art[1024] = {0};

static atomic_bool stop_requested = false;

static uint64_t dlna_download_generation = 0;
static bool track_ready = false;
static char ready_path[512] = {0};
static char ready_title[256] = {0};
static char ready_artist[256] = {0};
static char ready_album[256] = {0};
static char ready_art[1024] = {0};
static char current_path[512] = {0};
static char current_title[256] = {0};
static char current_artist[256] = {0};
static char current_album[256] = {0};
static char current_art[1024] = {0};
static char last_produced_path[512] = {0}; /* Superseded on the next successful download, then removed */

/* Guarded by dlna_mutex. Updated via dlna_control_notify_status(). */
static bool status_playing = false;
static bool status_paused = false;
static double progress_position = 0.0;
static double progress_duration = 0.0;
static bool cast_session_active = false;
static bool cast_play_posted = false;
static bool suppress_finish = false;

/* Set when play@ starts a download; cleared once real playback starts or stop is
 * requested. Kept for diagnostics only -- dmrd owns its transport state and is
 * driven by /data/dmr_control messages, not by state@ replies. */
static bool cast_intent_playing = false;

static atomic_bool pause_requested = false;
static atomic_bool resume_requested = false;
static atomic_bool reset_requested = false;

/* Worker that drains the dmrd control outbox and sends the once-a-second
 * set_position@<pos>@<dur> heartbeat. dmrd does not accept these from the UI
 * thread without risking a blocked connect(), so they go through a worker. */
static pthread_t control_thread;
static bool control_thread_started = false;
static atomic_bool control_running = false;
static pthread_mutex_t control_mutex = PTHREAD_MUTEX_INITIALIZER;
static char control_outbox[CONTROL_OUTBOX][64];
static int control_outbox_head = 0;
static int control_outbox_count = 0;

/* dmrd supervisor: it must not start before wlan0 has an IPv4 address, and a
 * failed UpnpInit (e.g. toggled DLNA on while Wi-Fi was still joining) must not
 * leave the renderer permanently absent. All of this runs on its own worker:
 * calling getifaddrs()/subprocess_run() from the LVGL thread crashed the UI. */
static bool dmrd_spawned = false;
static bool dmrd_ready = false;
static uint64_t dmrd_last_spawn_ms = 0;
static pthread_t dmrd_thread;
static bool dmrd_thread_started = false;
static atomic_bool dmrd_thread_running = false;

static uint64_t dlna_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000ULL + (uint64_t) ts.tv_nsec / 1000000ULL;
}

static bool dlna_has_ipv4(void) {
    struct ifaddrs * ifas = NULL;
    if (getifaddrs(&ifas) != 0) return true;
    bool found = false;
    for (struct ifaddrs * it = ifas; it; it = it->ifa_next) {
        if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) continue;
        if (strcmp(it->ifa_name, "lo") == 0) continue;
        if (!(it->ifa_flags & IFF_UP)) continue;
        found = true;
        break;
    }
    freeifaddrs(ifas);
    return found;
}

static void dlna_kill_dmrd(void) {
    dmrd_spawned = false;
    dmrd_ready = false;
    dmrd_last_spawn_ms = dlna_now_ms();
    dlna_kill_dmrd();
    unlink("/data/dmr_control");
}

static void dlna_spawn_dmrd(void) {
    unlink("/data/dlna_result.txt");
    /* A stale socket file from the previous boot/run prevents the fresh dmrd
     * from owning /data/dmr_control; dmrd reports init success but play/pause
     * notifications vanish into the dead socket. */
    unlink("/data/dmr_control");
    char * dmrd_argv[] = { (char *) "/usr/bin/dmrd", (char *) "-f", (char *) "HiBy R1", NULL };
    subprocess_spawn_daemon(dmrd_argv);
    dmrd_spawned = true;
    dmrd_ready = false;
    dmrd_last_spawn_ms = dlna_now_ms();
}

static void * dmrd_supervisor_thread_func(void * arg) {
    (void) arg;
    (void) prctl(PR_SET_NAME, "dlna-dmrd");
    while (atomic_load_explicit(&dmrd_thread_running, memory_order_acquire)) {
        if (dmrd_ready) break;
        if (!dmrd_spawned) {
            if (!dlna_has_ipv4()) {
                usleep(500 * 1000);
                continue;
            }
            dlna_spawn_dmrd();
        }
        usleep(300 * 1000);
        if (!atomic_load_explicit(&dmrd_thread_running, memory_order_acquire)) break;

        char result[64] = {0};
        FILE * f = fopen("/data/dlna_result.txt", "r");
        if (f) {
            if (fgets(result, sizeof(result), f)) { /* read one line */ }
            fclose(f);
        }
        if (strstr(result, "dlna_success_init")) {
            dmrd_ready = true;
            break;
        }
        bool failed = strstr(result, "dlna_fail_init") != NULL;
        uint64_t now = dlna_now_ms();
        if (failed || now - dmrd_last_spawn_ms > 4000) {
            /* The failed dmrd has exited (dlna_fail_init); do not run a
             * blocking subprocess killall here -- it can stall the worker and
             * prevent the retry. */
            unlink("/data/dmr_control");
            dmrd_spawned = false;
            dmrd_last_spawn_ms = now;
            usleep(1500 * 1000);
        }
    }
    return NULL;
}

static int connect_with_timeout(int fd, const struct sockaddr * addr, socklen_t len, int timeout_ms) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
        return connect(fd, addr, len);

    int rc = connect(fd, addr, len);
    if (rc < 0 && errno == EINPROGRESS) {
        struct pollfd p = { .fd = fd, .events = POLLOUT };
        rc = poll(&p, 1, timeout_ms);
        if (rc <= 0) {
            fcntl(fd, F_SETFL, flags);
            return -1;
        }
        int err = 0;
        socklen_t errlen = sizeof(err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &errlen) < 0 || err != 0) {
            fcntl(fd, F_SETFL, flags);
            return -1;
        }
        rc = 0;
    }
    fcntl(fd, F_SETFL, flags);
    return rc;
}

/* Connect, send one NUL-terminated message, close. dmrd parses C strings and
 * speaks one message per connection, like the stock firmware. */
static void control_send(const char * message) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", DMR_CONTROL_SOCKET_PATH);

    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    if (connect_with_timeout(fd, (struct sockaddr *) &addr, sizeof(addr), 1000) == 0) {
        ssize_t ignored = send(fd, message, strlen(message) + 1, MSG_NOSIGNAL);
        (void) ignored;
    }
    close(fd);
}

static void control_post(const char * message) {
    pthread_mutex_lock(&control_mutex);
    if (control_outbox_count == CONTROL_OUTBOX) {
        control_outbox_head = (control_outbox_head + 1) % CONTROL_OUTBOX;
        control_outbox_count--;
    }
    snprintf(control_outbox[(control_outbox_head + control_outbox_count) % CONTROL_OUTBOX],
             sizeof(control_outbox[0]), "%s", message);
    control_outbox_count++;
    pthread_mutex_unlock(&control_mutex);
}

static void control_flush(void) {
    for (;;) {
        char message[64];
        pthread_mutex_lock(&control_mutex);
        bool have = control_outbox_count > 0;
        if (have) {
            snprintf(message, sizeof(message), "%s", control_outbox[control_outbox_head]);
            control_outbox_head = (control_outbox_head + 1) % CONTROL_OUTBOX;
            control_outbox_count--;
        }
        pthread_mutex_unlock(&control_mutex);
        if (!have) return;
        control_send(message);
    }
}

static void * control_thread_func(void * arg) {
    (void) arg;
    (void) prctl(PR_SET_NAME, "dlna-ctl");
    int last_pos = -1;
    int ticks = 0;
    while (atomic_load_explicit(&control_running, memory_order_acquire)) {
        usleep(HEARTBEAT_TICK_MS * 1000);
        if (!atomic_load_explicit(&control_running, memory_order_acquire)) break;
        control_flush();
        if (++ticks < POSITION_EVERY_MS / HEARTBEAT_TICK_MS) continue;
        ticks = 0;

        bool active, playing;
        int pos, dur;
        pthread_mutex_lock(&dlna_mutex);
        active = cast_session_active;
        playing = status_playing || status_paused;
        pos = (int) (progress_position + 0.5);
        dur = (int) (progress_duration + 0.5);
        pthread_mutex_unlock(&dlna_mutex);

        if (!active || !playing) {
            last_pos = -1;
            continue;
        }
        if (pos == last_pos) continue;
        last_pos = pos;
        char message[64];
        snprintf(message, sizeof(message), "set_position@%d@%d", pos, dur);
        control_send(message);
    }
    return NULL;
}

/* dmrd reads replies as C strings, so include the terminating NUL. */
static void reply_text(int cfd, const char * text) {
    ssize_t ignored = send(cfd, text, strlen(text) + 1, MSG_NOSIGNAL);
    (void) ignored;
}

/* Metadata is display-only: keep a terminated prefix when the controller
 * sends more than the field holds. A URI is fetched, so an overflowing one
 * is rejected instead of downloaded as a different resource. */
static void copy_display_text(char * out, size_t out_size, const char * src) {
    if (!out || out_size == 0) return;
    size_t len = src ? strlen(src) : 0;
    if (len >= out_size) len = out_size - 1;
    if (len) memcpy(out, src, len);
    out[len] = '\0';
}

static bool copy_exact_text(char * out, size_t out_size, const char * src) {
    if (!out || out_size == 0 || !src) return false;
    size_t len = strlen(src);
    if (len >= out_size) return false;
    memcpy(out, src, len + 1);
    return true;
}

typedef struct {
    uint64_t generation;
    char uri[2048];
    char title[256];
    char artist[256];
    char album[256];
    char art[1024];
} dlna_download_request_t;

/* Maps supported audio Content-Type MIME strings to file extensions recognized
 * by decoder_open(). Returns NULL for unrecognized types. */
static const char * extension_for_content_type(const char * content_type) {
    if (strcasecmp(content_type, "audio/flac") == 0 || strcasecmp(content_type, "audio/x-flac") == 0) return ".flac";
    if (strcasecmp(content_type, "audio/mpeg") == 0 || strcasecmp(content_type, "audio/mp3") == 0) return ".mp3";
    if (strcasecmp(content_type, "audio/wav") == 0 || strcasecmp(content_type, "audio/x-wav") == 0 ||
        strcasecmp(content_type, "audio/wave") == 0 || strcasecmp(content_type, "audio/vnd.wave") == 0) return ".wav";
    if (strcasecmp(content_type, "audio/aiff") == 0 || strcasecmp(content_type, "audio/x-aiff") == 0) return ".aiff";
    if (strcasecmp(content_type, "audio/aac") == 0 || strcasecmp(content_type, "audio/aacp") == 0) return ".aac";
    if (strcasecmp(content_type, "audio/mp4") == 0 || strcasecmp(content_type, "audio/x-m4a") == 0 ||
        strcasecmp(content_type, "audio/m4a") == 0) return ".m4a";
    /* Bilibili's DLNA renderer sends audio-only DASH tracks as an MP4 with
     * Content-Type video/mp4. decoder_open() handles .mp4 audio containers. */
    if (strcasecmp(content_type, "video/mp4") == 0 || strcasecmp(content_type, "application/mp4") == 0)
        return ".mp4";
    if (strcasecmp(content_type, "audio/x-ape") == 0 || strcasecmp(content_type, "audio/ape") == 0) return ".ape";
    if (strcasecmp(content_type, "audio/x-ms-wma") == 0) return ".wma";
    if (strcasecmp(content_type, "audio/opus") == 0) return ".opus";
    /* Generic Ogg-container MIME types map to .ogg for Vorbis decoding. */
    if (strcasecmp(content_type, "audio/ogg") == 0 || strcasecmp(content_type, "application/ogg") == 0) return ".ogg";
    return NULL;
}

/* Pick the decoder extension from the bytes first, then Content-Type. NetEase
 * serves FLAC through a URL that ends in "/mp3?...flac" with Content-Type
 * audio/mpeg; trusting either alone makes the player open FLAC as MP3. */
static const char * extension_for_download(const char * path, const char * content_type, const char * uri) {
    unsigned char h[16] = {0};
    FILE * f = fopen(path, "rb");
    size_t n = f ? fread(h, 1, sizeof(h), f) : 0;
    if (f) fclose(f);
    if (n >= 4) {
        if (memcmp(h, "fLaC", 4) == 0) return ".flac";
        if (n >= 8 && memcmp(h + 4, "ftyp", 4) == 0) return ".mp4";
        if (memcmp(h, "ID3", 3) == 0 || (h[0] == 0xFF && (h[1] & 0xE0) == 0xE0)) return ".mp3";
        if (memcmp(h, "RIFF", 4) == 0) return ".wav";
        if (memcmp(h, "OggS", 4) == 0) return ".ogg";
        if (memcmp(h, "FORM", 4) == 0) return ".aiff";
        if (memcmp(h, "MAC ", 4) == 0) return ".ape";
    }
    if (uri && (strcasestr(uri, ".flac") != NULL || strcasestr(uri, "flac") != NULL)) return ".flac";
    return extension_for_content_type(content_type);
}

static bool dlna_download_progress(uint64_t received, uint64_t total, void *user);

static bool dlna_download_audio(const dlna_download_request_t *req, char final_path[512]) {
    char temp_path[600];
    snprintf(temp_path, sizeof(temp_path), DLNA_TEMP_DOWNLOAD_DIR "/dlna_track.%llu.download",
             (unsigned long long) req->generation);
    download_request_t request = {.url = req->uri, .dest_path = temp_path,
        .max_bytes = UINT64_C(2) << 30, .verify_tls = true,
        .connect_timeout_ms = 10000U, .read_timeout_ms = 30000U};
    download_result_t result;
    memset(&result, 0, sizeof(result));
    download_error_t error = download_to_file(&request, NULL, dlna_download_progress, NULL, &result);
    if (error != DOWNLOAD_OK && !(error == DOWNLOAD_ERR_DIR_SYNC && result.committed)) {
        DBG_LOG("dlna_control: download failed for '%s'\n", req->uri);
        remove(temp_path);
        return false;
    }
    if (error == DOWNLOAD_ERR_DIR_SYNC)
        DBG_LOG("dlna_control: download committed but directory sync failed\n");
    const char *ext = extension_for_download(temp_path, result.content_type, req->uri);
    if (!ext) {
        remove(temp_path);
        return false;
    }
    snprintf(final_path, 512, DLNA_TEMP_DOWNLOAD_DIR "/dlna_track.%llu%s",
             (unsigned long long) req->generation, ext);
    if (rename(temp_path, final_path) != 0) {
        DBG_LOG("dlna_control: rename to '%s' failed\n", final_path);
        remove(temp_path);
        return false;
    }
    if (!filesystem_sync_parent(final_path)) {
        DBG_LOG("dlna_control: committed '%s' but directory sync failed\n", final_path);
    }
    return true;
}

static void dlna_publish_download(const dlna_download_request_t *req, const char *final_path) {
    pthread_mutex_lock(&dlna_mutex);
    if (req->generation != dlna_download_generation) {
        /* A newer play request or stop invalidates this completion. */
        pthread_mutex_unlock(&dlna_mutex);
        remove(final_path);
        return;
    }
    if (last_produced_path[0] != '\0' && strcmp(last_produced_path, final_path) != 0)
        remove(last_produced_path);
    snprintf(last_produced_path, sizeof(last_produced_path), "%s", final_path);
    snprintf(ready_path, sizeof(ready_path), "%s", final_path);
    snprintf(ready_title, sizeof(ready_title), "%s", req->title);
    snprintf(ready_artist, sizeof(ready_artist), "%s", req->artist);
    snprintf(ready_album, sizeof(ready_album), "%s", req->album);
    snprintf(ready_art, sizeof(ready_art), "%s", req->art);
    track_ready = true;
    pthread_mutex_unlock(&dlna_mutex);
}

static bool dlna_download_progress(uint64_t received, uint64_t total, void *user) {
    (void) total;
    (void) user;
    /* Yield the single core to the UI every 128 KiB; the download thread also
     * runs at reduced priority (see below). */
    if ((received & 0x1FFFFu) < 0x2000u) usleep(1000);
    return true;
}

static void * dlna_download_thread_func(void *arg) {
    dlna_download_request_t *req = arg;
    /* Keep the LVGL UI responsive while a large (NetEase FLAC ~42 MB) track
     * downloads over Wi-Fi and is written to the card. */
    setpriority(PRIO_PROCESS, 0, 10);
    mkdir(DLNA_TEMP_DOWNLOAD_DIR, 0755);
    char final_path[512];
    if (dlna_download_audio(req, final_path)) dlna_publish_download(req, final_path);
    free(req);
    return NULL;
}

static void handle_play(void) {
    dlna_download_request_t * req = malloc(sizeof(*req));
    if (!req) return;
    pthread_mutex_lock(&dlna_mutex);
    snprintf(req->uri, sizeof(req->uri), "%s", pending_uri);
    snprintf(req->title, sizeof(req->title), "%s", pending_title);
    snprintf(req->artist, sizeof(req->artist), "%s", pending_artist);
    snprintf(req->album, sizeof(req->album), "%s", pending_album);
    snprintf(req->art, sizeof(req->art), "%s", pending_art);
    pending_art[0] = '\0';
    bool have_uri = req->uri[0] != '\0';
    if (have_uri) {
        /* Consume the URL: a later play without a new set_uri is a resume,
         * not a second download. */
        pending_uri[0] = '\0';
    }
    if (!have_uri) {
        pthread_mutex_unlock(&dlna_mutex);
        free(req);
        atomic_store_explicit(&resume_requested, true, memory_order_release);
        return;
    }
    cast_session_active = true;
    cast_intent_playing = true;
    cast_play_posted = true;
    req->generation = ++dlna_download_generation;
    pthread_mutex_unlock(&dlna_mutex);
    /* Enter PLAYING immediately so the controller does not give up while the
     * (sometimes slow) media URL downloads; audio position follows once the
     * first frames are decoded. */
    control_post("play");

    /* Run download in a detached thread to prevent blocking socket polling. */
    pthread_t t;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &attr, dlna_download_thread_func, req) != 0) {
        free(req);
    }
    pthread_attr_destroy(&attr);
}

static void handle_connection(int cfd) {
    unsigned char buf[4096];
    ssize_t n = read(cfd, buf, sizeof(buf) - 1);
    if (n <= 0) return; /* listener owns close/active-client cleanup */
    buf[n] = '\0';
    DBG_LOG("dlna_control: recv '%.100s'\n", (const char *) buf);

    if ((size_t) n >= 10 && memcmp(buf, "get_volume", 10) == 0) {
        reply_text(cfd, "100");
    } else if ((size_t) n >= 8 && memcmp(buf, "get_mute", 8) == 0) {
        reply_text(cfd, "0");
    } else if ((size_t) n >= 15 && memcmp(buf, "get_position_info", 15) == 0) {
        int pos, dur;
        pthread_mutex_lock(&dlna_mutex);
        pos = (int) (progress_position + 0.5);
        dur = (int) (progress_duration + 0.5);
        pthread_mutex_unlock(&dlna_mutex);
        char answer[32];
        snprintf(answer, sizeof(answer), "%d@%d", pos, dur);
        reply_text(cfd, answer);
    } else if ((size_t) n >= 6 && memcmp(buf, "state@", 6) == 0) {
        /* dmrd keeps its own transport state; the stock companion does not
         * answer state@. Replying here desynchronises dmrd's command socket. */
    } else if ((size_t) n > 8 && memcmp(buf, "set_uri:", 8) == 0) {
        /* A new cast replaces whatever was playing. Reset the transport first:
         * otherwise dmrd stays in PLAYING/PAUSED and rejects the controller's
         * Play with "Transition not allowed", which Bilibili shows as retry. */
        pthread_mutex_lock(&dlna_mutex);
        cast_session_active = false;
        cast_play_posted = false;
        suppress_finish = true;
        ++dlna_download_generation;
        track_ready = false;
        current_path[0] = '\0';
        if (!copy_exact_text(pending_uri, sizeof(pending_uri), (const char *) buf + 8))
            pending_uri[0] = '\0';
        pthread_mutex_unlock(&dlna_mutex);
        /* Synchronous: dmrd must be back in STOPPED before the controller's
         * Play arrives, otherwise it answers "Transition not allowed" and the
         * app (Bilibili) shows retry. This runs on the listener thread. */
        control_send("stop");
        atomic_store_explicit(&reset_requested, true, memory_order_release);
    } else if ((size_t) n > 16 && memcmp(buf, "set_meta:title:", 15) == 0) {
        pthread_mutex_lock(&dlna_mutex);
        copy_display_text(pending_title, sizeof(pending_title), (const char *) buf + 15);
        pthread_mutex_unlock(&dlna_mutex);
    } else if ((size_t) n > 17 && memcmp(buf, "set_meta:artist:", 16) == 0) {
        pthread_mutex_lock(&dlna_mutex);
        copy_display_text(pending_artist, sizeof(pending_artist), (const char *) buf + 16);
        pthread_mutex_unlock(&dlna_mutex);
    } else if ((size_t) n > 18 && memcmp(buf, "set_meta:creator:", 17) == 0) {
        pthread_mutex_lock(&dlna_mutex);
        copy_display_text(pending_artist, sizeof(pending_artist), (const char *) buf + 17);
        pthread_mutex_unlock(&dlna_mutex);
    } else if ((size_t) n > 16 && memcmp(buf, "set_meta:album:", 15) == 0) {
        pthread_mutex_lock(&dlna_mutex);
        copy_display_text(pending_album, sizeof(pending_album), (const char *) buf + 15);
        pthread_mutex_unlock(&dlna_mutex);
    } else if ((size_t) n > 21 && memcmp(buf, "set_meta:albumarturi:", 21) == 0) {
        pthread_mutex_lock(&dlna_mutex);
        copy_display_text(pending_art, sizeof(pending_art), (const char *) buf + 21);
        pthread_mutex_unlock(&dlna_mutex);
    } else if ((size_t) n >= 5 && memcmp(buf, "play@", 5) == 0) {
        handle_play();
    } else if ((size_t) n >= 5 && memcmp(buf, "pause", 5) == 0) {
        atomic_store_explicit(&pause_requested, true, memory_order_release);
    } else if ((size_t) n >= 4 && memcmp(buf, "stop", 4) == 0) {
        pthread_mutex_lock(&dlna_mutex);
        cast_intent_playing = false;
        cast_session_active = false;
        cast_play_posted = false;
        suppress_finish = false;
        ++dlna_download_generation;
        current_path[0] = '\0';
        track_ready = false;
        pthread_mutex_unlock(&dlna_mutex);
        control_post("stop");
        atomic_store_explicit(&stop_requested, true, memory_order_release); /* Consumed by LVGL/main thread */
    }
    /* Other commands are ignored without reply. */

}

/* Timeout for accept polling so listener_thread_func periodically checks the
 * running flag and terminates cleanly on stop. */
#define ACCEPT_POLL_TIMEOUT_MS 200

static void * listener_thread_func(void * arg) {
    (void) prctl(PR_SET_NAME, "dlna");
    (void) arg;
    while (atomic_load_explicit(&running, memory_order_acquire)) {
        pthread_mutex_lock(&listener_mutex);
        int fd = listen_fd;
        pthread_mutex_unlock(&listener_mutex);
        if (fd < 0) break;
        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, ACCEPT_POLL_TIMEOUT_MS);
        if (pr <= 0) continue; /* Timeout or interrupted -- re-check running */
        if (!atomic_load_explicit(&running, memory_order_acquire)) break;

        int cfd = accept(fd, NULL, NULL);
        if (cfd < 0) continue;
        struct timeval timeout = { .tv_sec = 1, .tv_usec = 0 };
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        pthread_mutex_lock(&listener_mutex);
        if (!atomic_load_explicit(&running, memory_order_acquire)) {
            pthread_mutex_unlock(&listener_mutex);
            close(cfd);
            break;
        }
        active_client_fd = cfd;
        pthread_mutex_unlock(&listener_mutex);
        handle_connection(cfd);
        pthread_mutex_lock(&listener_mutex);
        if (active_client_fd == cfd) {
            active_client_fd = -1;
            close(cfd);
        }
        pthread_mutex_unlock(&listener_mutex);
    }
    return NULL;
}

void dlna_control_start(void) {
    pthread_mutex_lock(&listener_mutex);
    if (atomic_load_explicit(&running, memory_order_acquire)) {
        pthread_mutex_unlock(&listener_mutex);
        return;
    }

    /* Listen before dmrd starts: dmrd is the side that connects to
     * /data/dmr_streamer, and a socket that does not exist yet leaves dmrd
     * announcing itself on the network while playing nothing. */
    unlink(DMR_STREAMER_SOCKET_PATH);

    listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        pthread_mutex_unlock(&listener_mutex);
        return;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", DMR_STREAMER_SOCKET_PATH);

    if (bind(listen_fd, (struct sockaddr *) &addr, sizeof(addr)) < 0) {
        close(listen_fd);
        listen_fd = -1;
        pthread_mutex_unlock(&listener_mutex);
        return;
    }
    chmod(DMR_STREAMER_SOCKET_PATH, 0777); /* Allow dmrd process to connect */

    if (listen(listen_fd, 8) < 0) {
        close(listen_fd);
        listen_fd = -1;
        pthread_mutex_unlock(&listener_mutex);
        return;
    }

    atomic_store_explicit(&running, true, memory_order_release);
    atomic_store_explicit(&stop_requested, false, memory_order_release);
    atomic_store_explicit(&pause_requested, false, memory_order_release);
    atomic_store_explicit(&resume_requested, false, memory_order_release);
    atomic_store_explicit(&reset_requested, false, memory_order_release);
    suppress_finish = false;
    if (pthread_create(&listener_thread, NULL, listener_thread_func, NULL) != 0) {
        atomic_store_explicit(&running, false, memory_order_release);
        close(listen_fd);
        listen_fd = -1;
        pthread_mutex_unlock(&listener_mutex);
        return;
    }

    pthread_mutex_lock(&control_mutex);
    control_outbox_head = 0;
    control_outbox_count = 0;
    pthread_mutex_unlock(&control_mutex);
    atomic_store_explicit(&control_running, true, memory_order_release);
    control_thread_started = pthread_create(&control_thread, NULL, control_thread_func, NULL) == 0;
    if (!control_thread_started)
        atomic_store_explicit(&control_running, false, memory_order_release);

    pthread_mutex_unlock(&listener_mutex);

    /* Only now is it safe to start dmrd, with the companion socket serving.
     * The actual spawn waits in dlna_control_poll() until wlan0 has an IPv4
     * address, and is retried if dmrd's UpnpInit fails. */
    dmrd_spawned = false;
    dmrd_ready = false;
    dmrd_last_spawn_ms = 0;
    atomic_store_explicit(&dmrd_thread_running, true, memory_order_release);
    dmrd_thread_started = pthread_create(&dmrd_thread, NULL, dmrd_supervisor_thread_func, NULL) == 0;
    if (!dmrd_thread_started)
        atomic_store_explicit(&dmrd_thread_running, false, memory_order_release);
}

void dlna_control_stop(void) {
    pthread_mutex_lock(&listener_mutex);
    if (!atomic_load_explicit(&running, memory_order_acquire)) {
        pthread_mutex_unlock(&listener_mutex);
        return;
    }

    pthread_mutex_lock(&dlna_mutex);
    ++dlna_download_generation;
    cast_session_active = false;
    pthread_mutex_unlock(&dlna_mutex);

    atomic_store_explicit(&control_running, false, memory_order_release);
    if (control_thread_started) {
        pthread_join(control_thread, NULL);
        control_thread_started = false;
    }

    atomic_store_explicit(&dmrd_thread_running, false, memory_order_release);
    if (dmrd_thread_started) {
        pthread_join(dmrd_thread, NULL);
        dmrd_thread_started = false;
    }

    atomic_store_explicit(&running, false, memory_order_release);
    int stopped_listen_fd = listen_fd;
    if (stopped_listen_fd >= 0) shutdown(stopped_listen_fd, SHUT_RDWR);
    if (active_client_fd >= 0) shutdown(active_client_fd, SHUT_RDWR);
    pthread_mutex_unlock(&listener_mutex);

    pthread_join(listener_thread, NULL);
    pthread_mutex_lock(&listener_mutex);
    if (listen_fd == stopped_listen_fd && listen_fd >= 0) {
        close(listen_fd);
        listen_fd = -1;
    }
    pthread_mutex_unlock(&listener_mutex);
    unlink(DMR_STREAMER_SOCKET_PATH);

    char * argv[] = { (char *) "killall", (char *) "dmrd", NULL };
    subprocess_run(argv, NULL, 0);
}

bool dlna_control_consume_ready_track(char * out_path, size_t path_size,
                                       char * out_title, size_t title_size,
                                       char * out_artist, size_t artist_size,
                                       char * out_album, size_t album_size,
                                       char * out_art, size_t art_size) {
    pthread_mutex_lock(&dlna_mutex);
    bool result = track_ready;
    if (result) {
        track_ready = false;
        snprintf(out_path, path_size, "%s", ready_path);
        snprintf(out_title, title_size, "%s", ready_title);
        snprintf(out_artist, artist_size, "%s", ready_artist);
        snprintf(out_album, album_size, "%s", ready_album);
        if (out_art && art_size) snprintf(out_art, art_size, "%s", ready_art);
        snprintf(current_path, sizeof(current_path), "%s", ready_path);
        snprintf(current_title, sizeof(current_title), "%s", ready_title);
        snprintf(current_artist, sizeof(current_artist), "%s", ready_artist);
        snprintf(current_album, sizeof(current_album), "%s", ready_album);
        snprintf(current_art, sizeof(current_art), "%s", ready_art);
    }
    pthread_mutex_unlock(&dlna_mutex);
    return result;
}

bool dlna_control_current_metadata(const char * path,
                                   char * out_title, size_t title_size,
                                   char * out_artist, size_t artist_size,
                                   char * out_album, size_t album_size,
                                   char * out_art, size_t art_size) {
    pthread_mutex_lock(&dlna_mutex);
    bool match = path && current_path[0] && strcmp(path, current_path) == 0;
    if (match) {
        snprintf(out_title, title_size, "%s", current_title);
        snprintf(out_artist, artist_size, "%s", current_artist);
        snprintf(out_album, album_size, "%s", current_album);
        if (out_art && art_size) snprintf(out_art, art_size, "%s", current_art);
    }
    pthread_mutex_unlock(&dlna_mutex);
    return match;
}

bool dlna_control_consume_stop_requested(void) {
    return atomic_exchange_explicit(&stop_requested, false, memory_order_acq_rel);
}

bool dlna_control_consume_pause_requested(void) {
    return atomic_exchange_explicit(&pause_requested, false, memory_order_acq_rel);
}

bool dlna_control_consume_resume_requested(void) {
    return atomic_exchange_explicit(&resume_requested, false, memory_order_acq_rel);
}

bool dlna_control_consume_reset_requested(void) {
    return atomic_exchange_explicit(&reset_requested, false, memory_order_acq_rel);
}

void dlna_control_notify_status(bool playing, bool paused,
                                double position_seconds, double duration_seconds) {
    static bool dbg_last_playing, dbg_last_paused;
    bool was_playing, was_paused, session;
    pthread_mutex_lock(&dlna_mutex);
    was_playing = status_playing;
    was_paused = status_paused;
    status_playing = playing;
    status_paused = paused;
    if (position_seconds >= 0.0) progress_position = position_seconds;
    if (duration_seconds > 0.0) progress_duration = duration_seconds;
    if (playing) {
        /* Real playback started; clear optimistic intent flag. */
        cast_intent_playing = false;
    }
    session = cast_session_active;
    bool suppress = suppress_finish;
    if (playing) suppress_finish = false;
    pthread_mutex_unlock(&dlna_mutex);
    if (playing != dbg_last_playing || paused != dbg_last_paused) {
        dbg_last_playing = playing;
        dbg_last_paused = paused;
    }
    if (!session) return;

    if (!playing && was_playing) {
        if (suppress) return; /* old audio stopped for a new cast, not a track end */
        /* Near the end, some decoder paths flip the audio to paused rather than
         * playing=0/paused=0. Treat either as the track ending; a pause in the
         * middle must remain a pause. */
        bool at_end = duration_seconds > 0.0 && position_seconds >= duration_seconds - 0.75;
        if (paused && !at_end) {
            cast_play_posted = false;
            control_post("pause");
        } else {
            /* Natural end of the cast track: tell dmrd so it advances the queue,
             * but do not send "stop", which a controller reads as a user stop. */
            control_post("play_finish");
            cast_play_posted = false;
            pthread_mutex_lock(&dlna_mutex);
            cast_session_active = false;
            pthread_mutex_unlock(&dlna_mutex);
        }
    } else if (playing && !was_playing) {
        bool already = cast_play_posted;
        cast_play_posted = true;
        if (!already) control_post("play");
    }
}

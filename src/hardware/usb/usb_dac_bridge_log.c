#include "usb_dac_bridge_log.h"

#include "../../core/system/logging/db_log.h"
#include "../../core/time/monotonic.h"

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>

/* Persistent diagnostic log written to .logs/usb_dac_bridge.log on the SD card
 * and mirrored to stderr, gated by the shared developer options toggle
 * (Settings -> System -> Developer Options -> "Enable database logging").
 * Flushed and fsync()'d after every line -- not just fflush(), which only
 * reaches the kernel page cache -- so evidence actually reaches the SD card
 * before an unrecoverable hang or hard reboot, and rotated to .log.1 past
 * BRIDGE_LOG_MAX_BYTES. */
#ifdef HOST_BUILD
#define BRIDGE_LOG_DIR "./music/.logs"
#else
#define BRIDGE_LOG_DIR "/data/mnt/sd_0/.logs"
#endif
#define BRIDGE_LOG_PATH BRIDGE_LOG_DIR "/usb_dac_bridge.log"
#define BRIDGE_LOG_ROTATED_PATH BRIDGE_LOG_DIR "/usb_dac_bridge.log.1"
#define BRIDGE_LOG_MAX_BYTES (2L * 1024 * 1024)

static pthread_mutex_t bridge_log_mutex = PTHREAD_MUTEX_INITIALIZER;
static FILE * bridge_log_file = NULL;

#ifndef HOST_BUILD
/* Must be called with bridge_log_mutex held and bridge_log_file non-NULL. */
static void bridge_log_rotate_if_needed_locked(void) {
    db_log_rotate_file_if_needed_locked(&bridge_log_file, BRIDGE_LOG_PATH, BRIDGE_LOG_ROTATED_PATH, BRIDGE_LOG_MAX_BYTES);
}
#endif

void usb_dac_bridge_set_debug_log_enabled(bool enabled) {
    if (!enabled) {
        pthread_mutex_lock(&bridge_log_mutex);
        if (bridge_log_file) {
            fflush(bridge_log_file);
            fclose(bridge_log_file);
            bridge_log_file = NULL;
        }
        pthread_mutex_unlock(&bridge_log_mutex);
    }
}

#ifndef HOST_BUILD /* the bridge threads that log are target-only */
/* Lines go through a small queue to a logger thread: the SD writes and the
 * fsync() below can block for hundreds of ms when the card is busy, and the
 * reader and writer threads that log must keep up with the audio (#244:
 * logging from the writer under SD load overflowed the ring). A full queue
 * drops lines and counts them. */
#define BRIDGE_LOG_QUEUE_LINES 32
#define BRIDGE_LOG_LINE_BYTES 256
static pthread_mutex_t bridge_log_queue_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t bridge_log_queue_cond = PTHREAD_COND_INITIALIZER;
static bool bridge_log_thread_started; /* under bridge_log_queue_mutex */
static char bridge_log_queue[BRIDGE_LOG_QUEUE_LINES][BRIDGE_LOG_LINE_BYTES];
static unsigned int bridge_log_queue_head, bridge_log_queue_count, bridge_log_queue_dropped;

/* Appends one line to the log file. Logger thread only. */
static void bridge_log_write(const char * line, unsigned int dropped) {
    pthread_mutex_lock(&bridge_log_mutex);
    if (!db_log_enabled()) {
        if (bridge_log_file) {
            fflush(bridge_log_file);
            fclose(bridge_log_file);
            bridge_log_file = NULL;
        }
        pthread_mutex_unlock(&bridge_log_mutex);
        return;
    }
    if (!bridge_log_file) {
        if (mkdir(BRIDGE_LOG_DIR, 0755) != 0 && errno != EEXIST) {
            pthread_mutex_unlock(&bridge_log_mutex);
            return;
        }
        bridge_log_file = fopen(BRIDGE_LOG_PATH, "a");
        if (!bridge_log_file) {
            pthread_mutex_unlock(&bridge_log_mutex);
            return;
        }
    }
    if (dropped) fprintf(bridge_log_file, "[usb_dac_bridge] %u log lines dropped (queue full)\n", dropped);
    fputs(line, bridge_log_file);
    fflush(bridge_log_file);
    /* fflush() only reaches the page cache. This log exists to survive a hard
     * power-cycle (the only recovery from a stuck USB mode switch with no
     * ADB access), so the latest lines are forced out to the card, at most
     * once a second: up to ~1 s of lines can be lost on a power cut. */
    static uint64_t last_fsync_ms = 0;
    uint64_t now_ms = monotonic_ns() / 1000000ULL;
    if (now_ms - last_fsync_ms >= 1000) {
        fsync(fileno(bridge_log_file));
        last_fsync_ms = now_ms;
    }
    bridge_log_rotate_if_needed_locked();
    pthread_mutex_unlock(&bridge_log_mutex);
}

static void * bridge_log_thread_func(void * arg) {
    (void) arg;
    (void) prctl(PR_SET_NAME, "usb_dac_log");
    char line[BRIDGE_LOG_LINE_BYTES];
    for (;;) {
        pthread_mutex_lock(&bridge_log_queue_mutex);
        while (bridge_log_queue_count == 0) pthread_cond_wait(&bridge_log_queue_cond, &bridge_log_queue_mutex);
        memcpy(line, bridge_log_queue[bridge_log_queue_head], sizeof(line));
        bridge_log_queue_head = (bridge_log_queue_head + 1) % BRIDGE_LOG_QUEUE_LINES;
        bridge_log_queue_count--;
        unsigned int dropped = bridge_log_queue_dropped;
        bridge_log_queue_dropped = 0;
        pthread_mutex_unlock(&bridge_log_queue_mutex);
        bridge_log_write(line, dropped);
    }
    return NULL;
}

/* Called with bridge_log_queue_mutex held; a failed start is retried by the
 * next line. */
static void bridge_log_thread_start_locked(void) {
    pthread_t thread;
    if (bridge_log_thread_started || pthread_create(&thread, NULL, bridge_log_thread_func, NULL) != 0) return;
    pthread_detach(thread);
    bridge_log_thread_started = true;
}

void bridge_log(const char * fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);

    if (!db_log_enabled()) return;

    pthread_mutex_lock(&bridge_log_queue_mutex);
    bridge_log_thread_start_locked();
    if (bridge_log_queue_count == BRIDGE_LOG_QUEUE_LINES) {
        bridge_log_queue_dropped++;
    } else {
        unsigned int slot = (bridge_log_queue_head + bridge_log_queue_count) % BRIDGE_LOG_QUEUE_LINES;
        char * line = bridge_log_queue[slot];
        int n = snprintf(line, BRIDGE_LOG_LINE_BYTES, "[usb_dac_bridge] t=%llu ",
                         (unsigned long long) (monotonic_ns() / 1000000ULL));
        if (n < 0) n = 0;
        if (n < BRIDGE_LOG_LINE_BYTES) {
            va_start(ap, fmt);
            vsnprintf(line + n, BRIDGE_LOG_LINE_BYTES - (size_t) n, fmt, ap);
            va_end(ap);
        }
        size_t len = strlen(line);
        if (len == BRIDGE_LOG_LINE_BYTES - 1 && line[len - 1] != '\n') line[len - 1] = '\n'; /* truncated */
        bridge_log_queue_count++;
        pthread_cond_signal(&bridge_log_queue_cond);
    }
    pthread_mutex_unlock(&bridge_log_queue_mutex);
}
#endif

#include "usb_dac_bridge.h"

#include "../../audio/engine/audio.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#if !defined(HOST_BUILD) || defined(USB_DAC_BRIDGE_TEST)
  #define USB_DAC_BRIDGE_HAS_WORKERS 1
  #include <poll.h>
  #include <sys/ioctl.h>
  #include "../../audio/output/audio_output.h"
#endif

/* Persistent diagnostic log written to .logs/usb_dac_bridge.log on the SD card
 * and mirrored to stderr, gated by the shared developer options toggle
 * (Settings -> System -> Developer Options -> "Enable database logging").
 * Flushed and fsync()'d after every line -- not just fflush(), which only
 * reaches the kernel page cache -- so evidence actually reaches the SD card
 * before an unrecoverable hang or hard reboot, and rotated to .log.1 past
 * BRIDGE_LOG_MAX_BYTES. */
#include "../../core/system/logging/db_log.h"
#include <stdarg.h>
#include <sys/stat.h>
#include <sys/prctl.h>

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
static uint64_t monotonic_ns(void);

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

static void bridge_log(const char * fmt, ...) {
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
#define BRIDGE_LOG(...) bridge_log(__VA_ARGS__)
#endif
#if defined(HOST_BUILD) && defined(USB_DAC_BRIDGE_TEST)
#define BRIDGE_LOG(...) ((void) 0)
#endif

#define UAC_SA_DEVICE_PATH "/dev/uac_sa"
/* Host stream format, as reported by the driver itself: ioctl(fd,
 * UAC_SA_IOC_GET_INFO, int[3] {format, rate, bits}) -- the same call the stock
 * HiBy player makes after opening the device. Verified on an R1 (2026-09-26)
 * against a Linux host playing 16-, 24- and 32-bit streams at 44.1, 48 and
 * 96 kHz: rate is the host's exact rate, bits is always 32 and format 1, and
 * the data is interleaved stereo S32_LE with the audio MSB-aligned whatever
 * the host's own sample size (a 16-bit sample 0x0365 arrives as 0x03650000).
 * Reading that as 16-bit stereo -- this bridge's former assumption -- is what
 * produced a "noise" first channel, L/R alternating on one channel, and a
 * byte-rate "measurement" of twice the real rate. */
#define UAC_SA_IOC_GET_INFO 1
#define BRIDGE_CHANNELS 2
#define USB_DEFAULT_SAMPLE_RATE 48000
#define USB_DEFAULT_BITS 32
#define BRIDGE_PERIOD_FRAMES 1024

#define OPEN_RETRY_TIMEOUT_MS 5000
#define POLL_INTERVAL_MS 200
/* The driver returns 0 from read() when nothing is queued yet, not only at a
 * session boundary; the stock player simply sleeps 1 ms and reads again. The
 * device stays open through those gaps. Only a longer silence gets a reopen
 * (a real host stop/start can need one), and RECOVERY_TIMEOUT_NS of silence
 * after a stream ends the reader; the GUI restarts the bridge while DAC mode
 * stays on. */
#define EMPTY_READ_SLEEP_US 1000
#define STREAM_IDLE_NS (250ULL * 1000000ULL)
#define REOPEN_AFTER_SILENCE_NS (1000ULL * 1000000ULL)
#define RECOVERY_TIMEOUT_NS (5ULL * 1000000000ULL)
/* Host format changes (a new rate) are picked up by re-reading the ioctl. */
#define FORMAT_REQUERY_NS (100ULL * 1000000ULL)

#ifdef USB_DAC_BRIDGE_HAS_WORKERS
static uint64_t monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;
}
#endif

static pthread_mutex_t bridge_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool bridge_running = false;
static bool bridge_streaming = false;
static bool output_allowed = false;
static bool bridge_owns_output = false;
static bool output_releasing = false;
static bool output_failed = false;
static unsigned int active_output_rate = USB_DEFAULT_SAMPLE_RATE;
static unsigned int active_output_bits = 16;
/* Host stream format from the driver's ioctl, published by the reader under
 * bridge_mutex and followed by the writer. g_host_format_gen changes with
 * every published change; see publish_host_format(). */
static unsigned int g_host_rate = USB_DEFAULT_SAMPLE_RATE;
static unsigned int g_host_bits = USB_DEFAULT_BITS;
#ifdef USB_DAC_BRIDGE_HAS_WORKERS
static bool g_host_format_known = false;
static unsigned int g_host_format_gen = 0;
static atomic_bool stop_requested = false;
#endif

#ifdef USB_DAC_BRIDGE_HAS_WORKERS
/* Bounded circular byte buffer connecting the reader and writer threads.
 *
 * Buffer Capacity Rationale:
 * At the maximum supported rate (384 kHz, stereo 16-bit = 1,536,000 bytes/sec),
 * 512 KiB stores ~350 ms of audio; at standard 48 kHz (192,000 bytes/sec),
 * it stores ~2.8 seconds of audio. This easily absorbs realistic ALSA write
 * latencies (e.g. buffer draining, thread scheduling, Bluetooth aplay pipe
 * latency) across the full 32kHz-384kHz range without overflowing during
 * normal operation. On this device with >64MB RAM, 512 KiB is a lightweight,
 * trivial allocation.
 *
 * Overflow Policy:
 * When full, DROP THE OLDEST data in the ring buffer to accommodate new incoming
 * USB packets. The reader thread NEVER blocks on buffer full, ensuring the read()
 * cadence and sample rate measurement directly mirror the host's actual USB
 * data transmission rate without playback backpressure interference.
 */
#define RING_BUFFER_CAPACITY (512 * 1024)

typedef struct {
    uint8_t * data;
    size_t capacity;
    size_t head; /* write position */
    size_t tail; /* read position */
    size_t count;
    bool producer_finished;
    bool initialized;
    pthread_mutex_t mutex;
    pthread_cond_t cond_data_available;
    uint64_t dropped_bytes_total;
    uint64_t last_drop_log_ns;
} ring_buffer_t;

/* Serializes complete start/stop operations. Workers never take this mutex;
 * bridge_mutex must not be held while joining them. */
static pthread_mutex_t lifecycle_mutex = PTHREAD_MUTEX_INITIALIZER;
static ring_buffer_t g_rb;
static bool g_reader_running = false;
static bool g_writer_running = false;
static pthread_t g_reader_thread;
static pthread_t g_writer_thread;
/* Owned by lifecycle_mutex; cleared only after a successful join. */
static bool g_reader_thread_created = false;
static bool g_writer_thread_created = false;

static bool ring_buffer_init(ring_buffer_t * rb, size_t capacity) {
    rb->data = malloc(capacity);
    if (!rb->data) {
        rb->capacity = 0;
        rb->head = 0;
        rb->tail = 0;
        rb->count = 0;
        rb->producer_finished = false;
        rb->initialized = false;
        rb->dropped_bytes_total = 0;
        rb->last_drop_log_ns = 0;
        return false;
    }
    rb->capacity = capacity;
    rb->head = 0;
    rb->tail = 0;
    rb->count = 0;
    rb->producer_finished = false;
    rb->initialized = false;
    rb->dropped_bytes_total = 0;
    rb->last_drop_log_ns = 0;
    if (pthread_mutex_init(&rb->mutex, NULL) != 0) goto fail;
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr) != 0) {
        pthread_mutex_destroy(&rb->mutex);
        goto fail;
    }
    int rc = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (rc == 0) rc = pthread_cond_init(&rb->cond_data_available, &attr);
    pthread_condattr_destroy(&attr);
    if (rc != 0) {
        pthread_mutex_destroy(&rb->mutex);
        goto fail;
    }
    rb->initialized = true;
    return true;

fail:
    free(rb->data);
    rb->data = NULL;
    rb->capacity = 0;
    return false;
}

static void ring_buffer_signal_finished(ring_buffer_t * rb) {
    if (!rb->initialized) return;
    pthread_mutex_lock(&rb->mutex);
    rb->producer_finished = true;
    pthread_cond_broadcast(&rb->cond_data_available);
    pthread_mutex_unlock(&rb->mutex);
}

static void ring_buffer_destroy(ring_buffer_t * rb) {
    if (!rb->initialized) return;
    pthread_mutex_lock(&rb->mutex);
    if (rb->data) {
        free(rb->data);
        rb->data = NULL;
    }
    rb->capacity = 0;
    rb->count = 0;
    rb->head = 0;
    rb->tail = 0;
    rb->producer_finished = false;
    rb->initialized = false;
    pthread_mutex_unlock(&rb->mutex);
    pthread_mutex_destroy(&rb->mutex);
    pthread_cond_destroy(&rb->cond_data_available);
}

/* Pushes incoming bytes into the ring buffer. If buffer would overflow,
 * drops the oldest unread data to make room, never blocking the reader. */
static void ring_buffer_write_drop_oldest(ring_buffer_t * rb, const uint8_t * src, size_t len) {
    if (len == 0 || rb->capacity == 0) return;

    uint64_t dropped_bytes_to_log = 0;
    pthread_mutex_lock(&rb->mutex);
    if (!rb->data) {
        pthread_mutex_unlock(&rb->mutex);
        return;
    }

    if (len > rb->capacity) {
        /* Incoming chunk larger than entire capacity (pathological): keep the newest suffix */
        size_t original_len = len;
        src += (len - rb->capacity);
        len = rb->capacity;

        size_t dropped_oversized = original_len - len;
        size_t previously_buffered = rb->count;
        rb->dropped_bytes_total += (uint64_t)(dropped_oversized + previously_buffered);
        rb->head = 0;
        rb->tail = 0;
        rb->count = 0;

        uint64_t now_ns = monotonic_ns();
        if (now_ns - rb->last_drop_log_ns >= 5000000000ULL) { /* rate-limit to once per ~5s */
            dropped_bytes_to_log = rb->dropped_bytes_total;
            rb->last_drop_log_ns = now_ns;
        }
    }

    size_t space = rb->capacity - rb->count;
    if (len > space) {
        size_t bytes_to_drop = len - space;
        rb->tail = (rb->tail + bytes_to_drop) % rb->capacity;
        rb->count -= bytes_to_drop;
        rb->dropped_bytes_total += (uint64_t) bytes_to_drop;

        uint64_t now_ns = monotonic_ns();
        if (now_ns - rb->last_drop_log_ns >= 5000000000ULL) { /* rate-limit to once per ~5s */
            dropped_bytes_to_log = rb->dropped_bytes_total;
            rb->last_drop_log_ns = now_ns;
        }
    }

    /* Copy src into rb->data at head (handling wrap-around) */
    size_t first_chunk = rb->capacity - rb->head;
    if (len <= first_chunk) {
        memcpy(rb->data + rb->head, src, len);
    } else {
        memcpy(rb->data + rb->head, src, first_chunk);
        memcpy(rb->data, src + first_chunk, len - first_chunk);
    }
    rb->head = (rb->head + len) % rb->capacity;
    rb->count += len;

    pthread_cond_signal(&rb->cond_data_available);
    pthread_mutex_unlock(&rb->mutex);
    if (dropped_bytes_to_log != 0) {
        BRIDGE_LOG("usb_dac_bridge: ring buffer overflow, dropped %llu bytes total (writer falling behind)\n",
                (unsigned long long) dropped_bytes_to_log);
    }
}

/* Reads up to max_len bytes from the ring buffer into dst.
 * Blocks on cond_data_available until data is available, stop_requested is set,
 * or the producer has finished.
 * Returns number of bytes read. */
static size_t ring_buffer_read(ring_buffer_t * rb, uint8_t * dst, size_t max_len) {
    if (max_len == 0) return 0;

    pthread_mutex_lock(&rb->mutex);
    while (rb->count == 0 && !stop_requested && !rb->producer_finished) {
        struct timespec until;
        clock_gettime(CLOCK_MONOTONIC, &until);
        until.tv_nsec += 50000000L;
        if (until.tv_nsec >= 1000000000L) { until.tv_sec++; until.tv_nsec -= 1000000000L; }
        int rc = pthread_cond_timedwait(&rb->cond_data_available, &rb->mutex, &until);
        if (rc == ETIMEDOUT) break;
    }

    if (rb->count == 0 || !rb->data) {
        pthread_mutex_unlock(&rb->mutex);
        return 0;
    }

    size_t to_read = (rb->count < max_len) ? rb->count : max_len;
    size_t first_chunk = rb->capacity - rb->tail;
    if (to_read <= first_chunk) {
        memcpy(dst, rb->data + rb->tail, to_read);
    } else {
        memcpy(dst, rb->data + rb->tail, first_chunk);
        memcpy(dst + first_chunk, rb->data, to_read - first_chunk);
    }
    rb->tail = (rb->tail + to_read) % rb->capacity;
    rb->count -= to_read;

    pthread_mutex_unlock(&rb->mutex);
    return to_read;
}

/* Discards up to max_len bytes from the front (oldest) of the ring buffer
 * without copying them anywhere. Non-blocking: never waits for more data to
 * arrive, only discards what is CURRENTLY buffered. Returns the number of
 * bytes actually discarded (may be less than max_len if the buffer doesn't
 * currently hold that much). */
static size_t ring_buffer_discard(ring_buffer_t * rb, size_t max_len) {
    if (max_len == 0) return 0;
    pthread_mutex_lock(&rb->mutex);
    size_t to_discard = (rb->count < max_len) ? rb->count : max_len;
    rb->tail = (rb->tail + to_discard) % rb->capacity;
    rb->count -= to_discard;
    pthread_mutex_unlock(&rb->mutex);
    return to_discard;
}

static size_t ring_buffer_get_occupancy(ring_buffer_t * rb) {
    if (!rb->initialized) return 0;
    pthread_mutex_lock(&rb->mutex);
    size_t count = rb->count;
    pthread_mutex_unlock(&rb->mutex);
    return count;
}

static void update_bridge_running_state(void) {
    pthread_mutex_lock(&bridge_mutex);
    bridge_running = !stop_requested && (g_reader_running || g_writer_running);
    if (!bridge_running) bridge_streaming = false;
    pthread_mutex_unlock(&bridge_mutex);
}

static void set_streaming(bool streaming) {
    pthread_mutex_lock(&bridge_mutex);
    bridge_streaming = streaming && !stop_requested;
    if (bridge_streaming) output_releasing = false;
    pthread_mutex_unlock(&bridge_mutex);
    if (g_rb.initialized) {
        pthread_mutex_lock(&g_rb.mutex);
        pthread_cond_broadcast(&g_rb.cond_data_available);
        pthread_mutex_unlock(&g_rb.mutex);
    }
}

static void set_active_output(unsigned int rate, unsigned int bits) {
    pthread_mutex_lock(&bridge_mutex);
    active_output_rate = rate;
    active_output_bits = bits;
    pthread_mutex_unlock(&bridge_mutex);
}

/* 1. READER THREAD:
 * Opens /dev/uac_sa, reads the host's stream format from the driver, and
 * pushes raw incoming bytes into the ring buffer. Never calls audio_output.h. */

/* Reader thread only, so no new-format bytes are queued before this returns.
 * On a change everything queued is in the old format: the ring is emptied
 * and the generation bumped under one bridge_mutex hold. A chunk the writer
 * took before the discard is then either played with the old generation
 * (still correct) or seen with the new one and dropped; after the discard
 * only new-format bytes can arrive. Lock order: bridge_mutex, then the ring
 * mutex (nothing takes them the other way round). Returns true when the
 * format changed. *frame_size_changed (optional) is set when the sample
 * container changed too: only then is the reader's partial-frame carry from
 * another layout; a rate-only change keeps the same framing, so the carry
 * still belongs to the continuing stream and must be kept. */
static bool publish_host_format(unsigned int rate, unsigned int bits, bool * frame_size_changed) {
    pthread_mutex_lock(&bridge_mutex);
    /* Compared against what is in effect (the defaults until the driver
     * answers), so a first answer that matches them is not a change and
     * cannot disturb framing already under way. */
    bool first = !g_host_format_known;
    g_host_format_known = true;
    bool changed = g_host_rate != rate || g_host_bits != bits;
    if (frame_size_changed) *frame_size_changed = g_host_bits != bits;
    if (changed) {
        ring_buffer_discard(&g_rb, SIZE_MAX);
        g_host_rate = rate;
        g_host_bits = bits;
        g_host_format_gen++;
    }
    pthread_mutex_unlock(&bridge_mutex);
    if (changed || first) BRIDGE_LOG("usb_dac_bridge: host stream %u Hz, %u-bit container\n", rate, bits);
    return changed;
}

/* Reads the driver's view of the host stream. Rates outside the gadget's
 * advertised 32-384 kHz range and unknown sample sizes are rejected, keeping
 * whatever was last published. 24 is accepted as a 32-bit container, the
 * only layout this driver has been seen to deliver. Returns true when the
 * frame size changed (see publish_host_format()). */
static bool query_host_format(int fd) {
    int info[3] = { 0, 0, 0 };
    if (ioctl(fd, UAC_SA_IOC_GET_INFO, info) != 0) {
        static int last_errno = 0;
        if (errno != last_errno) BRIDGE_LOG("usb_dac_bridge: format ioctl failed: %s\n", strerror(errno));
        last_errno = errno;
        return false;
    }
    unsigned int rate = info[1] > 0 ? (unsigned int) info[1] : 0;
    unsigned int bits = info[2] == 16 ? 16 : (info[2] == 24 || info[2] == 32) ? 32 : 0;
    if (rate < 32000 || rate > 384000 || bits == 0) {
        static int last_bad[3] = { -1, -1, -1 };
        if (memcmp(last_bad, info, sizeof(info)) != 0)
            BRIDGE_LOG("usb_dac_bridge: ignoring format ioctl result %d/%d/%d\n", info[0], info[1], info[2]);
        memcpy(last_bad, info, sizeof(info));
        return false;
    }
    bool frame_size_changed = false;
    publish_host_format(rate, bits, &frame_size_changed);
    return frame_size_changed;
}

static int open_uac_device(void) {
    int fd = open(UAC_SA_DEVICE_PATH, O_RDWR);
    if (fd >= 0) query_host_format(fd);
    return fd;
}

/* A reopen right after close() has been seen to fail with EBUSY on an R1
 * (the driver releasing the previous handle); keep trying for up to ~1 s
 * before giving up. */
static int reopen_uac_device(void) {
    int fd = -1;
    for (int attempt = 0; attempt < 50 && !stop_requested; attempt++) {
        fd = open_uac_device();
        if (fd >= 0 || (errno != EBUSY && errno != ENOENT)) break;
        usleep(20000);
    }
    return fd;
}

static void reader_finish(int fd, uint8_t * buf) {
    free(buf);
    if (fd >= 0) close(fd);
    /* Finish all ring access before publishing completion to stop(). */
    ring_buffer_signal_finished(&g_rb);
    pthread_mutex_lock(&bridge_mutex);
    g_reader_running = false;
    pthread_mutex_unlock(&bridge_mutex);
    update_bridge_running_state();
}

/* Backlog control (#244). The reader hands over data as soon as it arrives
 * and the kernel's own feedback is switched off (dynamic_feedback = 0), so
 * no buffering is added for it. Instead the writer averages the backlog
 * (ring plus held bytes) over about a second and turns the distance from
 * CATCHUP_TARGET_RESERVE_MS into a correction of at most +-500 ppm: sent to
 * the host through the driver's feedback_ppm when it exists, otherwise
 * applied by slipping one frame at a time, interpolated over 64 frames so
 * it does not click. The periodic trim is the safety net: it cuts a large
 * surplus once (audio queued before the output opened, a stalled writer)
 * instead of slewing it away over a minute. */
#define CATCHUP_TARGET_RESERVE_MS 20.0   /* controller target, also at startup and on a rate change */
#define CATCHUP_PERIODIC_INTERVAL_MS 500.0
#define CATCHUP_PERIODIC_TARGET_RESERVE_MS 40.0
#define CATCHUP_FADE_MS 10.0             /* fade-in after a trim, so the skip does not click */
/* The largest read: a period of the largest container. */
#define BRIDGE_READ_BYTES ((size_t) BRIDGE_PERIOD_FRAMES * BRIDGE_CHANNELS * sizeof(int32_t))

/* One read: about 10 ms (256 to BRIDGE_PERIOD_FRAMES frames), so the small
 * backlog targets hold at low rates too. */
static size_t bridge_read_bytes(unsigned int rate, size_t frame_bytes) {
    unsigned int frames = rate / 100 / 64 * 64;
    if (frames < 256) frames = 256;
    if (frames > BRIDGE_PERIOD_FRAMES) frames = BRIDGE_PERIOD_FRAMES;
    return (size_t) frames * frame_bytes;
}

/* Backlog target in bytes, at least two reads so a refill never passes the
 * trim target. */
static size_t backlog_target_bytes(unsigned int rate, size_t frame_bytes, double target_ms) {
    size_t target = (size_t) ((double) rate * target_ms / 1000.0) * frame_bytes;
    size_t floor = 2 * bridge_read_bytes(rate, frame_bytes);
    return target < floor ? floor : target;
}

#define UAC_SA_SYSFS_DIR "/sys/class/uac_sa/uac_sa/"
#define UAC_SA_DYNAMIC_FEEDBACK_PATH UAC_SA_SYSFS_DIR "dynamic_feedback"
#define UAC_SA_FEEDBACK_PPM_PATH UAC_SA_SYSFS_DIR "feedback_ppm"

static bool write_sysfs_int(const char * path, int value) {
    FILE * f = fopen(path, "w");
    if (!f) return false;
    bool ok = fprintf(f, "%d", value) > 0;
    return fclose(f) == 0 && ok;
}

/* The driver's own feedback follows its buffer fill, which the reader keeps
 * empty, so it always asks the host to send faster. 0 makes it report the
 * nominal rate; the writer's controller does the rest. */
static void disable_driver_feedback(void) {
    if (!write_sysfs_int(UAC_SA_DYNAMIC_FEEDBACK_PATH, 0))
        BRIDGE_LOG("usb_dac_bridge: could not set dynamic_feedback to 0\n");
}

/* Bytes for the next read, sized for the host format published so far. */
static size_t reader_read_bytes(void) {
    pthread_mutex_lock(&bridge_mutex);
    size_t frame_bytes = (size_t) BRIDGE_CHANNELS * (g_host_bits / 8);
    unsigned int rate = g_host_rate;
    pthread_mutex_unlock(&bridge_mutex);
    return frame_bytes ? bridge_read_bytes(rate, frame_bytes) : BRIDGE_READ_BYTES;
}

static void * bridge_reader_thread_func(void * arg) {
    (void) prctl(PR_SET_NAME, "usb_dac_rd");
    (void) arg;

    int uac_fd = -1;
    for (int waited_ms = 0; waited_ms < OPEN_RETRY_TIMEOUT_MS && !stop_requested; waited_ms += POLL_INTERVAL_MS) {
        uac_fd = open_uac_device();
        if (uac_fd >= 0) break;
        usleep(POLL_INTERVAL_MS * 1000);
    }
    if (uac_fd < 0) {
        if (!stop_requested) BRIDGE_LOG("usb_dac_bridge: %s never appeared, giving up\n", UAC_SA_DEVICE_PATH);
        reader_finish(-1, NULL);
        return NULL;
    }

    disable_driver_feedback();

    /* One period of the largest container, plus room for a partial frame
     * carried over: the ring only ever receives whole frames, which the
     * writer's conversion and trims rely on. */
    const size_t max_frame_bytes = (size_t) BRIDGE_CHANNELS * sizeof(int32_t);
    size_t buf_bytes = BRIDGE_READ_BYTES;
    uint8_t * buf = malloc(buf_bytes + max_frame_bytes);
    size_t carry = 0;
    if (!buf) {
        BRIDGE_LOG("usb_dac_bridge: failed to allocate read buffer\n");
        reader_finish(uac_fd, NULL);
        return NULL;
    }

    uint64_t total_bytes_read = 0;
    uint64_t now_ns = monotonic_ns();
    uint64_t last_data_ns = now_ns;
    uint64_t last_query_ns = now_ns;
    uint64_t last_reopen_ns = now_ns;
    int eperm_retries = 0;
    #define EPERM_RETRY_LIMIT 1500 /* ~5min at POLL_INTERVAL_MS between retries */
    int exit_errno = 0;
    const char * exit_reason = NULL;

    while (!stop_requested) {
        now_ns = monotonic_ns();
        if (now_ns - last_query_ns >= FORMAT_REQUERY_NS) {
            if (query_host_format(uac_fd)) carry = 0;
            last_query_ns = now_ns;
        }
        size_t read_bytes = reader_read_bytes();

        struct pollfd pfd = { .fd = uac_fd, .events = POLLIN };
        int pr = poll(&pfd, 1, POLL_INTERVAL_MS);
        if (pr < 0 && errno == EINTR) continue;

        ssize_t n = 0;
        int read_errno = 0;
        if (pr > 0 && (pfd.revents & POLLIN)) {
            n = read(uac_fd, buf + carry, read_bytes);
            read_errno = errno;
        }

        if (n > 0) {
            if (eperm_retries > 0) {
                BRIDGE_LOG("usb_dac_bridge: read() succeeded after %d EPERM retries\n", eperm_retries);
                eperm_retries = 0;
            }
            last_data_ns = monotonic_ns();
            total_bytes_read += (uint64_t) n;
            set_streaming(true);
            pthread_mutex_lock(&bridge_mutex);
            size_t frame_bytes = (size_t) BRIDGE_CHANNELS * (g_host_bits / 8);
            pthread_mutex_unlock(&bridge_mutex);
            size_t total = carry + (size_t) n;
            size_t whole = total - total % frame_bytes;
            /* Drops oldest if full; never blocks the reader. */
            ring_buffer_write_drop_oldest(&g_rb, buf, whole);
            carry = total - whole;
            memmove(buf, buf + whole, carry);
            continue;
        }

        if (n < 0 && read_errno == EPERM) {
            /* The host has not armed the streaming interface yet. */
            set_streaming(false);
            if (++eperm_retries == 1)
                BRIDGE_LOG("usb_dac_bridge: read() EPERM, waiting for host to arm streaming interface...\n");
            else if (eperm_retries % 25 == 0) /* ~5s periodic update */
                BRIDGE_LOG("usb_dac_bridge: still waiting on host stream (EPERM retries=%d)\n", eperm_retries);
            /* Waiting for a host that has not started yet may take minutes;
             * a stream that already ran and then stopped gets the usual
             * silence deadline, after which the GUI restarts the bridge. */
            bool stream_ran = total_bytes_read > 0;
            if (eperm_retries >= EPERM_RETRY_LIMIT ||
                (stream_ran && monotonic_ns() - last_data_ns >= RECOVERY_TIMEOUT_NS)) {
                exit_reason = stream_ran ? "host stream stopped (EPERM) for ~5s" : "EPERM retry limit reached";
                exit_errno = EPERM;
                break;
            }
            usleep(POLL_INTERVAL_MS * 1000);
            continue;
        }
        if (n < 0 && read_errno != EINTR && read_errno != EAGAIN) {
            exit_reason = "read() failed";
            exit_errno = read_errno;
            break; /* gadget likely torn down underneath us */
        }
        if (pr < 0 || (pr > 0 && (pfd.revents & (POLLERR | POLLNVAL)))) {
            exit_reason = "poll() reported an error";
            exit_errno = pr < 0 ? errno : EIO;
            break;
        }

        /* Nothing queued (read() returned 0, EAGAIN, or poll() timed out). */
        now_ns = monotonic_ns();
        uint64_t silent_ns = now_ns - last_data_ns;
        if (silent_ns >= STREAM_IDLE_NS) set_streaming(false);
        /* Only a stream that ran gets the restart; an idle host keeps the
         * reader waiting here instead of a restart every few seconds. */
        if (total_bytes_read > 0 && silent_ns >= RECOVERY_TIMEOUT_NS) {
            exit_reason = "no data for ~5s";
            break;
        }
        if (silent_ns >= REOPEN_AFTER_SILENCE_NS && now_ns - last_reopen_ns >= REOPEN_AFTER_SILENCE_NS) {
            close(uac_fd);
            uac_fd = reopen_uac_device();
            last_reopen_ns = monotonic_ns();
            /* After a full second of empty reads the driver queue is empty,
             * and USB audio packets carry whole frames, so a carried partial
             * frame has no remainder left to arrive: it is dropped and the
             * next byte read starts a frame. This driver has only been
             * seen returning whole frames, so a carry here would itself be
             * news worth logging. */
            if (carry != 0) BRIDGE_LOG("usb_dac_bridge: dropping %zu carried bytes at reopen\n", carry);
            carry = 0;
            if (uac_fd < 0) {
                exit_reason = "reopen failed";
                exit_errno = errno;
                break;
            }
            continue;
        }
        if (pr > 0) usleep(EMPTY_READ_SLEEP_US); /* poll() said readable but nothing came */
    }

    if (!stop_requested) {
        BRIDGE_LOG("usb_dac_bridge: reader exiting (%s, errno=%d %s) after %llu bytes total\n",
                   exit_reason ? exit_reason : "unknown", exit_errno, strerror(exit_errno),
                   (unsigned long long) total_bytes_read);
    } else {
        BRIDGE_LOG("usb_dac_bridge: reader stopped, %llu bytes read total\n", (unsigned long long) total_bytes_read);
    }
    reader_finish(uac_fd, buf);
    return NULL;
}

/* Discards ring backlog above target_reserve_ms (valid audio, just queued
 * longer than needed) and returns how many frames of fade-in the caller must
 * apply to what it plays next, or 0 when nothing was discarded. Frame size
 * follows the host container; discards stay frame-aligned. */
static uint64_t writer_catchup_trim(unsigned int rate, size_t frame_bytes, unsigned int format_gen,
                                    double target_reserve_ms, bool verbose) {
    size_t target_reserve_bytes = backlog_target_bytes(rate, frame_bytes, target_reserve_ms);
    /* Measured and cut under bridge_mutex (then the ring mutex, the same
     * order as publish_host_format()), and only while the ring still holds
     * the format the caller sized frame_bytes for: a trim computed for one
     * layout must never cut into another's frames. */
    pthread_mutex_lock(&bridge_mutex);
    if (g_host_format_gen != format_gen) {
        pthread_mutex_unlock(&bridge_mutex);
        return 0;
    }
    size_t occupancy_before = ring_buffer_get_occupancy(&g_rb);
    size_t discarded = 0;
    if (occupancy_before > target_reserve_bytes) {
        size_t excess = occupancy_before - target_reserve_bytes;
        excess -= excess % frame_bytes;
        discarded = ring_buffer_discard(&g_rb, excess);
    }
    pthread_mutex_unlock(&bridge_mutex);
    if (discarded == 0) return 0;

    if (verbose) {
        BRIDGE_LOG("usb_dac_bridge: catch-up trim: discarded %zu bytes (occupancy %zu -> %zu bytes, target ~%zu bytes, rate %u Hz)\n",
                   discarded, occupancy_before, ring_buffer_get_occupancy(&g_rb), target_reserve_bytes, rate);
    } else {
        static uint64_t silent_discarded_bytes_total = 0;
        static uint64_t last_silent_log_ns = 0;
        silent_discarded_bytes_total += (uint64_t) discarded;
        uint64_t now_ns = monotonic_ns();
        if (now_ns - last_silent_log_ns >= 10000000000ULL) { /* rate-limit to once per ~10s */
            BRIDGE_LOG("usb_dac_bridge: catch-up trim: discarded %llu bytes since last log (occupancy now %zu bytes, target ~%zu bytes, rate %u Hz)\n",
                       (unsigned long long) silent_discarded_bytes_total, ring_buffer_get_occupancy(&g_rb),
                       target_reserve_bytes, rate);
            silent_discarded_bytes_total = 0;
            last_silent_log_ns = now_ns;
        }
    }
    uint64_t fade_frames = (uint64_t) ((double) rate * CATCHUP_FADE_MS / 1000.0);
    return fade_frames > 0 ? fade_frames : 1;
}

/* Converts interleaved host frames to the output format. 32-bit containers
 * carry the audio MSB-aligned; S24 output is right-justified in 32 bits. The
 * first *fade_remaining frames (of fade_total) ramp up linearly. */
static void convert_frames(const uint8_t * in, size_t frames, unsigned int bits, bool s24,
                           int16_t * out16, int32_t * out24,
                           uint64_t * fade_remaining, uint64_t fade_total) {
    for (size_t i = 0; i < frames; i++) {
        double gain = 1.0;
        if (*fade_remaining > 0 && fade_total > 0) {
            gain = (double) (fade_total - *fade_remaining) / (double) fade_total;
            (*fade_remaining)--;
        }
        for (unsigned int c = 0; c < BRIDGE_CHANNELS; c++) {
            size_t idx = i * BRIDGE_CHANNELS + c;
            int32_t s32;
            if (bits == 16) {
                int16_t s16;
                memcpy(&s16, in + idx * sizeof(int16_t), sizeof(s16));
                s32 = (int32_t) ((uint32_t) (uint16_t) s16 << 16);
            } else {
                memcpy(&s32, in + idx * sizeof(int32_t), sizeof(s32));
            }
            if (gain < 1.0) s32 = (int32_t) ((double) s32 * gain);
            if (s24) out24[idx] = s32 >> 8;
            else out16[idx] = (int16_t) (s32 >> 16);
        }
    }
}

/* Drift controller (see the backlog comment above). Lives in the writer
 * thread: it needs no locking beyond what the ring occupancy read does. */
#define DRIFT_WINDOW_NS 1000000000ULL
#define DRIFT_LOG_NS 10000000000ULL
/* 1 ppm moves the backlog 0.001 ms per second; these gains settle it with
 * about 0.7 damping without chasing the measurement noise. */
#define DRIFT_PPM_PER_MS 20.0           /* proportional: reacts to the backlog */
#define DRIFT_PPM_PER_MS_SECOND 0.2     /* integral: learns the steady clock difference */
#define DRIFT_MAX_PPM 500
#define SLIP_SPAN_FRAMES 64
#define SLIP_FRAME_MICROS 1000000

typedef struct {
    bool use_feedback;           /* driver takes the correction via feedback_ppm */
    int correction_ppm;          /* positive: backlog too large, consume more */
    double learned_ppm;          /* integral part: the clocks' steady difference */
    int applied_feedback_ppm;
    int64_t acc_micro;           /* frames still owed to the slip, in millionths */
    uint64_t window_start_ns, window_bytes, window_samples;
    double avg_ms;
    uint64_t last_log_ns, drops, repeats;
} drift_ctl_t;

/* A failed write falls back to slipping frames: the host then keeps the
 * last rate it was given, which the slips correct like any other drift. */
static void drift_set_feedback(drift_ctl_t * d) {
    int ppm = -d->correction_ppm;
    if (!d->use_feedback || ppm == d->applied_feedback_ppm) return;
    if (write_sysfs_int(UAC_SA_FEEDBACK_PPM_PATH, ppm)) {
        d->applied_feedback_ppm = ppm;
    } else {
        d->use_feedback = false;
        BRIDGE_LOG("usb_dac_bridge: feedback_ppm write failed, slipping frames instead\n");
    }
}

/* Starts a fresh window. A trim keeps the learned clock difference; a
 * (re)open or a format change starts from nothing. */
static void drift_reset(drift_ctl_t * d, bool keep_learned) {
    if (!keep_learned) d->learned_ppm = 0;
    d->correction_ppm = (int) d->learned_ppm;
    d->acc_micro = 0;
    d->window_start_ns = d->window_bytes = d->window_samples = 0;
    drift_set_feedback(d);
}

static void drift_open(drift_ctl_t * d) {
    /* The driver may still hold the last session's rate: the nominal one is
     * written, not assumed, and feedback is used only if that works. */
    d->use_feedback = write_sysfs_int(UAC_SA_FEEDBACK_PPM_PATH, 0);
    d->applied_feedback_ppm = 0;
    drift_reset(d, false);
}

static void drift_log(drift_ctl_t * d, uint64_t now_ns) {
    if (d->last_log_ns == 0) d->last_log_ns = now_ns;
    if (now_ns - d->last_log_ns < DRIFT_LOG_NS) return;
    BRIDGE_LOG("usb_dac_bridge: drift: backlog %.1f ms, correction %+d ppm (%s), %llu drops, %llu repeats\n",
               d->avg_ms, d->correction_ppm, d->use_feedback ? "feedback" : "slip",
               (unsigned long long) d->drops, (unsigned long long) d->repeats);
    d->drops = d->repeats = 0;
    d->last_log_ns = now_ns;
}

static double drift_clamp(double ppm) {
    return ppm > DRIFT_MAX_PPM ? DRIFT_MAX_PPM : ppm < -DRIFT_MAX_PPM ? -DRIFT_MAX_PPM : ppm;
}

/* Called after each write with the backlog (ring plus held bytes). Once per
 * window (about a second) the average becomes the new correction. */
static void drift_sample(drift_ctl_t * d, size_t backlog_bytes, size_t frame_bytes, unsigned int rate,
                         uint64_t now_ns) {
    if (d->window_start_ns == 0) d->window_start_ns = now_ns;
    d->window_bytes += backlog_bytes;
    d->window_samples++;
    drift_log(d, now_ns);
    if (now_ns - d->window_start_ns < DRIFT_WINDOW_NS) return;
    double avg_frames = (double) d->window_bytes / (double) d->window_samples / (double) frame_bytes;
    d->avg_ms = avg_frames * 1000.0 / (double) rate;
    double error_ms = d->avg_ms - CATCHUP_TARGET_RESERVE_MS;
    /* While the correction is at its limit the integral holds, so a large
     * start-up surplus does not wind it up into an overshoot. */
    double learned = d->learned_ppm + DRIFT_PPM_PER_MS_SECOND * error_ms;
    double out = DRIFT_PPM_PER_MS * error_ms + learned;
    if (out <= DRIFT_MAX_PPM && out >= -DRIFT_MAX_PPM) d->learned_ppm = learned;
    d->correction_ppm = (int) drift_clamp(DRIFT_PPM_PER_MS * error_ms + d->learned_ppm);
    d->window_start_ns = now_ns;
    d->window_bytes = d->window_samples = 0;
    drift_set_feedback(d);
}

/* +1: drop a frame, -1: repeat one, 0: none due (always 0 in feedback mode). */
static int drift_slip_due(const drift_ctl_t * d) {
    if (d->use_feedback) return 0;
    if (d->acc_micro >= SLIP_FRAME_MICROS) return 1;
    if (d->acc_micro <= -SLIP_FRAME_MICROS) return -1;
    return 0;
}

static void drift_slipped(drift_ctl_t * d, int dir) {
    d->acc_micro -= (int64_t) dir * SLIP_FRAME_MICROS;
    if (dir > 0) d->drops++;
    else d->repeats++;
}

static void drift_played(drift_ctl_t * d, size_t frames) {
    if (!d->use_feedback) d->acc_micro += (int64_t) d->correction_ppm * (int64_t) frames;
}

static int64_t host_sample(const uint8_t * in, size_t idx, unsigned int bits) {
    if (bits == 16) {
        int16_t v;
        memcpy(&v, in + idx * sizeof(v), sizeof(v));
        return v;
    }
    int32_t v;
    memcpy(&v, in + idx * sizeof(v), sizeof(v));
    return v;
}

static void put_host_sample(uint8_t * out, size_t idx, unsigned int bits, int64_t value) {
    if (bits == 16) {
        int16_t v = (int16_t) value;
        memcpy(out + idx * sizeof(v), &v, sizeof(v));
    } else {
        int32_t v = (int32_t) value;
        memcpy(out + idx * sizeof(v), &v, sizeof(v));
    }
}

/* Writes SLIP_SPAN_FRAMES frames to span, interpolated from the first
 * SLIP_SPAN_FRAMES + dir frames of in: dir +1 drops a frame (65 in), -1
 * repeats one (63 in). Reads one frame beyond what it consumes (65 frames
 * must be available). Same container as in; the first frame passes through
 * and the span ends where the next unconsumed frame continues. */
static void slip_span(const uint8_t * in, uint8_t * span, unsigned int bits, int dir) {
    for (size_t k = 0; k < SLIP_SPAN_FRAMES; k++) {
        size_t pos = k * (size_t) (SLIP_SPAN_FRAMES + dir);
        size_t i = pos / SLIP_SPAN_FRAMES;
        int64_t f = (int64_t) (pos % SLIP_SPAN_FRAMES);
        for (unsigned int c = 0; c < BRIDGE_CHANNELS; c++) {
            int64_t a = host_sample(in, i * BRIDGE_CHANNELS + c, bits);
            int64_t b = host_sample(in, (i + 1) * BRIDGE_CHANNELS + c, bits);
            put_host_sample(span, k * BRIDGE_CHANNELS + c, bits, a + (b - a) * f / SLIP_SPAN_FRAMES);
        }
    }
}

/* Converts up to *frames of in for one write, starting with a slip span when
 * one is due (and the output plays normally, not in a fade). Returns the
 * frames to write and sets *used to the input frames they consume. */
static size_t writer_prepare_frames(const uint8_t * in, size_t frames, unsigned int bits, bool s24,
                                    int16_t * out16, int32_t * out24,
                                    uint64_t * fade_remaining, uint64_t fade_total,
                                    drift_ctl_t * drift, size_t * used) {
    int dir = (*fade_remaining == 0 && frames > SLIP_SPAN_FRAMES) ? drift_slip_due(drift) : 0;
    size_t lead_out = 0, lead_in = 0;
    if (dir != 0) {
        uint8_t span[SLIP_SPAN_FRAMES * BRIDGE_CHANNELS * sizeof(int32_t)];
        slip_span(in, span, bits, dir);
        lead_out = SLIP_SPAN_FRAMES;
        lead_in = (size_t) ((int) SLIP_SPAN_FRAMES + dir);
        convert_frames(span, lead_out, bits, s24, out16, out24, fade_remaining, fade_total);
        drift_slipped(drift, dir);
    }
    size_t rest = frames - lead_in;
    if (lead_out + rest > BRIDGE_PERIOD_FRAMES) rest = BRIDGE_PERIOD_FRAMES - lead_out;
    size_t frame_bytes = (size_t) BRIDGE_CHANNELS * (bits / 8);
    convert_frames(in + lead_in * frame_bytes, rest, bits, s24, out16 + lead_out * BRIDGE_CHANNELS,
                   out24 + lead_out * BRIDGE_CHANNELS, fade_remaining, fade_total);
    *used = lead_in + rest;
    return lead_out + rest;
}

static void writer_finish(uint8_t * in, int16_t * out16, int32_t * out24, bool close_output) {
    free(in);
    free(out16);
    free(out24);
    if (close_output) audio_output_close();
    pthread_mutex_lock(&bridge_mutex);
    bridge_owns_output = false;
    output_releasing = false;
    g_writer_running = false;
    pthread_mutex_unlock(&bridge_mutex);
    update_bridge_running_state();
}

static void writer_fail(uint8_t * in, int16_t * out16, int32_t * out24, bool started_output) {
    pthread_mutex_lock(&bridge_mutex);
    output_failed = true;
    if (started_output) output_releasing = true;
    else {
        bridge_owns_output = false;
        output_releasing = false;
    }
    pthread_mutex_unlock(&bridge_mutex);
    stop_requested = true;
    ring_buffer_signal_finished(&g_rb);
    writer_finish(in, out16, out24, started_output);
}

/* 2. WRITER THREAD:
 * Only thread calling audio_output.h. Takes host frames from the ring buffer,
 * follows the host format the reader publishes, converts, and plays them. */
static void * bridge_writer_thread_func(void * arg) {
    (void) prctl(PR_SET_NAME, "usb_dac_wr");
    (void) arg;

    /* Room for one period of the largest container plus a partial frame
     * carried over between reads. */
    const size_t max_frame_bytes = (size_t) BRIDGE_CHANNELS * sizeof(int32_t);
    const size_t in_cap = (size_t) BRIDGE_PERIOD_FRAMES * max_frame_bytes + max_frame_bytes;
    uint8_t * in = malloc(in_cap);
    int16_t * out16 = malloc((size_t) BRIDGE_PERIOD_FRAMES * BRIDGE_CHANNELS * sizeof(int16_t));
    int32_t * out24 = malloc((size_t) BRIDGE_PERIOD_FRAMES * BRIDGE_CHANNELS * sizeof(int32_t));
    if (!in || !out16 || !out24) {
        BRIDGE_LOG("usb_dac_bridge: failed to allocate write buffers\n");
        stop_requested = true;
        pthread_mutex_lock(&bridge_mutex);
        output_failed = true;
        pthread_mutex_unlock(&bridge_mutex);
        ring_buffer_signal_finished(&g_rb);
        writer_finish(in, out16, out24, false);
        return NULL;
    }

    unsigned int rate = 0, bits = 0, format_gen = 0;
    bool started_output = false;
    size_t have = 0;
    uint64_t fade_remaining = 0, fade_total = 0;
    uint64_t last_periodic_trim_ns = 0;
    uint64_t release_started_ns = 0;
    drift_ctl_t drift;
    memset(&drift, 0, sizeof(drift));

    while (!stop_requested) {
        pthread_mutex_lock(&bridge_mutex);
        bool allowed_now = output_allowed;
        bool streaming_now = bridge_streaming;
        pthread_mutex_unlock(&bridge_mutex);
        if (started_output && (!allowed_now || !streaming_now)) {
            if (release_started_ns == 0) {
                release_started_ns = monotonic_ns();
                pthread_mutex_lock(&bridge_mutex);
                output_releasing = true;
                pthread_mutex_unlock(&bridge_mutex);
            }
            if (monotonic_ns() - release_started_ns >= 300000000ULL) {
                audio_output_close();
                started_output = false;
                have = 0;
                release_started_ns = 0;
                pthread_mutex_lock(&bridge_mutex);
                bridge_owns_output = false;
                output_releasing = false;
                pthread_mutex_unlock(&bridge_mutex);
            }
        } else if (allowed_now && streaming_now) {
            release_started_ns = 0;
            pthread_mutex_lock(&bridge_mutex);
            output_releasing = false;
            pthread_mutex_unlock(&bridge_mutex);
        }
        if (!started_output && (!allowed_now || !streaming_now)) {
            pthread_mutex_lock(&bridge_mutex);
            if (bridge_owns_output) {
                bridge_owns_output = false;
                output_releasing = false;
            }
            pthread_mutex_unlock(&bridge_mutex);
            pthread_mutex_lock(&g_rb.mutex);
            bool reader_finished = g_rb.producer_finished;
            pthread_mutex_unlock(&g_rb.mutex);
            if (reader_finished) break;
            usleep(10000);
            continue;
        }

        /* Whole frames already held are played before waiting for more, so
         * they neither stall while the host pauses nor get lost at the end. */
        size_t held_frame_bytes = (size_t) BRIDGE_CHANNELS * (bits / 8);
        if (!started_output || have < held_frame_bytes) {
            size_t n = ring_buffer_read(&g_rb, in + have, in_cap - have);
            if (n == 0) {
                /* Woke up due to stop_requested or empty buffer after reader finished */
                if (stop_requested) break;
                pthread_mutex_lock(&g_rb.mutex);
                bool finished = g_rb.producer_finished && (g_rb.count == 0);
                pthread_mutex_unlock(&g_rb.mutex);
                if (finished) break;
                continue;
            }
            have += n;
        }

        /* Sampled after the read: bytes read under a newer generation than
         * the output was opened for are dropped below, never played. */
        pthread_mutex_lock(&bridge_mutex);
        unsigned int host_rate = g_host_rate;
        unsigned int host_bits = g_host_bits;
        unsigned int host_gen = g_host_format_gen;
        pthread_mutex_unlock(&bridge_mutex);

        if (!started_output || host_gen != format_gen) {
            if (started_output) {
                BRIDGE_LOG("usb_dac_bridge: host format %u Hz/%u -> %u Hz/%u, reopening output\n",
                           rate, bits, host_rate, host_bits);
            }
            rate = host_rate;
            bits = host_bits;
            format_gen = host_gen;
            /* Publish ownership while holding the same mutex used by the
             * session snapshot and permission revoke. This closes the race
             * where local playback could start between the idle check and
             * audio_output_ensure(). */
            pthread_mutex_lock(&bridge_mutex);
            bool may_open = output_allowed && bridge_streaming && !stop_requested;
            if (may_open) {
                bridge_owns_output = true;
                output_releasing = false;
            }
            pthread_mutex_unlock(&bridge_mutex);
            if (!may_open) { have = 0; continue; }

            uint64_t idle_wait_started_ns = monotonic_ns();
            while (!stop_requested && !audio_is_idle()) {
                pthread_mutex_lock(&bridge_mutex);
                may_open = output_allowed && bridge_streaming;
                pthread_mutex_unlock(&bridge_mutex);
                if (!may_open) break;
                if (monotonic_ns() - idle_wait_started_ns >= 2000000000ULL) {
                    writer_fail(in, out16, out24, started_output);
                    return NULL;
                }
                usleep(20000);
            }
            pthread_mutex_lock(&bridge_mutex);
            allowed_now = output_allowed;
            streaming_now = bridge_streaming;
            pthread_mutex_unlock(&bridge_mutex);
            if (stop_requested || !allowed_now || !streaming_now) {
                pthread_mutex_lock(&bridge_mutex);
                if (started_output) output_releasing = true;
                else {
                    bridge_owns_output = false;
                    output_releasing = false;
                }
                pthread_mutex_unlock(&bridge_mutex);
                have = 0;
                continue;
            }
            if (!audio_output_ensure(BRIDGE_CHANNELS, rate, true, true)) {
                BRIDGE_LOG("usb_dac_bridge: audio_output_ensure failed (rate=%u)\n", rate);
                writer_fail(in, out16, out24, started_output);
                return NULL;
            }
            started_output = true;
            size_t frame_bytes = (size_t) BRIDGE_CHANNELS * (bits / 8);
            /* Backlog built up before output was ready (or in the old
             * format) is stale: skip to the newest audio. The reader only
             * queues whole frames, so dropping `have` keeps alignment. */
            have = 0;
            fade_total = fade_remaining = writer_catchup_trim(rate, frame_bytes, format_gen, CATCHUP_TARGET_RESERVE_MS, true);
            if (fade_total == 0) fade_total = fade_remaining = (uint64_t) ((double) rate * CATCHUP_FADE_MS / 1000.0);
            last_periodic_trim_ns = monotonic_ns();
            drift_open(&drift);
            continue;
        }

        /* Cheap recheck; reopens only when the output target (e.g. Bluetooth
         * routing) changed. */
        if (!audio_output_ensure(BRIDGE_CHANNELS, rate, true, true)) {
            BRIDGE_LOG("usb_dac_bridge: audio_output_ensure failed (rate=%u)\n", rate);
        }
        bool s24 = audio_output_is_s24_active();
        set_active_output(rate, s24 ? 24 : 16);

        size_t frame_bytes = (size_t) BRIDGE_CHANNELS * (bits / 8);
        size_t frames = have / frame_bytes;
        bool write_ok = true;
        if (frames > 0) {
            size_t used_frames;
            frames = writer_prepare_frames(in, frames, bits, s24, out16, out24, &fade_remaining, fade_total,
                                           &drift, &used_frames);
            uint64_t written_frames = 0;
            write_ok = s24 ? audio_output_write_s24(out24, frames, BRIDGE_CHANNELS, &written_frames)
                           : audio_output_write(out16, frames, BRIDGE_CHANNELS, &written_frames);
            if (!write_ok || written_frames != (uint64_t) frames) {
                BRIDGE_LOG("usb_dac_bridge: audio_output_write failure/partial: ok=%d written=%" PRIu64 "/%zu frames\n",
                           write_ok ? 1 : 0, written_frames, frames);
            }
            drift_played(&drift, frames);
            size_t used = used_frames * frame_bytes;
            memmove(in, in + used, have - used);
            have -= used;
        }

        /* !stop_requested: keeps worst-case shutdown latency within
         * usb_dac_bridge_stop()'s join timeout. */
        if (write_ok && !stop_requested) {
            uint64_t now_ns = monotonic_ns();
            drift_sample(&drift, ring_buffer_get_occupancy(&g_rb) + have, frame_bytes, rate, now_ns);
            if (now_ns - last_periodic_trim_ns >= (uint64_t) (CATCHUP_PERIODIC_INTERVAL_MS * 1000000.0)) {
                uint64_t fade = writer_catchup_trim(rate, frame_bytes, format_gen, CATCHUP_PERIODIC_TARGET_RESERVE_MS, false);
                if (fade > 0) {
                    /* What is still in `in` precedes the cut; drop it so the
                     * fade starts right after the discontinuity. */
                    have = 0;
                    fade_total = fade_remaining = fade;
                    drift_reset(&drift, true);
                }
                last_periodic_trim_ns = now_ns;
            }
        }
    }

    BRIDGE_LOG("usb_dac_bridge: writer thread exiting\n");
    writer_finish(in, out16, out24, started_output);
    return NULL;
}

/* Caller holds lifecycle_mutex, never bridge_mutex. A failed join retains
 * ownership so no caller may destroy/reuse resources still owned by a worker. */
static bool join_owned_thread(pthread_t thread, bool * created) {
    if (!*created) return true;
    int rc = pthread_join(thread, NULL);
    if (rc != 0) {
        BRIDGE_LOG("usb_dac_bridge: pthread_join failed: %s\n", strerror(rc));
        return false;
    }
    *created = false;
    return true;
}

#endif

void usb_dac_bridge_start(void) {
#ifndef HOST_BUILD
    pthread_mutex_lock(&lifecycle_mutex);
    pthread_mutex_lock(&bridge_mutex);
    bool running = bridge_running;
    pthread_mutex_unlock(&bridge_mutex);
    if (running) {
        pthread_mutex_unlock(&lifecycle_mutex);
        return;
    }

    /* This may block on a prior timed-out stop. Keep its buffer and stop
     * request intact until every owned thread has actually been joined. */
    bool reader_joined = join_owned_thread(g_reader_thread, &g_reader_thread_created);
    bool writer_joined = join_owned_thread(g_writer_thread, &g_writer_thread_created);
    if (!reader_joined || !writer_joined) {
        pthread_mutex_unlock(&lifecycle_mutex);
        return;
    }
    ring_buffer_destroy(&g_rb);

    pthread_mutex_lock(&bridge_mutex);
    if (!ring_buffer_init(&g_rb, RING_BUFFER_CAPACITY)) {
        BRIDGE_LOG("usb_dac_bridge: failed to allocate %d bytes for ring buffer\n", RING_BUFFER_CAPACITY);
        g_reader_running = false;
        g_writer_running = false;
        bridge_running = false;
        bridge_streaming = false;
        pthread_mutex_unlock(&bridge_mutex);
        pthread_mutex_unlock(&lifecycle_mutex);
        return;
    }

    stop_requested = false;
    bridge_running = true;
    bridge_streaming = false;
    output_allowed = false;
    bridge_owns_output = false;
    output_releasing = false;
    output_failed = false;
    g_host_rate = USB_DEFAULT_SAMPLE_RATE;
    g_host_bits = USB_DEFAULT_BITS;
    g_host_format_known = false;
    active_output_rate = USB_DEFAULT_SAMPLE_RATE;
    active_output_bits = 16;

    /* Clear external USB DAC output request: operating as a USB audio device
     * gadget is mutually exclusive with driving an external USB host DAC. */
    audio_output_set_usb_requested(false, NULL);

    int rc_reader = pthread_create(&g_reader_thread, NULL, bridge_reader_thread_func, NULL);
    if (rc_reader == 0) {
        g_reader_running = true;
        g_reader_thread_created = true;
    } else {
        BRIDGE_LOG("usb_dac_bridge: failed to create reader thread: %s\n", strerror(rc_reader));
        g_reader_running = false;
    }

    int rc_writer = pthread_create(&g_writer_thread, NULL, bridge_writer_thread_func, NULL);
    if (rc_writer == 0) {
        g_writer_running = true;
        g_writer_thread_created = true;
    } else {
        BRIDGE_LOG("usb_dac_bridge: failed to create writer thread: %s\n", strerror(rc_writer));
        g_writer_running = false;
    }

    /* All-or-nothing: both threads must start successfully. If either failed,
     * immediately tear down whatever started and leave bridge cleanly stopped. */
    if (rc_reader != 0 || rc_writer != 0) {
        BRIDGE_LOG("usb_dac_bridge: partial startup failure (reader=%d writer=%d), rolling back\n",
                rc_reader, rc_writer);
        stop_requested = true;
        ring_buffer_signal_finished(&g_rb);

        bridge_running = false;
        bridge_streaming = false;
        pthread_mutex_unlock(&bridge_mutex);

        bool reader_joined = join_owned_thread(g_reader_thread, &g_reader_thread_created);
        bool writer_joined = join_owned_thread(g_writer_thread, &g_writer_thread_created);
        if (reader_joined && writer_joined) ring_buffer_destroy(&g_rb);
        pthread_mutex_unlock(&lifecycle_mutex);
        return;
    }

    pthread_mutex_unlock(&bridge_mutex);
    pthread_mutex_unlock(&lifecycle_mutex);
#endif
}

void usb_dac_bridge_stop(void) {
#ifndef HOST_BUILD
    pthread_mutex_lock(&lifecycle_mutex);
    stop_requested = true;
    pthread_mutex_lock(&bridge_mutex);
    bridge_running = false;
    bridge_streaming = false;
    output_allowed = false;
    output_releasing = bridge_owns_output;
    pthread_mutex_unlock(&bridge_mutex);

    /* Start the worker wait budget before waking the writer. Serialization
     * itself may wait for an overlapping start to reap an older session. */
    const uint64_t stop_timeout_ns = 3000000000ULL; /* 3.0 seconds */
    uint64_t stop_start_ns = monotonic_ns();
    if (g_rb.initialized) {
        pthread_mutex_lock(&g_rb.mutex);
        pthread_cond_broadcast(&g_rb.cond_data_available);
        pthread_mutex_unlock(&g_rb.mutex);
    }
    bool r_done = !g_reader_thread_created;
    bool w_done = !g_writer_thread_created;

    while (!r_done || !w_done) {
        pthread_mutex_lock(&bridge_mutex);
        if (!r_done && !g_reader_running) r_done = true;
        if (!w_done && !g_writer_running) w_done = true;
        pthread_mutex_unlock(&bridge_mutex);

        if (r_done && w_done) break;
        if ((monotonic_ns() - stop_start_ns) >= stop_timeout_ns) break;
        usleep(20000); /* 20ms poll */
    }

    /* Completion flags are published after blocking worker cleanup. Only a
     * successful join releases ownership; timeouts leave it for the next call. */
    if (r_done) join_owned_thread(g_reader_thread, &g_reader_thread_created);
    if (w_done) join_owned_thread(g_writer_thread, &g_writer_thread_created);

    if (!g_reader_thread_created && !g_writer_thread_created) {
        ring_buffer_destroy(&g_rb);
    }
    pthread_mutex_unlock(&lifecycle_mutex);
#endif
}

void usb_dac_bridge_set_bt_output(bool enabled) {
#ifndef HOST_BUILD
    /* Same shared flag audio_set_bt_output() itself sets (see
     * audio_output_set_bt_requested()) -- both call into the same
     * audio_output module, since only one of this bridge's thread or
     * audio.c's own playback thread is ever actually running at a time
     * (see audio_output.h's own comment on why that makes sharing this
     * safe without a lock). */
    audio_output_set_bt_requested(enabled);
#else
    (void) enabled;
#endif
}

void usb_dac_bridge_get_stream_info(usb_dac_stream_info_t * out) {
    if (!out) return;
    pthread_mutex_lock(&bridge_mutex);
    out->bridge_running = bridge_running;
    out->streaming = bridge_streaming;
    out->owns_output = bridge_owns_output;
    out->output_releasing = output_releasing;
    out->output_failed = output_failed;
    out->output_sample_rate = active_output_rate;
    out->output_bit_depth = active_output_bits;
    out->input_sample_rate = g_host_rate;
    out->input_bit_depth = g_host_bits;
    pthread_mutex_unlock(&bridge_mutex);
}

void usb_dac_bridge_set_output_allowed(bool allowed) {
    pthread_mutex_lock(&bridge_mutex);
    output_allowed = allowed;
    if (allowed && bridge_streaming) output_releasing = false;
    else if (!allowed && bridge_owns_output) output_releasing = true;
    pthread_mutex_unlock(&bridge_mutex);
}

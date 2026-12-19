#include "airplay_bridge.h"
#include "airplay_metadata.h"
#include "../../audio/engine/audio.h"
#include "../../audio/engine/audio_dsp.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/prctl.h>

#ifndef HOST_BUILD
  #include <poll.h>
  #include "../../audio/output/audio_output.h"
#endif

/* Fixed by the AirPlay 1/RAOP protocol itself -- see airplay_bridge.h's own
 * comment. 4096 frames (~93ms at 44100 Hz) matches this codebase's other
 * bridge's period-sized reads (usb_dac_bridge.c's own BRIDGE_PERIOD_FRAMES)
 * in spirit -- large enough to keep read()/write() call overhead low,
 * small enough to keep latency reasonable for a receive-mode use case that
 * was never going to be sample-accurate anyway. */
#define BRIDGE_CHANNELS 2
#define BRIDGE_SAMPLE_RATE 44100
#define BRIDGE_PERIOD_FRAMES 4096
#define FRAME_BYTES ((size_t) BRIDGE_CHANNELS * sizeof(int16_t))

/* Shortened from an original 200ms specifically to bound this bridge's own
 * contribution to the (still real, still not fully closed -- see
 * airplay_bridge_stop()'s own comment) race window against a NEW consumer
 * of the shared, lock-free audio_output singleton acquiring it before this
 * bridge's dying thread has actually called audio_output_close(). Does not
 * meaningfully change idle battery cost -- poll() still blocks in the
 * kernel either way, this only changes how often it wakes to recheck
 * stop_requested. */
#define POLL_INTERVAL_MS 50

typedef enum {
    BRIDGE_STOPPED = 0,
    BRIDGE_RUNNING,
    BRIDGE_STOPPING,
} bridge_state_t;

static pthread_mutex_t bridge_mutex = PTHREAD_MUTEX_INITIALIZER;
static bridge_state_t bridge_state = BRIDGE_STOPPED;
#ifndef HOST_BUILD
static bool restart_requested = false;
static atomic_bool stop_requested = false;
#endif

/* The UI overlay follows PCM streaming. Local Play also needs to see the
 * incoming session while it waits for the previous output owner to stop. */
static bool is_streaming = false;
static bool handoff_pending = false; /* Guarded by bridge_mutex. */

#ifndef HOST_BUILD /* only the target bridge thread drives these */
static bool set_streaming(bool streaming) {
    pthread_mutex_lock(&bridge_mutex);
    handoff_pending = false;
    bool accepted = !streaming || !stop_requested;
    if (accepted) is_streaming = streaming;
    pthread_mutex_unlock(&bridge_mutex);
    return accepted;
}

static bool set_handoff_pending(bool pending) {
    pthread_mutex_lock(&bridge_mutex);
    bool accepted = !pending || !stop_requested;
    if (accepted) handoff_pending = pending;
    pthread_mutex_unlock(&bridge_mutex);
    return accepted;
}
#endif

bool airplay_bridge_has_active_stream(void) {
    pthread_mutex_lock(&bridge_mutex);
    bool active = handoff_pending || is_streaming;
    pthread_mutex_unlock(&bridge_mutex);
    return active;
}

bool airplay_bridge_is_streaming(void) {
    pthread_mutex_lock(&bridge_mutex);
    bool streaming = is_streaming;
    pthread_mutex_unlock(&bridge_mutex);
    return streaming;
}

bool airplay_bridge_is_stopped(void) {
    pthread_mutex_lock(&bridge_mutex);
    bool stopped = (bridge_state == BRIDGE_STOPPED);
    pthread_mutex_unlock(&bridge_mutex);
    return stopped;
}

#ifndef HOST_BUILD
static void run_session(uint8_t * buf, size_t buf_bytes, uint64_t * total_bytes_read) {
    /* Carries 1-3 leftover bytes across read() calls within one streaming
     * run -- a pipe read() is NOT guaranteed to land on a 4-byte (stereo
     * s16) frame boundary just because shairport's own writes happen to be
     * frame-aligned; the kernel pipe layer doesn't preserve write-sized
     * boundaries at all. Dropping a stray remainder instead of carrying it
     * would silently and permanently misalign every sample for the rest of
     * the stream, not just glitch once. Reset whenever streaming actually
     * (re)starts, not merely on a fresh FIFO open, since a fresh open no
     * longer implies a fresh audio stream (see the listening/streaming
     * split below). */
    uint8_t leftover[FRAME_BYTES];
    size_t leftover_len = 0;

    /* Outer loop: one iteration per shairport connection/writer. A FIFO fd
     * that has already seen EOF (every writer closed) keeps reporting EOF
     * forever even after a NEW writer later opens the same path -- only a
     * fresh open() picks up the next session, so a normal (non-stop)
     * writer disconnect re-enters this loop instead of ending the bridge,
     * letting AirPlay stay "on" across multiple connect/play/disconnect
     * cycles from the phone without the user re-toggling the setting. */
    while (!stop_requested) {
        /* O_NONBLOCK so this open() itself can never block indefinitely
         * waiting for shairport to open its own end -- the poll() loop
         * below is what actually waits, and (like every other bridge/
         * daemon loop in this codebase) re-checks stop_requested every
         * POLL_INTERVAL_MS instead of blocking uninterruptibly.
         * airplay_control_start() guarantees the FIFO node itself exists
         * (mkfifo()) before this thread is ever started. */
        int fifo_fd = open(AIRPLAY_FIFO_PATH, O_RDONLY | O_NONBLOCK);
        if (fifo_fd < 0) {
            if (stop_requested) break;
            usleep(POLL_INTERVAL_MS * 1000);
            continue;
        }

        /* Remains in LISTENING state without touching audio_output until real
         * audio bytes arrive. Toggling AirPlay on does not interrupt local
         * playback until an incoming stream begins. */
        bool session_active = false;
        leftover_len = 0;

        bool stopped_mid_session = false;
        while (!stop_requested) {
            struct pollfd pfd = { .fd = fifo_fd, .events = POLLIN };
            int pr = poll(&pfd, 1, POLL_INTERVAL_MS);
            if (pr <= 0) continue; /* timeout or poll() error -- recheck stop_requested */

            ssize_t n = read(fifo_fd, buf + leftover_len, buf_bytes - leftover_len);
            if (n < 0) {
                if (errno == EAGAIN) continue; /* nothing ready despite POLLIN -- keep polling */
                break; /* genuine read error -- close and retry fresh below */
            }
            if (n == 0) break; /* every writer closed -- shairport session ended */

            if (!session_active) {
                /* Transition to STREAMING. Stops local playback and waits
                 * for the audio thread to release audio output before claiming it. */
                if (!set_handoff_pending(true)) break;
                audio_stop();
                while (!stop_requested && !audio_is_idle()) usleep(20000);
                if (stop_requested || !set_streaming(true)) break;
                session_active = true;
                leftover_len = 0;
            }

            *total_bytes_read += (uint64_t) n;
            /* Real-time streaming uses low-latency output configuration. */
            audio_output_ensure(BRIDGE_CHANNELS, BRIDGE_SAMPLE_RATE, true, false);

            size_t total = leftover_len + (size_t) n;
            size_t frame_count = total / FRAME_BYTES;
            size_t used_bytes = frame_count * FRAME_BYTES;

            /* AirPlay PCM reaches USB unscaled; follow the player volume like
             * local playback does. Whole frames only, never the leftover. */
            if (audio_output_is_usb_active())
                apply_gain((int16_t *) buf, frame_count * BRIDGE_CHANNELS, audio_get_usb_gain());

            /* Ignore write failure: no per-frame recovery here, same as
             * usb_dac_bridge.c -- audio_output_ensure() at the top of the
             * next chunk handles reconnection if the output device died. */
            (void) audio_output_write((int16_t *) buf, frame_count, BRIDGE_CHANNELS, NULL);

            size_t remainder = total - used_bytes;
            if (remainder > 0) memmove(leftover, buf + used_bytes, remainder);
            leftover_len = remainder;
            if (leftover_len > 0) memcpy(buf, leftover, leftover_len);
        }
        if (stop_requested) stopped_mid_session = true;
        set_handoff_pending(false);

        if (session_active) {
            /* Stream ended (writer closed, error, or a stop was requested
             * mid-stream) -- release the device immediately rather than
             * waiting for the whole bridge to fully stop, so local
             * playback can reclaim it the moment the phone's own stream
             * ends, not only when the user later toggles AirPlay off. */
            audio_output_close();
            /* Invalidate metadata BEFORE flipping is_streaming false, not
             * after -- gui_network_poll_airplay_overlay() reads is_
             * streaming() and airplay_metadata_consume_update() as two
             * independent, unsynchronized calls. If set_streaming(false)
             * ran first, the UI thread could observe streaming==false and
             * still consume a not-yet-invalidated `pending` update from
             * THIS session in the same tick (the overlay poll applies
             * metadata regardless of streaming, see its own comment) --
             * displaying this session's stale content on a screen with no
             * active stream, or worse, into the next one before it gets its
             * own update. Invalidating first means any update the UI can
             * possibly see once it observes streaming==false has already
             * gone through generation-checked publish_pending() with the
             * new generation, or been dropped by free_pending_locked() here.
             *
             * airplay_metadata.c's own reader has no notion of PCM session
             * boundaries and keeps running across many of these without
             * airplay_metadata_stop() ever being called (that only happens
             * on a full airplay_control_stop()), so without this call a
             * slow artwork decode for the session that just ended could
             * still publish afterward and surface on whatever reconnects
             * next. Harmless to call even when nothing was actually pending
             * or mid-decode. */
            airplay_metadata_invalidate();
            set_streaming(false);
        }

        close(fifo_fd);
        if (stopped_mid_session) break;
        /* Otherwise: writer disconnected normally -- loop back to
         * LISTENING and wait for the next one. */
    }
}

static void * bridge_thread_func(void * arg) {
    (void) prctl(PR_SET_NAME, "airplay_audio");
    (void) arg;

    size_t buf_bytes = (size_t) BRIDGE_PERIOD_FRAMES * FRAME_BYTES;
    uint8_t * buf = malloc(buf_bytes);
    if (!buf) {
        /* buf_bytes is a fixed ~16KB -- this is not expected to ever
         * actually fail on this target, but a NULL buf would otherwise
         * reach read(fifo_fd, buf + leftover_len, ...) as a wild pointer.
         * Fail safe: log, reset state, and never touch the FIFO/output
         * device at all this run rather than crash. */
        fprintf(stderr, "airplay_bridge: buffer allocation failed -- AirPlay audio will not work this session\n");
        pthread_mutex_lock(&bridge_mutex);
        bridge_state = BRIDGE_STOPPED;
        pthread_mutex_unlock(&bridge_mutex);
        return NULL;
    }
    uint64_t total_bytes_read = 0;

    /* Restart in place if restart was requested while stopping, preventing
     * multiple threads from running simultaneously. */
    for (;;) {
        run_session(buf, buf_bytes, &total_bytes_read);

        pthread_mutex_lock(&bridge_mutex);
        if (restart_requested) {
            restart_requested = false;
            stop_requested = false;
            pthread_mutex_unlock(&bridge_mutex);
            fprintf(stderr, "airplay_bridge: restarting in place (%llu bytes read so far)\n",
                    (unsigned long long) total_bytes_read);
            continue;
        }
        bridge_state = BRIDGE_STOPPED;
        pthread_mutex_unlock(&bridge_mutex);
        break;
    }

    fprintf(stderr, "airplay_bridge: stopped, %llu bytes read total\n", (unsigned long long) total_bytes_read);

    free(buf);
    /* Audio output is closed inside run_session() when session_active is true. */
    return NULL;
}
#endif

bool airplay_bridge_start(void) {
#ifndef HOST_BUILD
    pthread_mutex_lock(&bridge_mutex);
    if (bridge_state == BRIDGE_RUNNING) {
        pthread_mutex_unlock(&bridge_mutex);
        return true;
    }
    if (bridge_state == BRIDGE_STOPPING) {
        /* Tell stopping thread to restart itself rather than spawning a concurrent thread. */
        restart_requested = true;
        pthread_mutex_unlock(&bridge_mutex);
        return true;
    }
    bridge_state = BRIDGE_RUNNING;
    stop_requested = false;
    restart_requested = false;
    pthread_mutex_unlock(&bridge_mutex);

    pthread_t thread;
    if (pthread_create(&thread, NULL, bridge_thread_func, NULL) != 0) {
        /* Reset state if thread creation fails. */
        pthread_mutex_lock(&bridge_mutex);
        bridge_state = BRIDGE_STOPPED;
        pthread_mutex_unlock(&bridge_mutex);
        fprintf(stderr, "airplay_bridge: pthread_create failed -- AirPlay audio will not work this session\n");
        return false;
    }
    pthread_detach(thread);
    return true;
#else
    return true;
#endif
}

void airplay_bridge_stop(void) {
#ifndef HOST_BUILD
    pthread_mutex_lock(&bridge_mutex);
    if (bridge_state != BRIDGE_RUNNING) {
        /* Nothing to stop (already stopped, or a stop is already in
         * flight) -- also correctly absorbs a redundant stop() call
         * without clobbering a pending restart_requested. */
        pthread_mutex_unlock(&bridge_mutex);
        return;
    }
    bridge_state = BRIDGE_STOPPING;
    pthread_mutex_unlock(&bridge_mutex);

    stop_requested = true;

    /* The bridge releases the FIFO and output on its own thread. Local
     * playback waits asynchronously, with a two-second fallback. */
#endif
}

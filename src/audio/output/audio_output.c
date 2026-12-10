#include "audio_output.h"
#include "usb_dsd_output.h"
#include "../effects/peq.h"
#include "../../core/system/logging/debug_log.h"
#include "../../core/system/logging/db_log.h"
#include "../../core/time/monotonic.h"
#include "../../core/process/subprocess.h"
#include "../../hardware/device/headphone_status.h"
#include "../../network/bluetooth/control/bluetooth_control.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>

#include <tinyalsa/asoundlib.h>
#include <tinyalsa/mixer.h>
#include <sys/prctl.h>
#define ALSA_CARD 0
#define ALSA_DEVICE 0

static struct pcm * alsa_pcm = NULL;

/* The shared device handles have one logical producer at a time.  This gate
 * is held only for ownership bookkeeping; device I/O is never done under it. */
static pthread_mutex_t owner_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool owner_valid = false;
static pthread_t owner_thread;
static pthread_mutex_t config_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t state_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Playback health counters (see audio_output_diag_t). Written by the audio
 * thread, which is the only caller of the ALSA write wrappers, so a relaxed
 * load and store is enough. */
static atomic_uint diag_xruns_track, diag_xruns_session;
static atomic_uint diag_slowest_track_us, diag_slowest_session_us;
static atomic_bool diag_have_write_end;
/* The next write's underrun delta is not counted (skip, seek). */
static atomic_bool diag_absorb_xruns;
static atomic_uint diag_write_end_us;
static struct pcm * diag_pcm;
static unsigned int diag_pcm_xruns_seen;

static void diag_add(atomic_uint * counter, unsigned int add) {
    atomic_store_explicit(counter, atomic_load_explicit(counter, memory_order_relaxed) + add, memory_order_relaxed);
}

static void diag_max(atomic_uint * slot, unsigned int value) {
    if (value > atomic_load_explicit(slot, memory_order_relaxed)) atomic_store_explicit(slot, value, memory_order_relaxed);
}

void audio_output_diag_get(audio_output_diag_t * out) {
    out->xruns_track = atomic_load_explicit(&diag_xruns_track, memory_order_relaxed);
    out->xruns_session = atomic_load_explicit(&diag_xruns_session, memory_order_relaxed);
    out->slowest_us_track = atomic_load_explicit(&diag_slowest_track_us, memory_order_relaxed);
    out->slowest_us_session = atomic_load_explicit(&diag_slowest_session_us, memory_order_relaxed);
}

/* Finished tracks wait here for audio_output_diag_log_pending. Audio thread
 * only (push and log both run on it), so plain stores, no lock. When full the
 * oldest record is dropped. */
#define DIAG_RING_SIZE 64
typedef struct {
    char name[48];
    uint32_t rate, bits, xruns, slowest_ms;
} diag_track_record_t;
static diag_track_record_t diag_ring[DIAG_RING_SIZE];
static unsigned int diag_ring_head, diag_ring_count;
static diag_track_record_t diag_last_pushed;

void audio_output_diag_new_track(void) {
    atomic_store_explicit(&diag_xruns_track, 0, memory_order_relaxed);
    atomic_store_explicit(&diag_slowest_track_us, 0, memory_order_relaxed);
    memset(&diag_last_pushed, 0, sizeof(diag_last_pushed));
}

void audio_output_diag_push_track(const char * name, unsigned int rate, unsigned int bits) {
    diag_track_record_t r;
    r.xruns = atomic_load_explicit(&diag_xruns_track, memory_order_relaxed);
    r.slowest_ms = atomic_load_explicit(&diag_slowest_track_us, memory_order_relaxed) / 1000u;
    /* Nothing played, or nothing new since the last push of this track. */
    if ((r.xruns == 0 && r.slowest_ms == 0) ||
        (r.xruns == diag_last_pushed.xruns && r.slowest_ms == diag_last_pushed.slowest_ms)) return;
    diag_last_pushed.xruns = r.xruns;
    diag_last_pushed.slowest_ms = r.slowest_ms;
    r.rate = rate;
    r.bits = bits;
    size_t n = 0;
    for (; name && name[n] && n < sizeof(r.name) - 1; n++) r.name[n] = name[n];
    r.name[n] = '\0';
    unsigned int slot;
    if (diag_ring_count == DIAG_RING_SIZE) { /* drop the oldest */
        slot = diag_ring_head;
        diag_ring_head = (diag_ring_head + 1) % DIAG_RING_SIZE;
    } else {
        slot = (diag_ring_head + diag_ring_count++) % DIAG_RING_SIZE;
    }
    diag_ring[slot] = r;
}

/* Writes the pending records to the debug log. May block on the log, so call
 * it only with the device closed and no lock held. */
void audio_output_diag_log_pending(void) {
    audio_output_diag_t d;
    audio_output_diag_get(&d);
    while (diag_ring_count > 0) {
        const diag_track_record_t * r = &diag_ring[diag_ring_head];
        DB_LOG("audio", "playback %s %u Hz %u bit: underruns %u, slowest gap between writes %u ms (session: underruns %u, slowest %u ms)",
               r->name, r->rate, r->bits, r->xruns, r->slowest_ms, d.xruns_session, d.slowest_us_session / 1000u);
        diag_ring_head = (diag_ring_head + 1) % DIAG_RING_SIZE;
        diag_ring_count--;
    }
}

/* The stream is cut on purpose (skip, seek): the buffer may run dry while the
 * next decode starts. That is silence by design, not a dropout. */
void audio_output_diag_discontinuity(void) {
    atomic_store_explicit(&diag_have_write_end, false, memory_order_relaxed);
    atomic_store_explicit(&diag_absorb_xruns, true, memory_order_relaxed);
}

/* The one ALSA write: pcm_writei plus two clock reads and the atomic stores
 * above, no locks or syscalls beyond the clock. */
static int diag_pcm_writei(struct pcm * pcm, const void * buf, unsigned int frames) {
    uint32_t start_us = monotonic_us32();
    if (atomic_load_explicit(&diag_have_write_end, memory_order_relaxed)) {
        uint32_t gap_us = start_us - atomic_load_explicit(&diag_write_end_us, memory_order_relaxed);
        diag_max(&diag_slowest_track_us, gap_us);
        diag_max(&diag_slowest_session_us, gap_us);
    }
    int ret = pcm_writei(pcm, buf, frames);
    atomic_store_explicit(&diag_write_end_us, monotonic_us32(), memory_order_relaxed);
    atomic_store_explicit(&diag_have_write_end, true, memory_order_relaxed);
    unsigned int xruns = pcm_get_xruns(pcm);
    if (pcm != diag_pcm || xruns < diag_pcm_xruns_seen) {
        diag_pcm = pcm;
        diag_pcm_xruns_seen = 0;
    }
    if (xruns != diag_pcm_xruns_seen) {
        if (!atomic_load_explicit(&diag_absorb_xruns, memory_order_relaxed)) {
            diag_add(&diag_xruns_track, xruns - diag_pcm_xruns_seen);
            diag_add(&diag_xruns_session, xruns - diag_pcm_xruns_seen);
        }
        diag_pcm_xruns_seen = xruns;
    }
    atomic_store_explicit(&diag_absorb_xruns, false, memory_order_relaxed);
    return ret;
}

static bool caller_owns_output(void) {
    bool owns;
    pthread_mutex_lock(&owner_mutex);
    owns = owner_valid && pthread_equal(owner_thread, pthread_self());
    pthread_mutex_unlock(&owner_mutex);
    return owns;
}

/* Three possible output targets: local (ALSA), Bluetooth (bluealsa/aplay),
 * and USB DAC (handled by usb_dac_bridge.c). A tri-state enum rather than
 * multiple bools, since exactly one target is active at any time. */
typedef enum {
    OUTPUT_TARGET_LOCAL = 0,
    OUTPUT_TARGET_BT,
    OUTPUT_TARGET_USB,
} output_target_t;

/* requested_target is set from the GUI thread (poll_refresh_bt_icon() ->
 * audio_set_bt_output()/usb_dac_bridge_set_bt_output(), or the USB Audio
 * Output poll -> audio_output_set_usb_requested()); active_target records
 * which output audio_output_ensure() actually has open right now, so a
 * mismatch between the two (checked in audio_output_ensure(), same place a
 * sample-rate change is checked) is what triggers a reopen -- same lazy,
 * only-reopen-when-something-actually-changed shape the rate/channel check
 * already had, just with one more axis. tinyalsa itself only ever talks to
 * numbered hw: cards, so both Bluetooth and USB are a completely separate
 * mechanism from local playback: pipe raw PCM into `aplay -D <target>`,
 * letting the real ALSA library (which aplay is linked against, unlike
 * this app) resolve the target through its own plugin system -- for
 * Bluetooth, "bluealsa" through /etc/alsa/conf.d/20-bluealsa.conf
 * (confirmed by reading that file directly: `pcm.bluealsa` is already
 * `type plug` wrapping the raw bluealsa ioplug with `device
 * 00:00:00:00:00:00`, BlueALSA's own "most recently connected device"
 * default, and `profile a2dp`, so no MAC address bookkeeping is needed
 * here); for USB, a resolved `plughw:<card>,0` string from usb_audio_
 * output.c (also "plug"-wrapped, same reasoning: an arbitrary external DAC
 * isn't guaranteed to natively support whatever rate this app is decoding
 * at). Either way the "plug" wrapper transparently handles the caller's
 * sample rate without this code needing its own resampler. */
static output_target_t requested_target = OUTPUT_TARGET_LOCAL;
static output_target_t active_target = OUTPUT_TARGET_LOCAL;
static pid_t bt_aplay_pid = -1;
static int bt_aplay_fd = -1;
static pid_t usb_aplay_pid = -1;
static int usb_aplay_fd = -1;
static char usb_alsa_device[32] = "";
static char active_usb_device[32] = "";
static usb_dsd_output_t *usb_dsd = NULL;
static int requested_usb_dsd_mode, active_usb_dsd_mode;
static unsigned usb_dsd_refused_rate; /* config_mutex; reset on device/mode change */
static unsigned usb_native_refused_rate; /* config_mutex; native may fail while DoP works */

static unsigned int device_channels = 0;
static unsigned int device_sample_rate = 0;

/* Which ALSA tuning the CURRENTLY OPEN OUTPUT_TARGET_LOCAL device actually
 * used -- set by open_device() below, read by audio_output_ensure() so a
 * mode change (same channels/rate, different low_latency) is recognized as
 * needing a reopen instead of silently keeping whatever was already open.
 * Meaningless for BT or USB (aplay's own ALSA config, not this one). */
static bool active_low_latency = false;

/* Which ALSA format the CURRENTLY OPEN device actually used (meaningful
 * across LOCAL, USB, and BT targets). Set by open_device() below, read by
 * audio_output_ensure() to detect format changes needing a reopen, and by
 * audio_output_is_s24_active() to verify if S24_LE was actually achieved. */
static enum pcm_format active_format = PCM_FORMAT_S16_LE;

/* True while the open local device carries DoP (native DSD) with the codec's
 * DOP_EN switch on. Written under state_mutex like active_format. */
static bool active_dop = false;

/* Record of an observed hw_params rejection of PCM_FORMAT_S24_LE at a
 * specific (channels, sample_rate) -- set only inside open_device()'s
 * S16_LE fallback below. Exists so a real, reproducible rejection (S24_LE
 * period_size/period_count are explicitly unvalidated -- see open_device()'s
 * own TODO) doesn't get re-attempted on every single chunk of the same
 * track: without this, audio_output_ensure()'s format-mismatch check below
 * would see "S24_LE requested, S16_LE active" as a change worth reopening
 * for on every call, driving a close+reopen+fail+fallback cycle every chunk
 * for the rest of the track instead of settling once.
 *
 * Deliberately NOT permanent for the process's whole lifetime, though: a
 * single pcm_open() failure isn't necessarily a hardware fact -- it could be
 * transient (brief resource contention, a momentarily-busy device) rather
 * than "this config never works." Caching it forever would silently
 * downgrade every later track at this same (channels, rate) to S16_LE for
 * the rest of the session even after whatever caused the one failure has
 * long since cleared. audio_output_reset_s24_probe() clears this, called
 * once per NEW track becoming current (see its own doc comment and callers)
 * -- frequent enough that a real, reproducible hardware limitation still
 * gets caught again almost immediately (so the per-chunk thrashing this
 * exists to prevent stays prevented within any one track), infrequent
 * enough (once per track, not once per chunk) that a transient failure only
 * costs one extra failed pcm_open() attempt before the next track gets a
 * clean shot at S24_LE again. */
static bool s24_unsupported_known = false;
static unsigned int s24_unsupported_channels = 0;
static unsigned int s24_unsupported_rate = 0;

/* aplay's raw-PCM mode needs the format spelled out on the command line --
 * unlike a .wav it's reading straight off a pipe with no header to sniff
 * rate/channels/format from. `-D <device>` resolves through the real ALSA
 * library's plugin system (see requested_target's own doc comment above)
 * rather than tinyalsa, which is what makes either of these reachable at
 * all. Shared by Bluetooth and USB targets, with a Bluetooth-specific
 * period duration to keep resampling ratios simple. */
static bool spawn_aplay(const char * device, unsigned int channels, unsigned int sample_rate,
                         enum pcm_format format, bool bluetooth, pid_t * out_pid, int * out_fd) {
    char rate_str[16], channels_str[8];
    snprintf(rate_str, sizeof(rate_str), "%u", sample_rate);
    snprintf(channels_str, sizeof(channels_str), "%u", channels);

    const char * format_str = (format == PCM_FORMAT_S24_LE) ? "S24_LE" : "S16_LE";

    /* 100 ms gives integral periods at 44.1/48 kHz and their multiples.
     * The default 125 ms rounds 44.1 kHz to 5512 frames; Speex derives its
     * ratio from those period sizes, inflating the full coefficient table. */
    char * argv[] = { (char *) "aplay", (char *) "-q", (char *) "-D", (char *) device,
                       (char *) "-t", (char *) "raw", (char *) "-f", (char *) format_str,
                       (char *) "-r", rate_str, (char *) "-c", channels_str,
                       bluetooth ? (char *) "--period-time=100000" : NULL, NULL };
    if (!subprocess_popen_stdin(argv, out_pid, out_fd)) {
        DBG_LOG("audio_output: failed to spawn aplay for '%s' output\n", device);
        return false;
    }
    /* It feeds the device, so it runs where the audio thread ran before it
     * went real-time; the thread's children start at nice 0 (RESET_ON_FORK). */
    (void) setpriority(PRIO_PROCESS, (id_t) *out_pid, -15);
    int flags = fcntl(*out_fd, F_GETFL, 0);
    if (flags < 0 || fcntl(*out_fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        subprocess_terminate(*out_pid);
        close(*out_fd);
        *out_pid = -1;
        *out_fd = -1;
        DBG_LOG("audio_output: failed to set aplay pipe non-blocking for '%s' output\n", device);
        return false;
    }
    return true;
}

static struct mixer * get_alsa_mixer(void);

/* Preferences never change a running codec. Supported Cirrus drivers cache
 * these controls while powered down and restore them in their next prepare. */
static int requested_dac_filter;
static bool requested_dac_nos;
static bool requested_dac_dre = true;
/* The module replays its cached table on every prepare. Avoid repeating
 * unchanged controls: the R3 Pro II NOS callback busy-waits for 150 ms. */
static bool dac_preferences_written;
static int written_dac_filter;
static bool written_dac_nos;
static bool written_dac_dre;

void audio_output_set_dac_preferences(int filter, bool nos, bool dre) {
    pthread_mutex_lock(&config_mutex);
    requested_dac_filter = filter >= 0 && filter <= 3 ? filter : 0;
    requested_dac_nos = nos;
    requested_dac_dre = dre;
    pthread_mutex_unlock(&config_mutex);
}

bool audio_output_dac_nos_supported(void) {
#if (defined(BOARD_R1) || defined(BOARD_R3PROII)) && !defined(HOST_BUILD)
    struct mixer * mixer = get_alsa_mixer();
    return mixer && mixer_get_ctl_by_name(mixer, "NOS_EN");
#else
    return false;
#endif
}

static bool dac_controls_present(void) {
#if (defined(BOARD_R1) || defined(BOARD_R3PROII)) && !defined(HOST_BUILD)
    struct mixer * mixer = get_alsa_mixer();
    return mixer && mixer_get_ctl_by_name(mixer, "Digital Filter") &&
           audio_output_dac_nos_supported();
#elif defined(BOARD_R3II_2025) && !defined(HOST_BUILD)
    struct mixer * mixer = get_alsa_mixer();
    return mixer && mixer_get_ctl_by_name(mixer, "Digital Filter");
#else
    return false;
#endif
}

/* The 2025 codec takes 6 for its linear phase filter and treats any other
 * value as the default apodizing one, matching the stock HiBy firmware. */
static int dac_filter_value(int filter) {
#if defined(BOARD_R3II_2025)
    return filter == 1 ? 6 : 0;
#else
    return filter;
#endif
}

bool audio_output_dac_dre_supported(void) {
#if defined(BOARD_R3PROII) && !defined(HOST_BUILD)
    struct mixer * mixer = get_alsa_mixer();
    return dac_controls_present() && mixer && mixer_get_ctl_by_name(mixer, "DRE_EN");
#else
    return false;
#endif
}

bool audio_output_dac_controls_supported(void) {
    /* Hardware capability, independent of the currently selected route.
     * These preferences are applied only by the local open branch. */
    return dac_controls_present();
}

static void apply_dac_preferences(bool dop) {
    if (!dac_controls_present()) return;
    pthread_mutex_lock(&config_mutex);
    int filter = dac_filter_value(requested_dac_filter);
    bool nos = requested_dac_nos && !dop && audio_output_dac_nos_supported();
    bool dre = requested_dac_dre;
    pthread_mutex_unlock(&config_mutex);
    if (dac_preferences_written && filter == written_dac_filter &&
        nos == written_dac_nos && dre == written_dac_dre) return;
    struct mixer * mixer = get_alsa_mixer();
    /* Ordering preserves the stored filter when leaving NOS. Do not trust
     * the driver's dummy getters. Its saved table survives power cycles. */
    int filter_result = mixer_ctl_set_value(mixer_get_ctl_by_name(mixer, "Digital Filter"), 0, filter);
    int nos_result = 0;
    if (audio_output_dac_nos_supported())
        nos_result = mixer_ctl_set_value(mixer_get_ctl_by_name(mixer, "NOS_EN"), 0, nos ? 1 : 0);
    /* R3 Pro II's dual codec applies this to both chips and replays the
     * cached DRE setting during prepare for PCM and DSD alike. */
    int dre_result = 0;
    if (audio_output_dac_dre_supported())
        dre_result = mixer_ctl_set_value(mixer_get_ctl_by_name(mixer, "DRE_EN"), 0, dre ? 1 : 0);
    dac_preferences_written = filter_result == 0 && nos_result == 0 && dre_result == 0;
    if (dac_preferences_written) {
        written_dac_filter = filter;
        written_dac_nos = nos;
        written_dac_dre = dre;
    } else {
        DBG_LOG("audio_output: failed to apply DAC preferences; retry on next open\n");
    }
}

/* The codec's DoP switch. It must be set while no stream is running: on for
 * a DoP stream before its first write (before hw_params on R3 II 2025), off
 * again before any PCM stream opens, or the DAC reads PCM as DSD (noise).
 * The control reads back 0
 * whatever was written, so the last value written is tracked here instead;
 * -1 forces the first write, which also clears a switch left on by a
 * crashed process. Written only by the output owner thread; atomic because
 * the volume path also reads it to apply the DSD gain. */
static _Atomic int dop_switch_written = -1;

static bool refresh_hw_volume(void);

/* A DoP rate the DAC refused (hw_params or the switch), so later tracks at
 * that rate are converted without another failed open. Owner thread only. */
static unsigned int dop_refused_rate = 0;

static bool set_dop_switch(bool on) {
    if (dop_switch_written == (on ? 1 : 0)) return true;
    struct mixer * mixer = get_alsa_mixer();
    if (!mixer) return false; /* unknown, not absent: the switch may still be on */
    struct mixer_ctl * ctl = mixer_get_ctl_by_name(mixer, "DOP_EN");
    if (!ctl) {
        /* A card without the switch is never in DoP mode. */
        if (on) return false;
        dop_switch_written = 0;
        return true;
    }
    if (mixer_ctl_set_value(ctl, 0, on ? 1 : 0) != 0) {
        DBG_LOG("audio_output: failed to set DOP_EN=%d\n", on ? 1 : 0);
        return false;
    }
    dop_switch_written = on ? 1 : 0;
    /* Raise (or restore) the DAC level before any stream data flows. */
    refresh_hw_volume();
    return true;
}

static void close_bt_device(void) {
    if (bt_aplay_pid < 0) return;
    subprocess_terminate(bt_aplay_pid);
    close(bt_aplay_fd);
    bt_aplay_pid = -1;
    bt_aplay_fd = -1;
}

static void close_usb_device(void) {
    pthread_mutex_lock(&state_mutex);
    usb_dsd_output_t *direct = usb_dsd;
    usb_dsd = NULL;
    pthread_mutex_unlock(&state_mutex);
    usb_dsd_output_close(direct);
    if (usb_aplay_pid < 0) return;
    subprocess_terminate(usb_aplay_pid);
    close(usb_aplay_fd);
    usb_aplay_pid = -1;
    usb_aplay_fd = -1;
}

static usb_dsd_output_t * open_usb_passthrough(unsigned card, unsigned device, unsigned channels,
                                                unsigned sample_rate, const char *usb_device, int usb_mode) {
    usb_dsd_output_t *direct = NULL;
    pthread_mutex_lock(&config_mutex);
    bool native_refused = sample_rate == usb_native_refused_rate;
    bool try_native = usb_mode == 1 && !native_refused;
    pthread_mutex_unlock(&config_mutex);
    if (try_native) {
        direct = usb_dsd_output_open(card, device, true, channels, sample_rate);
        if (!direct) {
            pthread_mutex_lock(&config_mutex);
            if (requested_target == OUTPUT_TARGET_USB && requested_usb_dsd_mode == usb_mode &&
                !strcmp(usb_alsa_device, usb_device)) usb_native_refused_rate = sample_rate;
            pthread_mutex_unlock(&config_mutex);
            DBG_LOG("usb_dsd: native DSD refused at DoP-rate=%u; trying DoP\n", sample_rate);
        }
    }
    if (usb_mode == 1 && native_refused)
        DBG_LOG("usb_dsd: native DSD refusal cached at DoP-rate=%u; trying DoP\n", sample_rate);
    if (!direct) direct = usb_dsd_output_open(card, device, false, channels, sample_rate);
    if (!direct) {
        DBG_LOG("usb_dsd: DoP refused at rate=%u; falling back to PCM conversion\n", sample_rate);
        pthread_mutex_lock(&config_mutex);
        if (requested_target == OUTPUT_TARGET_USB && requested_usb_dsd_mode == usb_mode &&
            !strcmp(usb_alsa_device, usb_device)) usb_dsd_refused_rate = sample_rate;
        pthread_mutex_unlock(&config_mutex);
        return NULL;
    }
    return direct;
}

static struct pcm * open_local_pcm(struct pcm_config * config) {
    struct pcm * pcm = pcm_open(ALSA_CARD, ALSA_DEVICE, PCM_OUT, config);
    if ((!pcm || !pcm_is_ready(pcm)) && config->period_size == 16384) {
        if (pcm) pcm_close(pcm);
        /* Other boards may reject the larger buffer verified on the R1. */
        config->period_size = 8192;
        config->start_threshold = config->period_size * config->period_count;
        config->stop_threshold = config->period_size * config->period_count;
        pcm = pcm_open(ALSA_CARD, ALSA_DEVICE, PCM_OUT, config);
    }
    return pcm;
}

static bool open_device(unsigned int channels, unsigned int sample_rate, bool low_latency, bool want_s24,
                        bool dop, output_target_t target, const char * usb_device, int usb_mode) {
    if (target == OUTPUT_TARGET_USB) {
        enum pcm_format format = want_s24 ? PCM_FORMAT_S24_LE : PCM_FORMAT_S16_LE;
        usb_dsd_output_t *direct = NULL;
        if (dop) {
            unsigned card, device; char extra;
            if (!usb_mode || sscanf(usb_device, "plughw:%u,%u%c", &card, &device, &extra) != 2)
                return false;
            direct = open_usb_passthrough(card, device, channels, sample_rate, usb_device, usb_mode);
            if (!direct) return false;
        } else {
            DBG_LOG("usb_dsd: USB PCM requested device=%s channels=%u rate=%u bits=%u\n",
                    usb_device, channels, sample_rate, want_s24 ? 24u : 16u);
            if (!spawn_aplay(usb_device, channels, sample_rate, format, false,
                             &usb_aplay_pid, &usb_aplay_fd)) return false;
        }
        pthread_mutex_lock(&state_mutex);
        usb_dsd = direct;
        active_usb_dsd_mode = usb_mode;
        snprintf(active_usb_device, sizeof(active_usb_device), "%s", usb_device);
        active_dop = dop;
        active_target = OUTPUT_TARGET_USB;
        active_format = format;
        pthread_mutex_unlock(&state_mutex);
    } else if (target == OUTPUT_TARGET_BT) {
        if (dop) return false;
        if (!bt_control_prepare_source_volume()) return false;
        /* Prefer the rate-pinned PCM so ALSA converts this track to whatever
         * the transport negotiated. Opening BlueALSA at the track's own rate
         * makes it recreate the A2DP transport, dropping the accessory. */
        char bt_pcm[64];
        const char * bt_device = bt_control_prepare_playback_pcm(sample_rate, bt_pcm, sizeof(bt_pcm))
            ? bt_pcm : bt_control_get_playback_pcm();
        /* A stable wide pipe avoids reopening BlueALSA at mixed-depth track
         * boundaries; narrow writes are widened below before reaching it. */
        enum pcm_format format = PCM_FORMAT_S24_LE;
        if (!spawn_aplay(bt_device, channels, sample_rate, format, true, &bt_aplay_pid, &bt_aplay_fd)) return false;
        pthread_mutex_lock(&state_mutex);
        active_target = OUTPUT_TARGET_BT;
        active_format = format;
        pthread_mutex_unlock(&state_mutex);
    } else {
        if (dop && sample_rate > 384000) return false;
        apply_dac_preferences(dop);
        /* A PCM stream must never start with the DAC still in DoP mode; a
         * failed clear is retried by the caller's next open. */
        if (!dop && !set_dop_switch(false)) return false;
        /* A restore that failed earlier is retried before PCM starts. */
        if (!dop && !refresh_hw_volume()) return false;
        struct pcm_config config;
        memset(&config, 0, sizeof(config));
        config.channels = channels;
        config.rate = sample_rate;
        config.format = (want_s24 || dop) ? PCM_FORMAT_S24_LE : PCM_FORMAT_S16_LE;
        pthread_mutex_lock(&state_mutex);
        active_format = config.format;
        pthread_mutex_unlock(&state_mutex);
        active_low_latency = low_latency;
        if (low_latency) {
            /* Low-latency buffer tuning for live sources (USB DAC, AirPlay):
             * 4 periods of 512 frames up to 48 kHz and 1024 above, about
             * 46 ms at 44.1 kHz and 21 ms at 192 kHz. 512 passed the
             * hardware sweep. */
            config.period_size = sample_rate <= 48000 ? 512 : 1024;
            config.period_count = 4;
        } else {
            /* Standard buffer tuning targets a constant ~170-190ms of
             * underrun tolerance regardless of sample rate, not a constant
             * frame count. period_size was previously a flat 2048 frames at
             * every rate -- ~186ms at 44.1kHz, but only ~85ms at 96kHz and
             * ~43ms at 192kHz, since a fixed frame count covers proportionally
             * less wall-clock time as the rate rises. That halved-or-worse
             * buffer margin at high sample rates was the primary suspect in a
             * real user report of stutter on 24-bit/96kHz FLAC (investigated
             * with Codex/Grok/Gemini -- all three independently converged on
             * this as the dominant cause; see local/notes/development/ISSUES.md).
             *
             * period_count=4 is a hardware-validated constant, not a free
             * variable: tools/s24_hw_params_probe.c swept period_count in
             * {2,3,4} at period_size in {512,1024,2048,4096,8192} across
             * every standard rate 44.1kHz-384kHz and both S16_LE/S24_LE on a
             * real R1 -- period_count 2 and 3 failed hw_params (EINVAL) in
             * every single case; only 4 ever worked. Only period_size is
             * scaled here. Above 192kHz, 16384 x 4 was verified on the R1;
             * other boards fall back to 8192 if the larger buffer fails. */
            if (sample_rate <= 48000) {
                config.period_size = 2048;  /* ~186ms @ 44.1kHz, ~171ms @ 48kHz */
            } else if (sample_rate <= 96000) {
                config.period_size = 4096;  /* ~171ms @ 88.2/96kHz */
            } else if (sample_rate <= 192000) {
                config.period_size = 8192;  /* ~186ms @ 176.4kHz, ~171ms @ 192kHz */
            } else {
                config.period_size = 16384; /* ~186ms @ 352.8kHz, ~171ms @ 384kHz */
            }
            config.period_count = 4;
        }
        /* Explicit rather than left at the zeroed default -- matches
         * tinyalsa's own usual convention (full buffer size) rather than
         * relying on whatever the driver does with 0. */
        config.start_threshold = config.period_size * config.period_count;
        config.stop_threshold = config.period_size * config.period_count;

        /* The stock R3 II 2025 card consumes DOP_EN during hw_params, so
         * arm DoP before pcm_open() negotiates the stream. Other boards keep
         * the existing post-open path. */
#if defined(BOARD_R3II_2025) && !defined(HOST_BUILD)
        if (dop && !set_dop_switch(true)) {
            dop_refused_rate = sample_rate;
            return false;
        }
#endif
        alsa_pcm = open_local_pcm(&config);
        if (!alsa_pcm || !pcm_is_ready(alsa_pcm)) {
            DBG_LOG("audio_output: pcm_open failed (format=%d): %s\n", (int) config.format,
                    alsa_pcm ? pcm_get_error(alsa_pcm) : "unknown");
            if (alsa_pcm) pcm_close(alsa_pcm);
            alsa_pcm = NULL;
            /* DoP has no narrower fallback: 16 bits cannot hold a marker
             * and 16 DSD bits. The caller falls back to PCM conversion. */
            if (dop) {
                dop_refused_rate = sample_rate;
#if defined(BOARD_R3II_2025) && !defined(HOST_BUILD)
                /* Clear the mode flag for the next PCM hw_params. A failed
                 * clear is retried before the next PCM open. */
                (void) set_dop_switch(false);
#endif
            }
            if (!want_s24 || dop) return false;
            /* Fall back to S16_LE if S24_LE hw_params negotiation fails, and record
             * the unsupported format so subsequent chunks do not re-probe. */
            DBG_LOG("audio_output: S24_LE open failed, falling back to S16_LE\n");
            pthread_mutex_lock(&state_mutex);
            s24_unsupported_known = true;
            s24_unsupported_channels = channels;
            s24_unsupported_rate = sample_rate;
            pthread_mutex_unlock(&state_mutex);
            config.format = PCM_FORMAT_S16_LE;
            pthread_mutex_lock(&state_mutex);
            active_format = config.format;
            pthread_mutex_unlock(&state_mutex);
            alsa_pcm = open_local_pcm(&config);
            if (!alsa_pcm || !pcm_is_ready(alsa_pcm)) {
                DBG_LOG("audio_output: S16_LE fallback also failed: %s\n",
                        alsa_pcm ? pcm_get_error(alsa_pcm) : "unknown");
                if (alsa_pcm) pcm_close(alsa_pcm);
                alsa_pcm = NULL;
                return false;
            }
        }
        /* On other boards the stream is open but not yet prepared (that
         * happens on the first write), so the codec picks up the switch here.
         * The R3 II 2025 write above already armed it before hw_params. */
        if (dop && !set_dop_switch(true)) {
            dop_refused_rate = sample_rate;
            pcm_close(alsa_pcm);
            alsa_pcm = NULL;
            pthread_mutex_lock(&state_mutex);
            active_format = PCM_FORMAT_S16_LE;
            pthread_mutex_unlock(&state_mutex);
            return false;
        }
        pthread_mutex_lock(&state_mutex);
        active_target = OUTPUT_TARGET_LOCAL;
        active_dop = dop;
        pthread_mutex_unlock(&state_mutex);
    }
    pthread_mutex_lock(&state_mutex);
    device_channels = channels;
    device_sample_rate = sample_rate;
    pthread_mutex_unlock(&state_mutex);
    return true;
}

static void close_device_state(void) {
    pthread_mutex_lock(&state_mutex);
    output_target_t target = active_target;
    struct pcm * pcm = alsa_pcm;
    alsa_pcm = NULL;
    pthread_mutex_unlock(&state_mutex);
    if (target == OUTPUT_TARGET_BT) close_bt_device();
    if (target == OUTPUT_TARGET_USB) close_usb_device();
    if (pcm) pcm_close(pcm);
    /* The idle time until the next write is not decode time. */
    atomic_store_explicit(&diag_have_write_end, false, memory_order_relaxed);
    /* Back to PCM as soon as the DoP stream is gone. */
    if (dop_switch_written == 1) (void) set_dop_switch(false);
    pthread_mutex_lock(&state_mutex);
    active_target = OUTPUT_TARGET_LOCAL; /* only open_device() above was ever setting this to BT/USB, never this side */
    active_format = PCM_FORMAT_S16_LE;
    active_dop = false;
    device_channels = 0;
    device_sample_rate = 0;
    pthread_mutex_unlock(&state_mutex);
}

void audio_output_close(void) {
    if (!caller_owns_output()) return;
    close_device_state();
    pthread_mutex_lock(&owner_mutex);
    owner_valid = false;
    pthread_mutex_unlock(&owner_mutex);
}

static bool ensure_output(unsigned int channels, unsigned int sample_rate, bool low_latency, bool want_s24,
                          bool dop) {
    /* Refuse before claiming output: pass-through must never reach a PCM pipe. */
    if (dop && !audio_output_dsd_passthrough_requested(sample_rate)) return false;

    pthread_mutex_lock(&owner_mutex);
    if (owner_valid) {
        bool same_owner = pthread_equal(owner_thread, pthread_self());
        pthread_mutex_unlock(&owner_mutex);
        if (!same_owner) return false;
    } else {
        owner_thread = pthread_self();
        owner_valid = true;
        pthread_mutex_unlock(&owner_mutex);
    }

    pthread_mutex_lock(&config_mutex);
    output_target_t target = requested_target;
    int usb_mode = requested_usb_dsd_mode;
    char usb_device[sizeof(usb_alsa_device)];
    memcpy(usb_device, usb_alsa_device, sizeof(usb_device));
    pthread_mutex_unlock(&config_mutex);

    /* Already know this exact (channels, rate) fails S24_LE hw_params
     * negotiation (open_device()'s fallback set this on a real failure) --
     * downgrading here, before the format-mismatch check below, keeps a
     * fallen-back-to-S16 device from being torn down and re-attempted at
     * S24_LE on every subsequent chunk of the same track. */
    pthread_mutex_lock(&state_mutex);
    bool s24_known = s24_unsupported_known &&
        s24_unsupported_channels == channels && s24_unsupported_rate == sample_rate;
    pthread_mutex_unlock(&state_mutex);
    if (target == OUTPUT_TARGET_LOCAL && want_s24 && s24_known && !dop) {
        want_s24 = false;
    }
    if (dop) {
        want_s24 = true;
        low_latency = false;
    }

    /* Check if aplay died unexpectedly (e.g. transport disconnect) to force
     * reopening even if the requested output target has not changed. */
    if (active_target == OUTPUT_TARGET_BT && bt_aplay_pid >= 0) {
        int status;
        if (waitpid(bt_aplay_pid, &status, WNOHANG) == bt_aplay_pid) {
            DBG_LOG("audio_output: Bluetooth aplay died unexpectedly, reopening\n");
            bt_aplay_pid = -1; /* already reaped above -- close_bt_device() below must not wait on it again */
            close(bt_aplay_fd);
            bt_aplay_fd = -1;
        }
    }
    if (active_target == OUTPUT_TARGET_USB && usb_aplay_pid >= 0) {
        int status;
        if (waitpid(usb_aplay_pid, &status, WNOHANG) == usb_aplay_pid) {
            DBG_LOG("audio_output: USB aplay died unexpectedly, reopening\n");
            usb_aplay_pid = -1; /* already reaped above -- close_usb_device() below must not wait on it again */
            close(usb_aplay_fd);
            usb_aplay_fd = -1;
        }
    }

    bool device_open = (alsa_pcm != NULL || usb_dsd != NULL || bt_aplay_pid >= 0 || usb_aplay_pid >= 0);
    if (device_open && active_target != target) device_open = false;
    if (device_open && target == OUTPUT_TARGET_USB &&
        (strcmp(active_usb_device, usb_device) || (dop && active_usb_dsd_mode != usb_mode)))
        device_open = false;
    /* All PCM targets have format options -- a format or mode mismatch
     * must force a reopen the same as a channel/rate change. */
    enum pcm_format requested_format = (target == OUTPUT_TARGET_BT || want_s24)
                                       ? PCM_FORMAT_S24_LE : PCM_FORMAT_S16_LE;
    if (device_open && active_format != requested_format) device_open = false;
    if (device_open && target == OUTPUT_TARGET_LOCAL && active_low_latency != low_latency) device_open = false;
    if (device_open && active_dop != dop) device_open = false;
    if (device_open && device_channels == channels && device_sample_rate == sample_rate) return true;
    close_device_state();
    bool opened = open_device(channels, sample_rate, low_latency, want_s24, dop, target, usb_device, usb_mode);
    if (!opened) {
        pthread_mutex_lock(&owner_mutex);
        owner_valid = false;
        pthread_mutex_unlock(&owner_mutex);
    }
    return opened;
}

bool audio_output_ensure(unsigned int channels, unsigned int sample_rate, bool low_latency, bool want_s24) {
    return ensure_output(channels, sample_rate, low_latency, want_s24, false);
}

bool audio_output_ensure_dop(unsigned int channels, unsigned int sample_rate) {
    return ensure_output(channels, sample_rate, false, true, true);
}

bool audio_output_is_dop_active(void) {
    pthread_mutex_lock(&state_mutex);
    bool active = active_dop && active_format == PCM_FORMAT_S24_LE &&
                  ((active_target == OUTPUT_TARGET_LOCAL && alsa_pcm) ||
                   (active_target == OUTPUT_TARGET_USB && usb_dsd));
    pthread_mutex_unlock(&state_mutex);
    return active;
}

bool audio_output_dop_rate_refused(unsigned int sample_rate) {
    return sample_rate == dop_refused_rate;
}

bool audio_output_dop_supported(void) {
    static int supported = -1; /* the card's controls never change */
    if (supported < 0) {
        struct mixer * mixer = get_alsa_mixer();
        if (!mixer) return false; /* unknown until the mixer opens */
        supported = mixer_get_ctl_by_name(mixer, "DOP_EN") ? 1 : 0;
    }
    return supported == 1;
}

static bool write_pipe_bounded(int fd, const char * p, size_t remaining, size_t frame_bytes, size_t * out_written_bytes) {
    size_t total_bytes = remaining;
    size_t chunk_cap = PIPE_BUF - (PIPE_BUF % frame_bytes);
    if (frame_bytes > PIPE_BUF) chunk_cap = frame_bytes;

    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += 2;

    while (remaining > 0) {
        size_t write_len = (remaining < chunk_cap) ? remaining : chunk_cap;
        ssize_t n = write(fd, p, write_len);
        if (n > 0) {
            p += n;
            remaining -= (size_t) n;
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            long long remaining_ms = (long long)(deadline.tv_sec - now.tv_sec) * 1000 + (deadline.tv_nsec - now.tv_nsec) / 1000000;
            if (remaining_ms <= 0) {
                errno = ETIMEDOUT;
                *out_written_bytes = total_bytes - remaining;
                return false;
            }
            struct pollfd pfd = { .fd = fd, .events = POLLOUT };
            int pr = poll(&pfd, 1, remaining_ms);
            if (pr == 0) {
                errno = ETIMEDOUT;
                *out_written_bytes = total_bytes - remaining;
                return false;
            }
            if (pr < 0 && errno == EINTR) {
                continue;
            }
            if (pr < 0) {
                *out_written_bytes = total_bytes - remaining;
                return false;
            }
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                errno = EPIPE;
                *out_written_bytes = total_bytes - remaining;
                return false;
            }
            if (pfd.revents & POLLOUT) {
                continue;
            }
        }
        *out_written_bytes = total_bytes - remaining;
        return false;
    }
    *out_written_bytes = total_bytes;
    return true;
}

bool audio_output_write(const int16_t * buf, uint64_t frames, unsigned int channels, uint64_t * out_frames_written) {
    if (out_frames_written) *out_frames_written = 0;
    if (!caller_owns_output()) return false;
    if (active_target == OUTPUT_TARGET_BT && audio_output_is_s24_active()) {
        int32_t wide[1024];
        if (!buf || !channels || channels > sizeof(wide) / sizeof(wide[0])) return false;
        uint64_t done = 0;
        while (done < frames) {
            uint64_t chunk = frames - done;
            size_t capacity = sizeof(wide) / sizeof(wide[0]) / channels;
            if (chunk > capacity) chunk = capacity;
            for (size_t i = 0; i < chunk * channels; i++)
                wide[i] = (int32_t)buf[done * channels + i] * 256;
            uint64_t written = 0;
            bool ok = audio_output_write_s24(wide, chunk, channels, &written);
            done += written;
            if (out_frames_written) *out_frames_written = done;
            if (!ok || written != chunk) return false;
        }
        return true;
    }
    if (audio_output_is_s24_active()) {
        DBG_LOG("audio_output: audio_output_write called while device is S24_LE (target=%d format=%d)\n",
                (int) active_target, (int) active_format);
        return false;
    }
    if (active_target == OUTPUT_TARGET_BT || active_target == OUTPUT_TARGET_USB) {
        int fd = (active_target == OUTPUT_TARGET_BT) ? bt_aplay_fd : usb_aplay_fd;
        if (fd < 0) {
            /* No pipe open -- pace so the caller's loop doesn't spin */
            unsigned int rate = device_sample_rate ? device_sample_rate : 44100;
            usleep((useconds_t) ((uint64_t) frames * 1000000ULL / rate));
            return false;
        }
        /* Pipe write: bounded, frame-safe. */
        const char * p = (const char *) buf;
        size_t frame_bytes = channels * sizeof(int16_t);
        size_t total_bytes = (size_t) frames * frame_bytes;
        size_t written_bytes = 0;
        
        if (!write_pipe_bounded(fd, p, total_bytes, frame_bytes, &written_bytes)) {
            int err = errno;
            if (out_frames_written) {
                *out_frames_written = written_bytes / frame_bytes;
            }
            
            output_target_t target = active_target;
            if (target == OUTPUT_TARGET_BT) {
                close_bt_device();
            } else if (target == OUTPUT_TARGET_USB) {
                close_usb_device();
            }
            
            if (err == ETIMEDOUT) {
                DBG_LOG("audio_output: BT/USB pipe write timed out after 2s, closing device (target=%d written=%" PRIu64 "/%" PRIu64 " frames)\n",
                        (int) target, out_frames_written ? *out_frames_written : UINT64_C(0), frames);
            } else {
                DBG_LOG("audio_output: pipe write failed (target=%d errno=%d written=%" PRIu64 "/%" PRIu64 " frames)\n",
                        (int) target, err, out_frames_written ? *out_frames_written : UINT64_C(0), frames);
            }
            return false;
        }
        if (out_frames_written) *out_frames_written = frames;
        return true;
    }

    if (alsa_pcm) {
        /* pcm_writei blocks until ALSA has room -- natural backpressure.
         * Verify the full frame count was accepted; a short or negative
         * return means the device had an error (underrun, hw reset, etc.) */
        int ret = diag_pcm_writei(alsa_pcm, buf, (unsigned int) frames);
        if (ret < 0 || (unsigned int) ret != (unsigned int) frames) {
            uint64_t written = (ret > 0) ? (uint64_t) ret : 0;
            if (out_frames_written) *out_frames_written = written;
            DBG_LOG("audio_output: pcm_writei returned %d (wanted %u written=%" PRIu64 "): %s\n",
                    ret, (unsigned int) frames, written,
                    ret < 0 ? pcm_get_error(alsa_pcm) : "short write");
            return false;
        }
        if (out_frames_written) *out_frames_written = frames;
        return true;
    }

    /* Nothing open -- pace so the caller cannot race ahead of real time,
     * then report failure so the caller knows frames were not delivered. */
    unsigned int rate = device_sample_rate ? device_sample_rate : 44100;
    usleep((useconds_t) ((uint64_t) frames * 1000000ULL / rate));
    return false;
}

bool audio_output_write_s24(const int32_t * buf, uint64_t frames, unsigned int channels, uint64_t * out_frames_written) {
    if (out_frames_written) *out_frames_written = 0;
    if (!caller_owns_output()) return false;
    /* Checking active_target alone is not enough: open_device()'s own S24_LE
     * hw_params fallback can leave active_target == OUTPUT_TARGET_LOCAL while
     * active_format == PCM_FORMAT_S16_LE. Handing this 32-bit-per-sample
     * buffer to a PCM handle actually configured for S16_LE (2 bytes/sample)
     * would not fail -- pcm_writei() sizes bytes from pcm->config.format, so
     * it would happily write frames*channels*2 bytes read from a buffer
     * meant to be read at 4 bytes/sample, i.e. real, silent sample
     * corruption reaching the DAC, not a clean error. audio_output_is_s24_
     * active() is the one true precondition for this function. */
    if (!audio_output_is_s24_active()) {
        DBG_LOG("audio_output: audio_output_write_s24 called while device is not S24_LE (target=%d format=%d)\n",
                (int) active_target, (int) active_format);
        return false;
    }

    if (active_target == OUTPUT_TARGET_USB && usb_dsd)
        return usb_dsd_output_write(usb_dsd, buf, frames, out_frames_written);

    if (active_target == OUTPUT_TARGET_BT || active_target == OUTPUT_TARGET_USB) {
        output_target_t target = active_target;
        int fd = target == OUTPUT_TARGET_BT ? bt_aplay_fd : usb_aplay_fd;
        if (fd < 0) {
            unsigned int rate = device_sample_rate ? device_sample_rate : 44100;
            usleep((useconds_t) ((uint64_t) frames * 1000000ULL / rate));
            return false;
        }
        const char * p = (const char *) buf;
        size_t frame_bytes = channels * sizeof(int32_t);
        size_t total_bytes = (size_t) frames * frame_bytes;
        size_t written_bytes = 0;
        
        if (!write_pipe_bounded(fd, p, total_bytes, frame_bytes, &written_bytes)) {
            int err = errno;
            if (out_frames_written) {
                *out_frames_written = written_bytes / frame_bytes;
            }
            if (target == OUTPUT_TARGET_BT) close_bt_device();
            else close_usb_device();
            if (err == ETIMEDOUT) {
                DBG_LOG("audio_output: BT/USB S24 pipe write timed out after 2s, closing device (written=%" PRIu64 "/%" PRIu64 " frames)\n",
                        out_frames_written ? *out_frames_written : UINT64_C(0), frames);
            } else {
                DBG_LOG("audio_output: BT/USB S24 pipe write failed (errno=%d written=%" PRIu64 "/%" PRIu64 " frames)\n",
                        err, out_frames_written ? *out_frames_written : UINT64_C(0), frames);
            }
            return false;
        }
        if (out_frames_written) *out_frames_written = frames;
        return true;
    }

    if (alsa_pcm) {
        /* pcm_writei blocks until ALSA has room -- natural backpressure.
         * tinyalsa sizes bytes per frame internally from pcm->config.format
         * (PCM_FORMAT_S24_LE -> 4 bytes per sample / 8 bytes per stereo frame). */
        int ret = diag_pcm_writei(alsa_pcm, buf, (unsigned int) frames);
        if (ret < 0 || (unsigned int) ret != (unsigned int) frames) {
            uint64_t written = (ret > 0) ? (uint64_t) ret : 0;
            if (out_frames_written) *out_frames_written = written;
            DBG_LOG("audio_output: s24 pcm_writei returned %d (wanted %u written=%" PRIu64 "): %s\n",
                    ret, (unsigned int) frames, written,
                    ret < 0 ? pcm_get_error(alsa_pcm) : "short write");
            return false;
        }
        if (out_frames_written) *out_frames_written = frames;
        return true;
    }

    unsigned int rate = device_sample_rate ? device_sample_rate : 44100;
    usleep((useconds_t) ((uint64_t) frames * 1000000ULL / rate));
    return false;
}

void audio_output_set_usb_dsd_mode(int mode) {
    pthread_mutex_lock(&config_mutex);
    mode = mode >= 0 && mode <= 2 ? mode : 0;
    if (requested_usb_dsd_mode != mode) {
        usb_dsd_refused_rate = 0;
        usb_native_refused_rate = 0;
    }
    requested_usb_dsd_mode = mode;
    pthread_mutex_unlock(&config_mutex);
}

bool audio_output_dsd_passthrough_requested(unsigned int rate) {
    if (peq_get_mono()) return false;
    pthread_mutex_lock(&config_mutex);
    output_target_t target = requested_target;
    bool usb_allowed = requested_usb_dsd_mode != 0 && rate != usb_dsd_refused_rate;
    pthread_mutex_unlock(&config_mutex);
    if (target == OUTPUT_TARGET_USB) return usb_allowed;
    return target == OUTPUT_TARGET_LOCAL && rate <= 384000 &&
           !audio_output_dop_rate_refused(rate) && audio_output_dop_supported();
}

bool audio_output_is_local_requested(void) {
    pthread_mutex_lock(&config_mutex);
    bool local = requested_target == OUTPUT_TARGET_LOCAL;
    pthread_mutex_unlock(&config_mutex);
    return local;
}

bool audio_output_is_bluetooth_requested(void) {
    pthread_mutex_lock(&config_mutex);
    bool bluetooth = requested_target == OUTPUT_TARGET_BT;
    pthread_mutex_unlock(&config_mutex);
    return bluetooth;
}

bool audio_output_supports_wide_path(void) {
    pthread_mutex_lock(&config_mutex);
    bool supports = (requested_target == OUTPUT_TARGET_LOCAL || requested_target == OUTPUT_TARGET_USB ||
                     requested_target == OUTPUT_TARGET_BT);
    pthread_mutex_unlock(&config_mutex);
    return supports;
}

void audio_output_get_info(audio_output_info_t * out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    pthread_mutex_lock(&config_mutex);
    out->requested_route = requested_target == OUTPUT_TARGET_BT ? AUDIO_OUTPUT_ROUTE_BLUETOOTH :
                           requested_target == OUTPUT_TARGET_USB ? AUDIO_OUTPUT_ROUTE_USB : AUDIO_OUTPUT_ROUTE_WIRED;
    pthread_mutex_unlock(&config_mutex);
    pthread_mutex_lock(&state_mutex);
    out->active = device_sample_rate != 0 && device_channels != 0;
    out->route = active_target == OUTPUT_TARGET_BT ? AUDIO_OUTPUT_ROUTE_BLUETOOTH :
                 active_target == OUTPUT_TARGET_USB ? AUDIO_OUTPUT_ROUTE_USB : AUDIO_OUTPUT_ROUTE_WIRED;
    if (out->active) {
        out->sample_rate = device_sample_rate;
        out->channels = device_channels;
        out->bit_depth = active_format == PCM_FORMAT_S24_LE ? 24 : 16;
        out->native_dsd = usb_dsd && usb_dsd_output_is_native(usb_dsd);
        out->dop = active_dop && !out->native_dsd;
        out->hardware_format_known = active_target == OUTPUT_TARGET_LOCAL || usb_dsd != NULL;
        if (usb_dsd) {
            out->sample_rate = usb_dsd_output_hardware_rate(usb_dsd);
            out->bit_depth = usb_dsd_output_hardware_bits(usb_dsd);
        }
    }
    pthread_mutex_unlock(&state_mutex);
}

bool audio_output_is_s24_active(void) {
    pthread_mutex_lock(&state_mutex);
    bool active = (active_target == OUTPUT_TARGET_LOCAL || active_target == OUTPUT_TARGET_USB ||
                   active_target == OUTPUT_TARGET_BT) && active_format == PCM_FORMAT_S24_LE;
    pthread_mutex_unlock(&state_mutex);
    return active;
}

void audio_output_reset_s24_probe(void) {
    pthread_mutex_lock(&state_mutex);
    s24_unsupported_known = false;
    pthread_mutex_unlock(&state_mutex);
}


/* USB takes priority over Bluetooth if both are somehow requested at once
 * (see audio_output.h's own doc comment on audio_output_set_usb_requested())
 * -- computed fresh from both callers' last-known request rather than
 * tracking a single requested_target directly, so either caller can flip
 * its own flag independently without needing to know about the other's
 * current state. */
static bool bt_requested = false;
static bool usb_requested = false;

static void recompute_requested_target(void) {
    requested_target = usb_requested ? OUTPUT_TARGET_USB : (bt_requested ? OUTPUT_TARGET_BT : OUTPUT_TARGET_LOCAL);
}

void audio_output_set_bt_requested(bool requested) {
    pthread_mutex_lock(&config_mutex);
    bt_requested = requested;
    recompute_requested_target();
    pthread_mutex_unlock(&config_mutex);
}

void audio_output_set_usb_requested(bool requested, const char * alsa_device) {
    pthread_mutex_lock(&config_mutex);
    if (usb_requested != requested || (requested && strcmp(usb_alsa_device, alsa_device))) {
        usb_dsd_refused_rate = 0;
        usb_native_refused_rate = 0;
    }
    usb_requested = requested;
    if (requested) snprintf(usb_alsa_device, sizeof(usb_alsa_device), "%s", alsa_device);
    recompute_requested_target();
    pthread_mutex_unlock(&config_mutex);
}

/* Lazily opened, never closed -- lives for the process's lifetime, same as
 * every other singleton hardware handle in this codebase (e.g. the
 * backlight sysfs fd). The mixer belongs to the card, not to whatever PCM
 * stream is currently open, so it deliberately isn't tied to
 * open_device()/audio_output_close()'s own lifecycle. */
static struct mixer * alsa_mixer = NULL;
static pthread_mutex_t alsa_mixer_mutex = PTHREAD_MUTEX_INITIALIZER;

/* The volume worker and the output owner both use the mixer. */
static struct mixer * get_alsa_mixer(void) {
    pthread_mutex_lock(&alsa_mixer_mutex);
    if (!alsa_mixer) alsa_mixer = mixer_open(ALSA_CARD);
    struct mixer * mixer = alsa_mixer;
    pthread_mutex_unlock(&alsa_mixer_mutex);
    return mixer;
}

/* All of this is under hw_volume_mutex: the volume worker and the output
 * owner (DoP switch edges) both write the hardware volume. */
static pthread_mutex_t hw_volume_mutex = PTHREAD_MUTEX_INITIALIZER;
static int requested_raw_left = INT_MIN; /* what the volume path asked for */
static int requested_raw_right = INT_MIN;
static int dsd_gain_steps; /* raw steps removed while DoP is on */

/* The stock firmware's DSD gain: lower the attenuation while DoP plays,
 * never past the loudest step and never on the mute value. */
static int gained_raw(int raw) {
    if (raw >= HW_VOLUME_MAX_RAW || dop_switch_written != 1) return raw;
    return raw > dsd_gain_steps ? raw - dsd_gain_steps : 0;
}

/* Writes the requested volume (with gain) unless it is already in place.
 * True when the DAC holds the desired value afterwards (a control the card
 * lacks counts as nothing to write). Call with hw_volume_mutex held. */
static bool write_hw_volume_locked(void) {
    static struct mixer_ctl * left_ctl = NULL;
    static struct mixer_ctl * right_ctl = NULL;
    static int last_left = INT_MIN;
    static int last_right = INT_MIN;
    if (requested_raw_left == INT_MIN) return true;
    int raw_left = gained_raw(requested_raw_left);
    int raw_right = gained_raw(requested_raw_right);

    if (raw_left == last_left && raw_right == last_right) return true;

    struct mixer * mixer = get_alsa_mixer();
    if (!mixer) return false;
    if (!left_ctl) left_ctl = mixer_get_ctl_by_name(mixer, "Left Playback Volume");
    if (!right_ctl) right_ctl = mixer_get_ctl_by_name(mixer, "Right Playback Volume");
    if (left_ctl && raw_left != last_left && mixer_ctl_set_value(left_ctl, 0, raw_left) == 0)
        last_left = raw_left;
    if (right_ctl && raw_right != last_right && mixer_ctl_set_value(right_ctl, 0, raw_right) == 0)
        last_right = raw_right;
    return (!left_ctl || last_left == raw_left) && (!right_ctl || last_right == raw_right);
}

static void audio_output_set_hw_volume_raw(int raw_left, int raw_right) {
    pthread_mutex_lock(&hw_volume_mutex);
    requested_raw_left = raw_left;
    requested_raw_right = raw_right;
    write_hw_volume_locked();
    pthread_mutex_unlock(&hw_volume_mutex);
}

/* Makes the DAC hold the volume for the current DoP state; a no-op when it
 * already does. False if a write failed. */
static bool refresh_hw_volume(void) {
    pthread_mutex_lock(&hw_volume_mutex);
    bool ok = write_hw_volume_locked();
    pthread_mutex_unlock(&hw_volume_mutex);
    return ok;
}

void audio_output_set_dsd_gain_db(int db) {
    pthread_mutex_lock(&hw_volume_mutex);
    dsd_gain_steps = (db < 0 ? 0 : db > 6 ? 6 : db) * 2; /* 0.5 dB per raw step */
    write_hw_volume_locked();
    pthread_mutex_unlock(&hw_volume_mutex);
}

/* Route values for the R3 Pro II's "Output Port Switch" mixer control --
 * ported from a separate, already-working player for this same hardware. */
#define OUTPUT_PORT_HEADSET 2
#define OUTPUT_PORT_BALANCED 3
// TODO: add usb spdif output mode. reference https://github.com/hiby-modding/hiby_os_crack/blob/main/docs/r3proii/OUTPUT_MODES.md

/* Mirrors the ported detect_output(): balanced (4.4mm) takes priority over
 * plain 3.5mm if somehow both switch_dev nodes read connected at once,
 * otherwise 3.5mm, otherwise 3.5mm again as the default output port. */
static int detect_output_port(void) {
    return (get_headphone_state() == HEADPHONE_STATE_BALANCED) ? OUTPUT_PORT_BALANCED : OUTPUT_PORT_HEADSET;
}

/* Actual mixer write for output-port routing -- called from volume_worker_main()
 * to serialize access to ALSA mixer controls alongside hardware volume updates. */
static void apply_output_port(int port, bool force) {
    static struct mixer_ctl * port_ctl = NULL;
    static bool port_ctl_lookup_done = false;
    static int last_port = -1; /* -1 = never written yet */

    struct mixer * mixer = get_alsa_mixer();
    if (!mixer) return;
    if (!port_ctl_lookup_done) {
        port_ctl = mixer_get_ctl_by_name(mixer, "Output Port Switch");
        port_ctl_lookup_done = true;
    }
    if (!port_ctl) return; /* no such control -- R1/host; safe no-op either way */

    if (port == last_port && !force) return;
    if (mixer_ctl_set_value(port_ctl, 0, port) == 0) last_port = port;
}

static pthread_once_t volume_worker_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t volume_worker_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t volume_worker_cond = PTHREAD_COND_INITIALIZER;
static bool volume_worker_ready = false;
static bool volume_worker_pending = false;
static int volume_worker_left;
static int volume_worker_right;
/* Same mutex/cond as the volume request above -- one worker thread, two
 * kinds of pending work, checked together on every wake rather than
 * spinning up a second thread for something that changes this rarely. */
static bool output_port_worker_pending = false;
static int output_port_worker_value;
static bool output_port_worker_force = false;
/* Last port queued by the sync calls; -1 = never requested yet. */
static int output_port_last_requested = -1;

static void * volume_worker_main(void * unused) {
    (void) prctl(PR_SET_NAME, "volume_out");
    (void) unused;
    for (;;) {
        pthread_mutex_lock(&volume_worker_mutex);
        while (!volume_worker_pending && !output_port_worker_pending)
            pthread_cond_wait(&volume_worker_cond, &volume_worker_mutex);
        bool do_volume = volume_worker_pending;
        int left = volume_worker_left;
        int right = volume_worker_right;
        volume_worker_pending = false;
        bool do_output_port = output_port_worker_pending;
        int output_port = output_port_worker_value;
        bool force_port = output_port_worker_force;
        output_port_worker_pending = false;
        output_port_worker_force = false;
        pthread_mutex_unlock(&volume_worker_mutex);
        if (do_volume) audio_output_set_hw_volume_raw(left, right);
        if (do_output_port) apply_output_port(output_port, force_port);
    }
    return NULL;
}

static void start_volume_worker(void) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, volume_worker_main, NULL) == 0) {
        pthread_detach(thread);
        volume_worker_ready = true;
    }
}

/* Hands a route write to the volume worker, which owns the mixer. Called from
 * the UI thread only, so the last-requested port needs no lock. */
static void queue_output_port(int port, bool force) {
    output_port_last_requested = port;
    pthread_once(&volume_worker_once, start_volume_worker);
    if (!volume_worker_ready) {
        apply_output_port(port, force);
        return;
    }
    pthread_mutex_lock(&volume_worker_mutex);
    output_port_worker_value = port;
    output_port_worker_pending = true;
    output_port_worker_force = output_port_worker_force || force;
    pthread_cond_signal(&volume_worker_cond);
    pthread_mutex_unlock(&volume_worker_mutex);
}

/* Called every tick from update_timer_cb(): queues a write when the jack in
 * use changes. */
void audio_output_sync_balanced_output(void) {
    int port = detect_output_port();
    if (port != output_port_last_requested) queue_output_port(port, false);
}

/* Write the current route again even if it did not change. Sleep cuts power
 * to the output amplifier and this write powers it back up. */
void audio_output_rewrite_output_port(void) {
    queue_output_port(detect_output_port(), true);
}

void audio_output_request_hw_volume_raw(int raw_left, int raw_right) {
    pthread_once(&volume_worker_once, start_volume_worker);
    if (!volume_worker_ready) {
        audio_output_set_hw_volume_raw(raw_left, raw_right);
        return;
    }
    pthread_mutex_lock(&volume_worker_mutex);
    volume_worker_left = raw_left;
    volume_worker_right = raw_right;
    volume_worker_pending = true;
    pthread_cond_signal(&volume_worker_cond);
    pthread_mutex_unlock(&volume_worker_mutex);
}

bool audio_output_is_usb_active(void) {
    pthread_mutex_lock(&state_mutex);
    bool active = active_target == OUTPUT_TARGET_USB;
    pthread_mutex_unlock(&state_mutex);
    return active;
}

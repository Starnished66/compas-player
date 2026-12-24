#ifndef AUDIO_OUTPUT_H
#define AUDIO_OUTPUT_H

#include <stdbool.h>
#include <stdint.h>

#define HW_VOLUME_MAX_RAW 230 /* hardware volume raw value: full attenuation / silence */

/* Shared target-build PCM/DSD output device (local tinyalsa, Bluetooth/USB via aplay, USB DSD via tinyalsa); host simulator uses SDL.
 * Enforces a single owner thread from a successful ensure() until close(): non-owner ensure()/write()/close() calls fail or no-op
 * immediately (writes return false with 0 frames), even while the owner is blocked in device I/O.
 * A failed ensure() releases its reservation; the owner must close() before exiting its thread.
 * Route setters and state queries are safe from any thread and never wait on device I/O. */

/* Coherent output snapshot. Bluetooth and USB PCM use ALSA plug conversion;
 * only local output and direct USB DSD report the negotiated hardware format. */
typedef enum {
    AUDIO_OUTPUT_ROUTE_WIRED = 0,
    AUDIO_OUTPUT_ROUTE_BLUETOOTH,
    AUDIO_OUTPUT_ROUTE_USB,
} audio_output_route_t;

typedef struct {
    bool active;
    audio_output_route_t route;
    audio_output_route_t requested_route;
    unsigned int sample_rate;
    unsigned int bit_depth;
    unsigned int channels;
    bool dop;
    bool native_dsd; /* Native ALSA DSD words, distinct from DoP framing. */
    bool hardware_format_known;
} audio_output_info_t;

void audio_output_get_info(audio_output_info_t * out);

/* Local Cirrus DAC controls; changes take effect on the next stream open. */
bool audio_output_dac_controls_supported(void);
bool audio_output_dac_dre_supported(void);
bool audio_output_dac_nos_supported(void);
void audio_output_set_dac_preferences(int filter, bool nos, bool dre);

/* Opens (or reopens) the output device for the given format, target, and latency mode.
 * Returns false if opening failed.
 * If another thread currently owns the output, returns false immediately.
 *
 * low_latency configures smaller period/buffer sizes on the local tinyalsa path
 * (e.g. for real-time sources like AirPlay). */
bool audio_output_ensure(unsigned int channels, unsigned int sample_rate, bool low_latency, bool want_s24);

/* Opens a bit-exact DSD stream. USB uses the selected native/DoP mode
 * directly on hardware; the local DAC receives DoP frames (dsd_decoder.h) in
 * S24_LE at sample_rate, with the codec's DOP_EN switch on before the first
 * write. False for Bluetooth or USB PCM mode, when the DAC
 * refuses the rate (the R1 takes up to 384 kHz, so DSD64 and DSD128), or the
 * switch cannot be set; the caller then converts to PCM instead. Any later
 * PCM ensure() or close() turns the switch off again. Write the frames with
 * audio_output_write_s24(). */
bool audio_output_ensure_dop(unsigned int channels, unsigned int sample_rate);

/* USB preference: 0=PCM, 1=native DSD, 2=DoP. Safe from any thread. */
void audio_output_set_usb_dsd_mode(int mode);
/* Extra DAC level (0..6 dB) while local native DSD (DoP) plays. Safe from any thread. */
void audio_output_set_dsd_gain_db(int db);
/* Route/setting permits a bit-exact DSD attempt; ensure performs the hardware test. */
bool audio_output_dsd_passthrough_requested(unsigned int dop_rate);

/* True while the open device accepts unmodified DSD carrier words
 * (local/USB DoP or USB native DSD; ground truth, like
 * audio_output_is_s24_active()). */
bool audio_output_is_dop_active(void);

/* True when the local sound card has a DOP_EN control. */
bool audio_output_dop_supported(void);

/* True when the DAC already refused a DoP stream at this rate this session.
 * Call from the output owner thread. */
bool audio_output_dop_rate_refused(unsigned int sample_rate);

/* Blocks to write S16 frames to the open output (local tinyalsa, or BT/USB aplay pipe; BT widens S16 into its S24 pipe).
 * Local and USB S24 paths require audio_output_write_s24(). Returns true only if all frames were delivered.
 * If out_frames_written is non-NULL, stores the exact count delivered before any error.
 * Returns false with 0 frames immediately if called from a non-owner thread; if no device is open, sleeps for the chunk duration
 * and returns false with *out_frames_written = 0. */
bool audio_output_write(const int16_t * buf, uint64_t frames, unsigned int channels, uint64_t * out_frames_written);

/* Playback health counters, plain atomics written by the audio thread
 * around its ALSA writes and read from anywhere. Underruns are the ones
 * tinyalsa recovered silently. slowest_us is the longest time the audio
 * thread spent between two writes (decode, DSP, lock waits and track opens;
 * the write's own wait for buffer room is excluded), where anything near the ALSA buffer length
 * (about 170 ms) means an underrun. "track" resets at each track start,
 * "session" never does. Local ALSA output only; Bluetooth and USB pipes
 * are not counted. */
typedef struct {
    uint32_t xruns_track, xruns_session;
    uint32_t slowest_us_track, slowest_us_session;
} audio_output_diag_t;

void audio_output_diag_get(audio_output_diag_t * out);
void audio_output_diag_new_track(void);
/* Audio thread only. Queues the track's counters for the log (a few stores,
 * no lock); nothing is queued for a track that played nothing or has not
 * changed since its last push. */
void audio_output_diag_push_track(const char * name, unsigned int rate, unsigned int bits);
/* Audio thread only. Writes the queued records to the debug log; may block,
 * so call it with the device closed and no lock held. */
void audio_output_diag_log_pending(void);
/* Audio thread only. The stream is cut on purpose (skip, seek): the next
 * write's gap and underruns are not counted. */
void audio_output_diag_discontinuity(void);

/* Writes 32-bit frames (right-justified in low 24-bits, PCM_FORMAT_S24_LE) to local hardware, a Bluetooth/USB PCM pipe, or direct USB DSD.
 * Only valid when the device was successfully opened in S24_LE.
 * Returns false immediately if called while audio_output_is_s24_active() is false. */
bool audio_output_write_s24(const int32_t * buf, uint64_t frames, unsigned int channels, uint64_t * out_frames_written);

/* Returns true if OUTPUT_TARGET_LOCAL is the currently requested output target
 * (neither Bluetooth nor USB DAC output is requested). */
bool audio_output_is_local_requested(void);

/* Returns true when Bluetooth is the currently requested output target.
 * Reads the route request under the config mutex, so callers outside the
 * audio/UI threads can query it without observing a torn route update. */
bool audio_output_is_bluetooth_requested(void);

/* Returns true if the currently requested target supports wide output (S24).
 * Local, USB and Bluetooth accept S24 input. ALSA plug converts to the
 * negotiated Bluetooth transport format when required. */
bool audio_output_supports_wide_path(void);

/* Ground truth for whether the currently open device is actually running in PCM_FORMAT_S24_LE
 * (negotiated hw_params for local, or spawned aplay format for BT/USB), not merely what was requested.
 * Callers must re-check this after audio_output_ensure() before calling audio_output_write_s24(),
 * which refuses writes when S24_LE is inactive (e.g. after S16_LE fallback or route change). */
bool audio_output_is_s24_active(void);

/* Clears any remembered "S24_LE hw_params negotiation failed at this
 * (channels, rate)" record (see audio_output.c's s24_unsupported_known for
 * why one exists and why it's deliberately not permanent). Call once per
 * new track becoming current -- audio.c does this from
 * publish_current_format_locked(), the single point every "a different
 * decoder is now the current one" transition already goes through (initial
 * open, gapless handoff, crossfade promotion). Safe/cheap to call even when
 * nothing was cached. */
void audio_output_reset_s24_probe(void);

/* Closes whatever's open (local, Bluetooth, or USB) and resets format tracking,
 * so the next audio_output_ensure() call always does a fresh open. A call from
 * a non-owner thread is a no-op. */
void audio_output_close(void);

/* Routes subsequent audio_output_ensure()/_write() calls to a connected
 * Bluetooth accessory instead of local hardware. Takes effect on the next
 * audio_output_ensure() call. */
void audio_output_set_bt_requested(bool requested);

/* Routes subsequent audio_output_ensure()/_write() calls to an external USB ALSA device string (or back to local when false).
 * Takes priority over Bluetooth if both are requested. `alsa_device` is copied internally and ignored when `requested` is false.
 * Safe from any thread; takes effect lazily on the next audio_output_ensure() call. */
void audio_output_set_usb_requested(bool requested, const char * alsa_device);

/* R3 Pro II output-port routing. Picks a route (3.5mm headset vs. 4.4mm
 * balanced, headphone_status.h deciding which)
 * and writes it to the "Output Port Switch" mixer control -- a control
 * name and value scheme ported from a separate, already-working player for
 * this same hardware, not a guess. A genuine no-op on R1 and on host, since
 * neither switch_dev node nor this mixer control exist there. Safe to call
 * from any thread/frequency: the actual mixer write happens on the same
 * dedicated worker thread hardware volume writes use, not synchronously on
 * the caller's own thread. */
void audio_output_sync_balanced_output(void);

/* Forces the output route to be written again, on the same worker. Call after
 * a wake from sleep. No-op on boards without the route control. */
void audio_output_rewrite_output_port(void);

/* Coalesces hardware-volume writes on a dedicated process-lifetime worker,
 * keeping mixer I/O out of LVGL and playback callbacks. */
void audio_output_request_hw_volume_raw(int raw_left, int raw_right);

/* True only while audio_output_ensure() actually has a USB audio device open.
 * Used to apply digital PCM gain for USB output (which bypasses the local codec mixer).
 * Bluetooth volume is handled separately via AVRCP absolute volume rather than PCM gain. */
bool audio_output_is_usb_active(void);

#endif /* AUDIO_OUTPUT_H */

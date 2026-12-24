#ifndef BLUETOOTH_CONTROL_H
#define BLUETOOTH_CONTROL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* A complete "XX:XX:XX:XX:XX:XX" address. */
static inline bool bt_control_mac_valid(const char * mac) {
    if (!mac || strlen(mac) != 17) return false;
    for (int i = 0; i < 17; i++) {
        if (i % 3 == 2) {
            if (mac[i] != ':') return false;
        } else if (!((mac[i] >= '0' && mac[i] <= '9') ||
                     (mac[i] >= 'A' && mac[i] <= 'F') ||
                     (mac[i] >= 'a' && mac[i] <= 'f'))) return false;
    }
    return true;
}

typedef bool (*bt_control_cancel_callback_t)(void * ctx);

typedef struct {
    char mac[18]; /* "XX:XX:XX:XX:XX:XX" + NUL */
    char name[64];
    bool paired;
    bool connected;
    bool audio_sink;
} bt_device_t;

/* Negotiated Bluetooth transport/decoded PCM information. This describes
 * BlueALSA's incoming A2DP stream, not the original media file on the
 * phone/PC (which may already have been resampled by the host stack). */
typedef struct {
    bool available;
    bool running;
    char mac[18];
    char pcm_path[256];
    uint32_t generation;
    char device_name[64];
    char codec[32];
    char pcm_format[32];
    unsigned int sample_rate;
    unsigned int channels;
    unsigned int bit_depth; /* 0 when pcm_format cannot be mapped safely */
} bt_dac_stream_info_t;

/* Non-blocking, thread-safe cached snapshot. */
void bt_control_get_dac_stream_info(bt_dac_stream_info_t * out);
bool bt_control_dac_route_start(const bt_dac_stream_info_t * stream, bt_control_cancel_callback_t cancelled, void * ctx);
bool bt_control_dac_route_alive(void);
void bt_control_dac_set_reserved(bool reserved);
bool bt_control_dac_route_stop(void);

/* bluetoothd and BlueALSA 5 are already running on this device (plus an
 * in-process pairing agent); everything here just drives bluetoothctl's
 * non-interactive CLI mode (`bluetoothctl <command> [args]`), which
 * produces clean output with no ANSI/prompt junk to strip. */

bool bt_control_is_powered(void);

/* One device query; blocking, call from a worker. Empty on failure. */
void bt_control_get_device_name(const char *mac, char *out, size_t size);

/* Developer Options "Enable debug logging": records an HCI capture with btmon
 * to .logs/bluetooth.snoop on the SD card (opens in Wireshark). No-op on the
 * simulator or when btmon is missing. */
void bt_control_set_debug_log_enabled(bool enabled);
/* Stops the capture now without waiting (it holds a file on the SD card) and
 * keeps it stopped until resume: before the card is unmounted, repaired or
 * swapped. for_good (power-off, reboot) is never resumed. Resume once a
 * healthy card is mounted again. */
void bt_control_debug_capture_release(bool for_good);
/* after_failed_shutdown also lifts a for_good hold, when a power-off or
 * reboot did not happen and the UI carries on. */
void bt_control_debug_capture_resume(bool after_failed_shutdown);

/* Brings up the Bluetooth chip if it isn't already active (no hci0) by
 * running /usr/bin/bt_resume. No-op if hci0 already exists.
 * Call off the UI thread as this takes several seconds. */
bool bt_control_init_chip(void);
/* Reconcile the persisted outgoing codec with any daemon started by the
 * stock boot scripts. Call from a worker after Bluetooth startup readiness. */
bool bt_control_reconcile_source_settings(void);

/* Each blocks for about a second (bluetoothctl's own controller-power round
 * trip) -- call off the UI thread, same as everything else here. */
void bt_control_enable(void);
void bt_control_disable(void);

/* Returns 1 if any device is connected, 0 if none, or -1 on query failure
 * (callers should keep last known state on -1). Uses a single `devices Connected`
 * call when supported (may briefly count an unpaired device during pairing)
 * without falling back to per-device `info` forks on transient failure;
 * otherwise forks `info` per paired device, so poll at a throttled cadence. */
int bt_control_any_paired_connected(void);

/* Returns the full per-device paired/connected breakdown instead of
 * collapsing it into a single bool --
 * see the .c file for why (avoids paying for the same per-device query loop
 * twice per poll cycle). Returns how many entries were written into out[]
 * (capped at max_count, same convention as bt_control_scan()), or -1 if the
 * underlying query itself failed -- see the .c file's own comment on why
 * that's kept distinct from a genuine empty list. Blocking; call off the
 * UI thread. */
int bt_control_list_paired_states(bt_device_t * out, int max_count);

/* True if a real A2DP-source PCM (this device -> a connected headphone/
 * speaker) is currently registered with bluealsa -- a stronger, audio-
 * specific signal than bt_control_any_paired_connected()/bt_control_list_paired_states()
 * (those report ANY paired device with an active connection, not
 * necessarily one that actually supports/negotiated A2DP audio). Forks a
 * process (`bluealsactl list-pcms`); call off the UI thread. */
bool bt_control_is_a2dp_source_connected(void);

/* Writes the connected A2DP-source accessory's Bluetooth MAC address (e.g.
 * "DC:69:E2:99:43:06") into out, extracted from the same bluealsa PCM path
 * bt_control_is_a2dp_source_connected() already checks for
 * ("/org/bluealsa/hci0/dev_XX_XX_XX_XX_XX_XX/a2dpsrc/sink" -- underscores
 * swapped back to colons). Returns false (out left untouched) if nothing's
 * connected. Same subprocess cost as the other bt_control_* calls here;
 * call off the UI thread. */
bool bt_control_get_connected_device_mac(char * out, size_t out_size);

/* Writes the live-negotiated A2DP codec (from `bluealsactl info`, which may
 * differ from preferred bt_codec) into out and optionally the sample rate in Hz
 * (pass NULL to skip). Blocking subprocess call; run off the UI thread.
 * Returns false (out unchanged) if nothing is connected. */
bool bt_control_get_connected_device_stream(char * out, size_t out_size, unsigned int * out_sample_rate);

/* Known devices only, no inquiry: safe to call while audio is streaming.
 * Returns the device count, or -1 when the snapshot could not be read. */
int bt_control_list_devices(bt_device_t * out, int max_count);

/* Blocking: scans for `seconds` through a persistent bluetoothctl client on
 * stdin, then reads back the combined paired+discovered device list via
 * `info` on each one for Paired/Connected state. Call off the UI thread.
 * Returns how many devices were written into out[] (capped at max_count),
 * or -1 when the snapshot could not be read. */
int bt_control_scan(int seconds, bt_device_t * out, int max_count);

/* Pair (if not already) + trust + connect, in that order -- trusting first
 * means a future reconnect (e.g. after the device is turned off and back
 * on) won't need to go through this flow again, matching normal phone/OS
 * Bluetooth UX. Both audio modes use the in-process DisplayYesNo agent
 * (bt_pairing_agent.c): the user confirms numeric comparison on the player,
 * and legacy PIN requests are answered with 0000. Authenticated pairing also
 * supports Remote Control and car head units that require MITM protection. Blocking;
 * call off the UI thread. */
bool bt_control_connect_with_rate(const char * mac, unsigned int rate);

/* Unpairs and removes the saved device entry (bluetoothctl remove) --
 * disconnects it first if currently connected, as part of the same
 * command. Blocking; call off the UI thread. */
bool bt_control_forget(const char * mac);
/* Blocking; call off the UI thread. */
bool bt_control_disconnect(const char * mac);

/* Bounded, cancellation-aware reconnect of an already-paired trusted A2DP
 * headset. Never pairs or trusts. Call only from the reconnect worker; all
 * Bluetooth chip/control operations are serialized with manual actions. */
bool bt_control_reconnect_paired_with_rate(const char * preferred_mac, unsigned int rate,
                                           bt_control_cancel_callback_t cancel_cb,
                                           void * cancel_ctx);
unsigned int bt_control_get_sample_rate(void);

/* One-shot recovery for SSC's advertised 44.1 kHz choice. The selection
 * worker queues this before issuing SelectCodec, which can drop these peers. */
bool bt_control_ssc_rate_correction_peek(char * mac, size_t mac_size, unsigned int * rate);
bool bt_control_ssc_rate_correction_take(const char * mac, unsigned int rate);
void bt_control_ssc_rate_correction_cancel(void);
bool bt_control_reconnect_for_ssc_rate_correction(const char * mac, unsigned int rate,
                                                  bt_control_cancel_callback_t cancel_cb,
                                                  void * cancel_ctx);

/* One recovery per accessory/session when explicit SSC on Galaxy Buds is
 * still missing after endpoint discovery. Owned by the reconnect worker. */
bool bt_control_ssc_discovery_recovery_peek(char * mac, size_t mac_size);
bool bt_control_ssc_discovery_recovery_take(const char * mac);
void bt_control_ssc_discovery_recovery_finish(const char * mac);
void bt_control_ssc_discovery_recovery_cancel(void);
bool bt_control_reconnect_for_ssc_discovery(const char * mac, unsigned int rate,
                                            bt_control_cancel_callback_t cancel_cb,
                                            void * cancel_ctx);

/* Restarts BlueALSA 5 with both settings applied (briefly interrupts active BT
 * audio; blocking, call off the UI thread). dac_mode_enabled adds a2dp-sink,
 * starts/stops bluealsa-aplay routing, and toggles adapter discoverability;
 * volume_sync_enabled toggles volume mirroring via the BlueALSA 5 control API. */
bool bt_control_apply_output_settings(bool dac_mode_enabled, bool volume_sync_enabled);

/* Select the outgoing BlueALSA 5 encoder preference. `codec` is one of
 * "auto"/"ldac_hq"/"ldac_sq"/"ssc"/"aptx"/"aac"/"sbc"/"sbc_xq". The active
 * daemon is reconciled separately by bt_control_reconcile_source_settings().
 * This only updates the in-memory preference; settings persistence belongs to
 * the caller. */
bool bt_control_set_codec(const char * codec);

/* Restore the saved outgoing encoder preference without doing I/O. */
void bt_control_restore_codec_preference(const char * codec);

/* Selects the speex resampler for Bluetooth output instead of alsa-lib's
 * built-in linear one. On by default; roughly a point of CPU more. */
void bt_control_set_speexrate_enabled(bool enabled);
/* Requested A2DP transport rate in Hz, or 0 for BlueALSA's own choice
 * (highest up to 48 kHz). 44100 is applied as a daemon argument, so it needs
 * a Bluetooth off/on cycle; any other rate is selected per connection. */
void bt_control_set_sample_rate(unsigned int rate);
/* Same, for a rate the user just chose: also forgets a rate the connected
 * accessory refused before, which bt_control_set_sample_rate() keeps so a
 * reconnect does not retry it. */
void bt_control_choose_sample_rate(unsigned int rate);

/* Cycles the connected accessory's link so a changed transport rate is
 * negotiated. The radio stays on; only the device link drops. Blocks for
 * several seconds, so call it from a worker thread. False when nothing is
 * connected, in which case the new rate applies on the next connection. */
bool bt_control_reconnect_for_rate_change(unsigned int rate);

/* Rates the connected accessory supports for the codec currently in use,
 * newest query each call. Returns the count written, 0 when nothing is
 * connected or the rates could not be read. */
int bt_control_get_available_rates(unsigned int * out, int max_count);
/* ALSA PCM used for outgoing Bluetooth audio; an explicit preference selects
 * its BlueALSA CODEC parameter, while auto leaves negotiation unchanged. */
const char * bt_control_get_playback_pcm(void);

/* Prepares an ALSA PCM pinned to the rate the A2DP transport already
 * negotiated and reports its name, so playback never asks BlueALSA to change
 * the transport's rate (which recreates it and drops the accessory). False
 * when the transport cannot be read; open bt_control_get_playback_pcm()
 * directly in that case. input_rate is the track rate fed to the PCM; it
 * picks the rate converter. */
bool bt_control_prepare_playback_pcm(unsigned int input_rate, char * out, size_t out_size);
/* Select and seed the source gain mode before opening playback. Worker only. */
bool bt_control_prepare_source_volume(void);

/* Keeps this app's volume applied to a connected a2dp-source PCM, including
 * when local BlueALSA software gain is active. In effective hardware-volume
 * mode, accessory AVRCP changes also update the app; in software-gain mode
 * inbound AVRCP values are ignored. Call start whenever Bluetooth output is
 * actually in use and stop when it isn't; both are idempotent. Serialize
 * start/stop calls on one lifecycle worker; stop can wait for child cleanup
 * and must not run on the LVGL thread. */
void bt_control_source_volume_sync_start(void);
void bt_control_source_volume_sync_stop(void);
/* Nonblocking status snapshots, safe from the UI thread. */
bool bt_control_source_volume_sync_is_running(void);
bool bt_control_source_volume_sync_consume_percent(int * out_percent);

/* Fast a2dp-source disconnect monitor via `bluealsactl monitor`, confirming
 * removal only after a grace period so codec/rate reconfigures do not false-
 * trigger. start/stop are idempotent; consume() is edge-triggered and non-
 * blocking (a matching add cancels pending removal; EOF falls back to polling). */
#define BT_OUTPUT_RECONFIGURE_GRACE_MS 750
void bt_control_output_disconnect_watch_start(void);
void bt_control_output_disconnect_watch_stop(void);
bool bt_control_output_disconnect_watch_is_running(void);
bool bt_control_output_disconnect_consume(void);
/* Milliseconds a missing output should still be waited for because a codec
 * switch of ours is recreating the transport (at most 3 s), 0 when none is. */
uint32_t bt_control_reconfigure_hold_ms(void);

#endif /* BLUETOOTH_CONTROL_H */

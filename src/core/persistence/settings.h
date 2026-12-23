#ifndef SETTINGS_H
#define SETTINGS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../../hardware/input/button_mapping.h"
#include "../themes/ui_customization.h"
#include "../../network/bluetooth/control/bt_rc_trust.h"

#define DEFAULT_ACCENT_COLOR 0xB0142B /* deep red; keep startup_splash.c and the bootloader in sync */

/* Discrete screen-timeout presets. The original useful coarse progression
 * is preserved, with a new 15-second choice added at the beginning. */
extern const int SCREEN_TIMEOUT_STEPS[];
#define SCREEN_TIMEOUT_STEP_COUNT 7

extern const int SCREEN_DIM_DELAY_STEPS[];
#define SCREEN_DIM_DELAY_STEP_COUNT 7

extern const int CHARGE_LIMIT_STEPS[]; /* percent */
#define CHARGE_LIMIT_STEP_COUNT 3

/* Idle-shutdown choices, in minutes -- same discrete-steps reasoning as
 * SCREEN_TIMEOUT_STEPS above. This is a full poweroff (see idle_shutdown.h),
 * not a sleep, so the steps skew longer than the screen timeout. */
extern const int IDLE_SHUTDOWN_STEPS[];
#define IDLE_SHUTDOWN_STEP_COUNT 5

/* Sleep-timer choices, in minutes -- same discrete-steps reasoning as
 * SCREEN_TIMEOUT_STEPS above. This only persists which duration the quick-
 * drawer sleep icon (gui.c) arms next time it's tapped -- whether the timer
 * is currently counting down is live, session-only state, not saved here. */
extern const int SLEEP_TIMER_STEPS[];
#define SLEEP_TIMER_STEP_COUNT 10
#define SETTINGS_SUBSONIC_SAVED_MAX 16
#define SETTINGS_SUBFOLDER_MAX 256
#define REMOTE_CONTROL_PIN_MAX_LENGTH 12
#define SETTINGS_SETUP_PLUGIN_MAX 32
#define SETTINGS_SETUP_PLUGIN_ID_MAX 64

#define BT_DEVICE_RATE_MAX 8

typedef enum {
    USB_DSD_OUTPUT_PCM = 0,
    USB_DSD_OUTPUT_NATIVE = 1,
    USB_DSD_OUTPUT_DOP = 2
} usb_dsd_mode_t;

typedef enum {
    TOPBAR_HIDE_VOLUME = 1u << 0,
    TOPBAR_HIDE_WIFI = 1u << 1,
    TOPBAR_HIDE_BLUETOOTH = 1u << 2,
    TOPBAR_HIDE_CLOCK = 1u << 3,
    TOPBAR_HIDE_HEADPHONES = 1u << 4,
    TOPBAR_HIDE_A2DP = 1u << 5,
    TOPBAR_HIDE_USB_AUDIO = 1u << 6,
    TOPBAR_HIDE_PLAYBACK = 1u << 7,
    TOPBAR_HIDE_CODEC = 1u << 8,
    TOPBAR_HIDE_BATTERY = 1u << 9
} topbar_hidden_element_t;
#define TOPBAR_HIDE_ALL 0x3ffu

typedef enum {
    TOPBAR_CLOCK_CENTER = 0,
    TOPBAR_CLOCK_LEFT = 1,
    TOPBAR_CLOCK_RIGHT = 2
} topbar_clock_position_t;

#define KEYBOARD_LAYOUT_T9 0
#define KEYBOARD_LAYOUT_QWERTY 1
#define KEYBOARD_LAYOUT_AZERTY 2
#define KEYBOARD_LAYOUT_QWERTZ 3
#define KEYBOARD_LAYOUT_LEGACY_4 4
#define KEYBOARD_LAYOUT_LEGACY_5 5
#define KEYBOARD_LAYOUT_LEGACY_6 6
#define KEYBOARD_LAYOUT_RUSSIAN 7
#define KEYBOARD_LAYOUT_UKRAINIAN 8

typedef struct {
    bool native_play_through_folders;
    bool native_play_through_albums;
    bool native_audio_migrated;
    int native_gain_mode; /* -1 until explicitly chosen; 0 Low, 1 High. */
    int car_mode_gain_mode;       /* Gain used while Car mode is on; 0 Low, 1 High. */
    int car_mode_saved_gain_mode; /* Normal gain, kept while Car mode is on. */
    char native_mseb[1024];
    char native_soundstage[1024];
    bool mono_audio;             /* Fold stereo to mono across all PCM playback. */
    int channel_balance;         /* -100..100, 0 = center; negative attenuates right, positive attenuates left. */
    float volume;              /* 0.0 - 1.0 */
    char last_track[512];      /* absolute path, empty if none */
    struct { char path[512]; int scroll; } book_positions[16];
    double last_position;      /* seconds into last_track */
    int last_source_kind;      /* 0 = unknown/filesystem, 1 = All Songs, 2 = album */
    char last_source_name[128];/* album title when last_source_kind == 2 */

    /* Settings -> Playback -> Resume Last Track.
     * 0 = off (default), 1 = resume and start playing on boot,
     * 2 = load last track and seek to last position but stay paused.
     * Skips tracks in SUBSONIC_STREAM_CACHE_DIR.
     * Car Mode has its own separate, always-on, headphone-gated resume. */
    int resume_mode;

    /* Legacy field retained for settings compatibility. On load, configurations
     * without explicit Play/Pause mappings migrate this selector into bindings.
     * Mode 2 retains its 700 ms double window until the Play/Pause mapping is edited. */
    int play_pause_button_mode;

    /* Persistent action for each physical button and gesture. DEFAULT keeps
     * the existing hardware-specific behavior for that gesture. */
    button_mapping_binding_t button_bindings[BUTTON_MAPPING_BUTTON_COUNT];

    /* Settings -> Playback -> Volume Lock (Screen Off). When enabled,
     * volume actions are blocked while the screen is off, including volume
     * assigned to another button. Remapped non-volume actions remain available.
     * Defaults off to preserve existing hardware behavior. */
    bool volume_lock_screen_off;
    int hw_seek_step_seconds; /* 1..30 s per hardware-button seek step. */

    uint32_t accent_color;     /* packed 0xRRGGBB, applied to sliders/switches app-wide */
    bool accent_dynamic;       /* "Match album art": the playing cover's color replaces accent_color while shown */
    bool lyrics_accent_dynamic; /* lyrics highlight uses the album-art accent while "Match album art" is on */
    uint32_t accent_dynamic_color; /* Last effective album-art accent, separate from the manual pick. */
    bool accent_dynamic_color_valid; /* Allows black (#000000) and distinguishes old settings without a cache. */
    bool startup_splash_tint;  /* Tint the built-in startup splash with the accent color. */
    bool titlebar_icon_tint;   /* Breeze title-bar icons take the accent instead of the text color. */
    bool crossfade_enabled;    /* if true, fade into the next queued track near the current one's end */

    /* Default true -- gapless is this pipeline's normal behavior, not an
     * opt-in. Turning it off makes arm_next_track_for_audio() (gui_player.c)
     * stop arming the next track, so the playback thread reaches a true EOF
     * and the track finishes before the next one is opened, reopening the
     * output device between them. That is the same path a queue already
     * takes at its end, so nothing in audio.c changes.
     *
     * Crossfade needs an armed next track, so it cannot work while this is
     * off; turning this off turns crossfade off too, the same mutual
     * exclusion the DAC-mode toggles use. */
    bool gapless_enabled;

    /* Settings -> Playback -> ReplayGain. 0 = Off (no gain applied), 1 = Per
     * Track (default -- normalizes every track to the same perceived
     * loudness), 2 = Per Album (preserves intentional relative loudness
     * differences between tracks on the same album, falling back to track
     * gain for any track whose file has no album-level tag -- see gui.c's
     * own resolve_replaygain()). Replaced the old plain on/off replaygain_
     * enabled bool -- see settings.c's load path for the migration from
     * that field's old on-disk key. */
    int replaygain_mode;

    /* Settings -> Display -> Animation Speed. Duration multiplier in
     * percent: 0 = Off, 25/50/75 = faster, 100 = today's timing. */
    int animation_scale;

    /* Car Mode: unplugging power while something is loaded checkpoints position
     * and powers the device off; plugging power back in powers it back on and
     * can resume automatically. Off by default. */
    bool car_mode_enabled;
    /* Start playback on external-power boot while Car Mode is enabled. */
    bool car_mode_autoresume_enabled;

    /* In-line remote: Enables the use of Volume +/- buttons on the headphones,
     * along with single tapping the play/pause button to play/pause,
     * double tapping to skip to the next track, or triple tapping to go back
     * to the previous track. On by default. */
    bool inline_remote_enabled;

    /* Lyrics: enable the player's lyrics icon/view. On by default. */
    bool lyrics_enabled;
    /* Keep visible lyrics awake during playback; paused uses normal timeout. */
    bool lyrics_keep_screen_on;

    /* Subsonic-compatible (Subsonic/Navidrome/Airsonic/...) server config.
     * Stored in plaintext like every other setting here -- this project has
     * no secure-storage mechanism (keychain, encrypted-at-rest file, etc.)
     * on either host or target, so pretending otherwise would be dishonest;
     * a personal device's own settings file is the same trust boundary as
     * the passwords already sitting in most people's browser profiles. */
    char subsonic_url[256];      /* e.g. "https://music.example.com:4040", no trailing slash */
    char subsonic_username[128];
    char subsonic_password[128];
    bool subsonic_verify_tls;    /* false = accept self-signed certs for this server (opt-in, see http_client.h) */
    int subsonic_stream_quality; /* 0 Original, 1 Low (96), 2 Medium (192), 3 High (320 kbps). */
    char subsonic_download_subfolder[SETTINGS_SUBFOLDER_MAX]; /* relative to SD root; empty means SD root */
    int subsonic_download_layout; /* 0 Album Artist/Album, 1 Album Artist - Album. */
    char files_root[SETTINGS_SUBFOLDER_MAX]; /* Music > Files top folder, relative to SD root; empty means SD root */

    /* Saved Subsonic server profiles (the "Saved servers" list). Tagcache
     * cannot store these. The live list is the /usr/data sidecar
     * (subsonic_saved_servers.c, via metadata_db.h); this array is a
     * mirror loaded/saved with the rest of credentials so they survive an
     * unmounted SD card. url is the unique key -- saving the same URL
     * again replaces credentials rather than duplicating. */
    struct {
        char url[256];
        char username[128];
        char password[128];
        bool verify_tls;
    } subsonic_saved[SETTINGS_SUBSONIC_SAVED_MAX];
    int subsonic_saved_count;

    /* Local Cirrus DAC controls. Filter enum 0..3; NOS disables the
     * interpolation filter. DRE defaults on to match the R3 Pro II codec. */
    int dac_filter;
    bool dac_nos;
    bool dac_dre;
    usb_dsd_mode_t usb_dsd_output; /* Exact DSD pass-through bypasses software volume/DSP. */
    int dsd_gain_db; /* 0..6 dB of extra DAC level while local native DSD plays. */

    /* Bluetooth output settings -- see bluetooth_control.h for the BlueALSA
     * 5 service behavior. */
    bool bt_volume_sync_enabled; /* Mirror hardware volume changes to the paired device. */
    /* Remembered armed intent across restarts; incoming streams reserve output separately. */
    bool bt_dac_mode_enabled;
    char bt_codec[16];           /* "auto"/"ldac_hq"/"ldac_sq"/"ssc"/"aptx"/"aac"/"sbc"/"sbc_xq" */
    /* Resample Bluetooth output with the speex converter instead of
     * alsa-lib's built-in linear one. A track whose rate differs from the
     * A2DP transport's has to be converted either way, and speex measured
     * about a point of CPU more than linear on an R1 while sounding better,
     * so it is on by default and exposed under Bluetooth > Advanced only so
     * it can be turned off. Quality 5 costs far more; quality 10 cannot keep
     * up at all. */
    bool bt_speexrate_enabled;
    /* A2DP transport rate in Hz, or 0 for automatic. Automatic is the
     * default and means 44.1 kHz: resampling only happens when a track's
     * rate differs from the transport's, and CD-derived 44.1 kHz material is
     * the bulk of a typical music library. 44.1 is negotiated directly via a
     * daemon argument; any other rate needs the accessory's link
     * re-established, because A2DP fixes the rate when the configuration is
     * negotiated. */
    unsigned int bt_sample_rate;
    /* Per-accessory overrides of the rate above, because the right rate is a
     * property of the accessory: 44.1 kHz suits headphones fed CD-derived
     * music, while an LDAC device may be worth 96 kHz. Keyed by MAC, oldest
     * entry reused once full. */
    struct {
        char mac[18];
        unsigned int rate;
    } bt_device_rates[BT_DEVICE_RATE_MAX];
    int bt_device_rate_count;
    /* Per-accessory memory of Samsung SSC (bt_ssc_settings.h): it worked
     * before, and the backoff after repeated failures. */
    struct {
        char mac[18];
        bool worked;
        unsigned char failures;
        unsigned char skip;
    } bt_ssc_devices[BT_DEVICE_RATE_MAX];
    int bt_ssc_device_count;
    /* Bluetooth devices trusted for Remote Control without the PIN (bt_rc_trust_settings.h). */
    bt_rc_trust_entry_t bt_rc_trusted[BT_RC_TRUST_MAX];
    int bt_rc_trusted_count;
    char bt_last_output_mac[18]; /* verified A2DP source MAC, empty when none is remembered */
    /* When true, BLE devices without a broadcast name are hidden from the
     * "Available Devices" list (shown as raw MAC addresses otherwise).
     * Paired devices are always shown regardless of this setting. */
    bool bt_hide_unnamed_devices;
    bool wifi_restore_at_startup;
    bool bt_restore_at_startup;
    bool wifi_last_on;
    bool bt_last_on;

    /* AirPlay receive mode -- see airplay_control.h. Mutually exclusive with
     * bt_dac_mode_enabled (both would fight over the same physical audio
     * hardware), enforced in gui.c wherever either gets toggled on. */
    bool wifi_dac_mode_enabled;

    /* DLNA/UPnP-AV MediaRenderer receive mode -- see dlna_control.h. Not
     * mutually exclusive with bt_dac_mode_enabled/wifi_dac_mode_enabled
     * the way those two are with each other: unlike them, this doesn't
     * pipe raw external audio straight to the output hardware, it just
     * downloads a cast track and plays it through the normal local
     * decoder/playback pipeline, same as any other track. */
    bool dlna_renderer_enabled;

    /* Phone remote-control over Wi-Fi HTTP and paired Bluetooth RFCOMM -- see
     * remote_control.h. Remembered across restarts; default false, so users
     * explicitly choose when either transport can control playback and browse
     * the library. A shared PIN protects the API. */
    bool remote_control_enabled;
    /* Shared PIN required by phone clients after Remote Control is enabled.
     * Empty means the service should generate and persist one on first use.
     * Stored in the regular plaintext settings file like other credentials. */
    char remote_control_pin[REMOTE_CONTROL_PIN_MAX_LENGTH + 1];

    /* Auto screen-timeout (gui.c's update_timer_cb, backed by
     * backlight_set_screen_on()) -- screen_timeout_enabled=false means never
     * auto-off, screen stays on until the power button is pressed.
     * screen_timeout_seconds is meaningful only when enabled, always one of
     * SCREEN_TIMEOUT_STEPS above (see settings_load(), which snaps any
     * hand-edited or legacy value to the nearest step, since the settings
     * file is plaintext and could be hand-edited out of range). */
    bool screen_timeout_enabled;
    int screen_timeout_seconds;

    /* Pre-timeout low-brightness stage. When enabled, gui.c dims an idle
     * screen to BACKLIGHT_MIN_PERCENT before the final timeout. */
    bool screen_dimming_enabled;
    int screen_dim_delay_seconds;

    /* Hide the global status bar (and, on the Player specifically, the
     * standalone back arrow) while the Player or its fullscreen Lyrics
     * view is active. Other screens retain their status information. */
    bool hide_player_topbar;
    bool hide_player_back_button;

    /* Status-bar visibility and clock placement. Battery percentage remains
     * independently controlled by show_battery_percent below. */
    uint32_t topbar_hidden_elements;
    int topbar_clock_position;

    /* Settings -> Display -> Upside Down Screen. Rotates the screen 180
     * degrees so the device can be used with the headphone jack on top. */
    bool screen_upside_down;
    bool quick_drawer_volume_visible;
    bool quick_drawer_brightness_visible;
    ui_customization_t ui_customization;

    /* Charge-status LEDs (/sys/class/leds/{red,blue}, see led_control.h) --
     * false forces both off regardless of charge state, for e.g. leaving the
     * device charging overnight in a dark room. */
    bool led_indicator_enabled;

    /* Settings -> System -> Advanced -> "Enable debug logging" --
     * writes a detailed, timestamped log of library database scans and
     * album art cache jobs (including lazy load) to .logs/database_artwork.log
     * on the SD card (see db_log.h), and also gates the USB DAC bridge's own
     * diagnostic log to .logs/usb_dac_bridge.log (see usb_dac_bridge.h). */
    bool db_logging_enabled;
    /* Power + Volume Down (Power + Previous on the R3II 2025) takes a
     * screenshot. Off by default: the combination is easy to hit by accident
     * in a pocket, and nobody who does not know it exists should find the
     * card filling with images. */
    bool screenshot_combo_enabled;
    /* Stops charging early to extend battery longevity; see charge_limiter.h.
     * Read both through settings_charge_limit(). */
    bool charge_limiter_enabled;
    int charge_limit_percent; /* one of CHARGE_LIMIT_STEPS */

    /* Caps the AXP2101 constant-current charging phase at 500mA. Turning
     * this off deliberately leaves the PMIC's current setting unchanged. */
    bool safe_charging_enabled;

    /* Topbar battery percentage digits next to the battery icon -- only the
     * "NN%" readout is controlled here. The icon can independently be hidden
     * through topbar_hidden_elements. When percentage is off, gui.c's
     * sync_topbar_status_icon_positions() lets the Wi-Fi/Bluetooth status
     * icons slide into the space the percentage would otherwise occupy,
     * right next to the battery icon, instead of leaving it empty. On by
     * default, matching the always-on behavior every previous version of
     * this app had. */
    bool show_battery_percent;

    /* Show artist and album-artist artwork in their library rows. Album and
     * song artwork is independent. Defaults on to preserve the existing UI. */
    bool show_artist_images;
    bool peq_graph_include_preamp; /* EQ graph shows the combined response with the preamp; off shows the filter correction only */
    bool auto_update_library; /* opt-in: update the library without asking when the card changed (reinserted, USB storage) */
    bool join_albums; /* opt-in: album artists sharing an album and folder show as "Various Artists" when the library is published */
    int file_sort_mode; /* 0 Name, 1 Newest Modified; directories stay first. */
    bool file_sort_reverse;
    int album_sort_mode; /* 0 Name, 1 Recently Added, 2 Release Year, 3 Album Artist then Year, 8 Rating (highest first). */
    bool album_sort_reverse;
    bool all_songs_sort_reverse;
    int all_songs_sort_mode; /* 0: title, 1: rating. */
    int artist_albums_sort_mode; /* Ordering within an Artist's Albums view. */
    bool artist_albums_sort_reverse;
    int album_artist_albums_sort_mode; /* Ordering within an Album Artist's Albums view. */
    bool album_artist_albums_sort_reverse;
    int genre_view_mode; /* Inside a genre: 0 All Songs, 1 Artists, 2 Album Artist, 3 Albums. */

    /* Idle action after a long stretch idle (screen off, not playing, not
     * charging) -- either power_suspend_now() (suspend-to-RAM, see
     * idle_suspend_enabled below) or a full poweroff (idle_shutdown.h; the
     * same thing the stock firmware's own "Idle shutdown" setting does,
     * confirmed via strings on the stock binary: /sbin/poweroff,
     * power_save_shutdown_timer). On by default (10 minutes): real-world
     * feedback found users who never open Settings at all reporting
     * overnight battery drain, since a device left screen-off otherwise
     * just sits at full power indefinitely with nothing opted in. Existing
     * installs' saved settings are untouched by this default -- only a
     * fresh settings.txt (settings_load() finding none, see set_defaults())
     * picks it up. */
    bool idle_shutdown_enabled;
    int idle_shutdown_minutes;

    /* When true, the idle action above is power_suspend_now() (quick
     * resume) instead of idle_shutdown_now() (full poweroff) -- see
     * power_suspend.h for how real suspend was made to actually work on
     * this hardware. Only meaningful when idle_shutdown_enabled is true. On
     * by default alongside it: a full poweroff would cost the in-progress
     * queue/position and mean a real boot on every wake, exactly the "why
     * did my music reset" complaint a battery-drain fix shouldn't trade
     * for. */
    bool idle_suspend_enabled;

    /* Legacy on-disk marker retained for compatibility. It no longer causes
     * settings_load() to rewrite saved idle-action choices. */
    bool idle_suspend_default_migrated;

    /* Cover Flow became the first Music entry by default. Existing files
     * start false and are moved to the new default once if untouched. */
    bool music_cover_flow_default_migrated;

    /* USB gadget mode (Storage/USB DAC/ADB): see usb_mode_control.h for
     * usb_mode_t and how each is actually applied. Plain int here (values
     * matching usb_mode_t), not the enum itself, so this header does not
     * need to depend on usb_mode_control.h, same reasoning as bt_codec
     * above being a plain string rather than pulling in an enum from
     * bluetooth_control.h.
     *
     * Startup behavior: if the user enabled ADB, it persists and is
     * re-applied on boot because it lives behind Developer Options as an
     * explicit opt-in. Other modes start as Storage; usb_dac_mode_enabled
     * independently restores DAC only after host enumeration. */
    int usb_mode;
    /* Wireless ADB (adbd on TCP 5555), off by default; see wireless_adb.h. */
    bool wireless_adb_enabled;
    /* Saved USB DAC intent, independent of the currently bound gadget. */
    bool usb_dac_mode_enabled;

    /* USB DAC gadget: leave device charging disabled while connected as a
     * USB audio accessory. Enabled by default for iPhone compatibility. */
    bool usb_dac_disable_charging;

    /* Player queue play mode -- Sequential/Repeat All/Repeat One/Shuffle.
     * Plain int (values matching gui.c's own play_mode_t), same reasoning as
     * usb_mode above: this header doesn't need to depend on gui.c's own
     * playback-orchestration types for a value that's purely persisted user
     * preference. */
    int play_mode;

    /* Swipe up (anywhere on a screen) jumps straight back to Home, the same
     * destination as repeatedly swipe-right-to-go-back all the way out --
     * see screen_gesture_event_cb() in gui.c. A new, less-standard gesture
     * alongside the existing swipe-right (back one level) and swipe-left
     * (jump to Now Playing), opt-out rather than opt-in since it's additive
     * (doesn't remove or reassign either existing gesture) and doesn't
     * fire on a false positive the way a diagonal swipe or an accidental
     * two-finger touch could. */
    bool swipe_up_home_enabled;

    /* Matches a stock-firmware setting: launch at a fixed volume every time
     * rather than wherever the slider was last left. Default matches
     * stock's own default (fixed, 20%) -- disable to fall back to this
     * app's original behavior of resuming at last-used volume. Only
     * startup_volume_fixed_percent is meaningful when
     * startup_volume_fixed_enabled is true; the plain `volume` field above
     * still tracks and persists the live slider position either way, so
     * turning this off later resumes from wherever it was last left, not
     * from stale pre-feature state. */
    bool startup_volume_fixed_enabled;
    int startup_volume_fixed_percent;

    /* Dedicated volume applied whenever Car Mode is enabled. */
    int car_mode_volume_percent;

    /* Users chosen hard ceiling on the volume. 100 (the default) means no
     * limit. */
    int max_volume_percent;
    /* Hold the internal headphone codec at its loudest step while volume > 0. */
    bool line_out;

    /* Duration the quick-drawer sleep icon arms next time it's tapped --
     * see gui.c's quick_drawer_sleep_event_cb()/poll_sleep_timer(). Always
     * one of SLEEP_TIMER_STEPS (settings_load() snaps any hand-edited or
     * legacy value to the nearest step, same reasoning as
     * screen_timeout_seconds). Whether the timer is currently counting down
     * is live, session-only state, not saved here. */
    int sleep_timer_minutes;

    /* IANA time zone id (e.g. "America/New_York"), applied via
     * timezone_apply() (timezone_apply.h) both at startup and whenever
     * changed from the Time Zone picker (gui.c). Empty string means "not
     * set" -- this app has never applied anything, so the system falls
     * back to whatever (if anything) /usr/data/localtime already points
     * at, which is nothing by default on this hardware (confirmed live:
     * /etc/localtime is a symlink to a target that doesn't exist out of
     * the box), so time displays in UTC until a zone is chosen. */
    char timezone[64];

    /* Settings -> System -> Hostname. Empty means "use the stock device
     * name" (/usr/resource/hostname). When non-empty, applied at boot by
     * hostname_apply(). Requires a reboot to take effect. */
    char hostname[64];

    /* UI text size (Settings -> Display -> Font Size): 0 = Small, 1 =
     * Medium, 2 = "BlindMF" (largest). Applied at startup and live
     * via fallback_font_apply_size_tier(). Defaults to 1 (Medium). */
    int font_size_tier;

    /* Settings -> Display -> Keyboard. Persistent layout enum;
     * 0 = T9 and 1 = Latin QWERTY retain their original on-disk values.
     * Numeric fields always use the T9 numeric keypad. */
    int keyboard_layout;

    /* Settings -> Lyrics Text Size: independent text size control for the
     * fullscreen synchronized lyrics view (1 = Medium, 2 = Large). Defaults to 1 (Medium). */
    int lyrics_font_size_tier;

    /* Screen brightness (0-100), applied at startup and updated when adjusted.
     * Defaults to 80. */
    int brightness_percent;

    /* Settings -> System -> "24-Hour Clock". Controls the topbar clock format:
     * true renders 24-hour "%H:%M", false renders 12-hour "%I:%M" with an AM/PM sprite. */
    bool clock_24h;
    bool clock_automatic;
    int64_t clock_manual_epoch;
    int64_t clock_system_reference;

    /* Settings -> System -> Updates -> "Check for updates automatically":
     * one background check per day after Wi-Fi connects; the last completed
     * check is kept as epoch seconds (see gui_update_notify.h). */
    bool auto_update_check;
    int64_t update_check_last;

    /* Settings -> Display -> Font. Filename of the user-selected custom Latin
     * TTF font from <SD>/Fonts (e.g. "Roboto-Regular.ttf"). Empty string means
     * built-in Montserrat default. */
    char custom_font[64];

    /* Settings -> Display -> Player layout. Registry id of the layout the
     * Player screen is built from (src/ui/player/layout/player_layouts.h). Empty means the
     * built-in layout. An id that is no longer registered (a deleted XML
     * file) also falls back to the built-in one at build time. */
    char player_layout[64];

    /* Settings -> System -> Language. Code of the UI language (see
     * src/ui/text/i18n/i18n.h); "en" is the default and the fallback for any code
     * without a catalog. */
    char language[8];

    /* False only on a fresh install or unfinished first-run setup. */
    bool setup_complete;
    bool setup_intro_played; /* Reset with settings; prevents replay during setup. */
    int setup_step; /* Persisted IDs: 0 welcome, 1 language, 2 timezone, 3 Wi-Fi, 4 plugins, 5 scan, 6 complete, 7 layout, 8 gestures, 9 theme; retained across restarts. */
    /* Choices staged during first-run setup. Stored separately so restarting
     * at the scan step does not discard plugin or layout selections. */
    char setup_plugin_ids[SETTINGS_SETUP_PLUGIN_MAX][SETTINGS_SETUP_PLUGIN_ID_MAX];
    char setup_layout_plugin_id[SETTINGS_SETUP_PLUGIN_ID_MAX];
    bool setup_scan_music;
} player_settings_t;

/* Validate a folder path relative to the SD root (Subsonic downloads, Files root). Empty is a valid setting;
 * rejected values never alter out. */
bool settings_validate_subfolder(const char *value, char *out, size_t out_size);

/* Loads settings from disk into *out. If the settings file doesn't exist or
 * can't be parsed, *out is populated with sensible defaults (volume 1.0, no
 * last track, auto-resume on) and false is returned. */
bool settings_load(player_settings_t * out);
int settings_charge_limit(const player_settings_t * settings); /* percent, 0 when off */

/* Writes *settings to disk, overwriting any existing file. Writes to a
 * temporary file and renames it into place, so a crash or power loss
 * mid-write can't corrupt the settings file. */
void settings_save(const player_settings_t * settings);

/* Sets settings->remote_control_pin so a concurrent settings_save() or
 * settings_save_async() never persists a half-written PIN. */
void settings_set_remote_control_pin(player_settings_t * settings, const char * pin);

/* Bluetooth transport rate remembered per accessory; falls back to
 * bt_sample_rate when that accessory has no entry of its own. */
unsigned int settings_bt_rate_for(const player_settings_t * settings, const char * mac);
void settings_bt_set_rate_for(player_settings_t * settings, const char * mac, unsigned int rate);

/* Queue a durable save without blocking the caller on filesystem syncs.
 * Rapid requests are coalesced to the newest complete snapshot. */
void settings_save_async(const player_settings_t * settings);

/* Non-latching barrier: waits until every queued save has reached storage.
 * Later saves still work. Call before suspend or an in-process teardown. */
void settings_save_drain(void);

/* Terminal persistence barrier. Prevents later synchronous and asynchronous
 * saves, then waits for the newest queued snapshot and any active write to
 * finish. Call before deleting settings or exiting the process. */
void settings_shutdown_flush(void);
/* UI snapshot/latch followed by worker-only drain. */
bool settings_shutdown_start(void);
bool settings_shutdown_wait(void);
bool settings_shutdown_ready(void);

/* Reopen settings persistence after an aborted terminal transition. Call only
 * after settings_shutdown_flush() has returned and the terminal action failed. */
void settings_shutdown_cancel(void);

/* Upserts a Saved Servers profile by URL. Does not write disk -- call
 * settings_save() after, same as every other settings mutation. */
void settings_subsonic_server_upsert(player_settings_t * settings, const char * url, const char * username,
                                      const char * password, bool verify_tls);

/* Settings > System > Factory Reset: wipes all configuration files and data
 * in /usr/data except the "mnt" directory (the SD card mount point), then
 * reboots into default settings. Host builds remove only the settings files. */
void settings_factory_reset(void);
/* Terminal worker only, after shutdown persistence has completed. */
void settings_factory_reset_commit(void);


extern player_settings_t current_settings;
#endif /* SETTINGS_H */

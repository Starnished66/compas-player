#include "../../library/metadata/db/metadata_db.h"
#include <float.h>
#include "settings.h"
#include "../system/logging/debug_log.h"
#include <pthread.h>
player_settings_t current_settings;

/* Guards remote_control_pin: it is rewritten by the remote worker threads
 * while other threads copy or write out whole settings. */
static pthread_mutex_t settings_pin_mutex = PTHREAD_MUTEX_INITIALIZER;

void settings_set_remote_control_pin(player_settings_t * settings, const char * pin) {
    pthread_mutex_lock(&settings_pin_mutex);
    snprintf(settings->remote_control_pin, sizeof(settings->remote_control_pin), "%s", pin);
    pthread_mutex_unlock(&settings_pin_mutex);
}

/* Copies *settings, taking the PIN consistently. */
static void settings_snapshot(player_settings_t * dst, const player_settings_t * src) {
    pthread_mutex_lock(&settings_pin_mutex);
    *dst = *src;
    pthread_mutex_unlock(&settings_pin_mutex);
}
#include "../updates/firmware_update.h"
#include "../system/lifecycle/idle_shutdown.h"
#include "../process/subprocess.h"
#include "../../library/remote/subsonic/subsonic_saved_servers.h"
#include "storage_paths.h"
#include "bt_ssc_settings.h"
#include "bt_rc_trust_settings.h"
#include "settings_registry.h"
#include "../text/utf8_util.h"
#include "../../ui/player/layout/player_layouts.h"

#include <dirent.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <sys/stat.h>

#ifdef HOST_BUILD
  #define SETTINGS_DIR_PATH "."
#else
  /* /usr/data is the device's persistent ubifs partition (survives reboots,
   * unlike /tmp) -- the same place the stock firmware keeps its own small
   * settings files (theme_id, region, etc). */
  #define SETTINGS_DIR_PATH "/usr/data"
#endif

#define SETTINGS_TMP_FILE_PATH SETTINGS_FILE_PATH ".tmp"

/* Settings that load and save as a plain 0/1, integer or string, with no
 * validation or migration. Anything with rules of its own stays explicit in
 * settings_load() and settings_record_write(). */
typedef enum { PF_BOOL, PF_INT, PF_STR } pfield_kind_t;
typedef struct {
    const char * key;
    pfield_kind_t kind;
    size_t offset;
    size_t size;
} pfield_t;

/* _Generic rejects at compile time a field whose type does not match its kind. */
#define PF_AT(f, type) _Generic(((player_settings_t *) 0)->f, type: offsetof(player_settings_t, f))
#define PF_SIZE(f) sizeof(((player_settings_t *) 0)->f)
#define PF(k, kind, f) PF_##kind(k, f)
#define PF_PF_BOOL(k, f) { k, PF_BOOL, PF_AT(f, bool), PF_SIZE(f) }
#define PF_PF_INT(k, f) { k, PF_INT, PF_AT(f, int), PF_SIZE(f) }
#define PF_PF_STR(k, f) { k, PF_STR, PF_AT(f, char *), PF_SIZE(f) }
#define PF_BOOK(i) PF("book_path_" #i, PF_STR, book_positions[i].path), \
                   PF("book_scroll_" #i, PF_INT, book_positions[i].scroll)
static const pfield_t plain_fields[] = {
    PF_BOOK(0), PF_BOOK(1), PF_BOOK(2), PF_BOOK(3),
    PF_BOOK(4), PF_BOOK(5), PF_BOOK(6), PF_BOOK(7),
    PF_BOOK(8), PF_BOOK(9), PF_BOOK(10), PF_BOOK(11),
    PF_BOOK(12), PF_BOOK(13), PF_BOOK(14), PF_BOOK(15),
    PF("native_play_through_folders", PF_BOOL, native_play_through_folders),
    PF("native_play_through_albums", PF_BOOL, native_play_through_albums),
    PF("native_audio_migrated", PF_BOOL, native_audio_migrated),
    PF("native_gain_mode", PF_INT, native_gain_mode),
    PF("car_mode_gain_mode", PF_INT, car_mode_gain_mode),
    PF("car_mode_saved_gain_mode", PF_INT, car_mode_saved_gain_mode),
    PF("native_mseb", PF_STR, native_mseb),
    PF("native_soundstage", PF_STR, native_soundstage),
    PF("file_sort_reverse", PF_BOOL, file_sort_reverse),
    PF("all_songs_sort_reverse", PF_BOOL, all_songs_sort_reverse),
    PF("artist_albums_sort_reverse", PF_BOOL, artist_albums_sort_reverse),
    PF("album_artist_albums_sort_reverse", PF_BOOL, album_artist_albums_sort_reverse),
    PF("mono_audio", PF_BOOL, mono_audio),
    PF("channel_balance", PF_INT, channel_balance),
    PF("setup_complete", PF_BOOL, setup_complete),
    PF("setup_intro_played", PF_BOOL, setup_intro_played),
    PF("setup_step", PF_INT, setup_step),
    PF("setup_scan_music", PF_BOOL, setup_scan_music),
    PF("last_track", PF_STR, last_track),
    PF("last_source_kind", PF_INT, last_source_kind),
    PF("last_source_name", PF_STR, last_source_name),
    PF("resume_mode", PF_INT, resume_mode),
    PF("play_pause_button_mode", PF_INT, play_pause_button_mode),
    PF("volume_lock_screen_off", PF_BOOL, volume_lock_screen_off),
    PF("hw_seek_step_seconds", PF_INT, hw_seek_step_seconds),
    PF("accent_dynamic", PF_BOOL, accent_dynamic),
    PF("lyrics_accent_dynamic", PF_BOOL, lyrics_accent_dynamic),
    PF("startup_splash_tint", PF_BOOL, startup_splash_tint),
    PF("titlebar_icon_tint", PF_BOOL, titlebar_icon_tint),
    PF("crossfade", PF_BOOL, crossfade_enabled),
    PF("gapless", PF_BOOL, gapless_enabled),
    PF("replaygain_mode", PF_INT, replaygain_mode),
    PF("animation_scale", PF_INT, animation_scale),
    PF("car_mode_enabled", PF_BOOL, car_mode_enabled),
    PF("car_mode_autoresume_enabled", PF_BOOL, car_mode_autoresume_enabled),
    PF("inline_remote_enabled", PF_BOOL, inline_remote_enabled),
    PF("lyrics_enabled", PF_BOOL, lyrics_enabled),
    PF("lyrics_keep_screen_on", PF_BOOL, lyrics_keep_screen_on),
    PF("subsonic_url", PF_STR, subsonic_url),
    PF("subsonic_username", PF_STR, subsonic_username),
    PF("subsonic_password", PF_STR, subsonic_password),
    PF("subsonic_verify_tls", PF_BOOL, subsonic_verify_tls),
    PF("bt_volume_sync", PF_BOOL, bt_volume_sync_enabled),
    PF("bt_dac_mode", PF_BOOL, bt_dac_mode_enabled),
    PF("dac_nos", PF_BOOL, dac_nos),
    PF("bt_speexrate", PF_BOOL, bt_speexrate_enabled),
    PF("bt_codec", PF_STR, bt_codec),
    PF("bt_hide_unnamed_devices", PF_BOOL, bt_hide_unnamed_devices),
    PF("wifi_restore_at_startup", PF_BOOL, wifi_restore_at_startup),
    PF("bt_restore_at_startup", PF_BOOL, bt_restore_at_startup),
    PF("wifi_last_on", PF_BOOL, wifi_last_on),
    PF("bt_last_on", PF_BOOL, bt_last_on),
    PF("wifi_dac_mode", PF_BOOL, wifi_dac_mode_enabled),
    PF("dlna_renderer_enabled", PF_BOOL, dlna_renderer_enabled),
    PF("remote_control_enabled", PF_BOOL, remote_control_enabled),
    PF("screen_timeout_enabled", PF_BOOL, screen_timeout_enabled),
    PF("screen_timeout_seconds", PF_INT, screen_timeout_seconds),
    PF("screen_dimming_enabled", PF_BOOL, screen_dimming_enabled),
    PF("screen_dim_delay_seconds", PF_INT, screen_dim_delay_seconds),
    PF("hide_player_topbar", PF_BOOL, hide_player_topbar),
    PF("hide_player_back_button", PF_BOOL, hide_player_back_button),
    PF("screen_upside_down", PF_BOOL, screen_upside_down),
    PF("led_indicator_enabled", PF_BOOL, led_indicator_enabled),
    PF("db_logging_enabled", PF_BOOL, db_logging_enabled),
    PF("auto_update_check", PF_BOOL, auto_update_check),
    PF("screenshot_combo_enabled", PF_BOOL, screenshot_combo_enabled),
    PF("charge_limiter_enabled", PF_BOOL, charge_limiter_enabled),
    PF("charge_limit_percent", PF_INT, charge_limit_percent),
    PF("safe_charging_enabled", PF_BOOL, safe_charging_enabled),
    PF("show_battery_percent", PF_BOOL, show_battery_percent),
    PF("show_artist_images", PF_BOOL, show_artist_images),
    PF("peq_graph_include_preamp", PF_BOOL, peq_graph_include_preamp),
    PF("auto_update_library", PF_BOOL, auto_update_library),
    PF("join_albums", PF_BOOL, join_albums),
    PF("idle_shutdown_enabled", PF_BOOL, idle_shutdown_enabled),
    PF("idle_shutdown_minutes", PF_INT, idle_shutdown_minutes),
    PF("idle_suspend_enabled", PF_BOOL, idle_suspend_enabled),
    PF("idle_suspend_default_migrated", PF_BOOL, idle_suspend_default_migrated),
    PF("music_cover_flow_default_migrated", PF_BOOL, music_cover_flow_default_migrated),
    PF("usb_mode", PF_INT, usb_mode),
    PF("wireless_adb", PF_BOOL, wireless_adb_enabled),
    PF("usb_dac_mode", PF_BOOL, usb_dac_mode_enabled),
    PF("usb_dac_disable_charging", PF_BOOL, usb_dac_disable_charging),
    PF("play_mode", PF_INT, play_mode),
    PF("swipe_up_home_enabled", PF_BOOL, swipe_up_home_enabled),
    PF("home_swipe_page", PF_STR, home_swipe_page),
    PF("quick_drawer_volume_visible", PF_BOOL, quick_drawer_volume_visible),
    PF("quick_drawer_brightness_visible", PF_BOOL, quick_drawer_brightness_visible),
    PF("quick_drawer_enabled", PF_BOOL, ui_customization.drawer_enabled),
    PF("quick_drawer_eq_visible", PF_BOOL, ui_customization.drawer_eq_visible),
    PF("startup_volume_fixed_enabled", PF_BOOL, startup_volume_fixed_enabled),
    PF("startup_volume_fixed_percent", PF_INT, startup_volume_fixed_percent),
    PF("max_volume_percent", PF_INT, max_volume_percent),
    PF("line_out", PF_BOOL, line_out),
    PF("dsd_gain_db", PF_INT, dsd_gain_db),
    PF("sleep_timer_minutes", PF_INT, sleep_timer_minutes),
    PF("timezone", PF_STR, timezone),
    PF("hostname", PF_STR, hostname),
    PF("font_size_tier", PF_INT, font_size_tier),
    PF("lyrics_font_size_tier", PF_INT, lyrics_font_size_tier),
    PF("brightness_percent", PF_INT, brightness_percent),
    PF("clock_24h", PF_BOOL, clock_24h),
    PF("clock_automatic", PF_BOOL, clock_automatic),
};
#undef PF
#undef PF_PF_BOOL
#undef PF_PF_INT
#undef PF_PF_STR
#undef PF_AT
#undef PF_SIZE

static bool plain_field_parse(player_settings_t * s, const char * key, const char * value) {
    for (size_t i = 0; i < sizeof(plain_fields) / sizeof(plain_fields[0]); i++) {
        const pfield_t * field = &plain_fields[i];
        if (strcmp(key, field->key) != 0) continue;
        void * dst = (unsigned char *) s + field->offset;
        switch (field->kind) {
            case PF_BOOL:
                *(bool *) dst = strcmp(value, "1") == 0;
                break;
            case PF_INT:
                *(int *) dst = atoi(value);
                break;
            case PF_STR:
                snprintf(dst, field->size, "%s", value);
                break;
        }
        return true;
    }
    return false;
}

static void plain_fields_write(FILE * f, const player_settings_t * s) {
    for (size_t i = 0; i < sizeof(plain_fields) / sizeof(plain_fields[0]); i++) {
        const pfield_t * field = &plain_fields[i];
        const void * src = (const unsigned char *) s + field->offset;
        switch (field->kind) {
            case PF_BOOL:
                fprintf(f, "%s=%d\n", field->key, *(const bool *) src ? 1 : 0);
                break;
            case PF_INT:
                fprintf(f, "%s=%d\n", field->key, *(const int *) src);
                break;
            case PF_STR:
                fprintf(f, "%s=%s\n", field->key, (const char *) src);
                break;
        }
    }
}

static int normalize_keyboard_layout(int layout) {
    if (layout == KEYBOARD_LAYOUT_LEGACY_4 ||
        layout == KEYBOARD_LAYOUT_LEGACY_5 ||
        layout == KEYBOARD_LAYOUT_LEGACY_6) return KEYBOARD_LAYOUT_QWERTY;
    if (layout < KEYBOARD_LAYOUT_T9 || layout > KEYBOARD_LAYOUT_UKRAINIAN)
        return KEYBOARD_LAYOUT_QWERTY;
    return layout;
}

/* These names are part of the on-disk settings format. Keep them stable if
 * enum ordering or display labels change. */
static const char * const button_setting_names[BUTTON_MAPPING_BUTTON_COUNT] = {
    "power", "play_pause", "next", "previous", "volume_up", "volume_down"
};
static button_mapping_action_t * binding_action(button_mapping_binding_t *binding, int gesture) {
    switch (gesture) {
        case BUTTON_MAPPING_GESTURE_TAP: return &binding->tap;
        case BUTTON_MAPPING_GESTURE_DOUBLE: return &binding->double_tap;
        case BUTTON_MAPPING_GESTURE_HOLD_FIRST:
        case BUTTON_MAPPING_GESTURE_HOLD_REPEAT: return &binding->hold;
        default: return NULL;
    }
}

/* New button mapping values are small decimal enum numbers. Accept only a
 * complete sequence of ASCII digits in range; malformed values keep DEFAULT. */
static bool parse_button_action(const char *value, button_mapping_action_t *out) {
    if (!value || !value[0] || !out) return false;
    unsigned int parsed = 0;
    for (const unsigned char *p = (const unsigned char *)value; *p; ++p) {
        if (*p < '0' || *p > '9') return false;
        unsigned int digit = (unsigned int)(*p - '0');
        if (parsed > ((unsigned int)BUTTON_MAPPING_ACTION_COUNT - 1u - digit) / 10u) return false;
        parsed = parsed * 10u + digit;
    }
    *out = (button_mapping_action_t)parsed;
    return true;
}

static bool parse_double_setting(const char *value, double lo, double hi, double *out) {
    char *end;
    errno = 0;
    double parsed = strtod(value, &end);
    if (end == value || *end || errno || !isfinite(parsed) || parsed < lo || parsed > hi) return false;
    *out = parsed;
    return true;
}

static float parse_volume_setting(const char *value, float fallback) {
    double parsed;
    return parse_double_setting(value, 0.0, 1.0, &parsed) ? (float)parsed : fallback;
}

static int parse_album_sort_setting(const char *value) {
    char *end;
    long mode = strtol(value, &end, 10);
    return end != value && !*end && mode >= 0 && mode <= METADATA_DB_ALBUM_SORT_RATING &&
           album_sort_mode_valid((int)mode) ? (int)mode : 0;
}

/* Parse an unsigned decimal setting without accepting signs, trailing text,
 * or values that overflow uint32_t. */
static bool parse_u32_setting(const char *value, uint32_t *out) {
    if (!value || !value[0] || !out) return false;
    uint32_t parsed = 0;
    for (const unsigned char *p = (const unsigned char *)value; *p; ++p) {
        if (*p < '0' || *p > '9') return false;
        uint32_t digit = (uint32_t)(*p - '0');
        if (parsed > (UINT32_MAX - digit) / 10u) return false;
        parsed = parsed * 10u + digit;
    }
    *out = parsed;
    return true;
}

static bool parse_button_binding_key(const char *key, int *button, int *gesture) {
    if (!key || !button || !gesture) return false;
    static const char * const setting_gesture_names[] = { "tap", "double", "hold" };
    for (int b = 0; b < BUTTON_MAPPING_BUTTON_COUNT; ++b) {
        for (int g = 0; g < 3; ++g) {
            char expected[64];
            snprintf(expected, sizeof(expected), "button_binding_%s_%s",
                     button_setting_names[b], setting_gesture_names[g]);
            if (strcmp(key, expected) == 0) {
                *button = b;
                *gesture = g;
                return true;
            }
        }
    }
    return false;
}

const int SCREEN_TIMEOUT_STEPS[SCREEN_TIMEOUT_STEP_COUNT] = { 15, 30, 60, 120, 300, 600, 1800 };
const int SCREEN_DIM_DELAY_STEPS[SCREEN_DIM_DELAY_STEP_COUNT] = { 5, 10, 15, 30, 60, 120, 300 };
const int CHARGE_LIMIT_STEPS[CHARGE_LIMIT_STEP_COUNT] = { 80, 85, 90 };
const int IDLE_SHUTDOWN_STEPS[IDLE_SHUTDOWN_STEP_COUNT] = { 10, 15, 30, 60, 120 };
const int SLEEP_TIMER_STEPS[SLEEP_TIMER_STEP_COUNT] = { 5, 10, 15, 20, 30, 45, 60, 90, 120, 180 };

bool settings_validate_subfolder(const char *value, char *out, size_t out_size) {
    if (!value || !out || out_size == 0) return false;
    size_t length = strlen(value);
    if (length >= out_size) return false;
    if (length == 0) { out[0] = '\0'; return true; }

    char valid_utf8[SETTINGS_SUBFOLDER_MAX];
    utf8_truncate_safe_bounded(valid_utf8, sizeof(valid_utf8), value, length);
    if (strcmp(valid_utf8, value) != 0) return false;

    size_t component_length = 0;
    bool component_start = true;
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)value[i];
        if (c == '/') {
            if (component_length == 0) return false;
            component_length = 0;
            component_start = true;
            continue;
        }
        if (c == '\\' || (c < 0x80 && strchr(":*?\"<>|", c)) || c < 0x20 || c == 0x7F ||
            (component_start && c == '.')) return false;
        component_start = false;
        if (++component_length > 255) return false;
    }
    if (component_length == 0) return false;
    memcpy(out, value, length + 1);
    return true;
}

/* Snap hand-edited and legacy values onto the same presets used by the UI. */
static int nearest_step(int value, const int * steps, int count) {
    int best = steps[0];
    int best_diff = abs(value - best);
    for (int i = 1; i < count; i++) {
        int diff = abs(value - steps[i]);
        if (diff < best_diff) {
            best_diff = diff;
            best = steps[i];
        }
    }
    return best;
}

static bool valid_bt_output_mac(const char * value) {
    if (!value || strlen(value) != 17) return false;
    for (int i = 0; i < 17; i++) {
        if (i == 2 || i == 5 || i == 8 || i == 11 || i == 14) {
            if (value[i] != ':') return false;
        } else {
            const char c = value[i];
            const bool hex = (c >= '0' && c <= '9') ||
                             (c >= 'a' && c <= 'f') ||
                             (c >= 'A' && c <= 'F');
            if (!hex) return false;
        }
    }
    return true;
}

static bool valid_remote_control_pin(const char * value) {
    if (!value) return false;
    size_t length = strlen(value);
    if (length < 4 || length > REMOTE_CONTROL_PIN_MAX_LENGTH) return false;
    for (size_t i = 0; i < length; i++) {
        if (value[i] < '0' || value[i] > '9') return false;
    }
    return true;
}

static bool valid_setup_plugin_id(const char * value) {
    if (!value || !value[0] || strlen(value) >= SETTINGS_SETUP_PLUGIN_ID_MAX ||
        !((*value >= 'a' && *value <= 'z') || (*value >= '0' && *value <= '9'))) return false;
    for (const unsigned char * p = (const unsigned char *) value; *p; ++p) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') ||
              *p == '.' || *p == '_' || *p == '-')) return false;
    }
    return true;
}

static void set_resume_defaults(player_settings_t *out) {
    out->last_track[0] = '\0';
    memset(out->book_positions, 0, sizeof(out->book_positions));
    out->last_position = 0.0;
    out->last_source_kind = 0;
    out->last_source_name[0] = '\0';
}

/* Missing Car mode gains follow the current gain so an update changes nothing. */
static void default_car_mode_gains(player_settings_t * out) {
    int gain = out->native_gain_mode == 1;
    if (out->car_mode_gain_mode != 0 && out->car_mode_gain_mode != 1) out->car_mode_gain_mode = gain;
    if (out->car_mode_saved_gain_mode != 0 && out->car_mode_saved_gain_mode != 1)
        out->car_mode_saved_gain_mode = gain;
}

static void set_connection_defaults(player_settings_t * out) {
    out->subsonic_url[0] = '\0';
    out->subsonic_username[0] = '\0';
    out->subsonic_password[0] = '\0';
    out->subsonic_verify_tls = true;
    out->subsonic_stream_quality = 0;
    out->subsonic_download_subfolder[0] = '\0';
    out->files_root[0] = '\0';
    out->subsonic_download_layout = 0;
    memset(out->subsonic_saved, 0, sizeof(out->subsonic_saved));
    out->subsonic_saved_count = 0;
    out->bt_volume_sync_enabled = true;
    out->dac_filter = 0;
    out->dac_nos = false;
    out->dac_dre = true;
    out->usb_dsd_output = USB_DSD_OUTPUT_PCM;
    out->dsd_gain_db = 0;
    out->bt_dac_mode_enabled = false;
    out->bt_speexrate_enabled = true;
    out->bt_sample_rate = 0;
    out->bt_device_rate_count = 0;
    memset(out->bt_device_rates, 0, sizeof(out->bt_device_rates));
    out->bt_ssc_device_count = 0;
    memset(out->bt_ssc_devices, 0, sizeof(out->bt_ssc_devices));
    out->bt_rc_trusted_count = 0;
    memset(out->bt_rc_trusted, 0, sizeof(out->bt_rc_trusted));
    snprintf(out->bt_codec, sizeof(out->bt_codec), "auto");
    out->bt_last_output_mac[0] = '\0';
    out->bt_hide_unnamed_devices = true;
    out->wifi_restore_at_startup = false;
    out->bt_restore_at_startup = false;
    out->wifi_last_on = false;
    out->bt_last_on = false;
    out->wifi_dac_mode_enabled = false;
    out->dlna_renderer_enabled = false;
    out->remote_control_enabled = false;
    out->remote_control_pin[0] = '\0';
}

static void set_screen_and_power_defaults(player_settings_t * out) {
    out->screen_timeout_enabled = true;
    out->screen_timeout_seconds = 30;
    out->screen_dimming_enabled = true;
    out->screen_dim_delay_seconds = 10;
    out->hide_player_topbar = true;
    out->hide_player_back_button = false;
    out->topbar_hidden_elements = 0;
    out->topbar_clock_position = TOPBAR_CLOCK_CENTER;
    out->screen_upside_down = false;
    out->led_indicator_enabled = true;
    out->db_logging_enabled = false; /* opt-in developer diagnostic, off by default */
    out->screenshot_combo_enabled = false;
    out->charge_limiter_enabled = false; /* opt-in: a real behavior change the user should choose, not a default surprise */
    out->charge_limit_percent = 85;
    out->safe_charging_enabled = false; /* off means leave the PMIC charge-current setting untouched */
    out->show_battery_percent = true; /* on by default -- matches every previous version's always-on behavior */
    out->show_artist_images = true;
}

static void set_library_defaults(player_settings_t * out) {
    out->auto_update_library = false;
    out->join_albums = false;
    out->peq_graph_include_preamp = false;
    out->file_sort_mode = 0;
    out->file_sort_reverse = false;
    out->album_sort_mode = 0;
    out->album_sort_reverse = false;
    out->all_songs_sort_mode = 0;
    out->all_songs_sort_reverse = false;
    out->artist_albums_sort_mode = 0;
    out->artist_albums_sort_reverse = false;
    out->album_artist_albums_sort_mode = 0;
    out->album_artist_albums_sort_reverse = false;
    out->genre_view_mode = 0;
}

static void set_defaults(player_settings_t * out) {
    out->native_audio_migrated = false;
    out->native_gain_mode = -1;
    out->car_mode_gain_mode = -1;
    out->car_mode_saved_gain_mode = -1;
    out->native_mseb[0] = 0;
    out->native_soundstage[0] = 0;
    out->mono_audio = false;
    out->channel_balance = 0;
    out->native_play_through_folders = false;
    out->native_play_through_albums = false;
    out->setup_complete = false;
    out->setup_intro_played = false;
    out->setup_step = 0;
    memset(out->setup_plugin_ids, 0, sizeof(out->setup_plugin_ids));
    out->setup_layout_plugin_id[0] = '\0';
    out->setup_scan_music = true;
    out->volume = 1.0f;
    set_resume_defaults(out);
    out->resume_mode = 0;
    out->play_pause_button_mode = 0;
    for (int i = 0; i < BUTTON_MAPPING_BUTTON_COUNT; ++i) {
        out->button_bindings[i].tap = BUTTON_MAPPING_ACTION_DEFAULT;
        out->button_bindings[i].double_tap = BUTTON_MAPPING_ACTION_DEFAULT;
        out->button_bindings[i].hold = BUTTON_MAPPING_ACTION_DEFAULT;
    }
    out->volume_lock_screen_off = false;
    out->hw_seek_step_seconds = 3;
    out->accent_color = DEFAULT_ACCENT_COLOR;
    out->accent_dynamic = false;
    out->lyrics_accent_dynamic = true;
    out->accent_dynamic_color = 0;
    out->accent_dynamic_color_valid = false;
    out->startup_splash_tint = false;
    out->titlebar_icon_tint = false;
    out->crossfade_enabled = false;
    out->gapless_enabled = true; /* on by default -- see settings.h */
    out->replaygain_mode = 1; /* Per Track -- preserves the old replaygain_enabled=true default */
    out->animation_scale = 100;
    out->car_mode_enabled = false;
    out->car_mode_autoresume_enabled = true;
    out->inline_remote_enabled = true;
    out->lyrics_enabled = true;
    out->lyrics_keep_screen_on = true;
    set_connection_defaults(out);
    set_screen_and_power_defaults(out);
    set_library_defaults(out);
    /* Defaults on: a device left screen-off with idle_shutdown_enabled=false
     * sits at full power indefinitely. Suspend-to-RAM (not a full poweroff)
     * avoids resetting the music queue. 10 minutes (IDLE_SHUTDOWN_STEPS min)
     * to reliably catch devices left idle. */
    out->idle_shutdown_enabled = true;
    out->idle_shutdown_minutes = 10;
    out->idle_suspend_enabled = true;
    out->idle_suspend_default_migrated = true; /* prevent older releases from re-migrating saved preferences */
    out->music_cover_flow_default_migrated = true; /* fresh installs already have the new default */
    out->usb_mode = 0; /* USB_MODE_STORAGE -- see settings.h's own comment on why this is a plain int */
    out->wireless_adb_enabled = false;
    out->usb_dac_mode_enabled = false;
    out->usb_dac_disable_charging = true;
    out->play_mode = 0; /* PLAY_MODE_SEQUENTIAL */
    out->swipe_up_home_enabled = true;
    snprintf(out->home_swipe_page, sizeof(out->home_swipe_page), "queue");
    out->quick_drawer_volume_visible = true;
    out->quick_drawer_brightness_visible = true;
    ui_customization_defaults(&out->ui_customization);
    out->startup_volume_fixed_enabled = true; /* matches stock's own default */
    out->startup_volume_fixed_percent = 20;
    out->car_mode_volume_percent = 80;
    out->max_volume_percent = 100;
    out->line_out = false;
    out->sleep_timer_minutes = 15;
    out->timezone[0] = '\0';
    out->hostname[0] = '\0'; /* empty -- stock's own /usr/resource/hostname stays in effect */
    out->font_size_tier = 1;
    out->keyboard_layout = KEYBOARD_LAYOUT_QWERTY;
    out->lyrics_font_size_tier = 1; /* Medium -- see settings.h's own comment */
    out->brightness_percent = 80;
    out->clock_24h = true; /* matches the app's original, only-ever clock format -- existing installs see no change */
    out->clock_automatic = true;
    out->clock_manual_epoch = 0;
    out->clock_system_reference = 0;
    out->auto_update_check = true;
    out->update_check_last = 0;
    out->custom_font[0] = '\0';
    snprintf(out->player_layout, sizeof(out->player_layout), "%s", PLAYER_LAYOUT_ID_NEW_INSTALL);
    snprintf(out->language, sizeof(out->language), "en");
}

void settings_subsonic_server_upsert(player_settings_t * settings, const char * url, const char * username,
                                      const char * password, bool verify_tls) {
    if (!settings || !url || !url[0]) return;
    int found = -1;
    for (int i = 0; i < settings->subsonic_saved_count; i++) {
        if (strcmp(settings->subsonic_saved[i].url, url) == 0) {
            found = i;
            break;
        }
    }
    if (found < 0) {
        if (settings->subsonic_saved_count >= SETTINGS_SUBSONIC_SAVED_MAX) return;
        found = settings->subsonic_saved_count++;
        memset(&settings->subsonic_saved[found], 0, sizeof(settings->subsonic_saved[found]));
    }
    snprintf(settings->subsonic_saved[found].url, sizeof(settings->subsonic_saved[found].url), "%s", url);
    snprintf(settings->subsonic_saved[found].username, sizeof(settings->subsonic_saved[found].username), "%s",
             username ? username : "");
    snprintf(settings->subsonic_saved[found].password, sizeof(settings->subsonic_saved[found].password), "%s",
             password ? password : "");
    settings->subsonic_saved[found].verify_tls = verify_tls;
}

static void upsert_current_subsonic_url(player_settings_t * out) {
    if (out->subsonic_saved_count == 0 && out->subsonic_url[0]) {
        settings_subsonic_server_upsert(out, out->subsonic_url, out->subsonic_username, out->subsonic_password,
                                        out->subsonic_verify_tls);
    }
}

/* Sidecar is what gui.c reads (via metadata_db_load_subsonic_servers()).
 * Union settings.subsonic_saved into it, then mirror up to
 * SETTINGS_SUBSONIC_SAVED_MAX sidecar rows back into settings so
 * settings_save() still keeps a copy on /usr/data. Identical rows are not
 * rewritten -- upsert itself skips a no-op save. */
static void sync_subsonic_saved_sidecar(player_settings_t * out) {
    subsonic_saved_server_t * rows = NULL;
    int n = 0;
    subsonic_saved_servers_load(&rows, &n);

    bool wrote = false;
    for (int i = 0; i < out->subsonic_saved_count; i++) {
        if (!out->subsonic_saved[i].url[0]) continue;
        int found = -1;
        for (int j = 0; j < n; j++) {
            if (strcmp(rows[j].url, out->subsonic_saved[i].url) == 0) {
                found = j;
                break;
            }
        }
        if (found >= 0 && strcmp(rows[found].username, out->subsonic_saved[i].username) == 0 &&
            strcmp(rows[found].password, out->subsonic_saved[i].password) == 0 &&
            rows[found].verify_tls == out->subsonic_saved[i].verify_tls) {
            continue;
        }
        subsonic_saved_servers_upsert(out->subsonic_saved[i].url, out->subsonic_saved[i].username,
                                      out->subsonic_saved[i].password, out->subsonic_saved[i].verify_tls);
        wrote = true;
    }

    if (wrote) {
        free(rows);
        rows = NULL;
        n = 0;
        subsonic_saved_servers_load(&rows, &n);
    }

    if (n > 0) {
        int copy = n < SETTINGS_SUBSONIC_SAVED_MAX ? n : SETTINGS_SUBSONIC_SAVED_MAX;
        memset(out->subsonic_saved, 0, sizeof(out->subsonic_saved));
        out->subsonic_saved_count = copy;
        for (int i = 0; i < copy; i++) {
            snprintf(out->subsonic_saved[i].url, sizeof(out->subsonic_saved[i].url), "%s", rows[i].url);
            snprintf(out->subsonic_saved[i].username, sizeof(out->subsonic_saved[i].username), "%s", rows[i].username);
            snprintf(out->subsonic_saved[i].password, sizeof(out->subsonic_saved[i].password), "%s", rows[i].password);
            out->subsonic_saved[i].verify_tls = rows[i].verify_tls;
        }
    }
    free(rows);
}

static void finish_album_sort_settings(player_settings_t *out, bool artist_albums_sort_seen,
                                        bool album_artist_albums_sort_seen) {
    /* Existing installs inherit their previous global album order in each
     * nested collection until the user chooses a context-specific order. */
    if (!artist_albums_sort_seen)
        out->artist_albums_sort_mode = out->album_sort_mode <= 2 ? out->album_sort_mode : 0;
    if (!album_artist_albums_sort_seen)
        out->album_artist_albums_sort_mode = out->album_sort_mode <= 2 ? out->album_sort_mode : 0;
    /* Rating is descending only; value 8 avoids the existing reverse bit (4). */
    if (!album_sort_mode_has_reverse(out->album_sort_mode)) out->album_sort_reverse = false;
}

/* Once: an untouched Music order (Cover Flow off or on but not moved) takes
 * the new default, which lists Cover Flow first. Customised orders stay. */
static void migrate_music_cover_flow_default(player_settings_t * out) {
    if (out->music_cover_flow_default_migrated) return;
    #define LEGACY_MUSIC_ORDER "files,artists,albums,album_artist,genres,all_songs,playlists"
    char * text = out->ui_customization.music_order_text;
    if (strcmp(text, LEGACY_MUSIC_ORDER) == 0 || strcmp(text, LEGACY_MUSIC_ORDER ",cover_flow") == 0) {
        ui_customization_t fresh;
        ui_customization_defaults(&fresh);
        snprintf(text, sizeof(out->ui_customization.music_order_text), "%s", fresh.music_order_text);
    }
    out->music_cover_flow_default_migrated = true;
}
#undef LEGACY_MUSIC_ORDER

int settings_charge_limit(const player_settings_t * settings) {
    return settings->charge_limiter_enabled ? settings->charge_limit_percent : 0;
}

/* What the file held, for the migrations that run once it is all read. */
typedef struct {
    bool play_button_mapping_seen;
    bool artist_albums_sort_seen;
    bool album_artist_albums_sort_seen;
    bool car_mode_volume_percent_seen;
    bool legacy_car_mode_volume_percent_seen;
    int legacy_car_mode_volume_percent;
} settings_load_state_t;

/* Each parser below takes the keys of one topic and returns false for any
 * other key. A key belongs to exactly one of them. */
static bool parse_setup_key(player_settings_t * out, const char * key, const char * value) {
    if (strncmp(key, "setup_plugin_id_", 16) == 0) {
        int idx = -1;
        char extra;
        if (sscanf(key, "setup_plugin_id_%d%c", &idx, &extra) == 1 &&
            idx >= 0 && idx < SETTINGS_SETUP_PLUGIN_MAX && valid_setup_plugin_id(value)) {
            snprintf(out->setup_plugin_ids[idx], sizeof(out->setup_plugin_ids[idx]), "%s", value);
        }
    } else if (strcmp(key, "setup_layout_plugin_id") == 0) {
        if (valid_setup_plugin_id(value))
            snprintf(out->setup_layout_plugin_id, sizeof(out->setup_layout_plugin_id), "%s", value);
    } else {
        return false;
    }
    return true;
}

static bool parse_playback_key(player_settings_t * out, settings_load_state_t * load, const char * key, const char * value) {
    if (strcmp(key, "volume") == 0) {
        out->volume = parse_volume_setting(value, out->volume);
    } else if (strcmp(key, "last_position") == 0) {
        parse_double_setting(value, 0.0, DBL_MAX, &out->last_position);
    } else if (strcmp(key, "replaygain_enabled") == 0) {
        /* Legacy on/off key, from before the Off/Per Track/Per Album
         * mode selector -- settings_save() only ever writes the new
         * "replaygain_mode" key going forward, so an old config file has
         * this one but never both; if both somehow appear, whichever
         * comes later in the file wins (plain sequential key parsing),
         * same as every other key here. */
        out->replaygain_mode = (strcmp(value, "1") == 0) ? 1 : 0;
    } else if (strcmp(key, "car_mode_startup_volume_percent") == 0) {
        load->legacy_car_mode_volume_percent = atoi(value);
        load->legacy_car_mode_volume_percent_seen = true;
    } else if (strcmp(key, "car_mode_volume_percent") == 0) {
        out->car_mode_volume_percent = atoi(value);
        load->car_mode_volume_percent_seen = true;
    } else {
        return false;
    }
    return true;
}

static bool parse_dac_key(player_settings_t * out, const char * key, const char * value) {
    if (strcmp(key, "dac_filter") == 0) {
        out->dac_filter = value[0] >= '0' && value[0] <= '3' && value[1] == '\0'
            ? value[0] - '0' : 0;
    } else if (strcmp(key, "dac_dre") == 0) {
        out->dac_dre = true;
        if (strcmp(value, "0") == 0) out->dac_dre = false;
        else if (strcmp(value, "1") == 0) out->dac_dre = true;
    } else if (strcmp(key, "usb_dsd_output") == 0) {
        out->usb_dsd_output = value[0] >= '0' && value[0] <= '2' && value[1] == '\0'
            ? value[0] - '0' : USB_DSD_OUTPUT_PCM;
    } else {
        return false;
    }
    return true;
}

static bool parse_bluetooth_key(player_settings_t * out, const char * key, const char * value) {
    if (strcmp(key, "bt_device_rate") == 0) {
        /* "AA:BB:CC:DD:EE:FF,44100" */
        const char * comma = strchr(value, ',');
        char mac[18] = "";
        bool mac_length_ok = comma && (size_t) (comma - value) == 17;
        if (mac_length_ok) {
            memcpy(mac, value, 17);
            mac[17] = '\0';
        }
        char * rate_end = NULL;
        unsigned long parsed = comma ? strtoul(comma + 1, &rate_end, 10) : 0;
        /* A malformed line is dropped rather than stored: a bad rate here
         * would be pushed straight at the Bluetooth daemon. */
        if (comma && out->bt_device_rate_count < BT_DEVICE_RATE_MAX &&
                mac_length_ok && valid_bt_output_mac(mac) &&
                rate_end && rate_end != comma + 1 && *rate_end == '\0' &&
                (parsed == 0 || (parsed >= 8000 && parsed <= 192000))) {
            int i = out->bt_device_rate_count++;
            memcpy(out->bt_device_rates[i].mac, mac, sizeof(mac));
            out->bt_device_rates[i].rate = (unsigned int) parsed;
        }
    } else if (strcmp(key, "bt_ssc_device") == 0) {
        bt_ssc_settings_parse(out, value);
    } else if (strcmp(key, "bt_rc_trusted") == 0) {
        bt_rc_trust_settings_parse(out, value);
    } else if (strcmp(key, "bt_sample_rate") == 0) {
        uint32_t rate;
        if (parse_u32_setting(value, &rate) && (rate == 0 || (rate >= 8000 && rate <= 192000)))
            out->bt_sample_rate = rate;
    } else if (strcmp(key, "bt_last_output_mac") == 0) {
        if (valid_bt_output_mac(value)) {
            snprintf(out->bt_last_output_mac, sizeof(out->bt_last_output_mac), "%s", value);
        } else {
            out->bt_last_output_mac[0] = '\0';
        }
    } else {
        return false;
    }
    return true;
}

static bool parse_subsonic_key(player_settings_t * out, const char * key, const char * value) {
    if (strcmp(key, "subsonic_stream_quality") == 0) {
        int quality = atoi(value);
        out->subsonic_stream_quality = quality >= 0 && quality <= 3 ? quality : 0;
    } else if (strcmp(key, "subsonic_download_subfolder") == 0) {
        (void) settings_validate_subfolder(value, out->subsonic_download_subfolder,
            sizeof(out->subsonic_download_subfolder));
    } else if (strcmp(key, "subsonic_download_layout") == 0) {
        int layout = atoi(value);
        out->subsonic_download_layout = layout == 1 ? 1 : 0;
    } else if (strncmp(key, "subsonic_saved_", 15) == 0) {
        int idx = -1;
        char field[32];
        if (sscanf(key, "subsonic_saved_%d_%31s", &idx, field) == 2 && idx >= 0 &&
            idx < SETTINGS_SUBSONIC_SAVED_MAX) {
            if (idx + 1 > out->subsonic_saved_count) out->subsonic_saved_count = idx + 1;
            if (strcmp(field, "url") == 0) {
                snprintf(out->subsonic_saved[idx].url, sizeof(out->subsonic_saved[idx].url), "%s", value);
            } else if (strcmp(field, "username") == 0) {
                snprintf(out->subsonic_saved[idx].username, sizeof(out->subsonic_saved[idx].username), "%s", value);
            } else if (strcmp(field, "password") == 0) {
                snprintf(out->subsonic_saved[idx].password, sizeof(out->subsonic_saved[idx].password), "%s", value);
            } else if (strcmp(field, "verify_tls") == 0) {
                out->subsonic_saved[idx].verify_tls = (strcmp(value, "1") == 0);
            }
        }
    } else {
        return false;
    }
    return true;
}

/* Files root, sort orders and list order. */
static bool parse_library_key(player_settings_t * out, settings_load_state_t * load, const char * key, const char * value) {
    if (strcmp(key, "files_root") == 0) {
        (void) settings_validate_subfolder(value, out->files_root, sizeof(out->files_root));
    } else if (strcmp(key, "file_sort_mode") == 0) {
        out->file_sort_mode = strcmp(value, "1") == 0 ? 1 : 0;
    } else if (strcmp(key, "album_sort_reverse") == 0) {
        out->album_sort_reverse = strcmp(value, "1") == 0;
    } else if (strcmp(key, "album_sort_mode") == 0) {
        out->album_sort_mode = parse_album_sort_setting(value);
    } else if (strcmp(key, "all_songs_sort_mode") == 0) {
        out->all_songs_sort_mode = strcmp(value, "1") == 0;
    } else if (strcmp(key, "artist_albums_sort_mode") == 0) {
        out->artist_albums_sort_mode = strcmp(value, "1") == 0 ? 1 : (strcmp(value, "2") == 0 ? 2 : 0);
        load->artist_albums_sort_seen = true;
    } else if (strcmp(key, "album_artist_albums_sort_mode") == 0) {
        out->album_artist_albums_sort_mode = strcmp(value, "1") == 0 ? 1 : (strcmp(value, "2") == 0 ? 2 : 0);
        load->album_artist_albums_sort_seen = true;
    } else if (strcmp(key, "genre_view_mode") == 0) {
        int mode = atoi(value);
        out->genre_view_mode = mode >= 0 && mode <= 3 ? mode : 0;
    } else if (strcmp(key, "music_order") == 0) {
        /* Raw keys: plugin entries are resolved later, unknown keys are kept. */
        if (strlen(value) < sizeof(out->ui_customization.music_order_text))
            strcpy(out->ui_customization.music_order_text, value);
    } else {
        return false;
    }
    return true;
}

static bool parse_appearance_key(player_settings_t * out, const char * key, const char * value) {
    if (strcmp(key, "accent_color") == 0) {
        out->accent_color = (uint32_t) strtoul(value, NULL, 16);
    } else if (strcmp(key, "accent_dynamic_color") == 0) {
        if (strlen(value) == 6 && strspn(value, "0123456789abcdefABCDEF") == 6) {
            out->accent_dynamic_color = (uint32_t) strtoul(value, NULL, 16) & 0xFFFFFF;
            out->accent_dynamic_color_valid = true;
        }
    } else if (strcmp(key, "topbar_hidden_elements") == 0) {
        uint32_t parsed;
        if (parse_u32_setting(value, &parsed))
            out->topbar_hidden_elements = parsed & TOPBAR_HIDE_ALL;
    } else if (strcmp(key, "topbar_clock_position") == 0) {
        uint32_t parsed;
        if (parse_u32_setting(value, &parsed) && parsed <= TOPBAR_CLOCK_RIGHT)
            out->topbar_clock_position = (int)parsed;
    } else if (strcmp(key, "quick_drawer_order") == 0) {
        if (strlen(value) < sizeof(out->ui_customization.drawer_order_text))
            strcpy(out->ui_customization.drawer_order_text, value);
    } else if (strcmp(key, "keyboard_layout") == 0) {
        char * end;
        errno = 0;
        long layout = strtol(value, &end, 10);
        bool parsed = end != value && errno == 0;
        while (isspace((unsigned char) *end)) end++;
        out->keyboard_layout = parsed && *end == '\0' &&
            layout >= KEYBOARD_LAYOUT_T9 && layout <= KEYBOARD_LAYOUT_UKRAINIAN
            ? (int) layout : KEYBOARD_LAYOUT_QWERTY;
    } else if (strcmp(key, "custom_font") == 0) {
        if (!strchr(value, '/') && !strchr(value, '\\') && !strstr(value, "..")) {
            snprintf(out->custom_font, sizeof(out->custom_font), "%s", value);
        } else {
            out->custom_font[0] = '\0';
        }
    } else if (strcmp(key, "player_layout") == 0) {
        if (!strchr(value, '/') && !strchr(value, '\\') && !strstr(value, "..")) {
            snprintf(out->player_layout, sizeof(out->player_layout), "%s", value);
        } else {
            out->player_layout[0] = '\0';
        }
    } else if (strcmp(key, "language") == 0) {
        /* Short code made of letters, digits, '-' or '_'; anything else is English. */
        size_t n = strlen(value);
        bool ok = n > 0 && n < sizeof(out->language);
        for (size_t i = 0; ok && i < n; i++) {
            char c = value[i];
            ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
        }
        snprintf(out->language, sizeof(out->language), "%.*s",
                 (int)sizeof(out->language) - 1, ok ? value : "en");
    } else {
        return false;
    }
    return true;
}

static bool parse_system_key(player_settings_t * out, const char * key, const char * value) {
    if (strcmp(key, "remote_control_pin") == 0) {
        if (valid_remote_control_pin(value))
            snprintf(out->remote_control_pin, sizeof(out->remote_control_pin), "%s", value);
    } else if (strcmp(key, "clock_manual_epoch") == 0) {
        out->clock_manual_epoch = (int64_t) strtoll(value, NULL, 10);
    } else if (strcmp(key, "clock_system_reference") == 0) {
        out->clock_system_reference = (int64_t) strtoll(value, NULL, 10);
    } else if (strcmp(key, "update_check_last") == 0) {
        out->update_check_last = (int64_t) strtoll(value, NULL, 10);
    } else {
        return false;
    }
    return true;
}

static bool parse_button_binding(player_settings_t * out, settings_load_state_t * load,
                                 const char * key, const char * value) {
    int mapping_button = -1;
    int mapping_gesture = -1;
    if (!parse_button_binding_key(key, &mapping_button, &mapping_gesture)) return false;
    button_mapping_action_t *action = binding_action(&out->button_bindings[mapping_button], mapping_gesture);
    if (mapping_button == BUTTON_MAPPING_PLAY_PAUSE) load->play_button_mapping_seen = true;
    if (action) {
        button_mapping_action_t parsed_action = BUTTON_MAPPING_ACTION_DEFAULT;
        *action = parse_button_action(value, &parsed_action) ? parsed_action : BUTTON_MAPPING_ACTION_DEFAULT;
    }
    return true;
}

static void parse_setting(player_settings_t * out, settings_load_state_t * load, const char * key, const char * value) {
    (void) (plain_field_parse(out, key, value) ||
            parse_button_binding(out, load, key, value) ||
            parse_setup_key(out, key, value) ||
            parse_playback_key(out, load, key, value) ||
            parse_dac_key(out, key, value) ||
            parse_bluetooth_key(out, key, value) ||
            parse_subsonic_key(out, key, value) ||
            parse_library_key(out, load, key, value) ||
            parse_appearance_key(out, key, value) ||
            parse_system_key(out, key, value));
}

/* The file is plain text and may be hand-edited: bring every value back into range. */
static void clamp_loaded_settings(player_settings_t * out, const settings_load_state_t * load) {
    if (out->setup_step < 0 || out->setup_step > 9) out->setup_step = 0;
    if (out->usb_dsd_output < USB_DSD_OUTPUT_PCM || out->usb_dsd_output > USB_DSD_OUTPUT_DOP)
        out->usb_dsd_output = USB_DSD_OUTPUT_PCM;
    if (out->usb_mode < 0 || out->usb_mode > 2) out->usb_mode = 0; /* defensive re-clamp, same reasoning as screen_timeout_seconds -- the settings file is plaintext and could be hand-edited out of range */
    if (out->play_mode < 0 || out->play_mode > 4) out->play_mode = 0;
    if (out->font_size_tier < 0 || out->font_size_tier > 2) out->font_size_tier = 1;
    out->keyboard_layout = normalize_keyboard_layout(out->keyboard_layout);
    if (out->lyrics_font_size_tier != 1 && out->lyrics_font_size_tier != 2) out->lyrics_font_size_tier = 1; /* Medium/Large only, see settings.h */
    if (out->replaygain_mode < 0 || out->replaygain_mode > 2) out->replaygain_mode = 1; /* Off/Per Track/Per Album only, see settings.h */
    if (out->animation_scale != 0 && out->animation_scale != 25 && out->animation_scale != 50 &&
        out->animation_scale != 75 && out->animation_scale != 100) out->animation_scale = 100;
    if (out->startup_volume_fixed_percent < 0 || out->startup_volume_fixed_percent > 100) out->startup_volume_fixed_percent = 20;
    if (!load->car_mode_volume_percent_seen && load->legacy_car_mode_volume_percent_seen)
        out->car_mode_volume_percent = load->legacy_car_mode_volume_percent;
    if (out->car_mode_volume_percent < 0 || out->car_mode_volume_percent > 100) out->car_mode_volume_percent = 80;
    default_car_mode_gains(out);
    if (out->hw_seek_step_seconds < 1 || out->hw_seek_step_seconds > 30) out->hw_seek_step_seconds = 3;
    if (out->dsd_gain_db < 0 || out->dsd_gain_db > 6) out->dsd_gain_db = 0;
    if (out->max_volume_percent < 1 || out->max_volume_percent > 100) out->max_volume_percent = 100;
    if (out->channel_balance < -100) out->channel_balance = -100;
    if (out->channel_balance > 100) out->channel_balance = 100;
    if (out->brightness_percent < 0 || out->brightness_percent > 100) out->brightness_percent = 80;
    if (out->resume_mode < 0 || out->resume_mode > 2) out->resume_mode = 0;
    if (out->play_pause_button_mode < 0 || out->play_pause_button_mode > 2) out->play_pause_button_mode = 0;

    out->screen_timeout_seconds = nearest_step(out->screen_timeout_seconds, SCREEN_TIMEOUT_STEPS, SCREEN_TIMEOUT_STEP_COUNT);
    out->screen_dim_delay_seconds = nearest_step(out->screen_dim_delay_seconds, SCREEN_DIM_DELAY_STEPS, SCREEN_DIM_DELAY_STEP_COUNT);
    out->charge_limit_percent = nearest_step(out->charge_limit_percent, CHARGE_LIMIT_STEPS, CHARGE_LIMIT_STEP_COUNT);
    out->idle_shutdown_minutes = nearest_step(out->idle_shutdown_minutes, IDLE_SHUTDOWN_STEPS, IDLE_SHUTDOWN_STEP_COUNT);
    out->sleep_timer_minutes = nearest_step(out->sleep_timer_minutes, SLEEP_TIMER_STEPS, SLEEP_TIMER_STEP_COUNT);
}

/* Older settings only had the dedicated play/pause-button mode. Apply it
 * once to the new binding model only when no new play-button key exists;
 * an explicitly stored DEFAULT or malformed entry remains authoritative. */
static void migrate_play_button_mode(player_settings_t * out) {
    if (out->play_pause_button_mode == 1) {
        out->button_bindings[BUTTON_MAPPING_PLAY_PAUSE].tap = BUTTON_MAPPING_ACTION_PREVIOUS;
    } else if (out->play_pause_button_mode == 2) {
        out->button_bindings[BUTTON_MAPPING_PLAY_PAUSE].tap = BUTTON_MAPPING_ACTION_PLAY_PAUSE;
        out->button_bindings[BUTTON_MAPPING_PLAY_PAUSE].double_tap = BUTTON_MAPPING_ACTION_PREVIOUS;
    }
}

bool settings_load(player_settings_t * out) {
    set_defaults(out);

    settings_load_state_t load = { .legacy_car_mode_volume_percent = 80 };

    FILE * f = fopen(SETTINGS_FILE_PATH, "r");
    if (!f) {
        default_car_mode_gains(out);
        upsert_current_subsonic_url(out);
        sync_subsonic_saved_sidecar(out);
        return false;
    }

    /* Pre-setup settings files belong to existing users. An explicit zero
     * survives early boot saves and restarts until setup is finished. */
    out->setup_complete = true;
    out->player_layout[0] = '\0'; /* a file without the key keeps the built-in layout */
    out->music_cover_flow_default_migrated = false; /* a file without the key is an existing user */
    /* Room for the longest order text plus its key name. */
    static char line[UI_ORDER_TEXT_MAX + 32]; /* off the stack; settings_load runs on the main thread only */
    _Static_assert(sizeof(line) > sizeof("quick_drawer_order=") + UI_ORDER_TEXT_MAX + 1,
                   "a full order text must fit one settings line");
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';

        char * eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        parse_setting(out, &load, line, eq + 1);
    }

    clamp_loaded_settings(out, &load);
    migrate_music_cover_flow_default(out);
    if (!load.play_button_mapping_seen) migrate_play_button_mode(out);

    /* Keep the marker key readable/writable for compatibility, but never
     * rewrite a saved idle action. New installs get the suspend default from
     * set_defaults(); existing files retain their explicit values whether or
     * not they predate this marker. */

    upsert_current_subsonic_url(out);
    sync_subsonic_saved_sidecar(out);

    fclose(f);

    finish_album_sort_settings(out, load.artist_albums_sort_seen, load.album_artist_albums_sort_seen);
    return true;
}

/* Flushes directory metadata changes to flash so the rename survives an unclean
 * shutdown (atomic durable replace: write tmp -> fsync tmp -> rename -> fsync dir). */
static bool fsync_settings_dir(void) {
    int dir_fd = open(INTERNAL_COMPAS_DIR, O_RDONLY | O_DIRECTORY);
    if (dir_fd < 0) return false;
    bool ok = fsync(dir_fd) == 0;
    close(dir_fd);
    return ok;
}

static void write_button_bindings(FILE * f, const player_settings_t * settings) {
    for (int b = 0; b < BUTTON_MAPPING_BUTTON_COUNT; ++b) {
        for (int g = 0; g < 3; ++g) {
            button_mapping_binding_t binding = settings->button_bindings[b];
            button_mapping_action_t *action = binding_action(&binding, g);
            int value = action && *action >= BUTTON_MAPPING_ACTION_DEFAULT &&
                        *action < BUTTON_MAPPING_ACTION_COUNT ? (int)*action : BUTTON_MAPPING_ACTION_DEFAULT;
            fprintf(f, "button_binding_%s_%s=%d\n", button_setting_names[b],
                    g == 0 ? "tap" : (g == 1 ? "double" : "hold"), value);
        }
    }
}

static void write_subsonic_and_files_root(FILE * f, const player_settings_t * settings) {
    char subsonic_download_subfolder[SETTINGS_SUBFOLDER_MAX] = "";
    (void) settings_validate_subfolder(settings->subsonic_download_subfolder,
        subsonic_download_subfolder, sizeof(subsonic_download_subfolder));
    char files_root[SETTINGS_SUBFOLDER_MAX] = "";
    (void) settings_validate_subfolder(settings->files_root, files_root, sizeof(files_root));
    fprintf(f, "subsonic_stream_quality=%d\n", settings->subsonic_stream_quality);
    fprintf(f, "subsonic_download_subfolder=%s\n", subsonic_download_subfolder);
    fprintf(f, "files_root=%s\n", files_root);
    fprintf(f, "subsonic_download_layout=%d\n", settings->subsonic_download_layout == 1 ? 1 : 0);
    for (int i = 0; i < settings->subsonic_saved_count && i < SETTINGS_SUBSONIC_SAVED_MAX; i++) {
        fprintf(f, "subsonic_saved_%d_url=%s\n", i, settings->subsonic_saved[i].url);
        fprintf(f, "subsonic_saved_%d_username=%s\n", i, settings->subsonic_saved[i].username);
        fprintf(f, "subsonic_saved_%d_password=%s\n", i, settings->subsonic_saved[i].password);
        fprintf(f, "subsonic_saved_%d_verify_tls=%d\n", i, settings->subsonic_saved[i].verify_tls ? 1 : 0);
    }
}

static void write_dac_settings(FILE * f, const player_settings_t * settings) {
    fprintf(f, "dac_filter=%d\n", settings->dac_filter >= 0 && settings->dac_filter <= 3 ? settings->dac_filter : 0);
    fprintf(f, "dac_dre=%d\n", settings->dac_dre ? 1 : 0);
    fprintf(f, "usb_dsd_output=%d\n",
            settings->usb_dsd_output >= USB_DSD_OUTPUT_PCM &&
            settings->usb_dsd_output <= USB_DSD_OUTPUT_DOP
                ? settings->usb_dsd_output : USB_DSD_OUTPUT_PCM);
}

static void write_bluetooth_settings(FILE * f, const player_settings_t * settings) {
    fprintf(f, "bt_sample_rate=%u\n", settings->bt_sample_rate);
    for (int i = 0; i < settings->bt_device_rate_count && i < BT_DEVICE_RATE_MAX; i++)
        fprintf(f, "bt_device_rate=%s,%u\n", settings->bt_device_rates[i].mac,
                settings->bt_device_rates[i].rate);
    bt_ssc_settings_write(f, settings);
    bt_rc_trust_settings_write(f, settings);
    fprintf(f, "bt_last_output_mac=%s\n", settings->bt_last_output_mac);
}

static void write_remote_control_pin(FILE * f, const player_settings_t * settings) {
    char pin[sizeof(settings->remote_control_pin)];
    pthread_mutex_lock(&settings_pin_mutex);
    snprintf(pin, sizeof(pin), "%s", settings->remote_control_pin);
    pthread_mutex_unlock(&settings_pin_mutex);
    fprintf(f, "remote_control_pin=%s\n", pin);
}

static void write_topbar_settings(FILE * f, const player_settings_t * settings) {
    fprintf(f, "topbar_hidden_elements=%u\n", settings->topbar_hidden_elements & TOPBAR_HIDE_ALL);
    fprintf(f, "topbar_clock_position=%d\n",
            settings->topbar_clock_position >= TOPBAR_CLOCK_CENTER &&
            settings->topbar_clock_position <= TOPBAR_CLOCK_RIGHT
                ? settings->topbar_clock_position : TOPBAR_CLOCK_CENTER);
}

static void write_library_order(FILE * f, const player_settings_t * settings) {
    fprintf(f, "file_sort_mode=%d\n", settings->file_sort_mode == 1 ? 1 : 0);
    fprintf(f, "album_sort_mode=%d\n", album_sort_mode_valid(settings->album_sort_mode) ? settings->album_sort_mode : 0);
    fprintf(f, "album_sort_reverse=%d\n", album_sort_mode_has_reverse(settings->album_sort_mode) && settings->album_sort_reverse ? 1 : 0);
    fprintf(f, "all_songs_sort_mode=%d\n", settings->all_songs_sort_mode == 1);
    fprintf(f, "artist_albums_sort_mode=%d\n", settings->artist_albums_sort_mode >= 0 && settings->artist_albums_sort_mode <= 2 ? settings->artist_albums_sort_mode : 0);
    fprintf(f, "album_artist_albums_sort_mode=%d\n", settings->album_artist_albums_sort_mode >= 0 && settings->album_artist_albums_sort_mode <= 2 ? settings->album_artist_albums_sort_mode : 0);
    fprintf(f, "genre_view_mode=%d\n", settings->genre_view_mode >= 0 && settings->genre_view_mode <= 3 ? settings->genre_view_mode : 0);
}

static void write_setup_plugins(FILE * f, const player_settings_t * settings) {
    for (int i = 0; i < SETTINGS_SETUP_PLUGIN_MAX; ++i) {
        const char * id = valid_setup_plugin_id(settings->setup_plugin_ids[i]) ? settings->setup_plugin_ids[i] : "";
        fprintf(f, "setup_plugin_id_%d=%s\n", i, id);
    }
    const char * layout_id = valid_setup_plugin_id(settings->setup_layout_plugin_id)
        ? settings->setup_layout_plugin_id : "";
    fprintf(f, "setup_layout_plugin_id=%s\n", layout_id);
}

static bool settings_write_file(const player_settings_t * settings) {
    ui_customization_t ui_defaults;
    ui_customization_defaults(&ui_defaults);
    DBG_LOG("settings_save: called (idle_suspend_enabled=%d)\n", settings->idle_suspend_enabled ? 1 : 0);
    (void) mkdir(INTERNAL_COMPAS_DIR, 0755);
    /* This file contains the RC PIN and Subsonic credentials. Create or
     * rewrite the atomic temp file as owner-only even when an older temp
     * file exists with broader permissions. */
    int settings_fd = open(SETTINGS_TMP_FILE_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (settings_fd < 0) return false;
    if (fchmod(settings_fd, 0600) != 0) {
        close(settings_fd);
        return false;
    }
    FILE * f = fdopen(settings_fd, "w");
    if (!f) {
        close(settings_fd);
        return false;
    }

    plain_fields_write(f, settings);
    fprintf(f, "volume=%.3f\n", (double) settings->volume);
    fprintf(f, "last_position=%.3f\n", settings->last_position);
    write_button_bindings(f, settings);
    fprintf(f, "accent_color=%06X\n", (unsigned int) (settings->accent_color & 0xFFFFFF));
    if (settings->accent_dynamic_color_valid)
        fprintf(f, "accent_dynamic_color=%06X\n", (unsigned int) (settings->accent_dynamic_color & 0xFFFFFF));
    write_subsonic_and_files_root(f, settings);
    write_dac_settings(f, settings);
    write_bluetooth_settings(f, settings);
    write_remote_control_pin(f, settings);
    write_topbar_settings(f, settings);
    write_library_order(f, settings);
    fprintf(f, "music_order=%s\n", settings->ui_customization.music_order_text);
    if (strcmp(settings->ui_customization.drawer_order_text, ui_defaults.drawer_order_text) != 0)
        fprintf(f, "quick_drawer_order=%s\n", settings->ui_customization.drawer_order_text);
    fprintf(f, "car_mode_volume_percent=%d\n", settings->car_mode_volume_percent);
    int keyboard_layout = normalize_keyboard_layout(settings->keyboard_layout);
    fprintf(f, "keyboard_layout=%d\n", keyboard_layout);
    fprintf(f, "clock_manual_epoch=%lld\n", (long long) settings->clock_manual_epoch);
    fprintf(f, "clock_system_reference=%lld\n", (long long) settings->clock_system_reference);
    fprintf(f, "update_check_last=%lld\n", (long long) settings->update_check_last);
    fprintf(f, "custom_font=%s\n", settings->custom_font);
    fprintf(f, "player_layout=%s\n", settings->player_layout);
    fprintf(f, "language=%s\n", settings->language[0] ? settings->language : "en");
    write_setup_plugins(f, settings);

    bool write_ok = !ferror(f) && fflush(f) == 0;
    if (write_ok && fsync(fileno(f)) != 0) write_ok = false;
    if (fclose(f) != 0) write_ok = false;
    if (!write_ok) {
        (void) unlink(SETTINGS_TMP_FILE_PATH);
        return false;
    }
    if (rename(SETTINGS_TMP_FILE_PATH, SETTINGS_FILE_PATH) != 0) {
        (void) unlink(SETTINGS_TMP_FILE_PATH);
        return false;
    }
    chmod(SETTINGS_FILE_PATH, 0600);
    return fsync_settings_dir();
}

static bool settings_write_failed;
static void settings_record_write(const player_settings_t *settings) {
    settings_write_failed = !settings_write_file(settings);
}

/* Both synchronous callers and the coalescing worker share the same tmp
 * file, so writes must be serialized. The generation prevents an older
 * queued snapshot from landing after a newer synchronous save. */
static pthread_mutex_t settings_write_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t settings_queue_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t settings_queue_cond = PTHREAD_COND_INITIALIZER;
static pthread_once_t settings_worker_once = PTHREAD_ONCE_INIT;
static player_settings_t settings_queued_snapshot;
static uint64_t settings_save_generation = 0;
static uint64_t settings_queued_generation = 0;
static bool settings_save_pending = false;
static bool settings_save_in_flight = false;
static bool settings_shutdown_started = false;
static bool settings_worker_ready = false;

/* Rate remembered for one accessory, falling back to the global choice when
 * that accessory has never been given one. */
unsigned int settings_bt_rate_for(const player_settings_t * settings, const char * mac) {
    if (settings && mac && mac[0])
        for (int i = 0; i < settings->bt_device_rate_count && i < BT_DEVICE_RATE_MAX; i++)
            if (strcasecmp(settings->bt_device_rates[i].mac, mac) == 0)
                return settings->bt_device_rates[i].rate;
    return settings ? settings->bt_sample_rate : 0;
}

void settings_bt_set_rate_for(player_settings_t * settings, const char * mac, unsigned int rate) {
    if (!settings || !mac || !mac[0]) return;
    for (int i = 0; i < settings->bt_device_rate_count && i < BT_DEVICE_RATE_MAX; i++)
        if (strcasecmp(settings->bt_device_rates[i].mac, mac) == 0) {
            settings->bt_device_rates[i].rate = rate;
            return;
        }
    if (settings->bt_device_rate_count < BT_DEVICE_RATE_MAX) {
        int i = settings->bt_device_rate_count++;
        snprintf(settings->bt_device_rates[i].mac, sizeof(settings->bt_device_rates[i].mac), "%s", mac);
        settings->bt_device_rates[i].rate = rate;
        return;
    }
    /* Full: drop the oldest so a newly used accessory is still remembered. */
    memmove(&settings->bt_device_rates[0], &settings->bt_device_rates[1],
            sizeof(settings->bt_device_rates[0]) * (BT_DEVICE_RATE_MAX - 1));
    int last = BT_DEVICE_RATE_MAX - 1;
    snprintf(settings->bt_device_rates[last].mac, sizeof(settings->bt_device_rates[last].mac), "%s", mac);
    settings->bt_device_rates[last].rate = rate;
}

void settings_save(const player_settings_t * settings) {
    if (!settings) return;
    settings_registry_note_save(settings);
    pthread_mutex_lock(&settings_write_mutex);
    pthread_mutex_lock(&settings_queue_mutex);
    if (settings_shutdown_started) {
        pthread_mutex_unlock(&settings_queue_mutex);
        pthread_mutex_unlock(&settings_write_mutex);
        return;
    }
    settings_save_generation++;
    pthread_mutex_unlock(&settings_queue_mutex);
    settings_record_write(settings);
    pthread_mutex_unlock(&settings_write_mutex);
}

static void * settings_worker_main(void * unused) {
    (void) unused;
    for (;;) {
        pthread_mutex_lock(&settings_queue_mutex);
        while (!settings_save_pending)
            pthread_cond_wait(&settings_queue_cond, &settings_queue_mutex);
        player_settings_t snapshot = settings_queued_snapshot;
        uint64_t generation = settings_queued_generation;
        settings_save_pending = false;
        /* Mark this before releasing the queue lock. Shutdown must account
         * for work the worker has consumed but is still waiting to serialize. */
        settings_save_in_flight = true;
        pthread_mutex_unlock(&settings_queue_mutex);

        pthread_mutex_lock(&settings_write_mutex);
        pthread_mutex_lock(&settings_queue_mutex);
        bool current = generation == settings_save_generation;
        pthread_mutex_unlock(&settings_queue_mutex);
        if (current) settings_record_write(&snapshot);
        pthread_mutex_unlock(&settings_write_mutex);

        pthread_mutex_lock(&settings_queue_mutex);
        settings_save_in_flight = false;
        pthread_cond_broadcast(&settings_queue_cond);
        pthread_mutex_unlock(&settings_queue_mutex);
    }
    return NULL;
}

static void settings_start_worker(void) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, settings_worker_main, NULL) == 0) {
        pthread_detach(thread);
        settings_worker_ready = true;
    }
}

void settings_save_async(const player_settings_t * settings) {
    if (!settings) return;
    settings_registry_note_save(settings);
    pthread_once(&settings_worker_once, settings_start_worker);
    if (!settings_worker_ready) {
        settings_save(settings);
        return;
    }

    pthread_mutex_lock(&settings_queue_mutex);
    if (settings_shutdown_started) {
        pthread_mutex_unlock(&settings_queue_mutex);
        return;
    }
    settings_snapshot(&settings_queued_snapshot, settings);
    settings_queued_generation = ++settings_save_generation;
    settings_save_pending = true;
    pthread_cond_signal(&settings_queue_cond);
    pthread_mutex_unlock(&settings_queue_mutex);
}

void settings_save_drain(void) {
    pthread_mutex_lock(&settings_queue_mutex);
    while (settings_save_pending || settings_save_in_flight)
        pthread_cond_wait(&settings_queue_cond, &settings_queue_mutex);
    pthread_mutex_unlock(&settings_queue_mutex);
}

bool settings_shutdown_start(void) {
    pthread_once(&settings_worker_once, settings_start_worker);
    if (!settings_worker_ready) return false;
    pthread_mutex_lock(&settings_queue_mutex);
    if (settings_shutdown_started) { pthread_mutex_unlock(&settings_queue_mutex); return true; }
    settings_snapshot(&settings_queued_snapshot, &current_settings);
    settings_queued_generation = ++settings_save_generation;
    settings_save_pending = true;
    settings_shutdown_started = true;
    pthread_cond_broadcast(&settings_queue_cond);
    pthread_mutex_unlock(&settings_queue_mutex);
    return true;
}

bool settings_shutdown_wait(void) {
    pthread_mutex_lock(&settings_queue_mutex);
    while (settings_save_pending || settings_save_in_flight)
        pthread_cond_wait(&settings_queue_cond, &settings_queue_mutex);
    pthread_mutex_unlock(&settings_queue_mutex);

    /* A synchronous save may have passed its shutdown check just before the
     * latch was set. Taking the writer lock after draining the worker waits
     * for that last possible write. Later synchronous callers see the latch
     * under this same writer lock and return without touching disk. */
    pthread_mutex_lock(&settings_write_mutex);
    bool ok = !settings_write_failed;
    pthread_mutex_unlock(&settings_write_mutex);
    return ok;
}

void settings_shutdown_flush(void) {
    if (settings_shutdown_start()) (void)settings_shutdown_wait();
    else {
        settings_save(&current_settings);
        pthread_mutex_lock(&settings_queue_mutex);
        settings_shutdown_started = true;
        pthread_mutex_unlock(&settings_queue_mutex);
    }
}

bool settings_shutdown_ready(void) {
    pthread_mutex_lock(&settings_queue_mutex);
    bool ready = !settings_save_pending && !settings_save_in_flight;
    pthread_mutex_unlock(&settings_queue_mutex);
    if (!ready || pthread_mutex_trylock(&settings_write_mutex)) return false;
    pthread_mutex_unlock(&settings_write_mutex);
    return true;
}

void settings_shutdown_cancel(void) {
    pthread_mutex_lock(&settings_queue_mutex);
    /* Cancellation is valid only after settings_shutdown_flush() has drained
     * both queue and writer. Keep this check explicit to catch misuse during
     * development without introducing a second transition protocol. */
    if (!settings_save_pending && !settings_save_in_flight)
        settings_shutdown_started = false;
    pthread_cond_broadcast(&settings_queue_cond);
    pthread_mutex_unlock(&settings_queue_mutex);
}

void settings_factory_reset_commit(void) {
    DBG_LOG("settings_factory_reset: called\n");
    /* Do not erase settings while an update may be validating or writing
     * recovery state. This guard precedes all destructive reset work. */
    if (firmware_update_busy()) {
        DBG_LOG("settings_factory_reset: refused while firmware update is busy\n");
        return;
    }
    /* Latch settings persistence before removing files: a detached worker
     * must never recreate settings.txt after the reset has deleted it. */
    settings_shutdown_flush();
#ifndef HOST_BUILD
    /* Wipes every direct child of /usr/data except "mnt", preserving the physical
     * SD card mount (/usr/data/mnt/sd_0) while clearing all other configuration files. */
    DIR * dir = opendir(SETTINGS_DIR_PATH);
    if (dir) {
        struct dirent * entry;
        while ((entry = readdir(dir)) != NULL) {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0 ||
                strcmp(entry->d_name, "mnt") == 0) {
                continue;
            }
            char path[600];
            snprintf(path, sizeof(path), "%s/%s", SETTINGS_DIR_PATH, entry->d_name);
            DBG_LOG("settings_factory_reset: rm -rf %s\n", path);
            char * rm_argv[] = { (char *) "/bin/rm", (char *) "-rf", path, NULL };
            subprocess_run(rm_argv, NULL, 0);
        }
        closedir(dir);
    } else {
        DBG_LOG("settings_factory_reset: opendir(%s) failed, errno=%d\n", SETTINGS_DIR_PATH, errno);
    }
#endif
    /* Belt-and-suspenders: the loop above already covers these two (both
     * direct children of SETTINGS_DIR_PATH), but keeping the explicit
     * removes means this function still does SOMETHING sane on a host
     * build (SETTINGS_DIR_PATH is "." there, deliberately not wiped
     * wholesale -- see #ifndef HOST_BUILD above) and if opendir() above
     * ever failed. */
    remove(SETTINGS_FILE_PATH);
    remove(SETTINGS_TMP_FILE_PATH); /* stray leftover from an interrupted settings_save(), if any -- harmless to attempt even when it doesn't exist */

#ifndef HOST_BUILD
    if (!idle_shutdown_reboot_handoff()) {
        DBG_LOG("settings_factory_reset: reboot handoff failed\n");
    }
    /* Configuration was erased. Do not resume the old UI and let its state
     * recreate settings if a standalone reboot unexpectedly returns. */
    for (;;) pause();
#else
    /* A host reset returns to the live simulator instead of rebooting. */
    settings_shutdown_cancel();
#endif
}

/* Normal UI callers share the asynchronous shutdown persistence gate. */
void settings_factory_reset(void) {
#ifdef HOST_BUILD
    settings_factory_reset_commit();
#else
    idle_shutdown_factory_reset();
#endif
}

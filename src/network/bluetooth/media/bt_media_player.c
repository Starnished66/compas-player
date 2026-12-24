#include "bt_media_player.h"
#include "bt_play_mode.h"
#include "../control/bt_dbus_util.h"
#include "../../../core/system/logging/db_log.h"
#include "../../../core/system/logging/debug_log.h"
#include "../../hiby/hiby_sys_server.h"
#include "../../../core/text/utf8_util.h"

#include <dbus/dbus.h>
#include <limits.h>
#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <linux/input.h>
#include <pthread.h>
#include <sys/prctl.h>

#undef DBG_LOG
#define DBG_LOG(...) DB_LOG_DBG("BT", __VA_ARGS__)

/* AVRCP transport button support.
 * 1. Hosts a D-Bus org.mpris.MediaPlayer2.Player object via Media1.RegisterPlayer
 *    to answer metadata and status queries from AVRCP controllers.
 * 2. hw_buttons reads every BlueZ "<name> (AVRCP)" node and delivers
 *    KEY_PLAYCD, KEY_PAUSECD, KEY_NEXTSONG, and KEY_PREVIOUSSONG here.
 *    Volume, fast-forward, and rewind stay on the physical handler.
 */

#define BT_MEDIA_PLAYER_OBJECT_PATH "/org/mpris/MediaPlayer2"
#define BT_MEDIA_PLAYER_BUS_NAME "org.mpris.MediaPlayer2.compas"
#define BT_MEDIA_PLAYER_ADAPTER_PATH "/org/bluez/hci0"
/* Let GUI labels and decoder duration settle before notifying AVRCP. */
#define BT_MEDIA_PLAYER_METADATA_SETTLE_MS 500
/* Retry spacing when a settled metadata signal could not be queued. */
#define BT_MEDIA_PLAYER_SEND_RETRY_MS 200
/* A position this far from where playback should have put it counts as a seek. */
#define BT_MEDIA_PLAYER_SEEK_SECONDS 2.0

static DBusConnection * conn = NULL;
static pthread_t dispatch_thread;
static atomic_bool connect_thread_started = false;
static bool playing_state = false;    /* mirrors audio_is_playing(), for PlaybackStatus -- set via bt_media_player_notify_playback_state() */

static pthread_mutex_t state_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool play_pause_requested = false;
static bool next_requested = false;
static bool prev_requested = false;
/* Mirrors the player's play mode; an accessory's change is applied here at
 * once and stays requested until the GUI takes it. */
static play_mode_t play_mode_state = PLAY_MODE_SEQUENTIAL;
static bool play_mode_requested = false;

/* Current AVRCP track data, copied by the GUI thread and read by dispatch. */
typedef struct {
    char title[256], artist[256], album[256], genre[256];
    char art_url[256];
    int track_number;
    double position_seconds, duration_seconds;
    uint64_t generation;
} track_snapshot_t;
static track_snapshot_t track_state;
/* When track_state was last written, to spot a seek in notify_track. */
static struct timespec track_state_time;

/* The dispatch thread sleeps on this (see bt_dbus_wait_dispatch); every producer of work for it
 * calls bt_media_player_wake(). Created in bt_media_player_init. */
static atomic_int wake_fd = -1;

void bt_media_player_wake(void) {
    bt_dbus_wake_signal(atomic_load(&wake_fd));
}

static void call_register_player(bool register_it);
static void start_connect_thread(void);

static void copy_utf8(char * dst, size_t size, const char * src) {
    if (!src) src = "";
    size_t len = strlen(src);
    utf8_truncate_safe_bounded(dst, size, src, len);
    utf8_sanitize(dst);
}

static track_snapshot_t snapshot_copy(void) {
    pthread_mutex_lock(&state_mutex);
    track_snapshot_t copy = track_state;
    pthread_mutex_unlock(&state_mutex);
    return copy;
}

/* The legacy sys_server protocol accepts milliseconds in a signed long.
 * Keep conversion defined on 32-bit targets and for invalid decoder values. */
#ifndef BOARD_R3PROII
static long seconds_to_milliseconds(double seconds) {
    if (!isfinite(seconds) || seconds <= 0.0 || seconds > (double) LONG_MAX / 1000.0) {
        return 0;
    }
    return (long) (seconds * 1000.0);
}
#endif

static bool append_variant_bool(DBusMessageIter * iter, dbus_bool_t value) {
    DBusMessageIter variant;
    return dbus_message_iter_open_container(iter, DBUS_TYPE_VARIANT, "b", &variant) &&
           dbus_message_iter_append_basic(&variant, DBUS_TYPE_BOOLEAN, &value) &&
           dbus_message_iter_close_container(iter, &variant);
}

static bool append_variant_string(DBusMessageIter * iter, const char * value) {
    DBusMessageIter variant;
    return dbus_message_iter_open_container(iter, DBUS_TYPE_VARIANT, "s", &variant) &&
           dbus_message_iter_append_basic(&variant, DBUS_TYPE_STRING, &value) &&
           dbus_message_iter_close_container(iter, &variant);
}

static bool append_variant_int64(DBusMessageIter * iter, int64_t value) {
    DBusMessageIter variant;
    return dbus_message_iter_open_container(iter, DBUS_TYPE_VARIANT, "x", &variant) &&
           dbus_message_iter_append_basic(&variant, DBUS_TYPE_INT64, &value) &&
           dbus_message_iter_close_container(iter, &variant);
}

static int64_t seconds_to_microseconds(double seconds) {
    return seconds > 0 ? (int64_t) (seconds * 1000000.0) : 0;
}

static bool append_dict_string(DBusMessageIter * dict, const char * name,
                               const char * value) {
    DBusMessageIter entry;
    if (!dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry)) return false;
    if (!dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &name)) return false;
    if (!append_variant_string(&entry, value)) return false;
    return dbus_message_iter_close_container(dict, &entry);
}

static bool append_dict_bool(DBusMessageIter * dict, const char * name,
                             dbus_bool_t value) {
    DBusMessageIter entry;
    if (!dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry)) return false;
    if (!dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &name)) return false;
    if (!append_variant_bool(&entry, value)) return false;
    return dbus_message_iter_close_container(dict, &entry);
}

static bool append_dict_string_array(DBusMessageIter * dict, const char * name,
                                     const char * value) {
    DBusMessageIter entry, variant, array;
    if (!dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry)) return false;
    if (!dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &name)) return false;
    if (!dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "as", &variant)) return false;
    if (!dbus_message_iter_open_container(&variant, DBUS_TYPE_ARRAY, "s", &array)) return false;
    if (!dbus_message_iter_append_basic(&array, DBUS_TYPE_STRING, &value)) return false;
    if (!dbus_message_iter_close_container(&variant, &array)) return false;
    if (!dbus_message_iter_close_container(&entry, &variant)) return false;
    return dbus_message_iter_close_container(dict, &entry);
}

static bool append_dict_int32(DBusMessageIter * dict, const char * name, int32_t value) {
    DBusMessageIter entry, variant;
    if (!dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry)) return false;
    if (!dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &name)) return false;
    if (!dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "i", &variant)) return false;
    if (!dbus_message_iter_append_basic(&variant, DBUS_TYPE_INT32, &value)) return false;
    if (!dbus_message_iter_close_container(&entry, &variant)) return false;
    return dbus_message_iter_close_container(dict, &entry);
}

static bool append_dict_object_path(DBusMessageIter * dict, const char * name,
                                   const char * value) {
    DBusMessageIter entry, variant;
    if (!dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry)) return false;
    if (!dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &name)) return false;
    if (!dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "o", &variant)) return false;
    if (!dbus_message_iter_append_basic(&variant, DBUS_TYPE_OBJECT_PATH, &value)) return false;
    if (!dbus_message_iter_close_container(&entry, &variant)) return false;
    return dbus_message_iter_close_container(dict, &entry);
}

static bool append_dict_int64(DBusMessageIter * dict, const char * name, int64_t value) {
    DBusMessageIter entry;
    if (!dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry)) return false;
    if (!dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &name)) return false;
    if (!append_variant_int64(&entry, value)) return false;
    return dbus_message_iter_close_container(dict, &entry);
}

static bool append_metadata(DBusMessageIter * dict, const track_snapshot_t * s) {
    const char * track_id = "/org/openhibyplayer/track/current";
    if (!append_dict_string(dict, "xesam:title", s->title) ||
        !append_dict_string_array(dict, "xesam:artist", s->artist) ||
        !append_dict_string(dict, "xesam:album", s->album)) return false;
    if (s->art_url[0] && !append_dict_string(dict, "mpris:artUrl", s->art_url)) return false;
    if (s->genre[0] && !append_dict_string_array(dict, "xesam:genre", s->genre)) return false;
    if (s->track_number > 0 &&
        !append_dict_int32(dict, "xesam:trackNumber", s->track_number)) return false;
    if (s->duration_seconds > 0 &&
        !append_dict_int64(dict, "mpris:length", seconds_to_microseconds(s->duration_seconds))) return false;
    return append_dict_object_path(dict, "mpris:trackid", track_id);
}

static bool append_metadata_variant(DBusMessageIter * variant, const track_snapshot_t * s) {
    DBusMessageIter metadata;
    if (!dbus_message_iter_open_container(variant, DBUS_TYPE_ARRAY, "{sv}", &metadata)) return false;
    if (!append_metadata(&metadata, s)) return false;
    return dbus_message_iter_close_container(variant, &metadata);
}

static bool append_metadata_entry(DBusMessageIter * dict, const track_snapshot_t * s) {
    DBusMessageIter entry, variant;
    const char * name = "Metadata";
    if (!dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry)) return false;
    if (!dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &name)) return false;
    if (!dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "a{sv}", &variant)) return false;
    if (!append_metadata_variant(&variant, s)) return false;
    if (!dbus_message_iter_close_container(&entry, &variant)) return false;
    return dbus_message_iter_close_container(dict, &entry);
}

static bool append_position_entry(DBusMessageIter * dict, double seconds) {
    return append_dict_int64(dict, "Position", seconds_to_microseconds(seconds));
}

/* Returns NULL (not an error) if name isn't one of ours -- callers fall
 * through to "no such property" in that case. */
static const char * playback_status_string(void) {
    pthread_mutex_lock(&state_mutex);
    bool p = playing_state;
    pthread_mutex_unlock(&state_mutex);
    return p ? "Playing" : "Paused";
}

static play_mode_t play_mode_copy(void) {
    pthread_mutex_lock(&state_mutex);
    play_mode_t mode = play_mode_state;
    pthread_mutex_unlock(&state_mutex);
    return mode;
}

/* What BlueZ was last told; dispatch thread only. */
static play_mode_t sent_play_mode;

static bool append_play_mode_entries(DBusMessageIter * dict) {
    sent_play_mode = play_mode_copy();
    return append_dict_bool(dict, "Shuffle", bt_play_mode_shuffle(sent_play_mode)) &&
           append_dict_string(dict, "LoopStatus", bt_play_mode_loop_status(sent_play_mode));
}

/* Appends this property's value as a variant into iter (already
 * positioned correctly by the caller -- either directly for Get, or as a
 * dict-entry value for GetAll). Returns false if `property` isn't
 * recognized for `interface`. */
static bool append_property_value(DBusMessageIter * iter, const char * interface, const char * property) {
    if (strcmp(interface, "org.mpris.MediaPlayer2.Player") == 0) {
        if (strcmp(property, "PlaybackStatus") == 0)
            return append_variant_string(iter, playback_status_string());
        if (strcmp(property, "Metadata") == 0) {
            DBusMessageIter variant;
            track_snapshot_t s = snapshot_copy();
            if (!dbus_message_iter_open_container(iter, DBUS_TYPE_VARIANT, "a{sv}", &variant)) return false;
            if (!append_metadata_variant(&variant, &s)) return false;
            return dbus_message_iter_close_container(iter, &variant);
        }
        if (strcmp(property, "Position") == 0) {
            track_snapshot_t s = snapshot_copy();
            return append_variant_int64(iter, seconds_to_microseconds(s.position_seconds));
        }
        if (strcmp(property, "Shuffle") == 0)
            return append_variant_bool(iter, bt_play_mode_shuffle(play_mode_copy()));
        if (strcmp(property, "LoopStatus") == 0)
            return append_variant_string(iter, bt_play_mode_loop_status(play_mode_copy()));
        if (strcmp(property, "CanControl") == 0) return append_variant_bool(iter, TRUE);
        if (strcmp(property, "CanPlay") == 0) return append_variant_bool(iter, TRUE);
        if (strcmp(property, "CanPause") == 0) return append_variant_bool(iter, TRUE);
        if (strcmp(property, "CanGoNext") == 0) return append_variant_bool(iter, TRUE);
        if (strcmp(property, "CanGoPrevious") == 0) return append_variant_bool(iter, TRUE);
        return false;
    }
    if (strcmp(interface, "org.mpris.MediaPlayer2") == 0) {
        if (strcmp(property, "Identity") == 0) return append_variant_string(iter, "compás");
        if (strcmp(property, "CanQuit") == 0) return append_variant_bool(iter, FALSE);
        if (strcmp(property, "CanRaise") == 0) return append_variant_bool(iter, FALSE);
        if (strcmp(property, "HasTrackList") == 0) return append_variant_bool(iter, FALSE);
        return false;
    }
    return false;
}

/* Every property name this app exposes for `interface`, in the same order
 * append_property_value() recognizes them -- used by GetAll. NULL-terminated. */
static const char * const player_properties[] = {
    "PlaybackStatus", "Metadata", "Position", "Shuffle", "LoopStatus", "CanControl", "CanPlay", "CanPause",
    "CanGoNext", "CanGoPrevious", NULL
};
static const char * const root_properties[] = {
    "Identity", "CanQuit", "CanRaise", "HasTrackList", NULL
};

static const char * const * properties_for_interface(const char * interface) {
    if (strcmp(interface, "org.mpris.MediaPlayer2.Player") == 0) return player_properties;
    if (strcmp(interface, "org.mpris.MediaPlayer2") == 0) return root_properties;
    return NULL;
}

static DBusHandlerResult handle_properties_get(DBusConnection * c, DBusMessage * msg) {
    const char * interface = "";
    const char * property = "";
    DBusError err;
    dbus_error_init(&err);
    if (!dbus_message_get_args(msg, &err, DBUS_TYPE_STRING, &interface, DBUS_TYPE_STRING, &property, DBUS_TYPE_INVALID)) {
        dbus_error_free(&err);
        bt_dbus_reply_error(c, msg, DBUS_ERROR_INVALID_ARGS, "Expected (interface, property)");
        return DBUS_HANDLER_RESULT_HANDLED;
    }

    DBusMessage * reply = dbus_message_new_method_return(msg);
    if (!reply) return DBUS_HANDLER_RESULT_HANDLED;
    DBusMessageIter iter;
    dbus_message_iter_init_append(reply, &iter);
    if (!append_property_value(&iter, interface, property)) {
        dbus_message_unref(reply);
        bt_dbus_reply_error(c, msg, "org.freedesktop.DBus.Error.UnknownProperty", property);
        return DBUS_HANDLER_RESULT_HANDLED;
    }
    dbus_connection_send(c, reply, NULL);
    dbus_message_unref(reply);
    return DBUS_HANDLER_RESULT_HANDLED;
}

static DBusHandlerResult handle_properties_get_all(DBusConnection * c, DBusMessage * msg) {
    const char * interface = "";
    DBusError err;
    dbus_error_init(&err);
    if (!dbus_message_get_args(msg, &err, DBUS_TYPE_STRING, &interface, DBUS_TYPE_INVALID)) {
        dbus_error_free(&err);
        bt_dbus_reply_error(c, msg, DBUS_ERROR_INVALID_ARGS, "Expected (interface)");
        return DBUS_HANDLER_RESULT_HANDLED;
    }

    const char * const * names = properties_for_interface(interface);

    DBusMessage * reply = dbus_message_new_method_return(msg);
    if (!reply) return DBUS_HANDLER_RESULT_HANDLED;
    DBusMessageIter iter, dict_iter;
    dbus_message_iter_init_append(reply, &iter);
    dbus_message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "{sv}", &dict_iter);
    for (int i = 0; names && names[i]; i++) {
        DBusMessageIter entry_iter;
        dbus_message_iter_open_container(&dict_iter, DBUS_TYPE_DICT_ENTRY, NULL, &entry_iter);
        dbus_message_iter_append_basic(&entry_iter, DBUS_TYPE_STRING, &names[i]);
        append_property_value(&entry_iter, interface, names[i]);
        dbus_message_iter_close_container(&dict_iter, &entry_iter);
    }
    dbus_message_iter_close_container(&iter, &dict_iter);
    dbus_connection_send(c, reply, NULL);
    dbus_message_unref(reply);
    return DBUS_HANDLER_RESULT_HANDLED;
}

/* Takes an accessory's Shuffle or LoopStatus change from a Set(interface,
 * property, variant) call. */
static void request_play_mode(DBusMessage * msg) {
    DBusMessageIter iter, variant;
    const char * interface = "";
    const char * property = "";
    if (!dbus_message_has_signature(msg, "ssv") || !dbus_message_iter_init(msg, &iter)) return;
    dbus_message_iter_get_basic(&iter, &interface);
    dbus_message_iter_next(&iter);
    dbus_message_iter_get_basic(&iter, &property);
    dbus_message_iter_next(&iter);
    dbus_message_iter_recurse(&iter, &variant);
    if (strcmp(interface, "org.mpris.MediaPlayer2.Player") != 0) return;
    int type = dbus_message_iter_get_arg_type(&variant);

    pthread_mutex_lock(&state_mutex);
    play_mode_t mode = play_mode_state;
    if (strcmp(property, "Shuffle") == 0 && type == DBUS_TYPE_BOOLEAN) {
        dbus_bool_t shuffle;
        dbus_message_iter_get_basic(&variant, &shuffle);
        mode = bt_play_mode_with_shuffle(mode, shuffle);
    } else if (strcmp(property, "LoopStatus") == 0 && type == DBUS_TYPE_STRING) {
        const char * loop_status;
        dbus_message_iter_get_basic(&variant, &loop_status);
        mode = bt_play_mode_with_loop_status(mode, loop_status);
    }
    if (mode != play_mode_state) {
        play_mode_state = mode;
        play_mode_requested = true;
    }
    pthread_mutex_unlock(&state_mutex);
}

/* Volume and Rate are writable in the spec too, but volume does not go through
 * MPRIS (see bt_control_source_volume_sync_start() in bt_source_volume.c) and
 * there is no remote rate. They are accepted and ignored, so a conformant
 * client does not get an unexpected failure. */
static DBusHandlerResult handle_properties_set(DBusConnection * c, DBusMessage * msg) {
    request_play_mode(msg);
    bt_dbus_reply_empty(c, msg);
    return DBUS_HANDLER_RESULT_HANDLED;
}

static DBusHandlerResult message_handler(DBusConnection * c, DBusMessage * msg, void * user_data) {
    (void) user_data;
    const char * interface = dbus_message_get_interface(msg);
    const char * member = dbus_message_get_member(msg);
    if (!interface || !member) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

    if (strcmp(interface, "org.freedesktop.DBus.Properties") == 0) {
        if (strcmp(member, "Get") == 0) return handle_properties_get(c, msg);
        if (strcmp(member, "GetAll") == 0) return handle_properties_get_all(c, msg);
        if (strcmp(member, "Set") == 0) return handle_properties_set(c, msg);
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    }

    if (strcmp(interface, "org.freedesktop.DBus.Introspectable") == 0 && strcmp(member, "Introspect") == 0) {
        static const char xml[] =
            "<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\"\n"
            "\"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n"
            "<node>\n"
            "  <interface name=\"org.mpris.MediaPlayer2\">\n"
            "    <property name=\"Identity\" type=\"s\" access=\"read\"/>\n"
            "    <property name=\"CanQuit\" type=\"b\" access=\"read\"/>\n"
            "    <property name=\"CanRaise\" type=\"b\" access=\"read\"/>\n"
            "    <property name=\"HasTrackList\" type=\"b\" access=\"read\"/>\n"
            "  </interface>\n"
            "  <interface name=\"org.mpris.MediaPlayer2.Player\">\n"
            "    <method name=\"Play\"/>\n"
            "    <method name=\"Pause\"/>\n"
            "    <method name=\"PlayPause\"/>\n"
            "    <method name=\"Stop\"/>\n"
            "    <method name=\"Next\"/>\n"
            "    <method name=\"Previous\"/>\n"
            "    <property name=\"PlaybackStatus\" type=\"s\" access=\"read\"/>\n"
            "    <property name=\"Metadata\" type=\"a{sv}\" access=\"read\"/>\n"
            "    <property name=\"Position\" type=\"x\" access=\"read\"/>\n"
            "    <property name=\"Shuffle\" type=\"b\" access=\"readwrite\"/>\n"
            "    <property name=\"LoopStatus\" type=\"s\" access=\"readwrite\"/>\n"
            "    <property name=\"CanControl\" type=\"b\" access=\"read\"/>\n"
            "    <property name=\"CanPlay\" type=\"b\" access=\"read\"/>\n"
            "    <property name=\"CanPause\" type=\"b\" access=\"read\"/>\n"
            "    <property name=\"CanGoNext\" type=\"b\" access=\"read\"/>\n"
            "    <property name=\"CanGoPrevious\" type=\"b\" access=\"read\"/>\n"
            "  </interface>\n"
            "</node>\n";
        DBusMessage * reply = dbus_message_new_method_return(msg);
        if (reply) {
            const char * p = xml;
            dbus_message_append_args(reply, DBUS_TYPE_STRING, &p, DBUS_TYPE_INVALID);
            dbus_connection_send(c, reply, NULL);
            dbus_message_unref(reply);
        }
        return DBUS_HANDLER_RESULT_HANDLED;
    }

    if (strcmp(interface, "org.mpris.MediaPlayer2.Player") == 0) {
        /* Play/Pause/PlayPause/Stop all reduce to this app's single
         * audio_toggle_pause() (see gui.c's toggle_play_pause()); there's
         * no separate "force play" vs "force pause" entry point, so
         * Play()/Stop() only request a toggle when that would actually
         * move toward the state they're asking for, using the cached
         * playing_state. */
        pthread_mutex_lock(&state_mutex);
        bool currently_playing = playing_state;
        if (strcmp(member, "PlayPause") == 0) {
            play_pause_requested = true;
        } else if (strcmp(member, "Play") == 0) {
            if (!currently_playing) play_pause_requested = true;
        } else if (strcmp(member, "Pause") == 0 || strcmp(member, "Stop") == 0) {
            if (currently_playing) play_pause_requested = true;
        } else if (strcmp(member, "Next") == 0) {
            next_requested = true;
        } else if (strcmp(member, "Previous") == 0) {
            prev_requested = true;
        } else {
            pthread_mutex_unlock(&state_mutex);
            return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
        }
        pthread_mutex_unlock(&state_mutex);
        bt_dbus_reply_empty(c, msg);
        return DBUS_HANDLER_RESULT_HANDLED;
    }

    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

static DBusHandlerResult vtable_message_handler(DBusConnection * c, DBusMessage * msg, void * user_data) {
    return message_handler(c, msg, user_data);
}

static DBusObjectPathVTable vtable = {
    NULL, /* unregister_function */
    vtable_message_handler,
    NULL, NULL, NULL, NULL
};

static DBusHandlerResult interfaces_added_filter(DBusConnection * c, DBusMessage * msg, void * data) {
    (void) c;
    (void) data;
    if (!dbus_message_is_signal(msg, "org.freedesktop.DBus.ObjectManager", "InterfacesAdded"))
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

    DBusMessageIter iter, interfaces, interface_entry;
    if (!dbus_message_iter_init(msg, &iter) || dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_OBJECT_PATH)
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    const char * object_path = NULL;
    dbus_message_iter_get_basic(&iter, &object_path);
    if (!object_path || strcmp(object_path, BT_MEDIA_PLAYER_ADAPTER_PATH) != 0 ||
        !dbus_message_iter_next(&iter) || dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_ARRAY)
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

    dbus_message_iter_recurse(&iter, &interfaces);
    while (dbus_message_iter_get_arg_type(&interfaces) == DBUS_TYPE_DICT_ENTRY) {
        dbus_message_iter_recurse(&interfaces, &interface_entry);
        if (dbus_message_iter_get_arg_type(&interface_entry) == DBUS_TYPE_STRING) {
            const char * interface_name = NULL;
            dbus_message_iter_get_basic(&interface_entry, &interface_name);
            if (interface_name && strcmp(interface_name, "org.bluez.Media1") == 0) {
                call_register_player(true);
                break;
            }
        }
        if (!dbus_message_iter_next(&interfaces)) break;
    }
    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

/* Fire-and-forget: dbus_message_set_no_reply() tells BlueZ not to send a
 * reply, and dbus_connection_send() queues the call without blocking.
 * Neither RegisterPlayer's nor UnregisterPlayer's reply content is used
 * here beyond logging, and blocking on a reply would stall this thread's
 * own dispatch loop -- including incoming AVRCP button presses -- for up
 * to the reply timeout, which matters since this can fire during a
 * bluetoothd restart. */
static void call_register_player(bool register_it) {
    const char * member = register_it ? "RegisterPlayer" : "UnregisterPlayer";
    DBusMessage * msg = dbus_message_new_method_call("org.bluez", BT_MEDIA_PLAYER_ADAPTER_PATH,
                                                       "org.bluez.Media1", member);
    if (!msg) return;

    const char * path = BT_MEDIA_PLAYER_OBJECT_PATH;
    DBusMessageIter iter;
    dbus_message_iter_init_append(msg, &iter);
    if (!dbus_message_iter_append_basic(&iter, DBUS_TYPE_OBJECT_PATH, &path)) {
        dbus_message_unref(msg);
        return;
    }
    if (register_it) {
        /* BlueZ's RegisterPlayer handler reads CanPlay/CanPause/
         * CanControl/CanGoNext/CanGoPrevious directly out of this
         * properties dict argument to populate its internal capability
         * flags -- it never queries the registered object's own D-Bus
         * properties afterward. Leaving this dict empty leaves every flag
         * false, so bluetoothd silently no-ops button presses without
         * ever calling this app. This app always supports all five
         * (matching append_property_value()'s hardcoded TRUE for the same
         * properties). */
        DBusMessageIter dict_iter;
        if (!dbus_message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "{sv}", &dict_iter)) {
            dbus_message_unref(msg);
            return;
        }
        if (!append_dict_string(&dict_iter, "Identity", "compás")) {
            dbus_message_unref(msg);
            return;
        }
        static const char * const cap_names[] = {
            "CanPlay", "CanPause", "CanControl", "CanGoNext", "CanGoPrevious"
        };
        for (size_t i = 0; i < sizeof(cap_names) / sizeof(cap_names[0]); i++) {
            if (!append_dict_bool(&dict_iter, cap_names[i], TRUE)) {
                dbus_message_unref(msg);
                return;
            }
        }
        track_snapshot_t s = snapshot_copy();
        if (!append_dict_string(&dict_iter, "PlaybackStatus", playback_status_string())) {
            dbus_message_unref(msg);
            return;
        }
        if (!append_play_mode_entries(&dict_iter)) {
            dbus_message_unref(msg);
            return;
        }
        if (!append_metadata_entry(&dict_iter, &s)) {
            dbus_message_unref(msg);
            return;
        }
        if (!append_position_entry(&dict_iter, s.position_seconds)) {
            dbus_message_unref(msg);
            return;
        }
        if (!dbus_message_iter_close_container(&iter, &dict_iter)) {
            dbus_message_unref(msg);
            return;
        }
    }

    dbus_message_set_no_reply(msg, TRUE);
    if (!dbus_connection_send(conn, msg, NULL)) {
        DBG_LOG("bt_media_player: failed to queue %s\n", member);
    }
    dbus_message_unref(msg);
}

typedef struct {
    bool status, play_mode, metadata, position;
} changed_properties_t;

/* Emits PropertiesChanged with the current value of each property in `what`;
 * the track's come from `s` (NULL when none is included). */
static bool send_properties_changed(changed_properties_t what, const track_snapshot_t * s) {
    DBusMessage * signal = dbus_message_new_signal(BT_MEDIA_PLAYER_OBJECT_PATH, "org.freedesktop.DBus.Properties", "PropertiesChanged");
    if (!signal) return false;
    DBusMessageIter iter, dict, invalid;
    dbus_message_iter_init_append(signal, &iter);
    const char * interface_name = "org.mpris.MediaPlayer2.Player";
    bool ok = dbus_message_iter_append_basic(&iter, DBUS_TYPE_STRING, &interface_name);
    if (ok) ok = dbus_message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "{sv}", &dict);
    if (ok && what.status) ok = append_dict_string(&dict, "PlaybackStatus", playback_status_string());
    if (ok && what.play_mode) ok = append_play_mode_entries(&dict);
    if (ok && what.metadata) ok = append_metadata_entry(&dict, s);
    if (ok && what.position) ok = append_position_entry(&dict, s->position_seconds);
    if (ok) ok = dbus_message_iter_close_container(&iter, &dict);
    /* The invalidated property names: none, but the signature requires them. */
    if (ok) ok = dbus_message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "s", &invalid);
    if (ok) ok = dbus_message_iter_close_container(&iter, &invalid);
    if (ok) ok = dbus_connection_send(conn, signal, NULL);
    dbus_message_unref(signal);
    return ok;
}

static double seconds_between(const struct timespec * from, const struct timespec * to) {
    return (double) (to->tv_sec - from->tv_sec) + (double) (to->tv_nsec - from->tv_nsec) / 1000000000.0;
}

static void report_settled_track(const track_snapshot_t * current) {
#ifdef BOARD_R3PROII
    (void) current;
#else
    /* The GUI's immediate legacy report can precede async decoder
     * startup, when duration is still unknown. Report this
     * settled canonical snapshot once per generation so the
     * legacy AVRCP bridge receives the resolved duration too. */
    hiby_sys_server_report_metadata(current->title, current->artist,
                                    current->album, current->genre,
                                    seconds_to_milliseconds(current->duration_seconds));
    hiby_sys_server_report_position(seconds_to_milliseconds(current->position_seconds));
#endif
}

static void * dispatch_thread_func(void * arg) {
    (void) prctl(PR_SET_NAME, "bt_media");
    (void) arg;

    /* Forces the first loop iteration to send an initial PropertiesChanged
     * once registered, regardless of playing_state's default -- a fresh
     * connection shouldn't start from BlueZ's own default assumption if
     * this app already knows the real state. */
    bool last_notified_playing = !playing_state;

    /* Registers initially; a later adapter InterfacesAdded signal
     * re-registers the player after BlueZ recreates the adapter. */
    call_register_player(true);
    uint64_t last_seen_generation = snapshot_copy().generation;
    uint64_t last_emitted_generation = last_seen_generation;
    bool initial_metadata_pending = true;
    double last_position = snapshot_copy().position_seconds;
    DBG_LOG("bt_media_player: registered\n");

    struct timespec previous_iteration;
    clock_gettime(CLOCK_MONOTONIC, &previous_iteration);
    struct timespec metadata_change_time = previous_iteration;
    bool previous_playing = playing_state;
    for (;;) {
        bool more_phone_commands = bt_media_player_dispatch_phone_command();
        struct timespec iteration_time;
        clock_gettime(CLOCK_MONOTONIC, &iteration_time);
        double elapsed_seconds = seconds_between(&previous_iteration, &iteration_time);
        previous_iteration = iteration_time;
        pthread_mutex_lock(&state_mutex);
        bool current_playing = playing_state;
        pthread_mutex_unlock(&state_mutex);

        if (current_playing != last_notified_playing) {
            /* A headset's play/pause button follows this: without it the first press after a
             * mismatch asks for the state already playing and does nothing. */
            send_properties_changed((changed_properties_t) { .status = true }, NULL);
            track_snapshot_t status_track = snapshot_copy();
            send_properties_changed((changed_properties_t) { .position = true }, &status_track);
            hiby_sys_server_report_playback_status(current_playing);
            last_notified_playing = current_playing;
        }
        if (play_mode_copy() != sent_play_mode)
            send_properties_changed((changed_properties_t) { .play_mode = true }, NULL);
        track_snapshot_t current = snapshot_copy();
        if (current.generation != last_seen_generation) {
            last_seen_generation = current.generation;
            metadata_change_time = iteration_time;
        }
        double metadata_stable_seconds = seconds_between(&metadata_change_time, &iteration_time);
        bool metadata_pending = initial_metadata_pending || current.generation != last_emitted_generation;
        bool metadata_settled = metadata_stable_seconds >= (BT_MEDIA_PLAYER_METADATA_SETTLE_MS / 1000.0);
        bool emit_metadata = metadata_pending && metadata_settled;
        /* Iterations are only as frequent as events, so the playing state that applied since the
         * previous one is what moved the position, not the one just read. */
        double elapsed_position = last_position + (previous_playing ? elapsed_seconds : 0.0);
        bool seek_detected = (current.position_seconds - elapsed_position > BT_MEDIA_PLAYER_SEEK_SECONDS) ||
                             (elapsed_position - current.position_seconds > BT_MEDIA_PLAYER_SEEK_SECONDS);
        bool position_changed = emit_metadata || (!metadata_pending && seek_detected);
        if (emit_metadata || (!metadata_pending && seek_detected)) {
            bool sent = send_properties_changed((changed_properties_t) { .metadata = emit_metadata, .position = position_changed },
                                                &current);
            if (emit_metadata) {
                report_settled_track(&current);
                if (sent) {
                    last_emitted_generation = current.generation;
                    initial_metadata_pending = false;
                }
            }
        }
        last_position = current.position_seconds;
        previous_playing = current_playing;

        /* Sleep until something needs this thread: a bus message, a producer's wake (play state,
         * track change or seek from notify_*, a phone command), the end of the metadata settle
         * delay, or at once when more phone commands are queued. */
        int timeout_ms = -1;
        if (more_phone_commands) {
            timeout_ms = 0;
        } else if (initial_metadata_pending || current.generation != last_emitted_generation) {
            int settle_left_ms = BT_MEDIA_PLAYER_METADATA_SETTLE_MS - (int) (metadata_stable_seconds * 1000.0);
            timeout_ms = settle_left_ms > 0 ? settle_left_ms + 1 : BT_MEDIA_PLAYER_SEND_RETRY_MS;
        }
        if (!bt_dbus_wait_dispatch(conn, atomic_load(&wake_fd), timeout_ms) && !dbus_connection_get_is_connected(conn)) break;
    }

    /* The bus went away (for example bt_control restarted dbus-daemon). conn is only used by this
     * thread, so drop it here and let a fresh connect thread build a new connection and dispatch
     * thread. */
    DBG_LOG("bt_media_player: bus disconnected, reconnecting\n");
    dbus_connection_unref(conn);
    conn = NULL;
    start_connect_thread();
    return NULL;
}

/* Bounded retry for dbus_bus_get() to tolerate slow or in-progress D-Bus startup. */
#define DBUS_BUS_GET_RETRY_ATTEMPTS 10
#define DBUS_BUS_GET_RETRY_DELAY_US 300000

/* One connection attempt: get the bus, register our object path, start the
 * dispatch thread. Shared by the fast bounded retry in bt_media_player_
 * init() below and the slower background retry further down. */
static bool attempt_connect_once(void) {
    DBusError err;
    dbus_error_init(&err);
    conn = dbus_bus_get(DBUS_BUS_SYSTEM, &err);
    if (!conn) {
        DBG_LOG("bt_media_player: dbus_bus_get failed: %s\n", err.message ? err.message : "(no message)");
        dbus_error_free(&err);
        return false;
    }
    dbus_error_free(&err);
    /* dbus_bus_get() makes the library _exit(1) the whole player when the bus drops. */
    dbus_connection_set_exit_on_disconnect(conn, FALSE);

    int ownership = dbus_bus_request_name(conn, BT_MEDIA_PLAYER_BUS_NAME,
                                          DBUS_NAME_FLAG_DO_NOT_QUEUE, &err);
    if (dbus_error_is_set(&err) || (ownership != DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER &&
         ownership != DBUS_REQUEST_NAME_REPLY_ALREADY_OWNER)) {
        DBG_LOG("bt_media_player: cannot own MPRIS name: %s\n", err.message ? err.message : "already owned");
        dbus_error_free(&err);
        /* Older bases deny this name; keep the existing AVRCP provider
         * working under its unique name until the base is upgraded. */
    }
    if (!dbus_connection_register_object_path(conn, BT_MEDIA_PLAYER_OBJECT_PATH, &vtable, NULL)) {
        DBG_LOG("bt_media_player: failed to register object path\n");
        return false;
    }
    DBusError match_err;
    dbus_error_init(&match_err);
    dbus_bus_add_match(conn, "type='signal',sender='org.bluez',interface='org.freedesktop.DBus.ObjectManager',member='InterfacesAdded'", &match_err);
    if (dbus_error_is_set(&match_err)) {
        DBG_LOG("bt_media_player: failed to watch BlueZ interfaces: %s\n", match_err.message);
        dbus_error_free(&match_err);
    }
    dbus_connection_add_filter(conn, interfaces_added_filter, NULL, NULL);
    /* conn is used only by the dispatch thread started below; wake_fd lets it be woken to dispatch. */
    bt_dbus_wake_attach(conn, atomic_load(&wake_fd));
    DBG_LOG("bt_media_player: connected to system bus and registered %s\n", BT_MEDIA_PLAYER_OBJECT_PATH);

    pthread_create(&dispatch_thread, NULL, dispatch_thread_func, NULL);
    pthread_detach(dispatch_thread);
    return true;
}

/* Background retry delay when initial connection attempts fail. */
#define BT_MEDIA_PLAYER_BACKGROUND_RETRY_DELAY_US (5 * 1000000)

/* Connects to D-Bus and registers the media player, retrying in the background
 * if the bus is not immediately available. */
static void * connect_thread_func(void * arg) {
    (void) prctl(PR_SET_NAME, "bt_connect");
    (void) arg;
    for (int attempt = 0; attempt < DBUS_BUS_GET_RETRY_ATTEMPTS; attempt++) {
        if (attempt_connect_once()) return NULL;
        if (attempt + 1 < DBUS_BUS_GET_RETRY_ATTEMPTS) usleep(DBUS_BUS_GET_RETRY_DELAY_US);
    }

    DBG_LOG("bt_media_player: exhausted fast retry, falling back to background retry\n");
    for (;;) {
        usleep(BT_MEDIA_PLAYER_BACKGROUND_RETRY_DELAY_US);
        if (attempt_connect_once()) return NULL;
    }
}

static void start_connect_thread(void) {
    pthread_t connect_thread;
    if (pthread_create(&connect_thread, NULL, connect_thread_func, NULL) == 0) {
        pthread_detach(connect_thread);
    } else {
        atomic_store_explicit(&connect_thread_started, false, memory_order_release);
    }
}

void bt_media_player_init(void) {
    if (!atomic_exchange_explicit(&connect_thread_started, true, memory_order_acq_rel)) {
        atomic_store(&wake_fd, bt_dbus_wake_create());
        start_connect_thread();
    }
}

void bt_media_player_notify_playback_state(bool playing) {
    pthread_mutex_lock(&state_mutex);
    bool changed = playing_state != playing;
    playing_state = playing;
    pthread_mutex_unlock(&state_mutex);
    if (changed) bt_media_player_wake();
}

void bt_media_player_notify_play_mode(play_mode_t mode) {
    pthread_mutex_lock(&state_mutex);
    /* A request the GUI has not taken yet is newer than its mode. */
    bool changed = !play_mode_requested && play_mode_state != mode;
    if (changed) play_mode_state = mode;
    pthread_mutex_unlock(&state_mutex);
    if (changed) bt_media_player_wake();
}

void bt_media_player_notify_track(const char * title, const char * artist, const char * album,
                                  const char * genre, int track_number, double position_seconds,
                                  double duration_seconds, const char * art_url) {
    track_snapshot_t next = {0};
    copy_utf8(next.title, sizeof(next.title), title);
    copy_utf8(next.artist, sizeof(next.artist), artist);
    copy_utf8(next.album, sizeof(next.album), album);
    copy_utf8(next.genre, sizeof(next.genre), genre);
    copy_utf8(next.art_url, sizeof(next.art_url), art_url);
    next.track_number = track_number > 0 ? track_number : 0;
    next.position_seconds = position_seconds > 0 ? position_seconds : 0;
    next.duration_seconds = duration_seconds > 0 ? duration_seconds : 0;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    pthread_mutex_lock(&state_mutex);
    bool changed = strcmp(track_state.title, next.title) || strcmp(track_state.artist, next.artist) ||
                   strcmp(track_state.album, next.album) || strcmp(track_state.genre, next.genre) ||
                   track_state.track_number != next.track_number || track_state.duration_seconds != next.duration_seconds ||
                   strcmp(track_state.art_url, next.art_url);
    next.generation = track_state.generation + (changed ? 1 : 0);
    /* This runs on every GUI tick, so wake the dispatch thread only for what it acts on: new
     * metadata, or a position that is not where playback so far would have put it (a seek). */
    double since_last = (double) (now.tv_sec - track_state_time.tv_sec) +
                        (double) (now.tv_nsec - track_state_time.tv_nsec) / 1000000000.0;
    double expected_position = track_state.position_seconds + (playing_state ? since_last : 0.0);
    bool seeked = next.position_seconds - expected_position > BT_MEDIA_PLAYER_SEEK_SECONDS ||
                  expected_position - next.position_seconds > BT_MEDIA_PLAYER_SEEK_SECONDS;
    track_state = next;
    track_state_time = now;
    pthread_mutex_unlock(&state_mutex);
    if (changed || seeked) bt_media_player_wake();
}

/* hw_buttons is the only evdev reader. A press enqueues on the flags the
 * D-Bus Play/Pause/Next/Previous methods also set. Release and repeat are
 * accepted so the reader can drop them without touching physical hold state. */
void bt_media_player_dispatch_avrcp_key(unsigned short code, int value) {
    if (value != 1) return;
    pthread_mutex_lock(&state_mutex);
    switch (code) {
        case KEY_PLAYCD:
        case KEY_PAUSECD:      play_pause_requested = true; break;
        case KEY_NEXTSONG:     next_requested = true; break;
        case KEY_PREVIOUSSONG: prev_requested = true; break;
        default: break;
    }
    pthread_mutex_unlock(&state_mutex);
}

bool bt_media_player_consume_play_pause(void) {
    pthread_mutex_lock(&state_mutex);
    bool result = play_pause_requested;
    play_pause_requested = false;
    pthread_mutex_unlock(&state_mutex);
    return result;
}

bool bt_media_player_consume_next(void) {
    pthread_mutex_lock(&state_mutex);
    bool result = next_requested;
    next_requested = false;
    pthread_mutex_unlock(&state_mutex);
    return result;
}

bool bt_media_player_consume_prev(void) {
    pthread_mutex_lock(&state_mutex);
    bool result = prev_requested;
    prev_requested = false;
    pthread_mutex_unlock(&state_mutex);
    return result;
}

bool bt_media_player_consume_play_mode(play_mode_t * mode) {
    pthread_mutex_lock(&state_mutex);
    bool result = play_mode_requested;
    play_mode_requested = false;
    *mode = play_mode_state;
    pthread_mutex_unlock(&state_mutex);
    return result;
}

#include "../application/gui.h"
#include "../text/i18n/i18n.h"
#include "gui_network.h"
#include "../shell/gui_shell.h"
#include "../settings/gui_settings.h"
#include "../library/browse/gui_library.h"
#include "../widgets/builders/screen_builders.h"
#include "../../hardware/power/battery.h"
#include "../storage/usb_storage_session.h"
#include "../../hardware/usb/usb_dac_bridge.h"
#include "../../core/updates/firmware_update.h"
#include "../../core/system/lifecycle/idle_shutdown.h"
#include <stdio.h>
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include "gui_network_internal.h"

static lv_obj_t * usb_mode_screen;
/* Intent survives pauses; only a user Stop clears the saved setting. */
static bool usb_dac_paused = true;
static bool usb_dac_pause_pending;
static bool usb_dac_restore_pending;
/* A pause teardown failed; later pauses and shutdown do not wait on it again. */
static bool usb_dac_teardown_failed;

static pthread_t usb_dac_charging_thread;
static bool usb_dac_charging_active;
static atomic_bool usb_dac_charging_done = false;
static volatile bool usb_dac_charging_succeeded;
static bool usb_dac_charging_target_disabled;

/* ---- USB device mode (Settings > USB Mode) -- single-select list with an
 * accent-colored border on the active option. Applying a mode modifies
 * configfs/sysfs in a worker thread polled from update_timer_cb to prevent
 * blocking the UI thread. ---- */

typedef struct {
    usb_mode_t mode;
    const char * label;
} usb_mode_option_t;

static const usb_mode_option_t usb_mode_options[] = {
    { USB_MODE_STORAGE, N_("Storage") },
    { USB_MODE_DAC, N_("USB DAC") },
    { USB_MODE_ADB, N_("ADB") },
};
#define USB_MODE_OPTION_COUNT (sizeof(usb_mode_options) / sizeof(usb_mode_options[0]))

static lv_obj_t * usb_mode_list;

static pthread_t usb_mode_switch_thread;
static bool usb_mode_switch_active = false;
static bool usb_mode_switch_queued = false;
/* UI-owned guard; the detached worker only publishes completion. It may
 * wait indefinitely for an old bridge writer, so never join it on the UI. */
static bool usb_bridge_restart_active = false;
static atomic_bool usb_bridge_restart_done = false;
static atomic_bool usb_mode_switch_done_flag = false;
static volatile bool usb_mode_switch_succeeded = false;
static bool usb_mode_switch_lease_deferred;
static usb_mode_t usb_mode_switch_target;
static bool usb_cable_state_initialized;
static bool usb_cable_was_connected;
static bool usb_storage_rebind_pending;
/* Give a newly bound controller time to enumerate before one R1 retry. */
#define USB_STORAGE_RETRY_MS 3000
static bool usb_storage_retry_pending;
static uint32_t usb_storage_retry_tick;
static usb_storage_session_t usb_storage_session;
static void flush_sd_view_after_usb_storage(void);
static uint32_t usb_storage_host_check_tick;
/* The worker's current job holds (or releases) the DAC policy instead of
 * switching. held is only what a job confirmed; after a job that ran and
 * failed the state is unknown, and the latest request retries. */
#define USB_DAC_POLICY_RETRY_MS 2000
/* Power-off waits at most this long for the policy; the boot journal covers the rest. */
#define USB_DAC_POWER_POLICY_WAIT_MS 3000
static bool usb_dac_policy_job;
static bool usb_dac_policy_job_hold;
static bool usb_dac_policy_held;
static bool usb_dac_policy_known = true;
static bool usb_dac_policy_retry_wait;
static uint32_t usb_dac_policy_retry_tick;
/* The pending power action: no hold, and its wait for the policy is bounded. */
static usb_dac_power_action_t usb_dac_power_owner;
static uint32_t usb_dac_power_tick;

static void usb_mode_option_row_cb(lv_event_t * e);
static void finish_usb_dac_charging_update(bool show_failure, bool thread_already_joined);
/* ADB is a separate toggle, not a third equal option alongside Storage/DAC
 * -- matches the stock firmware's own USB device mode screen (confirmed by
 * the user against a real stock device: ADB overrides Storage/DAC while
 * on, turning it off falls back to the other two). This also matches the
 * actual gadget architecture: ADB lives under its own "adb_demo" configfs
 * directory, entirely separate from the "android0" one Storage and DAC
 * share (see usb_mode_control.c), so it really is orthogonal rather than a
 * third position in the same rotation. */
static bool adb_owns_usb_port(void);
static bool usb_dac_enable(bool quiet);

static void populate_usb_mode_screen(void) {
    if (!usb_mode_list) return;
    lv_obj_clean(usb_mode_list);

    /* ADB itself is toggled from Developer Options, not here, but it still
     * owns the port while on, so this screen keeps showing that the other
     * modes are unavailable. */
    bool adb_active = adb_owns_usb_port();

    for (size_t i = 0; i < USB_MODE_OPTION_COUNT; i++) {
        if (usb_mode_options[i].mode == USB_MODE_ADB) continue; /* handled by the toggle above */

        bool selected = !adb_active && current_settings.usb_mode == (int) usb_mode_options[i].mode;
        lv_obj_t * row = add_pill_option_row(usb_mode_list, TR(usb_mode_options[i].label),
                                            selected, usb_mode_option_row_cb, (void *) (intptr_t) i);

        if (adb_active) {
            /* Storage/DAC aren't meaningful choices while ADB owns the USB
             * port -- dimmed and inert rather than removed, so the row
             * stays put (no layout jump) and it's visually clear these
             * exist but aren't the current mode. */
            lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_style_opa(row, LV_OPA_50, 0);
        }
    }
}

static void * usb_mode_switch_thread_func(void * arg) {
    (void) arg;
    bool storage_busy = false;
    if (usb_dac_policy_job)
        usb_mode_switch_succeeded = usb_mode_control_hold_dac_policy(usb_dac_policy_job_hold);
    else
        usb_mode_switch_succeeded = usb_mode_control_apply_with_status(usb_mode_switch_target, &storage_busy);
    usb_mode_switch_lease_deferred = storage_busy && usb_mode_switch_target == USB_MODE_STORAGE;
    atomic_store_explicit(&usb_mode_switch_done_flag, true, memory_order_release); /* written last -- poll_usb_mode_switch only checks this flag */
    return NULL;
}

static void * usb_bridge_restart_thread_func(void * arg) {
    (void) arg;
    usb_dac_bridge_start();
    atomic_store_explicit(&usb_bridge_restart_done, true, memory_order_release);
    return NULL;
}

/* Returns whether the worker actually started. A launch that fails runs no
 * poll, so nothing else will ever correct a control left flipped in
 * anticipation of it -- the caller has to know. */
static bool start_usb_mode_worker(void) {
    atomic_store_explicit(&usb_mode_switch_done_flag, false, memory_order_relaxed);
    return pthread_create(&usb_mode_switch_thread, NULL, usb_mode_switch_thread_func, NULL) == 0;
}

static bool launch_usb_mode_switch(void) {
    usb_mode_switch_queued = false;
    if (!start_usb_mode_worker()) {
        /* Without this rollback, a transient low-memory/thread-creation
         * failure leaves the guard latched forever: every later tap is
         * ignored until the player or device is restarted. */
        usb_mode_switch_active = false;
        show_error_toast(TR("Could not start USB mode switch"));
        return false;
    }
    return true;
}

/* Returns whether the request was accepted. A caller that flips its own UI
 * ahead of the hardware needs to know when a tap was dropped, or the control
 * ends up showing a state nothing is working toward. */
bool start_usb_mode_switch(usb_mode_t target) {
    if (target == USB_MODE_STORAGE && gui_library_scan_active()) {
        show_info_toast(TR("Library is busy"));
        return false;
    }
    if (firmware_update_busy()) {
        show_error_toast(TR("An update is already in progress"));
        return false;
    }
    if (usb_mode_switch_queued && usb_mode_switch_target == USB_MODE_DAC && target != USB_MODE_DAC)
        gui_network_usb_dac_pause();
    if (usb_mode_switch_active) return false;
    usb_storage_retry_pending = false;
    if (target == USB_MODE_ADB) {
        usb_dac_paused = true;
        usb_dac_restore_pending = false;
        gui_shell_usb_dac_release();
    }
    gui_library_suspend_boot_prompt();
    usb_mode_switch_target = target;
    usb_mode_switch_active = true;
    /* Preserve the explicit request without letting gadget teardown race a
     * watchdog start already in flight. Polling launches it once safe. */
    if (target == USB_MODE_DAC) {
        if (current_settings.wifi_dac_mode_enabled || gui_network_airplay_enable_pending())
            disable_airplay_mode();
        if (gui_network_bt_dac_active() || gui_shell_bt_dac_busy())
            disable_bt_dac_mode();
    }
    usb_mode_switch_queued = usb_bridge_restart_active ||
        (target == USB_MODE_DAC && (gui_shell_bt_dac_busy() || gui_network_airplay_stop_pending()));
    if (!usb_mode_switch_queued) return launch_usb_mode_switch();
    return true;
}

/* ran: the worker did hardware work, so a failure leaves the state unknown. */
static void finish_usb_dac_policy_job(bool ran, bool ok) {
    usb_dac_policy_job = false;
    if (ok) usb_dac_policy_held = usb_dac_policy_job_hold;
    if (ok || ran) usb_dac_policy_known = ok;
    usb_dac_policy_retry_wait = !ok;
    usb_dac_policy_retry_tick = lv_tick_get();
}

/* An iPhone enumerates only if the R1 is already Sink when it is plugged in,
 * so the policy is held while the USB DAC screen is shown with USB DAC on. */
static void sync_usb_dac_policy(void) {
#if BOARD_R1_HARDWARE
    bool want = usb_dac_power_owner == USB_DAC_POWER_NONE && current_settings.usb_dac_mode_enabled &&
                gui_network_usb_dac_screen_visible() && !adb_owns_usb_port();
    if ((usb_dac_policy_known && want == usb_dac_policy_held) || usb_mode_switch_active) return;
    if (usb_dac_policy_retry_wait && lv_tick_elaps(usb_dac_policy_retry_tick) < USB_DAC_POLICY_RETRY_MS) return;
    usb_dac_policy_job_hold = want;
    usb_dac_policy_job = true;
    usb_mode_switch_target = (usb_mode_t) current_settings.usb_mode;
    if (start_usb_mode_worker()) usb_mode_switch_active = true;
    else finish_usb_dac_policy_job(false, false);
#endif
}

bool gui_network_usb_dac_pending(void) {
    return (usb_mode_switch_active && usb_mode_switch_target == USB_MODE_DAC) ||
           usb_bridge_restart_active || usb_dac_pause_pending ||
           (usb_mode_switch_active && current_settings.usb_mode == USB_MODE_DAC);
}

/* The state the ADB control should show: the target while a switch is in
 * flight, otherwise the recorded mode. */
bool gui_network_adb_active(void) {
    if (usb_mode_switch_active) return usb_mode_switch_target == USB_MODE_ADB;
    return current_settings.usb_mode == (int) USB_MODE_ADB;
}

/* Whether ADB still has a claim on the port, which is deliberately more
 * cautious than gui_network_adb_active(). Leaving ADB does not free the port
 * until the switch actually lands, so the modes that cannot be chosen yet stay
 * dimmed for the whole transition in both directions rather than offering rows
 * whose taps the in-flight guard would only reject. */
static bool adb_owns_usb_port(void) {
    bool recorded_adb = current_settings.usb_mode == (int) USB_MODE_ADB;
    if (usb_mode_switch_active) return recorded_adb || usb_mode_switch_target == USB_MODE_ADB;
    return recorded_adb;
}

static void finish_usb_mode_switch(void) {
    if (usb_storage_retry_pending) usb_storage_retry_tick = lv_tick_get();
    /* usb_mode_control_apply() only reports success once the target
     * gadget is actually verified bound, not just "the script ran" -- on
     * failure current_settings.usb_mode is deliberately left untouched
     * (the switch genuinely didn't happen) rather than optimistically
     * recording what was merely requested. */
    if (!usb_mode_switch_succeeded) {
        if (usb_mode_switch_lease_deferred) {
            usb_storage_rebind_pending = true;
            return; /* Retry quietly after setup releases the card. */
        }
        const char * label = TR("USB mode");
        for (size_t i = 0; i < USB_MODE_OPTION_COUNT; i++) {
            if (usb_mode_options[i].mode == usb_mode_switch_target) { label = TR(usb_mode_options[i].label); break; }
        }
        char msg[128];
        snprintf(msg, sizeof(msg), TR("Failed to switch to %s"), label);
        show_error_toast(msg);
        /* One try only: a failed pause or enable stays paused, intent kept, until the
         * next unplug/replug or tap, instead of retrying with a toast every poll. */
        if (usb_dac_pause_pending) usb_dac_teardown_failed = true;
        usb_dac_pause_pending = false;
        if (usb_mode_switch_target == USB_MODE_DAC) usb_dac_paused = true;
        /* apply() tears the old gadget down before bringing the target up, so
         * a failure can leave neither bound -- the recorded mode is then not
         * merely unchanged, it is wrong. Re-read the hardware so the rollback
         * below reflects what is actually there. */
        usb_mode_t actual_usb_mode;
        if (usb_mode_control_detect_current(&actual_usb_mode))
            current_settings.usb_mode = (int) actual_usb_mode;
        populate_usb_mode_screen(); /* in case current_settings.usb_mode's actual row needs re-highlighting */
        gui_settings_sync_adb_toggle(); /* roll the optimistic flip back to what the hardware actually did */
        gui_network_usb_dac_refresh();
        gui_shell_refresh_quick_drawer_expansion_toggles();
        return;
    }

    /* Leaving Storage while the PC is still attached ends its access too. */
    if (current_settings.usb_mode == (int) USB_MODE_STORAGE && usb_mode_switch_target != USB_MODE_STORAGE &&
        usb_storage_session.host_seen)
        flush_sd_view_after_usb_storage();
    current_settings.usb_mode = (int) usb_mode_switch_target;
    settings_save_async(&current_settings);
    usb_dac_teardown_failed = false;
    if (usb_mode_switch_target != USB_MODE_DAC) usb_dac_pause_pending = false;
    populate_usb_mode_screen();
    gui_settings_sync_adb_toggle();
    gui_network_usb_dac_refresh();
    gui_shell_refresh_quick_drawer_expansion_toggles();
}

void poll_usb_mode_switch(void) {
    finish_usb_dac_charging_update(true, false);
    sync_usb_dac_policy();
    if (usb_dac_pause_pending && !usb_mode_switch_active && !usb_bridge_restart_active) {
        if (current_settings.usb_mode != USB_MODE_DAC) usb_dac_pause_pending = false;
        else if (!gui_library_scan_active()) start_usb_mode_switch(USB_MODE_STORAGE);
    }
    if (usb_bridge_restart_active &&
        atomic_load_explicit(&usb_bridge_restart_done, memory_order_acquire)) {
        usb_bridge_restart_active = false;
    }
    if (usb_mode_switch_queued && !usb_bridge_restart_active &&
        (usb_mode_switch_target != USB_MODE_DAC ||
         (!gui_shell_bt_dac_busy() && !gui_network_airplay_stop_pending()))) {
        /* Deferred launch: same failure consequence as the immediate one, but
         * the original caller has long since returned, so the control it
         * flipped has to be corrected from here. */
        if (!launch_usb_mode_switch()) gui_settings_sync_adb_toggle();
    }
    /* If set to USB DAC mode but the audio bridge is not running, restart it.
     * Skipped while a mode switch is in flight to avoid racing
     * usb_mode_control_apply(). */
    if (!usb_mode_switch_active && !usb_bridge_restart_active &&
        current_settings.usb_mode == (int) USB_MODE_DAC && !usb_dac_paused) {
        usb_dac_stream_info_t info;
        usb_dac_bridge_get_stream_info(&info);
        if (!info.bridge_running && !info.output_failed) {
            if (current_settings.wifi_dac_mode_enabled || gui_network_airplay_enable_pending())
                disable_airplay_mode();
            if (gui_network_bt_dac_active()) disable_bt_dac_mode();
            if (gui_shell_bt_dac_busy() || gui_network_airplay_stop_pending()) return;
            pthread_attr_t attr;
            if (pthread_attr_init(&attr) == 0) {
                if (pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) == 0) {
                    pthread_t thread;
                    atomic_store_explicit(&usb_bridge_restart_done, false, memory_order_relaxed);
                    usb_bridge_restart_active = true;
                    if (pthread_create(&thread, &attr, usb_bridge_restart_thread_func, NULL) != 0)
                        usb_bridge_restart_active = false;
                }
                pthread_attr_destroy(&attr);
            }
        }
    }

    if (!usb_mode_switch_active || usb_mode_switch_queued || !atomic_load_explicit(&usb_mode_switch_done_flag, memory_order_acquire)) return;
    pthread_join(usb_mode_switch_thread, NULL);
    usb_mode_switch_active = false;
    if (usb_dac_policy_job) finish_usb_dac_policy_job(true, usb_mode_switch_succeeded);
    else finish_usb_mode_switch();
}

/* A fresh boot intentionally has no gadget bound, but previously nothing
 * reacted when a PC was plugged in: Storage only appeared after manually
 * switching to DAC/ADB and back, because those taps happened to perform the
 * missing UDC bind. Reapply Storage on every physical connection edge so a
 * PC enumerates it immediately. Never override an active DAC/ADB session. */
/* The card stays mounted here while a PC writes it over USB storage, so the
 * kernel keeps cached names for folders and files the PC renamed or deleted:
 * a renamed Playlists folder still opened by its old name, listing files that
 * then failed to open. Once the PC is done, write back anything the player
 * wrote and drop the unused dentry/inode caches so every later lookup reads
 * the card again. No unmount; in-use entries are left alone by the kernel. */
static void flush_sd_view_after_usb_storage(void) {
#ifndef HOST_BUILD
    sync();
    int fd = open("/proc/sys/vm/drop_caches", O_WRONLY | O_CLOEXEC);
    if (fd < 0) return;
    if (write(fd, "2", 1) != 1) fprintf(stderr, "[usb] drop_caches failed after storage session\n");
    close(fd);
#endif
}

void poll_usb_storage_hotplug(void) {
    battery_external_power_state_t power = battery_get_external_power_state();
    /* A failed power-supply read is not an unplug. Preserve both the cable
     * edge and confirmed host session until power presence is known again. */
    if (power == BATTERY_EXTERNAL_POWER_UNKNOWN) return;
    bool connected = power == BATTERY_EXTERNAL_POWER_CONNECTED;
    bool storage_configured = false;
    if (connected && !usb_storage_session.host_seen && !usb_mode_switch_active &&
        (!usb_cable_state_initialized || !usb_cable_was_connected ||
         lv_tick_elaps(usb_storage_host_check_tick) >= 250)) {
        usb_storage_host_check_tick = lv_tick_get();
        storage_configured = usb_mode_control_storage_host_configured();
    }
    bool storage_was_active = gui_network_usb_storage_session_active();
    bool storage_session_ended = usb_storage_session_poll(&usb_storage_session,
                                                          connected, storage_configured);
    if (!usb_cable_state_initialized) {
        usb_cable_state_initialized = true;
        usb_storage_rebind_pending = connected;
        usb_dac_restore_pending = current_settings.usb_dac_mode_enabled;
    } else if (connected && !usb_cable_was_connected) {
        usb_storage_rebind_pending = true;
        usb_dac_restore_pending = current_settings.usb_dac_mode_enabled;
    } else if (!connected && usb_cable_was_connected) {
        gui_network_usb_dac_pause();
    }
    if (!connected || !usb_cable_was_connected || usb_storage_session.host_seen)
        usb_storage_retry_pending = false;
    usb_cable_was_connected = connected;
    if (!storage_was_active && gui_network_usb_storage_session_active())
        gui_library_suspend_boot_prompt();
    if (storage_session_ended) flush_sd_view_after_usb_storage();
    /* Not while the device is a USB sound card. host_seen latches for the
     * whole cable session, so a Storage phase before the user switched to
     * DAC (poll_usb_storage_hotplug() force-binds Storage on every fresh
     * connect) was still latched here and fired a rescan on unplug -- the
     * modal "Updating music database..." taking over the DAC overlay, long
     * after the host was done with the card. The latch itself is already
     * cleared by usb_storage_session_poll() above, so this only suppresses
     * the rescan; anything the PC wrote during that earlier Storage phase
     * is picked up by the next ordinary rescan trigger or a manual one from
     * Settings. */
    if (storage_session_ended && current_settings.usb_mode != USB_MODE_DAC && gui_library_auto_rescan_enabled()) {
        gui_library_request_files_changed_prompt();
    }

    if (connected && usb_dac_restore_pending && !usb_dac_pause_pending &&
        !usb_mode_switch_active && !usb_bridge_restart_active &&
        !adb_owns_usb_port() && !firmware_update_busy() && !gui_network_bt_dac_active() && !gui_shell_bt_dac_busy() &&
        !current_settings.wifi_dac_mode_enabled && !gui_network_airplay_enable_pending() &&
        usb_mode_control_host_connected()) {
        usb_dac_enable(true);
        if (!usb_dac_paused) usb_storage_rebind_pending = false;
    }

    if (!connected || (!usb_storage_rebind_pending && !usb_storage_retry_pending) ||
        usb_mode_switch_active || gui_library_scan_active() ||
        usb_mode_control_storage_write_active()) return;

    bool retry = usb_storage_retry_pending && !usb_storage_rebind_pending;
    if (retry && lv_tick_elaps(usb_storage_retry_tick) < USB_STORAGE_RETRY_MS) return;
    usb_storage_retry_pending = false;
    usb_mode_t live;
    bool skip = BOARD_R1_HARDWARE
        ? usb_storage_session.host_seen || !usb_mode_control_storage_can_rebind()
        : usb_mode_control_detect_current(&live) && live != USB_MODE_STORAGE;
    if (skip) {
        usb_storage_rebind_pending = false;
        return;
    }

    if (start_usb_mode_switch(USB_MODE_STORAGE)) {
        usb_storage_rebind_pending = false;
        usb_storage_retry_pending = BOARD_R1_HARDWARE && !retry;
    }
}

bool gui_network_usb_storage_session_active(void) {
    if (!usb_storage_session.host_seen || !usb_cable_was_connected) return false;

    bool non_storage_confirmed = false;
    if (!usb_mode_switch_active) {
        usb_mode_t live_mode;
        non_storage_confirmed = usb_mode_control_detect_current(&live_mode) &&
                                (live_mode == USB_MODE_ADB || live_mode == USB_MODE_DAC);
    }
    return usb_storage_session_blocks_local_work(&usb_storage_session,
                                                  usb_cable_was_connected,
                                                  non_storage_confirmed);
}

bool gui_network_usb_storage_switch_pending(void) {
    return usb_mode_switch_active && !usb_dac_policy_job && usb_mode_switch_target == USB_MODE_STORAGE;
}

static void usb_mode_option_row_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    int index = (int) (intptr_t) lv_event_get_user_data(e);
    usb_mode_t target = usb_mode_options[index].mode;
    if (target == USB_MODE_DAC) {
        gui_network_open_usb_dac();
        return;
    }
    bool selected = current_settings.usb_mode == USB_MODE_STORAGE;
    disable_usb_dac_mode();
    /* A saved Storage selection can outlive a failed bind. Only an explicit
     * tap should retry here, not the other callers that disable DAC. */
    if (BOARD_R1_HARDWARE && selected && !usb_mode_switch_active && !usb_dac_pause_pending &&
        !adb_owns_usb_port() && !gui_library_scan_active() &&
        !usb_storage_session.host_seen && !usb_mode_control_storage_write_active() &&
        usb_mode_control_storage_can_rebind())
        start_usb_mode_switch(USB_MODE_STORAGE);
}

void usb_mode_settings_row_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    /* current_settings.usb_mode is only a UI hint (see settings.h's own
     * comment: never re-applied to hardware on startup, so it can't be
     * trusted to reflect reality after a reboot or any change made outside
     * this app) -- correct it against live gadget state whenever that
     * state is unambiguous, rather than showing a stale/wrong row
     * highlighted, which is exactly what was happening before (always
     * defaulted to showing Storage selected regardless of what was
     * actually connected). Just sysfs reads, fast enough for the UI
     * thread. */
    usb_mode_t detected;
    if (usb_mode_control_detect_current(&detected) && current_settings.usb_mode != (int) detected) {
        current_settings.usb_mode = (int) detected;
        settings_save_async(&current_settings);
    }
    populate_usb_mode_screen();
    nav_push(usb_mode_screen);
}

void gui_network_usb_build(void) {
    usb_mode_screen = network_list_screen(TR("USB mode"), &usb_mode_list);
}

void gui_network_usb_teardown(void) {
    network_delete_screen(&usb_mode_screen);
    usb_mode_list = NULL;
}

/* A policy job is left out: power-off bounds its own wait for one. */
bool gui_network_usb_has_work(void) {
    return (usb_mode_switch_active && !usb_dac_policy_job) || usb_bridge_restart_active ||
           usb_dac_charging_active;
}

void gui_network_usb_cancel(void) {
    if (usb_mode_switch_active) {
        if (!usb_mode_switch_queued) pthread_join(usb_mode_switch_thread, NULL);
        usb_mode_switch_queued = false;
        usb_mode_switch_active = false;
        usb_dac_policy_job = false;
    }
    if (usb_dac_charging_active) {
        pthread_join(usb_dac_charging_thread, NULL);
        finish_usb_dac_charging_update(false, true);
    }
}

#if BOARD_R1_HARDWARE
static void * usb_dac_charging_thread_func(void * arg) {
    (void) arg;
    usb_dac_charging_succeeded =
        usb_mode_control_set_dac_charging_disabled(usb_dac_charging_target_disabled);
    atomic_store_explicit(&usb_dac_charging_done, true, memory_order_release);
    return NULL;
}
#endif

static void finish_usb_dac_charging_update(bool show_failure, bool thread_already_joined) {
    if (!usb_dac_charging_active ||
        !atomic_load_explicit(&usb_dac_charging_done, memory_order_acquire)) return;
    usb_dac_charging_active = false;
    if (!thread_already_joined) pthread_join(usb_dac_charging_thread, NULL);
    if (usb_dac_charging_succeeded) {
        current_settings.usb_dac_disable_charging = usb_dac_charging_target_disabled;
        settings_save_async(&current_settings);
    }
    gui_settings_sync_usb_dac_charging_toggle();
    if (!usb_dac_charging_succeeded && show_failure)
        show_error_toast(TR("Failed to update USB charging"));
}

#if BOARD_R1_HARDWARE
void gui_network_set_usb_dac_charging_disabled(bool disabled) {
    if (usb_dac_charging_active) {
        show_info_toast(TR("USB charging setting is busy"));
        gui_settings_sync_usb_dac_charging_toggle();
        return;
    }

    usb_dac_charging_target_disabled = disabled;
    atomic_store_explicit(&usb_dac_charging_done, false, memory_order_relaxed);
    usb_dac_charging_active = true;
    int rc = pthread_create(&usb_dac_charging_thread, NULL, usb_dac_charging_thread_func, NULL);
    if (rc != 0) {
        usb_dac_charging_active = false;
        show_error_toast(TR("Could not start USB charging update"));
        gui_settings_sync_usb_dac_charging_toggle();
        return;
    }
}
#else
void gui_network_set_usb_dac_charging_disabled(bool disabled) {
    (void) disabled;
}
#endif

static bool usb_live_operation_blocks_update(void) {
    /* Check the live UDC state so a confirm click between polls cannot race
     * a newly-configured USB storage host. */
    return usb_mode_switch_active || usb_mode_switch_queued || usb_bridge_restart_active ||
           current_settings.usb_mode == USB_MODE_DAC || usb_mode_control_storage_host_configured();
}

bool gui_network_usb_prompt_invalidated(void) {
    return usb_live_operation_blocks_update() || gui_network_usb_storage_session_active();
}

bool gui_network_firmware_update_usb_blocked(void) {
    if (usb_live_operation_blocks_update()) return true;
    if (!gui_network_usb_storage_session_active()) return false;

    /* The historical latch stays set until unplug so storage cache flush and
     * rescan semantics remain intact. Permit updates on this cable only when
     * the currently configured gadget is positively identified as ADB. */
    usb_mode_t live_mode;
    return !usb_mode_control_detect_current(&live_mode) || live_mode != USB_MODE_ADB;
}




bool gui_network_usb_dac_active(void) {
    return current_settings.usb_dac_mode_enabled && !usb_dac_paused &&
           current_settings.usb_mode == USB_MODE_DAC &&
           (!usb_mode_switch_active || usb_mode_switch_target == USB_MODE_DAC);
}

/* quiet: an automatic restore, which needs no toast. Returns whether the
 * request was accepted (started, or waiting for a host). */
static bool usb_dac_enable(bool quiet) {
    if (adb_owns_usb_port()) {
        show_info_toast(TR("Turn off ADB first (Settings > System > Advanced), then enable USB DAC from here."));
        return false;
    }
    if (usb_mode_switch_active || usb_bridge_restart_active || usb_dac_pause_pending) return false;
    if (!usb_mode_control_host_connected()) {
        current_settings.usb_dac_mode_enabled = true;
        usb_dac_paused = true;
        usb_dac_restore_pending = true;
        settings_save_async(&current_settings);
        if (!quiet) show_info_toast(TR("Waiting for USB audio…"));
        gui_network_usb_dac_refresh();
        return true;
    }
    if (!start_usb_mode_switch(USB_MODE_DAC)) return false;
    current_settings.usb_dac_mode_enabled = true;
    usb_dac_paused = false;
    usb_dac_restore_pending = false;
    settings_save_async(&current_settings);
    if (!quiet) show_info_toast(TR("This may take a while"));
    gui_network_usb_dac_refresh();
    return true;
}

void enable_usb_dac_mode(void) { (void) usb_dac_enable(false); }

void gui_network_usb_dac_pause(void) {
    usb_dac_paused = true;
    usb_dac_restore_pending = false;
    if (usb_mode_switch_queued && usb_mode_switch_target == USB_MODE_DAC) {
        /* No worker owns this request yet. Normal prompt polling resumes once
         * the switch blocker is gone; suspend only requeued the prompt. */
        usb_mode_switch_queued = false;
        usb_mode_switch_active = false;
        usb_mode_t actual;
        if (usb_mode_control_detect_current(&actual)) current_settings.usb_mode = actual;
    }
    usb_dac_pause_pending = !usb_dac_teardown_failed && (current_settings.usb_mode == USB_MODE_DAC ||
        (usb_mode_switch_active && usb_mode_switch_target == USB_MODE_DAC) || usb_bridge_restart_active);
    gui_shell_usb_dac_release();
    gui_network_usb_dac_refresh();
    gui_shell_refresh_quick_drawer_expansion_toggles();
}

void gui_network_usb_dac_resume(void) {
    usb_dac_restore_pending = current_settings.usb_dac_mode_enabled;
    gui_network_usb_dac_power_cancelled(USB_DAC_POWER_IDLE); /* the idle suspend has ended */
}

/* A power-off already handed to persistence keeps the wait until it
 * completes or gui_network_usb_dac_power_off_failed() reports it failed. */
void gui_network_usb_dac_power_cancelled(usb_dac_power_action_t action) {
    if (action == usb_dac_power_owner && !idle_shutdown_pending())
        usb_dac_power_owner = USB_DAC_POWER_NONE;
}

void gui_network_usb_dac_power_off_failed(void) {
    usb_dac_power_owner = USB_DAC_POWER_NONE;
}

/* Power-off releases the screen's hold first, waiting for it at most
 * USB_DAC_POWER_POLICY_WAIT_MS. The first live action owns that wait until it
 * ends; a second caller shares it without taking it over or restarting it. */
static bool usb_dac_power_policy_waiting(usb_dac_power_action_t action) {
    if (usb_dac_power_owner == USB_DAC_POWER_NONE) {
        usb_dac_power_owner = action;
        usb_dac_power_tick = lv_tick_get();
    }
    sync_usb_dac_policy();
    return (usb_dac_policy_job || usb_dac_policy_held || !usb_dac_policy_known) &&
           lv_tick_elaps(usb_dac_power_tick) < USB_DAC_POWER_POLICY_WAIT_MS;
}

bool gui_network_usb_dac_shutdown(usb_dac_power_action_t action) {
    gui_network_usb_dac_pause();
    if (usb_dac_power_policy_waiting(action)) return false;
    /* A stuck policy job or a Storage teardown refused during a library scan
     * does not hold power-off back; the boot journal restores the policy. */
    if (usb_dac_policy_job || gui_library_scan_active()) return true;
    return !usb_dac_pause_pending && !usb_mode_switch_active && !usb_bridge_restart_active &&
           !gui_shell_usb_dac_owns_output();
}

void disable_usb_dac_mode(void) {
    current_settings.usb_dac_mode_enabled = false;
    settings_save_async(&current_settings);
    gui_network_usb_dac_pause();
    if (!usb_dac_pause_pending && current_settings.usb_mode != USB_MODE_STORAGE)
        start_usb_mode_switch(USB_MODE_STORAGE);
}

bool gui_network_toggle_usb_dac(void) {
    bool turning_on = !current_settings.usb_dac_mode_enabled || (usb_dac_paused && !usb_dac_restore_pending);
    bool accepted = turning_on && usb_dac_enable(false);
    if (!turning_on) disable_usb_dac_mode();
    gui_shell_refresh_quick_drawer_expansion_toggles();
    return accepted;
}

void gui_network_usb_dac_boot_reconcile(void) {
    /* Even a surviving gadget must relinquish its lease without a host. */
    usb_dac_paused = true;
    usb_dac_restore_pending = current_settings.usb_dac_mode_enabled;
    if (current_settings.usb_mode == USB_MODE_DAC) {
        if (current_settings.usb_dac_mode_enabled && usb_mode_control_host_connected())
            usb_dac_enable(true);
        else {
            gui_network_usb_dac_pause();
            usb_dac_restore_pending = current_settings.usb_dac_mode_enabled;
        }
    }
}

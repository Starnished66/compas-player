#ifndef FIRMWARE_UPDATE_H
#define FIRMWARE_UPDATE_H

#include <stdbool.h>
#include <stddef.h>

/* Triggers stock recovery via `/usr/bin/bootmode.sh Recovery`: the dedicated
 * kernel2/rootfs2 recovery partition flashes a *.upt ISO9660 image from the SD
 * root into the main kernel/rootfs slot and reboots. */

/* Selects the regular image with this board's expected filename at the SD
 * root. Other root .upt files are moved aside before recovery. */
bool firmware_update_scan(char * out_path, size_t out_size);
bool firmware_update_scan_checked(char * out_path, size_t out_size, char * error, size_t error_size);

typedef enum {
    FIRMWARE_UPDATE_IDLE,
    FIRMWARE_UPDATE_VALIDATING,
    FIRMWARE_UPDATE_BOOTFLAG,
    FIRMWARE_UPDATE_SYNC,
    FIRMWARE_UPDATE_REBOOT,
    FIRMWARE_UPDATE_FAILED
} firmware_update_phase_t;

typedef struct {
    firmware_update_phase_t phase;
    bool busy;
    bool delayed; /* helper exceeded 15 seconds; no retry while it still runs */
    char error[160];
} firmware_update_status_t;

/* UI completion after recovery persistence or reboot fails. */
void firmware_update_recovery_cancel(void);
void firmware_update_get_status(firmware_update_status_t * out);
bool firmware_update_busy(void);
/* Shared atomic gate for online check/download/install and manual recovery.
 * OTA release only drops an OTA-owned claim, never an active NAND operation. */
bool firmware_update_claim_ota(void);
void firmware_update_release_ota(void);
bool firmware_update_enter_ota_recovery_for_path(const char * path);
/* Starts manual recovery preparation on a single-flight worker. The SD path
 * checks the expected filename and regular-file type, parks other root .upt
 * files, and leaves package-content validation to stock recovery. No LVGL work.
 * All diagnostics are persisted at
 * SD/.compas/ota/update.log. */
bool firmware_update_start(const char * path, char * error, size_t error_size);
/* Synchronous worker/early-boot entry. Rechecks the selected SD filename and
 * file identity, checks erase/write and verifies the recovery flag before
 * flushing and rebooting. Host builds only check the handoff path. Returns
 * false on failure; runtime success schedules the UI persistence/reboot gate. NAND helpers are never killed by a UI deadline; delayed status
 * remains busy until they finish, preventing unsafe retries. */
bool firmware_update_enter_recovery_for_path(const char * path);
void firmware_update_enter_recovery(void);

/* Checks live key bitmap via EVIOCGKEY (not fresh press events) for Power +
 * Volume Up (Power + Play/Pause on R3II 2025) plus a present *.upt file.
 * Call once early in main() before GUI setup; enters recovery immediately
 * without prompting and does not return on success. */
void firmware_update_check_boot_combo(void);

#endif /* FIRMWARE_UPDATE_H */

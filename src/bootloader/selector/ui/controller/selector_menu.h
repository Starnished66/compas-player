#ifndef BOOTLOADER_SELECTOR_MENU_H
#define BOOTLOADER_SELECTOR_MENU_H

#include "../../assets/icons/selector_icons.h"

/* Stable identifiers shared by the Tools painter and controller. Keep script
 * selection in pending_script_index; script indexes are not actions. */
typedef enum {
    SELECTOR_ACTION_NONE = 0,
    SELECTOR_ACTION_ADB,
    SELECTOR_ACTION_SCRIPTS,
    SELECTOR_ACTION_REMOUNT_SD,
    SELECTOR_ACTION_CONFIRM_REPAIR,
    SELECTOR_ACTION_RESTART,
    SELECTOR_ACTION_SHUTDOWN,
    SELECTOR_ACTION_RECOVERY,
    SELECTOR_ACTION_REPAIR_SD,
    SELECTOR_ACTION_RUN_SCRIPT
} selector_action_t;

typedef struct {
    const char *title;
    selector_icon_id_t icon;
    selector_action_t action;
} selector_menu_item_t;

static const selector_menu_item_t selector_tools_menu[] = {
    { "ADB", SELECTOR_ICON_ADB, SELECTOR_ACTION_ADB },
    { "Run script", SELECTOR_ICON_SCRIPT, SELECTOR_ACTION_SCRIPTS },
    { "Remount SD", SELECTOR_ICON_MOUNT, SELECTOR_ACTION_REMOUNT_SD },
    { "Repair SD card", SELECTOR_ICON_REPAIR, SELECTOR_ACTION_CONFIRM_REPAIR },
    { "Restart", SELECTOR_ICON_REBOOT, SELECTOR_ACTION_RESTART },
    { "Shutdown", SELECTOR_ICON_SHUTDOWN, SELECTOR_ACTION_SHUTDOWN },
    { "Recovery", SELECTOR_ICON_RECOVERY, SELECTOR_ACTION_RECOVERY }
};

enum { SELECTOR_TOOLS_MENU_COUNT = sizeof(selector_tools_menu) / sizeof(selector_tools_menu[0]) };

#endif

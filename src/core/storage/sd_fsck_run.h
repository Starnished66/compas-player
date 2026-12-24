#ifndef SD_FSCK_RUN_H
#define SD_FSCK_RUN_H

#include "sd_fsck.h"

#include <stdbool.h>

typedef struct {
    bool started;           /* the card is being unmounted and checked in the background */
} sd_repair_kick_result_t;

/* True while a check is running or its remount is still waiting for the
 * UI thread. Mount attempts must not open the card during that window. */
bool sd_repair_in_progress(void);

/* The check has finished and the UI thread should mount the saved node. */
bool sd_repair_needs_remount(void);

const char * sd_repair_device(void);

/* False when the SD mount point has no filesystem. *readonly is set only
 * when this returns true. */
bool sd_repair_current_readonly(bool * readonly);

/* Called on the UI thread after the remount attempt. */
void sd_repair_complete(bool mounted, bool readonly);

/* If the SD mount is read-only, runs release_handles (optional), unmounts, and checks it on a background thread
 * (failed unmount still uses the remount hand-off). Writable cards are never checked automatically regardless of dirty bit.
 * Automatic polling tries once per card; an interrupted check is remembered across reboots and skipped with a warning. */
sd_repair_kick_result_t sd_readonly_repair_kick(void (* release_handles)(void));

/* Explicit boot-selector action. Unlike the automatic path, this may check a
 * mounted writable card, but it still requires a known supported device,
 * checker, safe memory budget, and no unfinished-check marker. */
sd_repair_kick_result_t sd_manual_repair_kick(void (* release_handles)(void));

sd_repair_note_t sd_repair_take_note(void);

#endif

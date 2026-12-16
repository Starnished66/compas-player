#ifndef SD_RELEASE_H
#define SD_RELEASE_H
/* The kernel marks a FAT volume dirty while it is mounted writable and
 * clears the mark only on unmount or a read-only remount. Finish pending
 * writes and release the card cleanly before powering off. `note` (may be
 * NULL) receives each step and its errno. */
#include "../../../bootloader/scan/scanner.h"
#include <errno.h>
#include <stddef.h>
#include <sys/mount.h>
#include <unistd.h>

static inline void sd_release(void (*note)(const char * phase, int error)) {
    sync();
    if (umount2(SD_MOUNT_POINT, 0) == 0) {
        if (note) note("sd unmounted", 0);
        return;
    }
    int error = errno;
    if (error == EINVAL || error == ENOENT) {
        if (note) note("sd not mounted", error);
        return;
    }
    if (note) note("sd unmount failed", error);
    if (mount(NULL, SD_MOUNT_POINT, NULL, MS_REMOUNT | MS_RDONLY, NULL) == 0) {
        if (note) note("sd remounted read-only", 0);
    } else if (note) {
        note("sd read-only remount failed", errno);
    }
}
#endif

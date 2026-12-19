#ifndef SD_RELEASE_H
#define SD_RELEASE_H
/* The kernel marks a FAT volume dirty while it is mounted writable and
 * clears the mark only on unmount or a read-only remount. Finish pending
 * writes and release the card cleanly before powering off. `note` (may be
 * NULL) receives each step and its errno. */
#include "../../../bootloader/scan/scanner.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <sys/mount.h>
#include <unistd.h>

/* A process powering off on its own must let go of the card first, or the
 * unmount below fails busy. Each handle is pointed at /dev/null rather than
 * closed, so another thread can neither reuse its number nor reach the card. */
static inline void sd_close_own_files(void) {
    int null_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    DIR * fds = null_fd >= 0 ? opendir("/proc/self/fd") : NULL;
    if (!fds) {
        if (null_fd >= 0) close(null_fd);
        return;
    }
    size_t root = strlen(SD_MOUNT_POINT);
    struct dirent * entry;
    while ((entry = readdir(fds))) {
        int fd = atoi(entry->d_name);
        if (entry->d_name[0] == '.' || fd == dirfd(fds) || fd == null_fd) continue;
        char link[32], target[PATH_MAX];
        snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
        ssize_t n = readlink(link, target, sizeof(target) - 1);
        if (n < (ssize_t) root) continue;
        target[n] = 0;
        if (!strncmp(target, SD_MOUNT_POINT, root) && (target[root] == '/' || !target[root])) dup2(null_fd, fd);
    }
    closedir(fds);
    close(null_fd);
}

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

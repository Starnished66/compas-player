#ifndef PLUGIN_RESERVED_DIRS_H
#define PLUGIN_RESERVED_DIRS_H

#include <stdbool.h>

/* Guards root-executed SD program folders (.apps, .apps-data, .emulators)
 * against plugin write/create/move/download APIs (reads stay allowed).
 * Matches lexically (case-insensitive, normalized) and by filesystem identity
 * so VFAT short names (APPS~1), symlinks, and alternate mounts are caught. */

/* True when path is one of the reserved folders or anything below them. */
bool plugin_path_in_program_dirs(const char * path);

/* The same with an explicit SD card root (tests). */
bool plugin_path_in_program_dirs_of(const char * sd_root, const char * path);

#endif

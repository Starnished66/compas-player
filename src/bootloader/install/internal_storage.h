#ifndef BOOTLOADER_INTERNAL_STORAGE_H
#define BOOTLOADER_INTERNAL_STORAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#ifndef INTERNAL_DATA_ROOT
#define INTERNAL_DATA_ROOT "/usr/data"
#endif

/* True only when INTERNAL_DATA_ROOT is its own writable UBIFS mount. Never
 * creates or writes files. On failure writes a short reason. */
bool internal_storage_ready(char * reason, size_t reason_size);

#endif /* BOOTLOADER_INTERNAL_STORAGE_H */

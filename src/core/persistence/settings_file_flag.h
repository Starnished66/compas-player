#ifndef SETTINGS_FILE_FLAG_H
#define SETTINGS_FILE_FLAG_H
/* Reads one `key=1` flag straight from settings.txt, for code that runs
 * before settings_load() or outside the player (loader, startup splash).
 * Bounded line count, no allocation; false when missing or unreadable. */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#define SETTINGS_FILE_FLAG_PATH "/usr/data/.compas/settings.txt"

static inline bool settings_file_flag_at(const char * path, const char * key) {
    FILE * file = fopen(path, "r");
    char line[256];
    size_t key_length = strlen(key);
    bool enabled = false;
    if (!file) return false;
    for (unsigned lines = 0; lines < 512 && fgets(line, sizeof(line), file); lines++) {
        if (!strchr(line, '\n') && !feof(file)) {
            int c;
            do { c = fgetc(file); } while (c != '\n' && c != EOF);
            continue;
        }
        if (strncmp(line, key, key_length) || line[key_length] != '=') continue;
        const char * p = line + key_length + 1;
        if (*p != '1') break;
        p++;
        while (*p == '\r' || *p == '\n' || *p == ' ' || *p == '\t') p++;
        enabled = *p == 0;
        break;
    }
    fclose(file);
    return enabled;
}

static inline bool settings_file_flag(const char * key) {
    return settings_file_flag_at(SETTINGS_FILE_FLAG_PATH, key);
}
#endif

#include "library_walk.h"
#include "../../browser/paths/library_ignore.h"
#include "../../parsers/cue/cue_parser.h"
#include "../../sacd/sacd_iso.h"
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* Kept in sync with audio_decoder_open.c's decoder dispatch. */
static const char * const PLAYABLE_EXTENSIONS[] = {
    ".flac", ".mp3", ".wav", ".rf64", ".w64", ".aiff", ".aif", ".aifc", ".dsf", ".dff", ".iso", ".aac", ".m4a", ".m4b", ".mp4", ".alac", ".wv", ".caf", ".ape", ".wma", ".opus", ".ogg", ".oga",
};

bool file_browser_is_playable_name(const char * name) {
    if (cue_reference_is(name)) {
        char source[PATH_MAX];
        unsigned ordinal;
        return cue_reference_parse(name, source, sizeof(source), &ordinal);
    }
    const char * ext = strrchr(name, '.');
    if (!ext) return false;
    for (size_t i = 0; i < sizeof(PLAYABLE_EXTENSIONS) / sizeof(PLAYABLE_EXTENSIONS[0]); i++) {
        if (strcasecmp(ext, PLAYABLE_EXTENSIONS[i]) == 0) return true;
    }
    return false;
}

/* ISO is a generic container extension; the library walk admits only SACD
 * images. Keep this check out of the pure filename classifier and UI index. */
static bool is_sacd_iso_path(const char * path) {
    FILE *file = fopen(path, "rb");
    if (!file) return false;
    sacd_area_t area;
    struct stat st;
    bool ok = fstat(fileno(file), &st) == 0 && st.st_size >= 0 &&
              sacd_read_area(file, (uint64_t) st.st_size, &area);
    fclose(file);
    return ok;
}

/* Maximum directory recursion depth when walking song directories. */
#define SCAN_ALL_SONGS_MAX_DEPTH 64


/* Bounded-memory variant used by the database scanner. Does not sort:
 * ordering belongs in the on-disk DB, not in the discovery pass.
 * False means the scan is void. Unreadable entries and subtrees are stepped
 * over and counted in *skipped, which marks the walk incomplete. add_files is
 * inherited from the parent and flipped by database.ignore/database.unignore;
 * subdirectories are descended either way, so a nested database.unignore can
 * re-include a subtree. */
static bool walk_all_songs_recursive(const char * dir_path, file_browser_song_visit_cb_t cb, void * user,
                                     int * count, int depth, atomic_int * progress,
                                     const char * excluded_top_level_dir, int * skipped, bool add_files) {
    if (depth > SCAN_ALL_SONGS_MAX_DEPTH) { (*skipped)++; return true; }

    DIR * dir = opendir(dir_path);
    if (!dir) { (*skipped)++; return true; }

    /* One path buffer for the whole frame: this function recurses to
     * SCAN_ALL_SONGS_MAX_DEPTH on a fixed-size thread stack. */
    char path_buf[PATH_MAX];
    add_files = library_dir_includes(dir_path, path_buf, sizeof(path_buf), add_files, NULL);

    bool fatal = false;
    struct dirent * de;
    for (;;) {
        errno = 0;
        de = readdir(dir);
        if (!de) {
            /* NULL is end-of-directory or a read error; errno separates them.
             * An error hides the rest of this directory, so it counts as an
             * omission rather than a clean end. */
            if (errno) (*skipped)++;
            break;
        }
        if (de->d_name[0] == '.') continue;

        int length = snprintf(path_buf, sizeof(path_buf), "%s/%s", dir_path, de->d_name);
        if (length < 0 || (size_t) length >= sizeof(path_buf)) { (*skipped)++; continue; }

        struct stat st;
        bool stat_ok = lstat(path_buf, &st) == 0;
        if (progress) atomic_fetch_add_explicit(progress, 1, memory_order_relaxed);
        if (!stat_ok) { (*skipped)++; continue; }
        /* Reject symlinks to prevent path traversal outside the music root. */
        if (S_ISLNK(st.st_mode)) continue;

        if (S_ISDIR(st.st_mode)) {
            /* Skip the excluded top-level directory before recursion.
             * depth==0 ensures subdirectories with the same name deeper
             * in the tree are still discovered. */
            if (depth == 0 && excluded_top_level_dir &&
                strcasecmp(de->d_name, excluded_top_level_dir) == 0)
                continue;
            if (!walk_all_songs_recursive(path_buf, cb, user, count, depth + 1, progress,
                                          excluded_top_level_dir, skipped, add_files)) {
                fatal = true;
                break;
            }
            continue;
        }
        if (!file_browser_is_playable_name(de->d_name)) continue;
        const char *ext = strrchr(de->d_name, '.');
        if (ext && strcasecmp(ext, ".iso") == 0 && !is_sacd_iso_path(path_buf)) continue;

        if (add_files) {
            (*count)++;
            if (cb && !cb(path_buf, user)) { fatal = true; break; }
        }
    }

    closedir(dir);
    return !fatal;
}

typedef enum { FOLDER_START_FOUND, FOLDER_START_EMPTY, FOLDER_START_REFUSED } folder_start_t;

/* Where the folder is on disk (stored spelling, "found"), judged component by
 * component the way a full walk reaches it: every component must exist with
 * exactly this spelling (FAT is case-insensitive, and a different spelling would
 * file the songs under another path), none may be a symlink, and the markers
 * of the folders above it set whether its files are included. A component that
 * is gone, or a symlink, delivers nothing (EMPTY); anything unreadable,
 * misspelled, hidden or excluded refuses the walk. */
static folder_start_t walk_folder_start(const char * root, const char * folder, const char * excluded_dir,
                                        char * out, size_t out_size, int * out_depth, bool * out_add_files) {
    bool add_files = true;
    int depth = 0;
    char probe[PATH_MAX];
    if (snprintf(out, out_size, "%s", root) >= (int) out_size) return FOLDER_START_REFUSED;
    for (const char * component = folder; ; ) {
        const char * slash = strchr(component, '/');
        size_t length = slash ? (size_t) (slash - component) : strlen(component);
        if (length == 0 || component[0] == '.' || (depth == 0 && excluded_dir &&
            strlen(excluded_dir) == length && strncasecmp(component, excluded_dir, length) == 0))
            return FOLDER_START_REFUSED;
        /* The folders above the target take part in the markers; the target applies its own. */
        add_files = library_dir_includes(out, probe, sizeof(probe), add_files, NULL);
        DIR * dir = opendir(out);
        if (!dir) return errno == ENOENT ? FOLDER_START_EMPTY : FOLDER_START_REFUSED;
        bool exact = false, other_case = false;
        bool read_failed = false;
        for (;;) {
            errno = 0;
            struct dirent * de = readdir(dir);
            if (!de) { read_failed = errno != 0; break; }
            if (strlen(de->d_name) != length) continue;
            if (strncmp(de->d_name, component, length) == 0) { exact = true; break; }
            if (strncasecmp(de->d_name, component, length) == 0) other_case = true;
        }
        closedir(dir);
        if (read_failed || (other_case && !exact)) return FOLDER_START_REFUSED;
        if (!exact) return FOLDER_START_EMPTY;
        size_t used = strlen(out);
        if (used + 1 + length >= out_size) return FOLDER_START_REFUSED;
        out[used] = '/';
        memcpy(out + used + 1, component, length);
        out[used + 1 + length] = '\0';
        struct stat st;
        if (lstat(out, &st) != 0) return errno == ENOENT ? FOLDER_START_EMPTY : FOLDER_START_REFUSED;
        if (S_ISLNK(st.st_mode)) return FOLDER_START_EMPTY;
        if (!S_ISDIR(st.st_mode)) return FOLDER_START_REFUSED;
        depth++;
        if (!slash) break;
        component = slash + 1;
    }
    *out_depth = depth;
    *out_add_files = add_files;
    return FOLDER_START_FOUND;
}

/* folder NULL walks everything under root. */
static bool walk_songs(const char * root, const char * folder, const char * excluded_dir,
                       file_browser_song_visit_cb_t cb, void * user, int * out_count,
                       atomic_int * progress, int * out_skipped) {
    int count = 0;
    int skipped = 0;
    if (out_count) *out_count = 0;
    if (out_skipped) *out_skipped = 0;
    /* A root that cannot be opened is a void scan, not an empty library. */
    DIR * root_dir = opendir(root);
    if (!root_dir) return false;
    closedir(root_dir);
    char start[PATH_MAX];
    const char * start_dir = root;
    int depth = 0;
    bool add_files = true;
    if (folder) {
        folder_start_t found = walk_folder_start(root, folder, excluded_dir, start, sizeof(start), &depth, &add_files);
        if (found == FOLDER_START_REFUSED) return false;
        if (found == FOLDER_START_EMPTY) return true;
        start_dir = start;
    }
    bool completed = walk_all_songs_recursive(start_dir, cb, user, &count, depth, progress, excluded_dir,
                                              &skipped, add_files);
    if (out_count) *out_count = count;
    if (out_skipped) *out_skipped = skipped;
    return completed;
}

bool file_browser_walk_all_songs_excluding_top_level(const char * root, const char * excluded_dir,
                                                     file_browser_song_visit_cb_t cb, void * user,
                                                     int * out_count, atomic_int * progress,
                                                     int * out_skipped) {
    return walk_songs(root, NULL, excluded_dir, cb, user, out_count, progress, out_skipped);
}

bool file_browser_walk_folder_songs(const char * root, const char * folder, const char * excluded_dir,
                                    file_browser_song_visit_cb_t cb, void * user,
                                    int * out_count, atomic_int * progress, int * out_skipped) {
    return folder && folder[0] && walk_songs(root, folder, excluded_dir, cb, user, out_count, progress, out_skipped);
}

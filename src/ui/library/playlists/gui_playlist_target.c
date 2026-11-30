#include "gui_playlist_target.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char add_to_playlist_target_path[GUI_PLAYLIST_TARGET_SONG_PATH_CAPACITY] = "";
static char add_to_playlist_target_dir[PATH_MAX];
static char **add_to_playlist_target_paths;
static int add_to_playlist_target_path_count;
static uint64_t add_to_playlist_target_generation;

void gui_playlist_target_copy(gui_playlist_target_snapshot_t *out) {
    if (!out) return;
    out->generation = add_to_playlist_target_generation;
    memcpy(out->song_path, add_to_playlist_target_path, sizeof(out->song_path));
    memcpy(out->folder_path, add_to_playlist_target_dir, sizeof(out->folder_path));
    out->paths = (const char *const *)add_to_playlist_target_paths;
    out->path_count = add_to_playlist_target_path_count;
    out->kind = out->folder_path[0] ? GUI_PLAYLIST_TARGET_FOLDER
        : add_to_playlist_target_paths ? GUI_PLAYLIST_TARGET_PATHS
        : (out->song_path[0] ? GUI_PLAYLIST_TARGET_SONG : GUI_PLAYLIST_TARGET_NONE);
}

char **gui_playlist_paths_copy(const char *const *paths, int count) {
    if (!paths || count <= 0) return NULL;
    char **copy = calloc((size_t)count, sizeof(*copy));
    if (!copy) return NULL;
    for (int i = 0; i < count; i++) {
        copy[i] = paths[i] ? strdup(paths[i]) : NULL;
        if (!copy[i]) { gui_playlist_paths_free(copy, count); return NULL; }
    }
    return copy;
}

void gui_playlist_paths_free(char **paths, int count) {
    for (int i = 0; paths && i < count; i++) free(paths[i]);
    free(paths);
}

static void release_target_paths(void) {
    gui_playlist_paths_free(add_to_playlist_target_paths, add_to_playlist_target_path_count);
    add_to_playlist_target_paths = NULL;
    add_to_playlist_target_path_count = 0;
}

uint64_t gui_playlist_target_begin_song(const char *path) {
    release_target_paths();
    add_to_playlist_target_dir[0] = '\0';
    snprintf(add_to_playlist_target_path, sizeof(add_to_playlist_target_path), "%s", path);
    add_to_playlist_target_generation++;
    return add_to_playlist_target_generation;
}

uint64_t gui_playlist_target_begin_folder(const char *path) {
    release_target_paths();
    snprintf(add_to_playlist_target_dir, sizeof(add_to_playlist_target_dir), "%s", path);
    add_to_playlist_target_path[0] = '\0';
    add_to_playlist_target_generation++;
    return add_to_playlist_target_generation;
}

bool gui_playlist_target_begin_paths(const char *const *paths, int count) {
    char **copy = gui_playlist_paths_copy(paths, count);
    if (!copy) return false;
    release_target_paths();
    add_to_playlist_target_dir[0] = '\0';
    add_to_playlist_target_path[0] = '\0';
    add_to_playlist_target_paths = copy;
    add_to_playlist_target_path_count = count;
    add_to_playlist_target_generation++;
    return true;
}

uint64_t gui_playlist_target_begin_standalone(void) {
    release_target_paths();
    add_to_playlist_target_path[0] = '\0';
    add_to_playlist_target_dir[0] = '\0';
    add_to_playlist_target_generation++;
    return add_to_playlist_target_generation;
}

void gui_playlist_target_clear_folder(void) {
    release_target_paths();
    add_to_playlist_target_dir[0] = '\0';
    add_to_playlist_target_generation++;
}

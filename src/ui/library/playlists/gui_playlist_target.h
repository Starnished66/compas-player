#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <limits.h>

#define GUI_PLAYLIST_TARGET_SONG_PATH_CAPACITY 600

typedef enum {
    GUI_PLAYLIST_TARGET_NONE,
    GUI_PLAYLIST_TARGET_SONG,
    GUI_PLAYLIST_TARGET_FOLDER,
    GUI_PLAYLIST_TARGET_PATHS
} gui_playlist_target_kind_t;

typedef struct {
    gui_playlist_target_kind_t kind;
    uint64_t generation;
    char song_path[GUI_PLAYLIST_TARGET_SONG_PATH_CAPACITY];
    char folder_path[PATH_MAX];
    /* Borrowed from the target; valid until it changes. Jobs copy them. */
    const char *const *paths;
    int path_count;
} gui_playlist_target_snapshot_t;

/* UI-thread-only model for the current Add to Playlist target. Snapshots are
 * copied values; background folder jobs must use their captured request. */
void gui_playlist_target_copy(gui_playlist_target_snapshot_t *out);
uint64_t gui_playlist_target_begin_song(const char *path);
uint64_t gui_playlist_target_begin_folder(const char *path);
/* Copies the song paths (an album's songs); false when nothing could be held. */
bool gui_playlist_target_begin_paths(const char *const *paths, int count);
uint64_t gui_playlist_target_begin_standalone(void);
/* Owned copy of a path list for jobs that outlive the target. */
char **gui_playlist_paths_copy(const char *const *paths, int count);
void gui_playlist_paths_free(char **paths, int count);
/* Clear the folder (or path list) and advance once, preserving the song path. Callers keep
 * request-validity decisions at their original point before UI side effects. */
void gui_playlist_target_clear_folder(void);

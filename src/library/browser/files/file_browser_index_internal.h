#ifndef FILE_BROWSER_INDEX_INTERNAL_H
#define FILE_BROWSER_INDEX_INTERNAL_H

/* What the browser screen shares with its folder index (file_browser_index.c). */

#include "file_browser.h"

#include <limits.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    char name[256];
    bool is_dir;
    bool is_playlist;
    bool is_cue;
    bool is_other; /* not media; listed only with LIST_ALL_FILES */
    int64_t size;
    bool size_known;
    int64_t mtime;
    bool mtime_known;
    int32_t playable_ordinal;
} dir_entry_t;

struct file_browser_index {
    atomic_uint refs;
    int az_jump[27];
    int fd;
    int playable_fd;
    int directory_fd;
    dir_entry_t *memory_rows;
    dir_entry_t *memory_playable_rows;
    bool memory_backed;
    unsigned count;
    unsigned playable_count;
    unsigned directory_count;
    bool reverse;
    file_browser_sort_mode_t sort_mode;
    char directory[PATH_MAX];
};

/* What a listing includes besides folders, playlists and playable files. */
enum {
    LIST_CUE = 1u << 0,       /* .cue sheets */
    LIST_ALL_FILES = 1u << 1, /* every other regular file */
    LIST_HIDDEN = 1u << 2,    /* names starting with a dot */
};

/* Builds the index of a folder. cancel may be NULL. errno is EFBIG for a
 * folder too large to index and EBUSY while the card is being repaired. */
bool file_index_open(const char * directory, file_browser_index_t ** out, unsigned * out_count, unsigned flags,
                     atomic_bool * cancel, file_browser_sort_mode_t mode, bool reverse);
bool file_index_cancelled(atomic_bool * cancel);
/* The row shown at ordinal, in the index's order. */
bool file_index_entry_at(const file_browser_index_t * index, unsigned ordinal, dir_entry_t * out);
bool file_index_row_playable(const dir_entry_t * row);

/* Lists a folder in memory, sorted, for the caller to free. Returns the row
 * count, 0 when it cannot be opened and -1 when it does not fit. */
int file_index_scan(const char * directory, dir_entry_t ** out, file_browser_sort_mode_t mode, unsigned flags);
unsigned file_index_directory_count(const dir_entry_t * rows, unsigned count);
/* Where a row lands when each of the folder and file groups is reversed. */
unsigned file_index_reverse_row(unsigned count, unsigned directories, unsigned row, bool reverse);

unsigned char file_index_fold_ascii(unsigned char c);

#endif

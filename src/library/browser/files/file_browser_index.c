/* The folder index behind the file browser: reads a folder, sorts it in memory
 * or in temporary files when it is large, and serves rows by position. */
#include "file_browser_index_internal.h"

#include "file_ops.h"
#include "../../../core/files/file_visibility.h"
#include "../../../core/storage/sd_fsck_run.h"
#include "../../../core/text/utf8_util.h"
#include "../../artwork/support/library_endian.h"
#include "../../playlists/playlist_files.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef INDEX_RUN_SIZE
#define INDEX_RUN_SIZE 256
#endif
#define INDEX_MEMORY_MAX_ROWS 4096

static bool skip_name(const char * name, unsigned flags) {
    return file_name_is_hidden(name, (flags & LIST_HIDDEN) != 0);
}

static bool is_cue_file(const char * name) {
    const char * ext = strrchr(name, '.');
    if (!ext) return false;
    return strcasecmp(ext, ".cue") == 0;
}

unsigned char file_index_fold_ascii(unsigned char c) {
    return c >= 'A' && c <= 'Z' ? (unsigned char)(c + ('a' - 'A')) : c;
}

/* Compare digit runs by value without converting them to a fixed-width
 * integer. If the natural keys tie (including zero padding or ASCII case),
 * compare_entries_mode's bytewise fallback keeps distinct names ordered. */
static int compare_filename_natural(const char *a, const char *b) {
    while (*a && *b) {
        if (*a >= '0' && *a <= '9' && *b >= '0' && *b <= '9') {
            const char *a_digits = a, *b_digits = b;
            while (*a_digits == '0') a_digits++;
            while (*b_digits == '0') b_digits++;
            const char *a_end = a_digits, *b_end = b_digits;
            while (*a_end >= '0' && *a_end <= '9') a_end++;
            while (*b_end >= '0' && *b_end <= '9') b_end++;
            size_t a_length = (size_t)(a_end - a_digits);
            size_t b_length = (size_t)(b_end - b_digits);
            if (a_length != b_length) return a_length < b_length ? -1 : 1;
            int digits = a_length ? memcmp(a_digits, b_digits, a_length) : 0;
            if (digits) return digits;
            while (*a >= '0' && *a <= '9') a++;
            while (*b >= '0' && *b <= '9') b++;
            continue;
        }
        unsigned char ca = file_index_fold_ascii((unsigned char)*a++);
        unsigned char cb = file_index_fold_ascii((unsigned char)*b++);
        if (ca != cb) return (int)ca - (int)cb;
    }
    if (*a || *b) return *a ? 1 : -1;
    return 0;
}

static int compare_entries_mode(const void * a, const void * b, file_browser_sort_mode_t mode) {
    const dir_entry_t * ea = (const dir_entry_t *) a;
    const dir_entry_t * eb = (const dir_entry_t *) b;
    if (ea->is_dir != eb->is_dir) return ea->is_dir ? -1 : 1; /* directories before files */
    if (mode == FILE_BROWSER_SORT_NEWEST) {
        if (ea->mtime_known != eb->mtime_known) return ea->mtime_known ? -1 : 1;
        if (ea->mtime_known && ea->mtime != eb->mtime) return ea->mtime > eb->mtime ? -1 : 1;
    }
    int by_name = compare_filename_natural(ea->name, eb->name);
    return by_name ? by_name : strcmp(ea->name, eb->name);
}

static int compare_entries_name(const void *a, const void *b) {
    return compare_entries_mode(a, b, FILE_BROWSER_SORT_NAME);
}
static int compare_entries_newest(const void *a, const void *b) {
    return compare_entries_mode(a, b, FILE_BROWSER_SORT_NEWEST);
}
static int (*sort_comparator(file_browser_sort_mode_t mode))(const void *, const void *) {
    return mode == FILE_BROWSER_SORT_NEWEST ? compare_entries_newest : compare_entries_name;
}

static int index_make_entry(int directory_fd, const char *name, unsigned char type,
                            dir_entry_t *out, unsigned flags) {
    struct stat st;
    bool mtime_known = fstatat(directory_fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0;
    if (!mtime_known && errno == ENOENT) return 0;
    if (mtime_known && !S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode)) return 0;
    /* Preserve useful entries when the filesystem supplies a reliable dirent
     * type but cannot provide metadata. Their unknown timestamp sorts last. */
    bool dir;
    if (mtime_known) dir = S_ISDIR(st.st_mode);
    else if (type == DT_DIR) dir = true;
    else if (type == DT_REG) dir = false;
    else return -1;
    bool playlist = !dir && library_is_m3u_file(name);
    bool cue = !dir && (flags & LIST_CUE) && is_cue_file(name);
    bool other = !dir && !playlist && !cue && !file_browser_is_playable_name(name);
    if (other && !(flags & LIST_ALL_FILES)) return 0;
    memset(out, 0, sizeof(*out));
    utf8_truncate_safe(out->name, name, sizeof(out->name));
    out->is_dir = dir; out->is_playlist = playlist; out->is_cue = cue; out->is_other = other;
    out->mtime_known = mtime_known;
    if (mtime_known) {
        out->mtime = (int64_t)st.st_mtime;
        out->size = (int64_t)st.st_size;
        out->size_known = !dir && st.st_size >= 0;
    }
    return 1;
}

/* A temp file of at most this many rows (about 0.14 MB) goes to RAM-backed
 * /tmp; a larger one stays in the listed folder so a huge folder cannot
 * exhaust memory. Folders up to this many entries sort entirely in RAM: a
 * finished index takes about 0.29 MB and the build peaks at about 0.43 MB.
 * Card handles are closed by file_browser_release_storage() on removal. */
#define INDEX_RAM_MAX_ROWS 512

static int index_temp_fd(int directory_fd, size_t rows, bool ram) {
    if (ram && rows <= INDEX_RAM_MAX_ROWS) {
        char tmp[] = "/tmp/.compas_files_XXXXXX";
        int fd = mkstemp(tmp);
        if (fd >= 0) { unlink(tmp); return fd; }
    }
    char name[64];
    for (unsigned attempt = 0; attempt < 100; attempt++) {
        snprintf(name, sizeof(name), ".compas_files_%ld_%u", (long)getpid(), attempt);
        int fd = openat(directory_fd, name, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) { if (unlinkat(directory_fd, name, 0) != 0) { close(fd); return -1; } return fd; }
        if (errno != EEXIST) return -1;
    }
    return -1;
}

static size_t index_fd_rows(int fd) {
    struct stat st;
    return fstat(fd, &st) == 0 ? (size_t)st.st_size / sizeof(dir_entry_t) : SIZE_MAX;
}

static int index_read_record(int fd, dir_entry_t *row) {
    size_t got = 0;
    while (got < sizeof(*row)) {
        ssize_t n = read(fd, (char *)row + got, sizeof(*row) - got);
        if (n > 0) { got += (size_t)n; continue; }
        if (n == 0 && got == 0) return 1;
        if (n < 0 && errno == EINTR) continue;
        return -1;
    }
    return 0;
}

static bool index_write_full(int fd, const void *data, size_t size) {
    const char *p = data;
    while (size) {
        ssize_t n = write(fd, p, size);
        if (n > 0) { p += n; size -= (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}

static int index_write_run(int directory_fd, dir_entry_t *rows, size_t count, file_browser_sort_mode_t mode, bool ram) {
    qsort(rows, count, sizeof(*rows), sort_comparator(mode));
    int fd = index_temp_fd(directory_fd, count, ram);
    if (fd < 0 || !index_write_full(fd, rows, count * sizeof(*rows))) {
        if (fd >= 0) close(fd);
        return -1;
    }
    lseek(fd, 0, SEEK_SET); return fd;
}

static int index_merge_runs(int left, int right, int directory_fd, atomic_bool *cancel, file_browser_sort_mode_t mode, bool ram) {
    int out = index_temp_fd(directory_fd, index_fd_rows(left) + index_fd_rows(right), ram);
    if (out < 0) { close(left); close(right); return -1; }
    dir_entry_t a, b;
    int na = index_read_record(left, &a), nb = index_read_record(right, &b);
    if (na < 0 || nb < 0) { close(left); close(right); close(out); return -1; }
    while (na == 0 || nb == 0) {
        if (cancel && atomic_load(cancel)) { close(left); close(right); close(out); return -1; }
        dir_entry_t *pick;
        if (nb != 0 || (na == 0 && compare_entries_mode(&a, &b, mode) <= 0)) pick = &a;
        else pick = &b;
        if (!index_write_full(out, pick, sizeof(*pick))) { close(left); close(right); close(out); return -1; }
        if (pick == &a) na = index_read_record(left, &a); else nb = index_read_record(right, &b);
        if (na < 0 || nb < 0) { close(left); close(right); close(out); return -1; }
    }
    close(left); close(right); lseek(out, 0, SEEK_SET); return out;
}

static bool index_push_run(int levels[32], int fd, int dfd, atomic_bool *cancel, file_browser_sort_mode_t mode, bool ram) {
    for (unsigned level = 0; level < 32; level++) {
        if (levels[level] < 0) { levels[level] = fd; return true; }
        int prior = levels[level]; levels[level] = -1;
        fd = index_merge_runs(prior, fd, dfd, cancel, mode, ram);
        if (fd < 0) return false;
    }
    close(fd); return false;
}

bool file_index_cancelled(atomic_bool *cancel) {
    return cancel && atomic_load_explicit(cancel, memory_order_acquire);
}

static bool index_open_memory(const char *directory, DIR *dir, int dfd,
                              file_browser_index_t **out,
                              unsigned *out_count, unsigned flags,
                              atomic_bool *cancel, file_browser_sort_mode_t mode, bool reverse) {
    dir_entry_t *rows = malloc(sizeof(*rows) * INDEX_MEMORY_MAX_ROWS);
    if (!rows) { close(dfd); closedir(dir); return false; }
    unsigned count = 0;
    bool ok = true;
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(dir);
        if (!de) { if (errno) ok = false; break; }
        if (file_index_cancelled(cancel)) { ok = false; break; }
        if (skip_name(de->d_name, flags)) continue;
        dir_entry_t candidate;
        int status = index_make_entry(dfd, de->d_name, de->d_type, &candidate, flags);
        if (status < 0) { ok = false; break; }
        if (status > 0) {
            if (count >= INDEX_MEMORY_MAX_ROWS) { errno = EFBIG; ok = false; break; }
            rows[count] = candidate;
            count++;
        }
    }
    int failure_errno = errno;
    closedir(dir);
    if (!ok) { free(rows); close(dfd); errno = failure_errno; return false; }
    qsort(rows, count, sizeof(*rows), sort_comparator(mode));
    file_browser_index_t *idx = calloc(1, sizeof(*idx));
    if (!idx) { free(rows); close(dfd); return false; }
    atomic_init(&idx->refs, 1);
    idx->fd = -1; idx->playable_fd = -1; idx->directory_fd = dfd;
    idx->memory_rows = rows;
    idx->memory_playable_rows = count ? malloc(sizeof(*rows) * count) : NULL;
    idx->memory_backed = true; idx->count = count;
    idx->reverse = reverse; idx->sort_mode = mode;
    if (count && !idx->memory_playable_rows) {
        free(idx->memory_rows); free(idx); close(dfd); return false;
    }
    for (unsigned i = 0; i < count; i++) {
        if (idx->memory_rows[i].is_dir) idx->directory_count++;
        idx->memory_rows[i].playable_ordinal = -1;
        if (file_index_row_playable(&idx->memory_rows[i])) {
            idx->memory_rows[i].playable_ordinal = (int32_t)idx->playable_count;
            idx->memory_playable_rows[idx->playable_count++] = idx->memory_rows[i];
        }
    }
    snprintf(idx->directory, sizeof(idx->directory), "%s", directory);
    *out = idx; if (out_count) *out_count = count;
    return true;
}

static bool index_build(const char *directory, file_browser_index_t **out,
                        unsigned *out_count, unsigned flags,
                        atomic_bool *cancel, file_browser_sort_mode_t mode, bool reverse, bool ram) {
    if (!directory || !out) return false;
    *out = NULL; if (out_count) *out_count = 0;
    DIR *dir = opendir(directory); if (!dir) return false;
    int dfd = dup(dirfd(dir)), levels[32];
    if (dfd < 0) { closedir(dir); return false; }
#ifdef FILE_BROWSER_TEST_FORCE_MEMORY_INDEX
    return index_open_memory(directory, dir, dfd, out, out_count, flags, cancel, mode, reverse);
#endif
    memset(levels, -1, sizeof(levels));
    errno = 0;
    int probe = index_temp_fd(dfd, SIZE_MAX, false);
    if (probe < 0 && (errno == EROFS || errno == EACCES || errno == EPERM)) {
        return index_open_memory(directory, dir, dfd, out, out_count, flags, cancel, mode, reverse);
    }
    if (probe < 0) goto fail;
    close(probe);
    size_t row_count = 0; unsigned total = 0;
    dir_entry_t rows[INDEX_RUN_SIZE]; struct dirent *de;
    for (;;) {
        errno = 0;
        de = readdir(dir);
        if (!de) { if (errno) goto fail; break; }
        if (cancel && atomic_load(cancel)) goto fail;
        if (skip_name(de->d_name, flags)) continue;
        int entry_status = index_make_entry(dfd, de->d_name, de->d_type, &rows[row_count], flags);
        if (entry_status < 0) goto fail;
        if (entry_status == 0) continue;
        if (++row_count == INDEX_RUN_SIZE) {
            int fd = index_write_run(dfd, rows, row_count, mode, ram);
            if (fd < 0 || !index_push_run(levels, fd, dfd, cancel, mode, ram)) goto fail;
            total += (unsigned)row_count; row_count = 0;
        }
    }
    if (row_count) {
        int fd = index_write_run(dfd, rows, row_count, mode, ram);
        if (fd < 0 || !index_push_run(levels, fd, dfd, cancel, mode, ram)) goto fail;
        total += (unsigned)row_count;
    }
    closedir(dir);
    int final = -1; for (unsigned level = 0; level < 32; level++) if (levels[level] >= 0) { int prior = levels[level]; levels[level] = -1; if (final < 0) final = prior; else { final = index_merge_runs(prior, final, dfd, cancel, mode, ram); if (final < 0) goto fail_closed; } }
    file_browser_index_t *idx = calloc(1, sizeof(*idx)); if (!idx) { if (final >= 0) close(final); goto fail_closed; }
    atomic_init(&idx->refs, 1);
    idx->fd = final >= 0 ? final : index_temp_fd(dfd, total, ram); idx->count = total; idx->playable_fd = index_temp_fd(dfd, total, ram); idx->directory_fd = dup(dfd); idx->playable_count = 0;
    if (idx->fd < 0 || idx->playable_fd < 0 || idx->directory_fd < 0) { file_browser_index_close(idx); goto fail_closed; }
    idx->reverse = reverse; idx->sort_mode = mode;
    dir_entry_t row;
    for (unsigned i = 0; i < idx->count; i++) {
        if (file_index_cancelled(cancel)) {
            file_browser_index_close(idx);
            goto fail_closed;
        }
        if (pread(idx->fd, &row, sizeof(row), (off_t)i * sizeof(row)) != (ssize_t)sizeof(row)) { file_browser_index_close(idx); goto fail_closed; }
        if (row.is_dir) idx->directory_count++;
        row.playable_ordinal = -1;
        if (file_index_row_playable(&row)) {
            row.playable_ordinal = (int32_t)idx->playable_count;
            if (pwrite(idx->fd, &row, sizeof(row), (off_t)i * sizeof(row)) != (ssize_t)sizeof(row) ||
                !index_write_full(idx->playable_fd, &row, sizeof(row))) { file_browser_index_close(idx); goto fail_closed; }
            idx->playable_count++;
        }
    }
    if (file_index_cancelled(cancel)) {
        file_browser_index_close(idx);
        goto fail_closed;
    }
    lseek(idx->playable_fd, 0, SEEK_SET);
    snprintf(idx->directory, sizeof(idx->directory), "%s", directory);
    close(dfd); *out = idx; if (out_count) *out_count = idx->count; return true;
fail:
    closedir(dir);
fail_closed:
    close(dfd); for (unsigned i = 0; i < 32; i++) if (levels[i] >= 0) close(levels[i]); return false;
}

/* Temp files go to RAM first; a full /tmp (ENOSPC) retries with every temp
 * file on the listed folder. */
bool file_index_open(const char *directory, file_browser_index_t **out,
                                       unsigned *out_count, unsigned flags,
                                       atomic_bool *cancel, file_browser_sort_mode_t mode, bool reverse) {
    /* The repair unmounts the card: no index may pin it meanwhile. */
    if (directory && out && file_op_path_on_card(directory) && sd_repair_in_progress()) {
        *out = NULL; if (out_count) *out_count = 0;
        errno = EBUSY;
        return false;
    }
    if (index_build(directory, out, out_count, flags, cancel, mode, reverse, true)) return true;
    if (errno != ENOSPC || file_index_cancelled(cancel)) return false;
    return index_build(directory, out, out_count, flags, cancel, mode, reverse, false);
}

bool file_browser_index_open(const char *directory, file_browser_index_t **out, unsigned *out_count) {
    return file_index_open(directory, out, out_count, 0, NULL, file_browser_get_sort_mode(), file_browser_get_sort_reverse());
}

bool file_browser_index_open_all(const char *directory, file_browser_index_t **out, unsigned *out_count) {
    return file_index_open(directory, out, out_count, LIST_ALL_FILES, NULL, file_browser_get_sort_mode(), file_browser_get_sort_reverse());
}

bool file_browser_index_open_cancelable(const char *directory, file_browser_index_t **out,
                                        unsigned *out_count, atomic_bool *cancel) {
    return file_index_open(directory, out, out_count, 0, cancel, file_browser_get_sort_mode(), file_browser_get_sort_reverse());
}

bool file_browser_index_retain(const file_browser_index_t *source, file_browser_index_t **out) {
    if (!source || !out) return false;
    file_browser_index_t *copy = calloc(1, sizeof(*copy));
    if (!copy) return false;
    atomic_init(&copy->refs, 1);
    copy->reverse = source->reverse; copy->sort_mode = source->sort_mode;
    copy->directory_count = source->directory_count;
    if (source->memory_backed) {
        copy->fd = -1; copy->playable_fd = -1;
        copy->directory_fd = dup(source->directory_fd);
        copy->count = source->count; copy->playable_count = source->playable_count;
        copy->memory_backed = true;
        copy->memory_rows = malloc(sizeof(*copy->memory_rows) * copy->count);
        copy->memory_playable_rows = malloc(sizeof(*copy->memory_playable_rows) * copy->playable_count);
        if (copy->directory_fd < 0 || (copy->count && !copy->memory_rows) ||
            (copy->playable_count && !copy->memory_playable_rows)) {
            if (copy->directory_fd >= 0) close(copy->directory_fd);
            free(copy->memory_rows); free(copy->memory_playable_rows); free(copy); return false;
        }
        memcpy(copy->memory_rows, source->memory_rows, sizeof(*copy->memory_rows) * copy->count);
        memcpy(copy->memory_playable_rows, source->memory_playable_rows,
               sizeof(*copy->memory_playable_rows) * copy->playable_count);
        snprintf(copy->directory, sizeof(copy->directory), "%s", source->directory);
        *out = copy; return true;
    }
    copy->fd = dup(source->fd); copy->playable_fd = dup(source->playable_fd); copy->directory_fd = dup(source->directory_fd);
    if (copy->fd < 0 || copy->playable_fd < 0 || copy->directory_fd < 0) { file_browser_index_close(copy); return false; }
    copy->count = source->count; copy->playable_count = source->playable_count; snprintf(copy->directory, sizeof(copy->directory), "%s", source->directory); *out = copy; return true;
}

bool file_browser_index_path_at(const file_browser_index_t *index, unsigned ordinal, char *out_path, size_t out_size) {
    if (!index || ordinal >= index->count || !out_path || !out_size) return false;
    dir_entry_t row;
    if (!file_index_entry_at(index, ordinal, &row)) return false;
    return snprintf(out_path, out_size, "%s/%s", index->directory, row.name) < (int)out_size;
}

bool file_index_row_playable(const dir_entry_t *row) {
    return row && !row->is_dir && !row->is_playlist && !row->is_cue && !row->is_other;
}

unsigned file_browser_index_playable_count(const file_browser_index_t *index) {
    if (!index) return 0;
    return index->playable_count;
}

bool file_browser_index_playable_path_at(const file_browser_index_t *index, unsigned ordinal,
                                         char *out_path, size_t out_size) {
    if (!index || !out_path || !out_size) return false;
    if (ordinal >= index->playable_count) return false;
    if (index->reverse) ordinal = index->playable_count - 1 - ordinal;
    dir_entry_t row;
    if (index->memory_backed) row = index->memory_playable_rows[ordinal];
    else if (pread(index->playable_fd, &row, sizeof(row), (off_t)ordinal * sizeof(row)) != (ssize_t)sizeof(row)) return false;
    return snprintf(out_path, out_size, "%s/%s", index->directory, row.name) < (int)out_size;
}

int file_browser_index_dup_directory_fd(const file_browser_index_t *index) {
    return index ? dup(index->directory_fd) : -1;
}

const char *file_browser_index_directory(const file_browser_index_t *index) {
    return index ? index->directory : NULL;
}

void file_browser_index_close(file_browser_index_t *index) {
    if (!index || atomic_fetch_sub(&index->refs, 1) != 1) return;
    if (index->fd >= 0) close(index->fd);
    if (index->playable_fd >= 0) close(index->playable_fd);
    if (index->directory_fd >= 0) close(index->directory_fd);
    free(index->memory_rows); free(index->memory_playable_rows); free(index);
}

/* Reverse within each partition so folders stay first. */
unsigned file_index_reverse_row(unsigned count, unsigned dirs, unsigned row, bool reverse) {
    if (!reverse) return row;
    return row < dirs ? dirs - 1 - row : dirs + count - 1 - row;
}

unsigned file_index_directory_count(const dir_entry_t *rows, unsigned count) {
    unsigned dirs = 0;
    while (dirs < count && rows[dirs].is_dir) dirs++;
    return dirs;
}

bool file_index_entry_at(const file_browser_index_t *index, unsigned ordinal, dir_entry_t *out) {
    if (!index || ordinal >= index->count || !out) return false;
    ordinal = file_index_reverse_row(index->count, index->directory_count, ordinal, index->reverse);
    if (index->memory_backed) *out = index->memory_rows[ordinal];
    else if (pread(index->fd, out, sizeof(*out), (off_t)ordinal * sizeof(*out)) != (ssize_t)sizeof(*out)) return false;
    if (index->reverse && out->playable_ordinal >= 0)
        out->playable_ordinal = (int32_t)(index->playable_count - 1 - (unsigned)out->playable_ordinal);
    return true;
}

bool file_browser_index_entry_name(const file_browser_index_t *index, unsigned ordinal,
                                   char *name, size_t name_size, bool *is_dir) {
    dir_entry_t row;
    if (!name || name_size == 0 || !file_index_entry_at(index, ordinal, &row)) return false;
    if (strlen(row.name) >= name_size) return false;
    memcpy(name, row.name, strlen(row.name) + 1);
    if (is_dir) *is_dir = row.is_dir;
    return true;
}

/* Scans dir_path into a freshly malloc'd, sorted (dirs-first, then alpha)
 * array of playable entries. Caller owns the result (free() it). Used both
 * for the interactive browser's current directory (via scan_current_dir)
 * and for one-shot lookups that don't touch the browser's own state (e.g.
 * resuming a track without ever having opened the browser screen). */
static int scan_entry_limit(void) {
    const char *limit = getenv("FILE_BROWSER_TEST_ENTRY_LIMIT");
    if (!limit || !limit[0]) return INT_MAX;
    char *end = NULL;
    long value = strtol(limit, &end, 10);
    if (end == limit || value < 0 || value > INT_MAX) return INT_MAX;
    return (int) value;
}

/* Returns the entry count, 0 when the directory cannot be opened, and -1
 * when memory cannot hold the whole directory. A short list is never
 * reported as success. */
int file_index_scan(const char * dir_path, dir_entry_t ** out_entries,
                          file_browser_sort_mode_t mode, unsigned flags) {
    DIR * dir = opendir(dir_path);
    if (!dir) {
        fprintf(stderr, "file_browser: failed to open '%s'\n", dir_path);
        *out_entries = NULL;
        return 0;
    }

    int capacity = 32;
    int count = 0;
    int limit = scan_entry_limit();
    dir_entry_t * result = malloc(sizeof(dir_entry_t) * (size_t) capacity);
    if (!result) {
        closedir(dir);
        *out_entries = NULL;
        return -1;
    }

    struct dirent * de;
    while ((de = readdir(dir)) != NULL) {
        if (skip_name(de->d_name, flags)) continue;

        dir_entry_t candidate;
        int status = index_make_entry(dirfd(dir), de->d_name, de->d_type,
                                      &candidate, flags);
        if (status < 0) {
            free(result);
            closedir(dir);
            *out_entries = NULL;
            return -1;
        }
        if (status == 0) continue;

        if (count >= limit) {
            free(result);
            closedir(dir);
            *out_entries = NULL;
            return -1;
        }
        if (count == capacity) {
            dir_entry_t * grown = realloc(result, sizeof(dir_entry_t) * (size_t) (capacity * 2));
            if (!grown) {
                free(result);
                closedir(dir);
                *out_entries = NULL;
                return -1;
            }
            result = grown;
            capacity *= 2;
        }

        result[count] = candidate;
        count++;
    }

    closedir(dir);

    qsort(result, (size_t) count, sizeof(dir_entry_t), sort_comparator(mode));
    *out_entries = result;
    return count;
}

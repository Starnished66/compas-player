#include <stdatomic.h>
#include "file_browser.h"
#include "../../../core/files/file_visibility.h"
#include "../../../core/storage/storage_roots.h"
#include "../../../core/storage/sd_fsck_run.h"
#include "../paths/library_paths.h" /* MUSIC_ROOT_DIR */
#include "../../../ui/text/i18n/i18n.h"
#include "../../../ui/assets/assets.h"
#include "../../../ui/widgets/builders/screen_builders.h" /* STATUS_BAR_CLEARANCE / TITLE_ROW_HEIGHT / LIST_ROW_* */
#include "../../../ui/shell/gui_notifications.h"
#include "../../../ui/shell/gui_navigation.h"
#include "../../playlists/playlist_files.h" /* playlist_files_resolve_path() -- shared M3U line resolution */
#include "../../artwork/support/library_endian.h"
#include "../../parsers/cue/cue_parser.h"
#include "../../sacd/sacd_iso.h"
#include "../../../ui/text/rendering/fallback_font.h"
#include "file_ops.h" /* file_op_path_in_root() */
#include "file_browser_index_internal.h"
#include "../../../ui/diagnostics/ui_frame_trace.h"

#include "../../../ui/library/library_az_index.h"
#include "../../../ui/library/library_az_table.h"
#include "../../../ui/library/library_thumbnails.h"
#include "../../../ui/widgets/lists/lv_idempotent.h"
#include "../../../ui/text/rendering/ui_label_text.h"
#include <ctype.h>
#include <dirent.h>
#include <sys/stat.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>

/* Where each ancestor's list was when a folder was opened from it, so going
 * back up returns to the same scroll offset instead of the top.
 * Deeper than the stack, back simply starts at the top. The listing loads
 * asynchronously, so the offset is applied once the parent's index arrives
 * (restore_generation ties it to that exact request). */
#define FILE_BROWSER_POSITION_STACK 32
typedef struct {
    int32_t scroll_y;
} browser_position_t;

struct file_browser {
    file_browser_t * next; /* in the live `browsers` list */
    lv_obj_t * screen;
    lv_obj_t * path_label;
    lv_obj_t * list;
    lv_obj_t * state_list;
    const char *icons[5];
    uint32_t icon_epoch;
    lv_color_t icon_text;
    bool icons_ready;
    int32_t list_full_height;
    int32_t bottom_reserve;
    gui_popup_t path_popup;
    gui_popup_t find_popup;
    lv_timer_t * find_timer;
    lv_timer_t * find_mark_timer;
    int find_mark_ordinal;
    char find_query[256];
    unsigned find_cursor, find_remaining, find_generation;
    bool find_wrapped;
    bool find_pending_popup;
    uint32_t find_started;
    lv_timer_t * index_poll_timer;
    char root_dir[PATH_MAX];
    char current_dir[PATH_MAX];
    /* Storage list (options.storage_roots): sd_dir is the SD card root the
     * browser was created with; home_dir (with home_label) is where the SD card
     * opens, the SD root or the options.home_subdir folder; root_dir is the
     * storage being browsed. While roots_view is set the top level is the list
     * of storages and current_dir is empty. */
    char sd_dir[PATH_MAX];
    char home_dir[PATH_MAX];
    char home_label[USB_DRIVE_LABEL_BYTES];
    char root_label[USB_DRIVE_LABEL_BYTES];
    bool roots_view;
    unsigned list_flags;
    file_browser_options_t callbacks;

    /* Only storage rows are eager; folder rows come from the retained index. */
    file_browser_index_t * current_index;
    bool listing_released; /* storage left: no scan until the next listing request */
    dir_entry_t entries[STORAGE_ROOTS_MAX];
    int entry_count; /* -1 when the folder could not be read */

    /* Index worker state. The worker writes under index_worker_mu. */
    atomic_bool index_worker_running;
    atomic_bool index_worker_cancel;
    atomic_bool index_worker_error;
    atomic_bool index_worker_oversized;
    bool deleted; /* freed by the worker when it finishes after the screen went */
    unsigned index_request_generation;
    file_browser_index_t * index_worker_result;
    unsigned index_worker_result_generation;
    unsigned index_error_generation;
    unsigned index_error_rendered_generation;

    browser_position_t position_stack[FILE_BROWSER_POSITION_STACK];
    int position_depth;
    int position_overflow;
    bool restore_pending;
    int32_t restore_scroll_y;
    unsigned restore_generation;

    /* Selection mode: one bit per current_index ordinal. */
    bool selecting;
    uint8_t * selected;
    unsigned selected_count;
};

static file_browser_t * browsers;
static pthread_mutex_t index_worker_mu = PTHREAD_MUTEX_INITIALIZER;
static atomic_int current_sort_mode;
static atomic_bool current_sort_reverse;

/* Snapshot of the directory + raw on-screen row (index ordinal, not the
 * file-only position select_cb receives) a file/playlist was last tapped
 * from -- set in entry_click_cb() right before invoking select_cb(), for
 * gui.c's player "List" option to later reopen the browser at that same
 * spot. */
static char last_selected_dir[PATH_MAX];
static int last_selected_row = -1;

static void rebuild_list(file_browser_t * fb);
static void scan_current_dir(file_browser_t * fb);

static void find_cancel(file_browser_t * fb, bool forget);
static void find_clear_mark(file_browser_t * fb);

static void browser_screen_unloaded_cb(lv_event_t * event) {
    file_browser_t * fb = lv_event_get_user_data(event);
    if (fb && lv_event_get_code(event) == LV_EVENT_SCREEN_UNLOADED) {

        gui_popup_hide(&fb->path_popup);
        find_cancel(fb, false);
    }
}

static bool at_root(const file_browser_t *fb);

/* Complete display-only path; filesystem paths remain untouched. */

void file_browser_friendly_path(const file_browser_t *fb, char *friendly, size_t capacity) {
    if (fb->roots_view) {
        snprintf(friendly, capacity, "%s", TR("Storage"));
        return;
    }
    const char *root = fb->root_dir;
    const char *current = fb->current_dir;
    size_t root_len = strlen(root);
    while (root_len > 1 && root[root_len - 1] == '/') root_len--;

    size_t current_len = strlen(current);
    while (current_len > 1 && current[current_len - 1] == '/') current_len--;

    const char *relative = NULL;
    if (root_len > 0 && current_len >= root_len && memcmp(current, root, root_len) == 0 &&
        (current_len == root_len || root[root_len - 1] == '/' || current[root_len] == '/')) {
        relative = current + root_len;
        while (*relative == '/') relative++;
    }

    /* Every separator reads " / "; only the heading may shorten this. */
    char tail[3 * PATH_MAX] = "";
    if (relative && *relative) {
        size_t n = 0;
        for (const char *c = relative; *c && n + 4 < sizeof(tail); c++) {
            if (*c == '/') {
                if (c[1] && c[1] != '/') n += (size_t)snprintf(tail + n, sizeof(tail) - n, " / ");
            } else {
                tail[n++] = *c;
            }
        }
        tail[n] = '\0';
    }
    if (!relative) {
        snprintf(friendly, capacity, "%.*s", (int)current_len, current);
    } else if (!*tail) {
        snprintf(friendly, capacity, "%s", fb->root_label);
    } else {
        snprintf(friendly, capacity, "%s / %s", fb->root_label, tail);
    }
}

static void set_path_label(file_browser_t *fb) {
    char friendly[FILE_BROWSER_FRIENDLY_PATH_MAX];
    file_browser_friendly_path(fb, friendly, sizeof(friendly));
    const char *current = fb->current_dir;
    size_t current_len = strlen(current);
    while (current_len > 1 && current[current_len - 1] == '/') current_len--;
    const lv_font_t *font = lv_obj_get_style_text_font(fb->path_label, LV_PART_MAIN);
    int32_t letter_space = lv_obj_get_style_text_letter_space(fb->path_label, LV_PART_MAIN);
    lv_obj_update_layout(fb->path_label);
    int32_t available = lv_obj_get_content_width(fb->path_label);
    lv_point_t text_size;
    lv_text_get_size(&text_size, friendly, font, letter_space, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    if (!fb->roots_view && !at_root(fb) && text_size.x > available) {
        const char *end = current + current_len;
        const char *base = end;
        while (base > current && base[-1] != '/') base--;
        size_t base_len = (size_t)(end - base);
        const char *separator = strstr(friendly, " / ");
        const bool nested = separator && strstr(separator + 3, " / ") != NULL;
        snprintf(friendly, sizeof(friendly), nested ? "%s / \xE2\x80\xA6 / %.*s" : "%s / %.*s",
                 fb->root_label, (int)base_len, base);
        lv_text_get_size(&text_size, friendly, font, letter_space, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        /* Still too long: cut the folder name at a UTF-8 boundary and add the ellipsis. */
        while (text_size.x > available && base_len > 0) {
            do base_len--; while (base_len > 0 && (base[base_len] & 0xC0) == 0x80);
            snprintf(friendly, sizeof(friendly), nested ? "%s / \xE2\x80\xA6 / %.*s\xE2\x80\xA6" : "%s / %.*s\xE2\x80\xA6",
                     fb->root_label, (int)base_len, base);
            lv_text_get_size(&text_size, friendly, font, letter_space, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        }
    }
    lv_label_set_text(fb->path_label, friendly);
}

static void notify_selection(file_browser_t * fb) {
    if (fb->callbacks.on_selection) fb->callbacks.on_selection(fb);
}

/* The selection names ordinals of current_index, so it ends with it. */
static void drop_selection(file_browser_t * fb) {
    bool had = fb->selecting || fb->selected_count;
    free(fb->selected);
    fb->selected = NULL;
    fb->selected_count = 0;
    fb->selecting = false;
    if (had) notify_selection(fb);
}

static void free_entries(file_browser_t * fb) {
    compact_list_set_items(fb->list, NULL, 0);
    if (fb->current_index) { file_browser_index_close(fb->current_index); fb->current_index = NULL; }
    memset(fb->entries, 0, sizeof(fb->entries));
    fb->entry_count = 0;
    drop_selection(fb);
}

typedef struct {
    file_browser_t * fb;
    unsigned generation;
    char directory[PATH_MAX];
    unsigned list_flags;
    file_browser_sort_mode_t sort_mode;
    bool reverse;
} index_worker_request_t;

static void *index_worker_main(void *arg) {
    index_worker_request_t request = *(index_worker_request_t *)arg;
    free(arg);
    file_browser_t * fb = request.fb;
    unsigned generation = request.generation;
    file_browser_index_t *built = NULL; unsigned count = 0;
    bool ok = file_index_open(request.directory, &built, &count, request.list_flags,
                                         &fb->index_worker_cancel, request.sort_mode, request.reverse);
    bool oversized = !ok && errno == EFBIG;
    if (ok) {
        for (int i = 0; i < 27; i++) built->az_jump[i] = -1;
        /* Fold both folders-first partitions into their earliest matching row.
         * This also works for newest/reversed order, without assuming sorting. */
        for (unsigned i = 0; i < built->count && !file_index_cancelled(&fb->index_worker_cancel); i++) {
            dir_entry_t row;
            if (!file_index_entry_at(built, i, &row)) break;
            int letter = library_az_letter(row.name);
            if (built->az_jump[letter] < 0) built->az_jump[letter] = (int)i;
        }
        for (int i = 24; i >= 0; i--)
            if (built->az_jump[i] < 0) built->az_jump[i] = built->az_jump[i + 1];
    }
    pthread_mutex_lock(&index_worker_mu);
    if (fb->deleted) {
        pthread_mutex_unlock(&index_worker_mu);
        if (built) file_browser_index_close(built);
        free(fb);
        return NULL;
    }
    if (ok && !atomic_load(&fb->index_worker_cancel) && generation == fb->index_request_generation) {
        if (fb->index_worker_result) file_browser_index_close(fb->index_worker_result);
        fb->index_worker_result = built; fb->index_worker_result_generation = generation;
    } else {
        if (built) file_browser_index_close(built);
        if (!ok && generation == fb->index_request_generation) {
            atomic_store(&fb->index_worker_error, true);
            atomic_store(&fb->index_worker_oversized, oversized);
            fb->index_error_generation = generation;
        }
    }
    atomic_store(&fb->index_worker_running, false);
    pthread_mutex_unlock(&index_worker_mu);
    return NULL;
}

/* Called with index_worker_mu held; all mutable inputs are copied into this
 * request before the worker starts, so a newer scan cannot change its order. */
static bool index_worker_launch_locked(file_browser_t * fb, unsigned generation) {
    index_worker_request_t *request = calloc(1, sizeof(*request));
    if (!request) return false;
    request->fb = fb;
    request->generation = generation;
    snprintf(request->directory, sizeof(request->directory), "%s", fb->current_dir);
    request->list_flags = fb->list_flags;
    request->sort_mode = file_browser_get_sort_mode();
    request->reverse = file_browser_get_sort_reverse();
    atomic_store(&fb->index_worker_cancel, false);
    atomic_store(&fb->index_worker_running, true);
    pthread_t thread;
    if (pthread_create(&thread, NULL, index_worker_main, request) != 0) {
        free(request);
        atomic_store(&fb->index_worker_running, false);
        return false;
    }
    pthread_detach(thread);
    return true;
}

static void index_poll_cb(lv_timer_t *timer) {
    file_browser_t * fb = lv_timer_get_user_data(timer);
    pthread_mutex_lock(&index_worker_mu);
    file_browser_index_t *ready = fb->index_worker_result;
    unsigned generation = fb->index_worker_result_generation;
    fb->index_worker_result = NULL;
    bool running = atomic_load(&fb->index_worker_running);
    pthread_mutex_unlock(&index_worker_mu);
    if (!ready || generation != fb->index_request_generation) {
        if (ready) file_browser_index_close(ready);
        if (!running && atomic_load(&fb->index_worker_error) &&
            fb->index_error_generation == fb->index_request_generation &&
            fb->index_error_rendered_generation != fb->index_request_generation) {
            fb->index_error_rendered_generation = fb->index_request_generation;
            free_entries(fb);
            fb->entry_count = -1;
            rebuild_list(fb);
        }
        else if (!running && !fb->listing_released && !atomic_load(&fb->index_worker_error) &&
                 !fb->current_index && fb->entry_count == 0) {
            pthread_mutex_lock(&index_worker_mu);
            if (!index_worker_launch_locked(fb, fb->index_request_generation)) {
                atomic_store(&fb->index_worker_error, true);
                fb->index_error_generation = fb->index_request_generation;
            }
            pthread_mutex_unlock(&index_worker_mu);
        }
        /* Nothing left to wait for: sleep until scan_current_dir() asks again. */
        if (!running && (fb->current_index || fb->roots_view || fb->listing_released ||
                         fb->index_error_rendered_generation == fb->index_request_generation))
            lv_timer_pause(timer);
        return;
    }
    if (fb->current_index) file_browser_index_close(fb->current_index);
    fb->current_index = ready; fb->entry_count = (int)ready->count;
    free(fb->selected);
    fb->selected = NULL;
    fb->selected_count = 0;
    if (fb->callbacks.on_selection && ready->count)
        fb->selected = calloc((ready->count + 7) / 8, 1); /* NULL: selection unavailable */
    rebuild_list(fb);
    if (fb->restore_pending && fb->restore_generation == generation) {
        fb->restore_pending = false;
        if (fb->entry_count > 0) {
            /* Clamped by LVGL if the folder shrank since. */
            lv_obj_update_layout(fb->list);
            lv_obj_scroll_to_y(fb->list, fb->restore_scroll_y, LV_ANIM_OFF);
        }
    }
}

/* The list of storages: every mounted one is a folder row. It is built here,
 * not by the index worker, because it is a handful of rows in memory. */
static void fill_storage_entries(file_browser_t * fb) {
    storage_root_t roots[STORAGE_ROOTS_MAX];
    size_t count = storage_roots_list(roots, STORAGE_ROOTS_MAX);
    for (size_t i = 0; i < count && i < STORAGE_ROOTS_MAX; i++) {
        dir_entry_t * entry = &fb->entries[i];
        memset(entry, 0, sizeof(*entry));
        utf8_truncate_safe(entry->name, storage_root_name(&roots[i], TR("SD card"), TR("USB storage")),
                           sizeof(entry->name));
        entry->is_dir = true;
        fb->entry_count = (int) (i + 1);
    }
}

/* The repair unmounts the card: no listing may hold a directory fd on it. */
static bool listing_blocked_by_repair(const file_browser_t * fb) {
    return !fb->roots_view && sd_repair_in_progress() && file_op_path_in_root(fb->current_dir, fb->sd_dir);
}

static void scan_current_dir(file_browser_t * fb) {
    find_cancel(fb, true);

    free_entries(fb);
    bool blocked = listing_blocked_by_repair(fb);
    pthread_mutex_lock(&index_worker_mu);
    fb->listing_released = blocked; /* the relist after the repair clears it */
    unsigned generation = ++fb->index_request_generation;
    atomic_store(&fb->index_worker_error, false);
    atomic_store(&fb->index_worker_oversized, false);
    atomic_store(&fb->index_worker_cancel, true);
    if (fb->index_worker_result) { file_browser_index_close(fb->index_worker_result); fb->index_worker_result = NULL; }
    if (!fb->roots_view && !blocked && !atomic_load(&fb->index_worker_running) && !index_worker_launch_locked(fb, generation)) {
        atomic_store(&fb->index_worker_error, true);
        fb->index_error_generation = generation;
    }
    pthread_mutex_unlock(&index_worker_mu);
    if (fb->roots_view) {
        fill_storage_entries(fb);
        return;
    }
    fb->entry_count = 0;
    if (fb->index_poll_timer) lv_timer_resume(fb->index_poll_timer);
}

/* A running worker still uses fb (its cancel flag), so it frees fb itself. */
static void browser_delete_cb(lv_event_t *event) {
    file_browser_t * fb = lv_event_get_user_data(event);
    for (file_browser_t ** link = &browsers; *link; link = &(*link)->next) {
        if (*link == fb) { *link = fb->next; break; }
    }
    library_az_index_unregister(fb->screen);
    /* Stop visible callbacks before freeing their browser context. */
    library_thumbnails_forget_list(fb->list);
    compact_list_set_row_decorator(fb->list, NULL, NULL);
    compact_list_set_selection(fb->list, NULL, NULL);
    compact_list_set_items(fb->list, NULL, 0);
    lv_obj_remove_event_cb_with_user_data(fb->screen, browser_screen_unloaded_cb, fb);
    if (fb->index_poll_timer) lv_timer_delete(fb->index_poll_timer);

    gui_popup_teardown(&fb->path_popup);
    find_cancel(fb, true);
    find_clear_mark(fb);
    gui_popup_teardown(&fb->find_popup);

    free(fb->selected);
    pthread_mutex_lock(&index_worker_mu);
    ++fb->index_request_generation;
    atomic_store(&fb->index_worker_cancel, true);
    if (fb->index_worker_result) { file_browser_index_close(fb->index_worker_result); fb->index_worker_result = NULL; }
    if (fb->current_index) { file_browser_index_close(fb->current_index); fb->current_index = NULL; }
    bool worker_frees = atomic_load(&fb->index_worker_running);
    fb->deleted = worker_frees;
    pthread_mutex_unlock(&index_worker_mu);
    if (!worker_frees) free(fb);
}

/* Child path must fit entirely. A truncated join would name a different file. */
static bool join_child_path(char * out, size_t out_size, const char * dir, const char * name) {
    int n = snprintf(out, out_size, "%s/%s", dir, name);
    if (n <= 0 || (size_t) n >= out_size) {
        if (out_size > 0) out[0] = '\0';
        return false;
    }
    return true;
}

/* Builds the playlist from every playable file in the current directory
 * (in the same sorted order they're displayed) and reports which position
 * within that file-only list corresponds to `file_display_index`. */
static void build_playlist_and_select(file_browser_t * fb, int file_display_index) {
    dir_entry_t selected_entry;
    if (!file_index_entry_at(fb->current_index, (unsigned)file_display_index, &selected_entry)) return;
    if (fb->callbacks.on_index_select) {
        unsigned playable = fb->current_index->playable_count;
        unsigned selected = selected_entry.playable_ordinal >= 0 ? (unsigned)selected_entry.playable_ordinal : 0;
        file_browser_index_t *retained = NULL;
        if (file_browser_index_retain(fb->current_index, &retained))
            fb->callbacks.on_index_select(retained, playable, selected);
        return;
    }
    dir_entry_t *all = NULL;
    int all_count = file_index_scan(fb->current_dir, &all, fb->current_index->sort_mode, fb->list_flags & LIST_CUE);
    if (all_count <= 0) { free(all); return; }
    char ** playlist = malloc(sizeof(char *) * (size_t) all_count);
    if (!playlist) { free(all); return; }
    int count = 0;
    int selected = -1;

    unsigned dirs = file_index_directory_count(all, (unsigned)all_count);
    for (int r = 0; r < all_count; r++) {
        unsigned i = file_index_reverse_row((unsigned)all_count, dirs, (unsigned)r, fb->current_index->reverse);
        if (all[i].is_dir || all[i].is_playlist || all[i].is_cue) continue;

        char full_path[PATH_MAX];
        if (!join_child_path(full_path, sizeof(full_path), fb->current_dir, all[i].name)) continue;
        if (strcmp(all[i].name, selected_entry.name) == 0) selected = count;
        playlist[count] = strdup(full_path);
        if (!playlist[count]) { for (int j = 0; j < count; j++) free(playlist[j]); free(playlist); free(all); return; }
        count++;
    }
    free(all);

    if (selected < 0) {
        for (int i = 0; i < count; i++) free(playlist[i]);
        free(playlist);
        return;
    }

    fb->callbacks.on_select(playlist, count, selected);
}

file_browser_sort_mode_t file_browser_get_sort_mode(void) {
    int mode = atomic_load_explicit(&current_sort_mode, memory_order_acquire);
    return mode == FILE_BROWSER_SORT_NEWEST ? FILE_BROWSER_SORT_NEWEST : FILE_BROWSER_SORT_NAME;
}

static void refresh_browser_order(void) {
    last_selected_row = -1;
    /* Ordering changed, so previously saved row and scroll offsets no longer
     * identify the same entries. Keep the current path and restart there. */
    for (file_browser_t * fb = browsers; fb; fb = fb->next) {

        fb->position_depth = 0;
        fb->position_overflow = 0;
        fb->restore_pending = false;
        fb->restore_scroll_y = 0;
        if (fb->listing_released) continue; /* storage left: do not list it again */
        scan_current_dir(fb);
        rebuild_list(fb);
    }
}

void file_browser_set_sort_mode(file_browser_sort_mode_t mode) {
    if (mode != FILE_BROWSER_SORT_NEWEST) mode = FILE_BROWSER_SORT_NAME;
    if (file_browser_get_sort_mode() == mode) return;
    atomic_store_explicit(&current_sort_mode, mode, memory_order_release);
    refresh_browser_order();
}

bool file_browser_get_sort_reverse(void) {
    return atomic_load_explicit(&current_sort_reverse, memory_order_acquire);
}

void file_browser_set_sort_reverse(bool reverse) {
    if (file_browser_get_sort_reverse() == reverse) return;
    atomic_store_explicit(&current_sort_reverse, reverse, memory_order_release);
    refresh_browser_order();
}

bool file_browser_build_playlist_from_m3u(const char * m3u_path, char *** out_playlist, int * out_count) {
    char ** paths = NULL;
    int count = 0;
    *out_playlist = NULL;
    *out_count = 0;
    if (!playlist_files_read(m3u_path, &paths, &count)) return false;
    int kept = 0;
    for (int i = 0; i < count; i++) {
        if (file_browser_is_playable_name(paths[i])) paths[kept++] = paths[i];
        else free(paths[i]);
    }
    if (!kept) { free(paths); return false; }
    *out_playlist = paths;
    *out_count = kept;
    return true;
}

static bool at_root(const file_browser_t * fb) {
    return strlen(fb->current_dir) <= strlen(fb->root_dir);
}

/* With a USB drive mounted the top level is the list of storages. */
static bool storage_list_wanted(const file_browser_t * fb) {
    return fb->callbacks.storage_roots && storage_roots_drive_count() > 0;
}

/* Nothing above: the storage list, or the root when there is no list. */
static bool at_top(const file_browser_t * fb) {
    return fb->roots_view || (at_root(fb) && !storage_list_wanted(fb));
}

static void notify_storage_list(const file_browser_t * fb) {
    if (fb->callbacks.on_storage_list) fb->callbacks.on_storage_list(fb->roots_view);
}

static void set_root_dir(file_browser_t * fb, const char * path, const char * label) {
    fb->roots_view = false;
    notify_storage_list(fb);
    snprintf(fb->root_dir, sizeof(fb->root_dir), "%s", path);
    snprintf(fb->current_dir, sizeof(fb->current_dir), "%s", path);
    snprintf(fb->root_label, sizeof(fb->root_label), "%s", label);
}

/* The SD card opens at home_dir: the SD root unless options.home_subdir names
 * a folder that exists, so a removed card or deleted folder falls back to the
 * SD root while the setting stays. */
static void resolve_home(file_browser_t * fb) {
    snprintf(fb->home_dir, sizeof(fb->home_dir), "%s", fb->sd_dir);
    snprintf(fb->home_label, sizeof(fb->home_label), "SD");
    const char * sub = fb->callbacks.home_subdir ? fb->callbacks.home_subdir() : NULL;
    if (!sub || !*sub) return;
    char path[PATH_MAX];
    struct stat st;
    if (snprintf(path, sizeof(path), "%s/%s", fb->sd_dir, sub) >= (int)sizeof(path) ||
        stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) return;
    const char * name = strrchr(sub, '/');
    name = name ? name + 1 : sub;
    utf8_truncate_safe_bounded(fb->home_label, sizeof(fb->home_label), name, strlen(name));
    memcpy(fb->home_dir, path, strlen(path) + 1);
}

static void enter_home(file_browser_t * fb) {
    set_root_dir(fb, fb->home_dir, fb->home_label);
}

static void enter_storage(file_browser_t * fb, const storage_root_t * root) {
    if (root->removable) set_root_dir(fb, root->path, storage_root_name(root, "", TR("USB storage")));
    else enter_home(fb);
}

static void show_listing_from_top(file_browser_t * fb) {
    fb->position_depth = fb->position_overflow = 0;
    fb->restore_pending = false;
    scan_current_dir(fb);
    rebuild_list(fb);
}

static void show_storage_list(file_browser_t * fb) {
    fb->roots_view = true;
    notify_storage_list(fb);
    fb->current_dir[0] = '\0';
    show_listing_from_top(fb);
}

/* Back to where a fresh browser starts: the storage list while a drive is
 * mounted, otherwise the SD card. */
static void reset_to_home(file_browser_t * fb) {
    resolve_home(fb);
    enter_home(fb);
    if (storage_list_wanted(fb)) {
        show_storage_list(fb);
        return;
    }
    show_listing_from_top(fb);
}

/* Steps current_dir up one level toward root_dir and rebuilds the list.
 * No-op if already at root. */
static void go_up(file_browser_t * fb) {
    char * last_slash = strrchr(fb->current_dir, '/');
    if (last_slash && !at_root(fb)) {
        *last_slash = '\0';
        if (strlen(fb->current_dir) < strlen(fb->root_dir)) {
            memcpy(fb->current_dir, fb->root_dir, sizeof(fb->current_dir));
        }
        bool restore = false;
        if (fb->position_overflow > 0) {
            fb->position_overflow--;
        } else if (fb->position_depth > 0) {
            fb->position_depth--;
            fb->restore_scroll_y = fb->position_stack[fb->position_depth].scroll_y;
            restore = true;
        }
        scan_current_dir(fb);
        fb->restore_pending = restore;
        fb->restore_generation = fb->index_request_generation;
        rebuild_list(fb);
    }
}

bool file_browser_go_up_for_screen(lv_obj_t * screen) {
    for (file_browser_t * fb = browsers; fb; fb = fb->next) {
        if (fb->screen != screen) continue;
        if (fb->find_timer) { find_cancel(fb, false); return true; }
        if (fb->path_popup.popup && !lv_obj_has_flag(fb->path_popup.popup, LV_OBJ_FLAG_HIDDEN)) {
            gui_popup_hide(&fb->path_popup);
            return true;
        }
        if (fb->selecting) { file_browser_set_selecting(fb, false); return true; }
        if (at_top(fb)) return false;
        if (at_root(fb)) show_storage_list(fb);
        else go_up(fb);
        return true;
    }
    return false;
}

static void path_close_cb(lv_event_t * e) {
    file_browser_t * fb = lv_event_get_user_data(e);
    gui_popup_hide(&fb->path_popup);
}

static void path_up_cb(lv_event_t * e) {
    file_browser_t * fb = lv_event_get_user_data(e);
    gui_popup_hide(&fb->path_popup);
    if (at_root(fb)) show_storage_list(fb);
    else go_up(fb);
}

static void path_open_cb(lv_event_t * e) {
    file_browser_t * fb = lv_event_get_user_data(e);
    if (fb->roots_view) return;
    gui_popup_teardown(&fb->path_popup);
    char friendly[FILE_BROWSER_FRIENDLY_PATH_MAX];
    file_browser_friendly_path(fb, friendly, sizeof(friendly));
    build_text_popup(&fb->path_popup, TR("Location"), friendly, path_close_cb, fb);
    if (!at_top(fb))
        add_popup_action_row(fb->path_popup.popup, TR("Up"), accent_lv_color(), path_up_cb, fb);
    add_popup_action_row(fb->path_popup.popup, TR("Cancel"), accent_lv_color(), path_close_cb, fb);
    gui_popup_show(&fb->path_popup);
}

/* Rows are children of the list, whose user data is its browser. */
static file_browser_t * browser_of(lv_event_t * e) {
    return lv_obj_get_user_data(lv_obj_get_parent(lv_event_get_current_target_obj(e)));
}

static void find_clear_mark(file_browser_t * fb) {
    if (fb->find_mark_timer) { lv_timer_delete(fb->find_mark_timer); fb->find_mark_timer = NULL; }
    fb->find_mark_ordinal = -1;
    if (compact_list_is_live(fb->list)) compact_list_refresh_visible(fb->list);
}

static void find_cancel(file_browser_t * fb, bool forget) {
    fb->find_pending_popup = false;
    if (fb->find_timer) { lv_timer_delete(fb->find_timer); fb->find_timer = NULL; }
    gui_popup_hide(&fb->find_popup);
    if (forget) fb->find_query[0] = '\0';
}

static void find_cancel_cb(lv_event_t * e) {
    file_browser_t * fb = lv_event_get_user_data(e);
    find_cancel(fb, false);
}

static void find_mark_expired(lv_timer_t * timer) {
    file_browser_t * fb = lv_timer_get_user_data(timer);
    find_clear_mark(fb);
}

static bool filename_contains(const char * name, const char * query) {
    for (; *name; name++) {
        const char * a = name, * b = query;
        while (*a && *b && file_index_fold_ascii((unsigned char)*a) == file_index_fold_ascii((unsigned char)*b)) { a++; b++; }
        if (!*b) return true;
    }
    return false;
}

static void show_find_match(file_browser_t *fb, unsigned ordinal) {
    bool wrapped = fb->find_wrapped;
    find_cancel(fb, false);
    find_clear_mark(fb);
    fb->find_mark_ordinal = (int)ordinal;
    compact_list_scroll_to_index(fb->list, (int)ordinal);
    compact_list_refresh_visible(fb->list);
    fb->find_mark_timer = lv_timer_create(find_mark_expired, 2500, fb);
    if (wrapped) show_info_toast(TR("Search wrapped"));
}

/* Explicit-submit search: bounded slices over existing index records. The
 * cursor continues after a hit, so Next match does not rescan earlier entries. */
static void find_tick(lv_timer_t * timer) {
    file_browser_t * fb = lv_timer_get_user_data(timer);
    if (fb->find_generation != fb->index_request_generation || !fb->current_index || fb->roots_view) {
        find_cancel(fb, true);
        return;
    }
    /* Text entry invokes its callback before popping. Do not replace popup
     * objects or accept popup input while that navigation still owns focus. */
    if (lv_screen_active() != fb->screen || gui_navigation_transition_in_progress()) return;
    for (unsigned step = 0; step < 16 && fb->find_remaining; step++) {
        unsigned ordinal = fb->find_cursor;
        dir_entry_t entry;
        if (!file_index_entry_at(fb->current_index, ordinal, &entry)) {
            find_cancel(fb, false);
            show_error_toast(TR("Unable to read folder"));
            return;
        }
        fb->find_remaining--;
        fb->find_cursor = (ordinal + 1) % fb->current_index->count;
        if (filename_contains(entry.name, fb->find_query)) {
            show_find_match(fb, ordinal);
            return;
        }
        if (!fb->find_cursor) fb->find_wrapped = true;
    }
    if (!fb->find_remaining) {
        find_cancel(fb, false);
        show_info_toast(TR("No match"));
    } else if (fb->find_pending_popup && lv_tick_elaps(fb->find_started) >= 300) {
        fb->find_pending_popup = false;
        if (!fb->find_popup.popup) {
            build_text_popup(&fb->find_popup, TR("Find"), TR("This may take a while"), find_cancel_cb, fb);
            add_popup_action_row(fb->find_popup.popup, TR("Cancel"), accent_lv_color(), find_cancel_cb, fb);
        }
        gui_popup_show(&fb->find_popup);
    }
}

bool file_browser_has_find(const file_browser_t * fb) { return fb && fb->find_query[0]; }

void file_browser_find(file_browser_t * fb, const char * query) {
    if (!fb || fb->roots_view || !fb->current_index || !fb->current_index->count) {
        show_info_toast(TR("No match"));
        return;
    }
    find_cancel(fb, false);
    find_clear_mark(fb);
    if (query) {
        snprintf(fb->find_query, sizeof(fb->find_query), "%s", query);
        fb->find_cursor = 0;
    }
    if (!fb->find_query[0]) return;
    fb->find_wrapped = !query && fb->find_cursor == 0;
    fb->find_remaining = fb->current_index->count;
    fb->find_generation = fb->index_request_generation;
    fb->find_pending_popup = true;
    fb->find_started = lv_tick_get();
    fb->find_timer = lv_timer_create(find_tick, 10, fb);
    if (!fb->find_timer) find_cancel(fb, false);
}

/* Entries in the folder's index; entry_count is -1 after a read error. */
static unsigned listed_count(const file_browser_t * fb) {
    return fb->current_index ? fb->current_index->count : 0;
}

static bool is_selected(const file_browser_t * fb, unsigned ordinal) {
    return fb->selected && ordinal < listed_count(fb) &&
           ((fb->selected[ordinal / 8] >> (ordinal % 8)) & 1u);
}

static void set_selected(file_browser_t * fb, unsigned ordinal, bool on) {
    if (!fb->selected || ordinal >= listed_count(fb) || is_selected(fb, ordinal) == on) return;
    fb->selected[ordinal / 8] ^= (uint8_t) (1u << (ordinal % 8));
    if (on) fb->selected_count++;
    else fb->selected_count--;
}

static bool selection_available(const file_browser_t * fb) {
    if (!fb || !fb->selected || !fb->current_index || fb->roots_view) return false;
    return fb->callbacks.select_songs_only
        ? fb->current_index->playable_count > 0
        : fb->current_index->count > 0;
}

static bool entry_selectable(const file_browser_t * fb, const dir_entry_t * entry) {
    return !fb->callbacks.select_songs_only || file_index_row_playable(entry);
}

static void enter_child_directory(file_browser_t *fb, const char *path) {
    snprintf(fb->current_dir, sizeof(fb->current_dir), "%s", path);
    if (fb->position_depth < FILE_BROWSER_POSITION_STACK) {

        fb->position_stack[fb->position_depth].scroll_y = lv_obj_get_scroll_y(fb->list);
        fb->position_depth++;
    } else {
        fb->position_overflow++;
    }
    fb->restore_pending = false;

    scan_current_dir(fb);
    rebuild_list(fb);
}

static void entry_click(file_browser_t *fb, int index) {
    if (fb->roots_view) {
        storage_root_t roots[STORAGE_ROOTS_MAX];
        size_t count = storage_roots_list(roots, STORAGE_ROOTS_MAX);
        if (index < 0 || (size_t) index >= count) return;
        enter_storage(fb, &roots[index]);
        show_listing_from_top(fb);
        return;
    }
    dir_entry_t clicked;
    if (!file_index_entry_at(fb->current_index, (unsigned)index, &clicked)) return;

    if (fb->selecting) {
        if (!entry_selectable(fb, &clicked)) return;
        set_selected(fb, (unsigned) index, !is_selected(fb, (unsigned) index));
        compact_list_refresh_item(fb->list, index);
        notify_selection(fb);
        return;
    }

    char path[PATH_MAX];
    if (!join_child_path(path, sizeof(path), fb->current_dir, clicked.name)) return;
    if (clicked.is_dir) {
        enter_child_directory(fb, path);
    } else if (fb->callbacks.on_pick_file) {
        fb->callbacks.on_pick_file(path);
    } else if (clicked.is_playlist) {
        char ** playlist;
        int count;
        if (file_browser_build_playlist_from_m3u(path, &playlist, &count)) {
            snprintf(last_selected_dir, sizeof(last_selected_dir), "%s", fb->current_dir);
            last_selected_row = index;
            fb->callbacks.on_select(playlist, count, 0);
        }
    } else if (clicked.is_cue) {
        snprintf(last_selected_dir, sizeof(last_selected_dir), "%s", fb->current_dir);
        last_selected_row = index;
        fb->callbacks.on_cue_select(path);
    } else if (clicked.is_other) {
        fb->callbacks.on_open_other(path);
    } else {
        snprintf(last_selected_dir, sizeof(last_selected_dir), "%s", fb->current_dir);
        last_selected_row = index;
        if (fb->callbacks.on_cue_select) {
            cue_sheet_t sheet = {0};
            bool embedded = cue_parse_embedded(path, &sheet);
            cue_sheet_free(&sheet);
            if (embedded) {
                fb->callbacks.on_cue_select(path);
                return;
            }
        }
        build_playlist_and_select(fb, index);
    }
}

/* A long press opens the caller's action menu when configured; otherwise it
 * starts selection mode (used by More > File Manager). */
static void entry_long_press(file_browser_t *fb, int index) {
    if (fb->selecting || fb->roots_view || index < 0) return;
    unsigned ordinal = (unsigned)index;
    dir_entry_t entry;
    if (!file_index_entry_at(fb->current_index, ordinal, &entry)) return;
    if (fb->callbacks.on_long_press) {
        if (!entry.is_dir && !file_index_row_playable(&entry)) return;
        char path[PATH_MAX];
        if (!join_child_path(path, sizeof(path), fb->current_dir, entry.name)) return;
        lv_indev_wait_release(lv_indev_active());
        fb->callbacks.on_long_press(path, entry.is_dir);
        return;
    }
    if (!fb->callbacks.on_selection) return;
    if (!selection_available(fb) || !entry_selectable(fb, &entry)) return;
    set_selected(fb, ordinal, true);
    fb->selecting = true;
    /* Consume the release that follows the selection-mode transition. */
    lv_indev_wait_release(lv_indev_active());
    find_clear_mark(fb);
    notify_selection(fb);
}

/* A single touch-list row, shared geometry/style with every other row list
 * in the app (LIST_ROW_* in screen_builders.h). `icon_src` is NULL for a
 * plain file (just an indented label); directories and playlists each get
 * their own real icon. */
/* Breeze glyphs come pre-tinted in the current text color. */
static const char * resolve_file_row_icon(const char * stock) {
    char breeze[96];
    bool use_breeze = breeze_row_icon(stock, breeze, sizeof(breeze));
    return use_breeze ? text_glyph_asset(breeze) : asset_path(stock);
}

static lv_obj_t * add_file_row(file_browser_t * fb, const char * label_text, const char * icon_src,
                               lv_event_cb_t cb, void * user_data) {
    lv_obj_t * row = lv_obj_create(fb->state_list);
    /* Files uses the same font-aware ordinary row height as other native
     * lists, including the music browser, as a minimum. */
    lv_obj_add_style(row, &native_row_min_style, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_add_style(row, &pill_row_bg_style, 0);
    lv_obj_add_style(row, &list_row_pressed_style, LV_STATE_PRESSED);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    /* Label x is measured from the row's content box, which starts inside the
     * border and padding, so both come off the width or the text would reach
     * the right edge. The usual right margin is the pill rows' (screen_builders_menus.c),
     * measured from the row edge. Selection-capable folder listings always
     * reserve the box and gap, so entering selection never reflows names. */
    const int32_t border = lv_obj_get_style_border_width(row, LV_PART_MAIN);
    const int32_t pad_right = lv_obj_get_style_pad_right(row, LV_PART_MAIN);
    const bool has_icon = icon_src != NULL;
    const int32_t label_x = has_icon ? LIST_ROW_LABEL_WITH_ICON_INSET : LIST_ROW_LABEL_INSET;
    const bool reserve_selection = fb->callbacks.on_selection && !fb->roots_view;
    const int32_t right_space = reserve_selection
        ? LV_MAX(LIST_ROW_CHEVRON_RESERVE, border + pad_right + GUI_TEXT_INSET + BOARD_SCALE_PX(24) + BOARD_SCALE_PX(8))
        : (has_icon ? BOARD_SCALE_PX(24) : LIST_ROW_LABEL_INSET);
    const int32_t label_w = ui_row_label_width(row, LIST_ROW_WIDTH_WIDE, label_x, right_space);

    lv_obj_t * label = lv_label_create(row);
    lv_obj_add_style(label, &style_theme_text_primary, 0);
    lv_obj_set_style_text_font(label, &LIST_ROW_FONT, 0);
    lv_obj_set_width(label, label_w);
    lv_label_set_text(label, label_text);

    lv_obj_t * icon = NULL;
    if (has_icon) {
        icon = scaled_icon_create(row, icon_src, LIST_ROW_ICON_SIZE,
                                  LIST_ROW_ICON_SIZE, false, NULL);
    }
    const bool tall = ui_row_fit_label_bounded(row, label, &LIST_ROW_FONT,
        LIST_ROW_WIDTH_WIDE, label_x, label_w, 3);
    if (!tall) {
        /* Glyph lines up with the category menus' row icons. */
        if (icon) lv_obj_align(icon, LV_ALIGN_LEFT_MID, LIST_ROW_ICON_INSET, 0);
    } else if (icon) {
        const int32_t row_h = ui_list_row_height();
        const int32_t pad_ver = lv_obj_get_style_pad_top(row, LV_PART_MAIN);
        /* Align the shared slot to the first line's minimum-height cell.
         * No extra container is needed, and the slot cannot size the row. */
        lv_obj_add_flag(icon, LV_OBJ_FLAG_FLOATING);
        lv_obj_align(icon, LV_ALIGN_TOP_LEFT, LIST_ROW_ICON_INSET,
                     (row_h - LIST_ROW_ICON_SIZE) / 2 - pad_ver - border);
    }
    if (cb) {
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, cb, LV_EVENT_CLICKED, user_data);
    }
    return row;
}

static void recovery_retry_cb(lv_event_t * e) { file_browser_refresh(browser_of(e)); }
static void recovery_up_cb(lv_event_t * e) {
    file_browser_t * fb = browser_of(e);
    if (at_root(fb)) show_storage_list(fb); else go_up(fb);
}
static void recovery_hidden_cb(lv_event_t * e) { file_browser_set_show_hidden(browser_of(e), true); }
static void recovery_new_cb(lv_event_t * e) {
    file_browser_t * fb = browser_of(e);
    if (fb->callbacks.on_new_folder) fb->callbacks.on_new_folder();
}

/* Compact callbacks name the active screen just like the shared A-Z callbacks;
 * each browser still owns its own provider, selection and navigation state. */
static file_browser_t * active_browser(void) {
    for (file_browser_t *fb = browsers; fb; fb = fb->next)
        if (fb->screen == lv_screen_active()) return fb;
    return NULL;
}

static void compact_entry_click(int index) {
    file_browser_t *fb = active_browser();
    if (fb) entry_click(fb, index);
}

static void compact_entry_long_press(int index) {
    file_browser_t *fb = active_browser();
    if (fb) entry_long_press(fb, index);
}

static void storage_click_cb(lv_event_t *e) {
    entry_click(browser_of(e), (int)(intptr_t)lv_event_get_user_data(e));
}

static void retain_provider(void *ctx) {
    file_browser_index_t *index = ctx;
    atomic_fetch_add(&index->refs, 1);
}

static void release_provider(void *ctx) { file_browser_index_close(ctx); }

#ifndef FILE_BROWSER_NO_ROW_ICONS
/* The covers of one page: its playable files are looked up in the library together. */
typedef struct {
    char (*paths)[sizeof(((song_row_t *) 0)->path)];
    const char **path_ptrs;
    int *rows;
    song_row_t *found;
    int count;
} cover_batch_t;

static void cover_batch_close(cover_batch_t *batch) {
    free(batch->paths); free(batch->path_ptrs); free(batch->rows); free(batch->found);
    *batch = (cover_batch_t) {0};
}

static bool cover_batch_open(cover_batch_t *batch, int capacity) {
    *batch = (cover_batch_t) {0};
    batch->paths = calloc((size_t)capacity, sizeof(*batch->paths));
    batch->path_ptrs = calloc((size_t)capacity, sizeof(*batch->path_ptrs));
    batch->rows = calloc((size_t)capacity, sizeof(*batch->rows));
    batch->found = calloc((size_t)capacity, sizeof(*batch->found));
    if (batch->paths && batch->path_ptrs && batch->rows && batch->found) return true;
    cover_batch_close(batch);
    return false;
}

static void cover_batch_add(cover_batch_t *batch, int row, const char *directory, const char *name) {
    char *path = batch->paths[batch->count];
    if (snprintf(path, sizeof(batch->paths[0]), "%s/%s", directory, name) >= (int)sizeof(batch->paths[0])) return;
    batch->path_ptrs[batch->count] = path;
    batch->rows[batch->count++] = row;
}

/* A library file takes its song's cover key and the song id as the row identity, so the cover is
 * shared with the library lists. Any other file is keyed by its folder like an untagged song, and
 * its identity is negative (its own position), which tells the decorator it has no song id. */
static void cover_batch_apply(cover_batch_t *batch, int offset, compact_list_page_row_t rows[]) {
    if (!batch->count) return;
    /* Never wait for a scan: a busy database leaves every file keyed by its folder. */
    (void)metadata_db_try_get_songs_by_paths(batch->path_ptrs, batch->count, batch->found);
    for (int i = 0; i < batch->count; i++) {
        compact_list_page_row_t *row = &rows[batch->rows[i]];
        if (batch->found[i].id > 0) {
            row->identity = batch->found[i].id;
            row->artwork_key = song_album_thumbnail_key(&batch->found[i]);
            continue;
        }
        song_row_t file = { .id = 0 };
        snprintf(file.path, sizeof(file.path), "%s", batch->path_ptrs[i]);
        row->identity = -(int64_t)(offset + batch->rows[i]) - 1;
        row->artwork_key = song_album_thumbnail_key(&file);
    }
}
#endif

static int fetch_entries(void *ctx, int offset, int count, compact_list_page_row_t rows[]) {
    const file_browser_index_t *index = ctx;
    int n = 0;
#ifndef FILE_BROWSER_NO_ROW_ICONS
    cover_batch_t covers;
    bool covering = cover_batch_open(&covers, count);
#endif
    for (; n < count; n++) {
        dir_entry_t entry;
        if (!file_index_entry_at(index, (unsigned)(offset + n), &entry)) break;
        compact_list_page_row_t *row = &rows[n];
        snprintf(row->label, sizeof(row->label), "%s", entry.name);
        /* A filename's control characters must not become a subtitle. Details
         * and all file operations still use the unmodified index name. */
        for (char *c = row->label; *c; c++)
            if (*c == '\n' || *c == '\r' || *c == '\t') *c = ' ';
        row->identity = offset + n;
        row->aux_key = entry.is_dir ? 1 : (entry.is_playlist || entry.is_cue) ? 2 : entry.is_other ? 3 : 4;
#ifndef FILE_BROWSER_NO_ROW_ICONS
        if (covering && row->aux_key == 4) cover_batch_add(&covers, n, index->directory, entry.name);
#endif
        if (!entry.is_dir) {
            char extension[256] = "", size[64] = "";
            const char *dot = strrchr(entry.name, '.');
            if (dot) {
                size_t i = 0;
                for (dot++; *dot && i + 1 < sizeof(extension); dot++)
                    extension[i++] = (char)toupper((unsigned char)*dot);
                extension[i] = '\0';
            }
            if (entry.size_known) ui_format_file_size((uint64_t)entry.size, size, sizeof(size));
            snprintf(row->subtitle, sizeof(row->subtitle), "%.180s%s%.64s",
                     extension, extension[0] && size[0] ? " · " : "", size);
        }
    }
#ifndef FILE_BROWSER_NO_ROW_ICONS
    if (covering) {
        cover_batch_apply(&covers, offset, rows);
        cover_batch_close(&covers);
    }
#endif
    return n;
}

static int selection_state(int index, void *ctx) {
    file_browser_t *fb = ctx;
    if (!fb->selecting || index < 0) return -1;
    if (fb->callbacks.select_songs_only) {
        uint64_t kind;
        if (!compact_list_cached_aux_key(fb->list, index, &kind) || kind != 4) return -1;
    }
    return (int)is_selected(fb, (unsigned)index);
}

#ifndef FILE_BROWSER_NO_ROW_ICONS
/* Resolve the handful of glyph assets once per theme, never per index row. */
static const char *entry_icon(file_browser_t *fb, unsigned kind) {
    lv_style_value_t text;
    lv_color_t color = lv_style_get_prop(&style_theme_text_primary, LV_STYLE_TEXT_COLOR, &text) ==
                       LV_STYLE_RES_FOUND ? text.color : lv_color_white();
    uint32_t epoch = assets_path_cache_epoch();
    if (!fb->icons_ready || fb->icon_epoch != epoch || !lv_color_eq(fb->icon_text, color)) {
        fb->icons[1] = resolve_file_row_icon("touch_list/list_folder.png");
        fb->icons[2] = resolve_file_row_icon("sub_back/btn_playlist.png");
        fb->icons[3] = LV_SYMBOL_FILE;
        char breeze[96];
        fb->icons[4] = breeze_row_icon("touch_list/list_song.png", breeze, sizeof(breeze))
            ? text_glyph_asset(breeze) : LV_SYMBOL_AUDIO;
        fb->icon_epoch = epoch;
        fb->icon_text = color;
        fb->icons_ready = true;
    }
    return kind < 5 ? fb->icons[kind] : NULL;
}
#endif

static void decorate_find_mark(const file_browser_t *fb, lv_obj_t *row, int index) {
    /* Decorators run again for every visible row whenever a cover lands: write only changes. */
    int32_t width = index == fb->find_mark_ordinal ? BOARD_SCALE_PX_MIN(2, 1) : 0;
    if (width) lv_obj_set_style_outline_color(row, accent_lv_color(), 0);
    if (!lv_idem_local_is(row, LV_STYLE_OUTLINE_WIDTH, width)) lv_obj_set_style_outline_width(row, width, 0);
}

#ifndef FILE_BROWSER_NO_ROW_ICONS
/* The file at a row, asked for only when its cover has to be decoded. */
static bool entry_path(void *ctx, int index, char *out, size_t size) {
    const file_browser_t *fb = ctx;
    return file_browser_index_path_at(fb->current_index, (unsigned)index, out, size);
}
#endif

static void decorate_entry(lv_obj_t *list, lv_obj_t *row, lv_obj_t *image, int index,
                          int slot, int64_t identity, uint64_t artwork_key,
                          const char *artwork_name, void *ctx) {
    (void)slot; (void)artwork_name;
    file_browser_t *fb = ctx;
    compact_list_page_row_t cached;
    const char *src = NULL;
#ifndef FILE_BROWSER_NO_ROW_ICONS
    /* Only playable files carry a cover key; a negative identity is a file outside the library. */
    if (artwork_key) {
        library_thumbnails_decorate_file_row(list, row, image, index, identity > 0 ? identity : 0,
                                             artwork_key, entry_path, fb);
        decorate_find_mark(fb, row, index);
        return;
    }
    if (compact_list_copy_cached_row(list, index, &cached)) {
        src = entry_icon(fb, (unsigned)cached.aux_key);
    }
#else
    (void)cached; (void)identity; (void)artwork_key;
#endif
    lv_idem_image_set_src(image, src);
    if (src) {
        lv_idem_set_hidden(image, false);
        int32_t width = lv_image_get_src_width(image);
        bool symbol = lv_image_src_get_type(src) == LV_IMAGE_SRC_SYMBOL;
        /* LVGL draws symbols at font size. Center them in the same icon slot;
         * the decorator image's user data is its supported alignment offset. */
        /* Beside song covers, the icon sits centred in the cover column and the name lines up
         * with the song titles. */
        bool cover_column = fb->current_index && fb->current_index->playable_count > 0;
        int32_t shift = cover_column ? (BOARD_LIBRARY_THUMB_PX - LIST_ROW_ICON_SIZE) / 2 : 0;
        lv_obj_set_user_data(image, (void *)(intptr_t)((symbol ? (width - LIST_ROW_ICON_SIZE) / 2 : 0) - shift));
        if (width > 0) lv_idem_image_set_scale(image, symbol ? LV_SCALE_NONE :
            (uint32_t)LIST_ROW_ICON_SIZE * LV_SCALE_NONE / width);
        lv_idem_set_pad_left(row, cover_column ? BOARD_LIBRARY_THUMB_TEXT_X : LIST_ROW_LABEL_WITH_ICON_INSET);
    } else {
        lv_idem_set_hidden(image, true);
        lv_idem_set_pad_left(row, LIST_ROW_LABEL_INSET);
    }
    decorate_find_mark(fb, row, index);
}

static void browser_az_table(int jump[27]) {
    file_browser_t *fb = active_browser();
    for (int i = 0; i < 27; i++)
        jump[i] = fb && fb->current_index ? fb->current_index->az_jump[i] : -1;
}

static bool browser_az_allowed(void) {
    file_browser_t *fb = active_browser();
    return fb && !fb->roots_view && fb->current_index && fb->entry_count > 0;
}

static void rebuild_list(file_browser_t * fb) {
    find_clear_mark(fb);
    compact_list_set_items(fb->list, NULL, 0);
    lv_obj_clean(fb->state_list);
    lv_obj_add_flag(fb->list, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(fb->state_list, LV_OBJ_FLAG_HIDDEN);
    set_path_label(fb);

    if (fb->entry_count < 0) {
        bool oversized = atomic_load(&fb->index_worker_oversized);
        build_list_message(fb->state_list, oversized
            ? TR("Folder too large to index (tap Back)")
            : TR("Unable to read folder"), NULL);
        if (!oversized) add_file_row(fb, TR("Retry"), NULL, recovery_retry_cb, NULL);
        if (!at_top(fb)) add_file_row(fb, TR("Up"), NULL, recovery_up_cb, NULL);
        return;
    }

    if (fb->entry_count == 0) {
        /* No index yet: the worker is still reading the folder, so don't
         * claim it is empty (issue #190). index_poll_cb rebuilds on arrival. */
        if (!fb->current_index && !fb->listing_released)
            build_list_message(fb->state_list, TR("Loading..."), NULL);
        else if (fb->list_flags & LIST_ALL_FILES) {
            build_list_message(fb->state_list, TR("This folder is empty"), NULL);
            if (fb->callbacks.on_new_folder && !fb->roots_view)
                add_file_row(fb, TR("New folder"), NULL, recovery_new_cb, NULL);
            if (!(fb->list_flags & LIST_HIDDEN))
                add_file_row(fb, TR("Show hidden files"), NULL, recovery_hidden_cb, NULL);
            if (!at_top(fb)) add_file_row(fb, TR("Up"), NULL, recovery_up_cb, NULL);
        }
        else
            build_list_message(fb->state_list,
                               !at_root(fb)
                                   ? TR("No playable files here")
                                   : TR("No playable audio files found"),
                               TR("Open a folder containing supported audio files."));
        return;
    }

    if (fb->roots_view) {
        const char *folder = resolve_file_row_icon("touch_list/list_folder.png");
        for (int i = 0; i < fb->entry_count; i++)
            add_file_row(fb, fb->entries[i].name, folder, storage_click_cb,
                         (void *)(intptr_t)i);
        return;
    }
    lv_obj_add_flag(fb->state_list, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(fb->list, LV_OBJ_FLAG_HIDDEN);
    library_az_index_set_reverse(fb->screen, fb->current_index->reverse);
    library_thumbnails_group_rows_rebuilt(fb->list);
    compact_list_set_paged_provider(fb->list, fetch_entries, fb->current_index, fb->entry_count);
}

static void build_browser_path_label(file_browser_t *fb) {
    fb->path_label = lv_label_create(fb->screen);
    lv_obj_add_flag(fb->path_label, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(fb->path_label, BOARD_SCALE_PX(4));
    lv_obj_add_event_cb(fb->path_label, path_open_cb, LV_EVENT_CLICKED, fb);
    lv_obj_add_style(fb->path_label, &style_theme_text_muted, 0);
    lv_obj_set_width(fb->path_label, lv_display_get_horizontal_resolution(lv_display_get_default()) -
                                     BOARD_SCALE_PX(68));
    lv_label_set_long_mode(fb->path_label, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(fb->path_label, gui_theme_font(GUI_FONT_ROLE_SUBTEXT), 0);
    lv_obj_set_height(fb->path_label, lv_font_get_line_height(gui_theme_font(GUI_FONT_ROLE_SUBTEXT)));
    lv_obj_align(fb->path_label, LV_ALIGN_TOP_LEFT, BOARD_SCALE_PX(34),
                 STATUS_BAR_CLEARANCE + TITLE_ROW_HEIGHT + BOARD_SCALE_PX(4));
    set_path_label(fb);
}

static void build_browser_lists(file_browser_t *fb) {
    /* Plain flex-column container, not lv_list -- rows are hand-built pill
     * shapes (add_file_row), not lv_list's own button/text item API. */
    lv_obj_t * list = lv_obj_create(fb->screen);
    fb->state_list = list;
    lv_obj_set_user_data(list, fb);
    lv_obj_set_size(list, lv_pct(100),
                    lv_display_get_vertical_resolution(lv_display_get_default()) - STATUS_BAR_CLEARANCE -
                        TITLE_ROW_HEIGHT - (lv_font_get_line_height(gui_theme_font(GUI_FONT_ROLE_SUBTEXT)) +
                        BOARD_SCALE_PX(10)) - HOME_INDICATOR_CONTENT_INSET);
    lv_obj_align(list, LV_ALIGN_BOTTOM_MID, 0, -HOME_INDICATOR_CONTENT_INSET);
    lv_obj_set_style_bg_opa(list, 0, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    /* Vertical-only scrolling so horizontal back-swipe gestures can escalate
     * to LV_EVENT_GESTURE instead of being consumed as scroll events. */
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    screen_builders_configure_scrollbar(list);
    /* Clear default theme padding so rows center properly without edge clipping. */
    lv_obj_set_style_pad_all(list, 0, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_gap(list, GUI_ROW_GAP, 0);
    lv_obj_set_style_pad_top(list, GUI_ROW_GAP, 0);
    lv_obj_set_style_pad_bottom(list, BOARD_SCALE_PX(8), 0);
    /* Rows follow the live display width. The single column track is centered
     * too: with START it sat at the left edge, leaving both side margins on
     * the right. */
    lv_obj_set_flex_align(list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_update_layout(list);
    fb->list_full_height = lv_obj_get_height(list);
    fb->list = build_compact_list_widget(fb->screen, NULL, 0, compact_entry_click,
        (fb->callbacks.on_selection || fb->callbacks.on_long_press) ? compact_entry_long_press : NULL,
        LIST_ROW_WIDTH, false, NULL);
    lv_obj_set_size(fb->list, lv_pct(100), fb->list_full_height);
    lv_obj_align(fb->list, LV_ALIGN_BOTTOM_MID, 0, -HOME_INDICATOR_CONTENT_INSET);
    compact_list_set_row_height(fb->list, MUSIC_LIST_ROW_HEIGHT);
    compact_list_set_title_ellipsis(fb->list, true);
    compact_list_set_alternate_rows(fb->list, true);
    compact_list_set_empty_heading(fb->list, "");
    compact_list_set_provider_lifetime(fb->list, retain_provider, release_provider);
    compact_list_set_row_decorator(fb->list, decorate_entry, fb);
    library_thumbnails_bind_list(fb->screen, fb->list, LIBRARY_THUMB_LIST_FILE_BROWSER);
    if (fb->callbacks.on_selection) compact_list_set_selection(fb->list, selection_state, fb);
    library_az_index_register_table(fb->screen, fb->list, browser_az_table, browser_az_allowed);
}

file_browser_t * file_browser_create(lv_obj_t * parent, const char * root,
                                     const file_browser_options_t * options) {
    file_browser_t * fb = calloc(1, sizeof(*fb));
    if (!fb) return NULL;
    fb->screen = parent;
    fb->find_mark_ordinal = -1;
    fb->callbacks = *options;
    fb->list_flags = ((options->on_cue_select || options->on_pick_file) ? LIST_CUE : 0u) |
                     ((options->on_open_other || options->on_pick_file) ? LIST_ALL_FILES : 0u);
    snprintf(fb->sd_dir, sizeof(fb->sd_dir), "%s", root);
    resolve_home(fb);
    enter_home(fb);
    if (storage_list_wanted(fb)) {
        fb->roots_view = true;
        notify_storage_list(fb);
        fb->current_dir[0] = '\0';
    }
    fb->next = browsers;
    browsers = fb;
    lv_obj_add_event_cb(parent, browser_delete_cb, LV_EVENT_DELETE, fb);
    lv_obj_add_event_cb(parent, browser_screen_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, fb);

    build_browser_path_label(fb);

    build_browser_lists(fb);

    fb->index_poll_timer = lv_timer_create(index_poll_cb, 100, fb);
    scan_current_dir(fb);
    rebuild_list(fb);
    return fb;
}

/* Resets each browser to root and refreshes the directory listing on SD card
 * hotplug events (mount/unmount) to avoid displaying stale or removed files. */
void file_browser_reset_to_root(void) {
    for (file_browser_t * fb = browsers; fb; fb = fb->next) reset_to_home(fb);
}

/* The Files root setting changed: reopen every browser that follows it at its new home. */
void file_browser_home_changed(void) {
    for (file_browser_t * fb = browsers; fb; fb = fb->next) {
        if (!fb->callbacks.home_subdir) continue;
        resolve_home(fb);
        enter_home(fb);
        show_listing_from_top(fb);
    }
}

const char * file_browser_home_dir(const file_browser_t * fb) {
    return fb->home_dir;
}

/* The card is gone or about to be unmounted: close every listing handle on it
 * (also for browsers whose screen is not showing) and list nothing until the
 * next reset or navigation, so no new handle is opened on the dying mount. */
void file_browser_release_storage(void) {
    for (file_browser_t * fb = browsers; fb; fb = fb->next) {
        if (storage_list_wanted(fb)) { reset_to_home(fb); continue; }
        enter_home(fb);

        fb->position_depth = fb->position_overflow = 0;
        fb->restore_pending = false;

        free_entries(fb);
        pthread_mutex_lock(&index_worker_mu);
        fb->listing_released = true;
        ++fb->index_request_generation;
        atomic_store(&fb->index_worker_cancel, true);
        if (fb->index_worker_result) { file_browser_index_close(fb->index_worker_result); fb->index_worker_result = NULL; }
        pthread_mutex_unlock(&index_worker_mu);
        rebuild_list(fb);
        if (fb->index_poll_timer) lv_timer_resume(fb->index_poll_timer);
    }
}

void file_browser_storage_changed(void) {
    storage_root_t roots[STORAGE_ROOTS_MAX];
    size_t count = storage_roots_list(roots, STORAGE_ROOTS_MAX);
    for (file_browser_t * fb = browsers; fb; fb = fb->next) {
        if (!fb->callbacks.storage_roots) continue;
        bool in_home = strcmp(fb->root_dir, fb->home_dir) == 0;
        if (fb->roots_view && count > 1) show_storage_list(fb); /* the names or the set changed */
        else if (fb->roots_view || !storage_roots_find_path(roots, count, fb->root_dir, NULL)) reset_to_home(fb);
        else if (in_home && count > 1 && at_root(fb)) show_storage_list(fb);
    }
}

bool file_browser_at_storage_list(const file_browser_t * fb) {
    return fb && fb->roots_view;
}

void file_browser_refresh(file_browser_t * fb) {
    if (fb->listing_released) return; /* storage left: only a reset or navigation lists again */

    int32_t scroll_y = lv_obj_get_scroll_y(fb->list);
    scan_current_dir(fb);

    fb->restore_pending = true;
    fb->restore_scroll_y = scroll_y;
    fb->restore_generation = fb->index_request_generation;
    rebuild_list(fb);
}

bool file_browser_open_dir(file_browser_t * fb, const char * dir) {
    storage_root_t storage[STORAGE_ROOTS_MAX];
    size_t storage_index = 0;
    const char * root = fb->root_dir;
    if (fb->callbacks.storage_roots) {
        size_t count = storage_roots_list(storage, STORAGE_ROOTS_MAX);
        if (!storage_roots_find_path(storage, count, dir, &storage_index)) return false;
        root = storage[storage_index].path;
    }
    size_t root_len = strlen(root);
    size_t len = strlen(dir);
    while (len > root_len && dir[len - 1] == '/') len--;
    struct stat st;
    char path[PATH_MAX];
    if (len >= sizeof(path)) return false;
    memcpy(path, dir, len);
    path[len] = '\0';
    if (!file_op_path_in_root(path, root) || stat(path, &st) != 0 || !S_ISDIR(st.st_mode))
        return false;
    if (fb->callbacks.storage_roots) enter_storage(fb, &storage[storage_index]);
    memcpy(fb->current_dir, path, len + 1);
    show_listing_from_top(fb);
    return true;
}

void file_browser_refresh_all(void) {
    for (file_browser_t * fb = browsers; fb; fb = fb->next) file_browser_refresh(fb);
}

const char * file_browser_current_dir(const file_browser_t * fb) {
    return fb->current_dir;
}

void file_browser_set_show_hidden(file_browser_t * fb, bool show) {
    if (show == file_browser_shows_hidden(fb)) return;
    fb->list_flags ^= LIST_HIDDEN;
    file_browser_refresh(fb);
}

bool file_browser_shows_hidden(const file_browser_t * fb) {
    return fb->list_flags & LIST_HIDDEN;
}

bool file_browser_is_selecting(const file_browser_t * fb) {
    return fb && fb->selecting;
}

void file_browser_set_selecting(file_browser_t * fb, bool selecting) {
    if (!fb) return;
    if (selecting && !selection_available(fb)) selecting = false;
    if (!selecting && fb->selected) {
        memset(fb->selected, 0, ((size_t) listed_count(fb) + 7) / 8);
        fb->selected_count = 0;
    }
    if (fb->selecting == selecting) return;
    fb->selecting = selecting;
    find_clear_mark(fb);
    notify_selection(fb);
}

void file_browser_select_all(file_browser_t * fb) {
    if (!selection_available(fb)) return;
    unsigned count = listed_count(fb);
    if (fb->callbacks.select_songs_only) {
        unsigned start = fb->current_index->directory_count;
        /* Directories sit first in the index; if all remaining entries are playable, skip disk reads. */
        if (fb->current_index->playable_count == count - start) {
            for (unsigned i = start; i < count; i++) set_selected(fb, i, true);
        } else {
            for (unsigned i = start; i < count; i++) {
                dir_entry_t entry;
                if (file_index_entry_at(fb->current_index, i, &entry) && file_index_row_playable(&entry))
                    set_selected(fb, i, true);
            }
        }
    } else {
        for (unsigned i = 0; i < count; i++) set_selected(fb, i, true);
    }
    fb->selecting = true;
    find_clear_mark(fb);
    notify_selection(fb);
}

unsigned file_browser_selected_count(const file_browser_t * fb) {
    return fb ? fb->selected_count : 0;
}

bool file_browser_selected_paths(const file_browser_t * fb, char *** out_paths, int * out_count) {
    *out_paths = NULL;
    *out_count = 0;
    if (!fb || !fb->selected_count) return false;
    char ** paths = calloc(fb->selected_count, sizeof(*paths));
    if (!paths) return false;
    int count = 0;
    for (unsigned i = 0; i < listed_count(fb) && count < (int) fb->selected_count; i++) {
        if (!is_selected(fb, i)) continue;
        char path[PATH_MAX];
        if (!file_browser_index_path_at(fb->current_index, i, path, sizeof(path)) ||
            !(paths[count] = strdup(path))) {
            for (int j = 0; j < count; j++) free(paths[j]);
            free(paths);
            return false;
        }
        count++;
    }
    *out_paths = paths;
    *out_count = count;
    return true;
}

const char * file_browser_get_last_selected_dir(void) {
    return last_selected_dir;
}

int file_browser_get_last_selected_row(void) {
    return last_selected_row;
}

bool file_browser_open_lazy_directory(const char *track_path, file_browser_index_t **out_index,
                                      unsigned *out_playable, unsigned *out_selected) {
    if (out_index) *out_index = NULL;
    if (out_playable) *out_playable = 0;
    if (out_selected) *out_selected = 0;
    if (!track_path || !out_index || !out_playable || !out_selected) return false;
    const char *slash = strrchr(track_path, '/');
    if (!slash || slash == track_path) return false;
    char dir_path[PATH_MAX];
    size_t dir_len = (size_t) (slash - track_path);
    if (dir_len >= sizeof(dir_path)) return false;
    memcpy(dir_path, track_path, dir_len);
    dir_path[dir_len] = '\0';
    file_browser_index_t *index = NULL;
    unsigned count = 0;
    if (!file_browser_index_open(dir_path, &index, &count)) return false;
    unsigned playable = file_browser_index_playable_count(index);
    for (unsigned i = 0; i < playable; i++) {
        char path[PATH_MAX];
        if (!file_browser_index_playable_path_at(index, i, path, sizeof(path))) {
            file_browser_index_close(index);
            return false;
        }
        if (strcmp(path, track_path) == 0) {
            *out_index = index;
            *out_playable = playable;
            *out_selected = i;
            return true;
        }
    }
    file_browser_index_close(index);
    return false;
}

bool file_browser_selected_details(const file_browser_t * fb, file_browser_details_t * details) {
    if (!fb || !details || fb->selected_count != 1 || !fb->current_index) return false;
    for (unsigned i = 0; i < fb->current_index->count; i++) {
        if (!is_selected(fb, i)) continue;
        dir_entry_t entry;
        if (!file_index_entry_at(fb->current_index, i, &entry)) return false;
        *details = (file_browser_details_t) {
            .is_dir = entry.is_dir, .size_known = entry.size_known,
            .mtime_known = entry.mtime_known, .size = entry.size, .mtime = entry.mtime,
        };
        snprintf(details->name, sizeof(details->name), "%s", entry.name);
        return true;
    }
    return false;
}

void file_browser_reserve_bottom(file_browser_t * fb, int32_t height) {
    if (!fb) return;
    fb->bottom_reserve = LV_MAX(0, height);
    lv_obj_align(fb->list, LV_ALIGN_BOTTOM_MID, 0, -HOME_INDICATOR_CONTENT_INSET - fb->bottom_reserve);
    lv_obj_set_height(fb->list, fb->list_full_height - fb->bottom_reserve);
    lv_obj_set_height(fb->state_list, fb->list_full_height - fb->bottom_reserve);
    lv_obj_align(fb->state_list, LV_ALIGN_BOTTOM_MID, 0, -HOME_INDICATOR_CONTENT_INSET - fb->bottom_reserve);
}

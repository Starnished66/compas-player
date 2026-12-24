#pragma once

/* Shared by file_browser.c and file_browser_rows.c. */

#include "file_browser.h"
#include "file_browser_index_internal.h"
#include "../../../ui/widgets/lists/compact_list.h"
#include "../../../core/storage/storage_roots.h"
#include "../../../core/storage/usb_drive.h"
#include "../../../ui/widgets/builders/screen_builders.h"
#include <limits.h>
#include <stdatomic.h>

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

/* In file_browser.c. */
bool file_browser_is_selected(const file_browser_t * fb, unsigned ordinal);
const char * file_browser_row_icon(const char * stock);

/* In file_browser_rows.c. */
void file_browser_retain_provider(void *ctx);
void file_browser_release_provider(void *ctx);
int file_browser_fetch_rows(void *ctx, int offset, int count, compact_list_page_row_t rows[]);
int file_browser_row_selection(int index, void *ctx);
void file_browser_decorate_row(lv_obj_t *list, lv_obj_t *row, lv_obj_t *image, int index, int slot,
                               int64_t identity, uint64_t artwork_key, const char *artwork_name, void *ctx);

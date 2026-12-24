#pragma once

/* Shared by compact_list.c and compact_list_rows.c. */

#include "compact_list.h"
#include <stdatomic.h>
#include <pthread.h>

/* ---- Compact list (virtualized) ---- */

/* Real row objects that exist at once, reused (repositioned + relabeled)
 * as the list scrolls, regardless of how many items the list actually
 * has -- generous enough to cover the visible viewport (~8 rows at this
 * screen height) plus overscan on both sides so a fast flick doesn't
 * visibly pop rows in/out, without ever approaching the thousands-of-
 * objects cost this whole scheme exists to avoid. */
#define COMPACT_LIST_POOL_SIZE 20

/* Paged mode -- see compact_list_set_paged_provider()'s own doc comment
 * (screen_builders.h, also where compact_list_fetch_page_cb_t/COMPACT_LIST_
 * LABEL_MAX are declared). One cached page comfortably covers the visible
 * pool plus generous overscan without re-fetching on every single-row
 * scroll -- matches the original DB-load scoping doc's own "64-128 records
 * per cached page" recommendation. Labels are copied here (fixed-size
 * buffers, not pointers) since a paged fetch's source rows (song_row_t/
 * group_row_t) are only ever short-lived stack values -- there is no
 * long-lived backing array to point into the way eager mode's items[] can. */
#define COMPACT_LIST_PAGE_CACHE_SIZE 128

typedef struct {
    compact_list_item_t * items; /* owned copy -- see build_compact_list_screen()'s own doc comment. Eager mode only (fetch_page == NULL); untouched/stale in paged mode. */
    int item_count;
    compact_list_click_cb_t on_click;
    compact_list_click_cb_t on_long_press; /* NULL for a list with no long-press action (e.g. Artists/Albums name rows) */
    int32_t row_height;
    int32_t requested_row_height;
    int32_t row_stride;
    int32_t top_offset; /* height of the header above the first row (compact_list_set_header()); 0 without one */
    lv_obj_t * header; /* current non-paged header, if any */
    lv_obj_t * paged_header; /* compact_list_set_paged_header(): shown only while a provider feeds the list */
    int32_t paged_header_height;
    uint32_t magic; /* COMPACT_LIST_MAGIC while alive; cleared on delete (stale-list guard) */
    lv_obj_t * self; /* the list widget this data belongs to */
    void * next_live; /* intrusive live-list registry link (compact_list_virtual_data_t *) */
    int window_start; /* index currently shown by rows[0]; -1 forces the first update to actually run */
    int refresh_index; /* >=0 requests a targeted repaint without disturbing the recycled window */
    lv_obj_t * rows[COMPACT_LIST_POOL_SIZE];
    lv_obj_t * selection_boxes[COMPACT_LIST_POOL_SIZE][2];
    bool title_ellipsis;
    bool alternate_rows; /* compact_list_set_alternate_rows() */
    compact_list_selection_cb_t selection_state;
    void *selection_ctx;
    lv_obj_t * leading_images[COMPACT_LIST_POOL_SIZE];
    lv_obj_t * trailing_images[COMPACT_LIST_POOL_SIZE];
    lv_obj_t * subtitle_labels[COMPACT_LIST_POOL_SIZE];
    lv_obj_t * title_labels[COMPACT_LIST_POOL_SIZE]; /* opt-in, unpadded ellipsis labels */
    lv_obj_t * action_circles[COMPACT_LIST_POOL_SIZE];
    bool row_is_section_header[COMPACT_LIST_POOL_SIZE];
    lv_obj_t *section_ratings[COMPACT_LIST_POOL_SIZE];
    void * row_ctx[COMPACT_LIST_POOL_SIZE]; /* opaque to this struct, freed alongside it -- see compact_list_row_ctx_t below */
    int row_logical_index[COMPACT_LIST_POOL_SIZE]; /* item currently represented by each recycled slot; -1 when unused */
    uint64_t row_artwork_key[COMPACT_LIST_POOL_SIZE]; /* artwork key of the item in each slot; 0 when none */
    uint32_t row_content_hash[COMPACT_LIST_POOL_SIZE]; /* hash of everything a bind shows for the slot's item; lets a landed fetch skip rows that would repaint identically */
    bool landing_rebind; /* set while a landed fetch repaints: bound rows whose content is unchanged are left alone */
    lv_obj_t * spacer; /* repositioned by compact_list_set_items() when item_count changes */
    lv_obj_t * message;
    const char * empty_heading;
    lv_obj_t * now_playing_bar; /* NULL if this list wasn't built with enable_now_playing -- see compact_list_set_now_playing() */
    int now_playing_index; /* -1 = nothing playing/matching in this list */

    /* NULL fetch_page = eager mode (default, existing behavior above
     * unchanged). Non-NULL = paged mode: item_count still holds the
     * logical total (from compact_list_set_paged_provider()'s own
     * total_count arg), but rows are fetched into cache_labels[] on demand
     * as the list scrolls, never all materialized at once. */
    compact_list_fetch_page_cb_t fetch_page;
    void * provider_ctx;
    void (*provider_retain)(void *);
    void (*provider_release)(void *);
    int cache_start; /* requested logical offset; -1 = cache empty/invalid, forces a fetch on next window update */
    int cache_count; /* how many returned rows are valid in cache_rows[] */
    int cache_requested_count; /* requested range covered by the completed fetch, even if the provider returned fewer rows */
    compact_list_page_row_t * cache_rows; /* Allocated for paged lists, retained until deletion. */
    compact_list_row_decorator_cb_t row_decorator;
    void * row_decorator_ctx;
    compact_list_click_cb_t on_trailing_click;
    compact_list_press_cb_t on_press; /* see compact_list_set_press_cb() */
    int press_index; /* row the finger is on (any press, whatever callbacks the list has); -1 none */
    bool press_notified; /* on_press(index, true) was reported and not yet withdrawn */
    lv_timer_t * press_timer; /* the notice waits for the render of the pressed highlight */
    /* What the press saw: the click only counts as the same tap while the list was not rebound
     * (items or provider replaced, refetched) and the row still names the same item. */
    uint32_t bind_gen;
    uint32_t press_bind_gen;
    int64_t press_identity;
    uint32_t press_label_hash;
    /* When the list last scrolled a step: a finger that lands within COMPACT_LIST_PRESS_AFTER_SCROLL_MS
     * of it is stopping a fling, not choosing a row, so no press is reported for it. */
    uint32_t last_scroll_tick;
    bool scrolled;

    /* Background page fetch -- see compact_list_ensure_cache()'s own
     * comment for why this moved off the scroll-event/UI thread. NULL
     * when no fetch is currently in flight for this list; at most one at a
     * time (see that function's own reasoning). pending_job_started_at is
     * only meaningful while pending_job is non-NULL. poll_timer is created
     * once per list (build_compact_list_widget()) and paused whenever
     * nothing is pending, so it costs nothing while idle. */
    struct compact_list_fetch_job_s * pending_job;
    struct timespec pending_job_started_at;
    lv_timer_t * poll_timer;
    /* Leading images that got a new picture, became visible or changed box:
     * invalidated again once the layout pass of the frame has settled their
     * final position (compact_list_layout_done_cb), so the frame that shows
     * the new picture also paints it. */
    bool image_repaint[COMPACT_LIST_POOL_SIZE];
    /* Slots whose picture was taken away because the cache dropped it: the
     * next targeted refresh rebinds them whatever artwork key it names. */
    bool redecorate[COMPACT_LIST_POOL_SIZE];
} compact_list_virtual_data_t;

typedef struct {
    compact_list_virtual_data_t * data;
    int pool_slot;
    int logical_index;
} compact_list_row_ctx_t;

/* Heap-allocated separately from compact_list_virtual_data_t so an in-flight fetch can safely outlive list deletion or provider replacement.
 * The worker touches only its own fields via fetch_page() and never LVGL or list state; the UI poll timer applies finished results. */
typedef struct compact_list_fetch_job_s {
    pthread_t thread;
    compact_list_fetch_page_cb_t fetch_page;
    void * provider_ctx;
    void (*provider_release)(void *);
    int offset;
    int count;
    compact_list_page_row_t rows[COMPACT_LIST_PAGE_CACHE_SIZE];
    /* -1 until the worker thread finishes; written last as the completion signal
     * polled by the UI thread timer. atomic_int ensures well-ordered cross-thread access. */
    atomic_int result_count;
    /* Shared reference count between the worker thread and the UI thread.
     * Released via compact_list_job_release() so whichever thread finishes last
     * frees the job struct. */
    atomic_int refs;
} compact_list_fetch_job_t;

/* In compact_list_rows.c. */
bool compact_list_run_row_decorator(lv_obj_t * list, compact_list_virtual_data_t * data, int slot, int index,
                                    const compact_list_item_t * item);
void compact_list_align_row_decoration(compact_list_virtual_data_t * data, int slot, bool is_action);
bool compact_list_row_item(const compact_list_virtual_data_t * data, int index, compact_list_item_t * item);
void compact_list_place_spacer(compact_list_virtual_data_t * data);
void compact_list_hide_slot(compact_list_virtual_data_t * data, int slot);
void compact_list_bind_row(lv_obj_t * list, compact_list_virtual_data_t * data, int slot, int index);

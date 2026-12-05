/* Raw pointer polling is intentional: LV_EVENT_PRESSING does not fire in
 * this LVGL build, so touch ownership cannot use that event. A dedicated
 * timer keeps A-Z dragging separate from the quick-drawer gestures. It is
 * resumed by a fresh press-down and paused when idle, just like the drawer. */
#include "library_az_index.h"

#include "../assets/assets.h"
#include "../widgets/lists/compact_list.h"
#include "../text/rendering/fallback_font.h"
#include "../widgets/builders/screen_builders.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>

#define AZ_INDEX_BINDING_COUNT 12 /* Library, Subsonic, Files, File manager and file pickers. */
#define AZ_INDEX_HIDE_DELAY_MS 900

typedef struct {
    lv_obj_t * screen;
    lv_obj_t * list;
    lv_obj_t * strip;
    lv_obj_t * popup;
    lv_obj_t * popup_label;
    bool reverse;
    bool scrollbar_hidden;
    lv_scrollbar_mode_t scrollbar_mode;
    unsigned lifetime;
    int jump[27];
    int32_t generation;
    bool loaded;
    bool available;
    metadata_db_az_kind_t db_kind;
    library_az_index_table_t table; /* set for an in-memory list, which has no db_kind */
    library_az_index_allowed_t allowed; /* optional, for a table list */
} az_index_binding_t;

static az_index_binding_t az_index_bindings[AZ_INDEX_BINDING_COUNT];
static int az_index_registered_count;
static lv_timer_t * az_index_visibility_timer;
static az_index_binding_t * az_index_visibility_binding;
static bool az_index_dragging;
/* Whether this press's origin has already been judged against the strip --
 * see the poll callback's own comment on deciding ownership once. */
static bool az_index_press_judged;
static lv_timer_t * az_index_drag_timer;
static az_index_binding_t * az_index_active_binding;
typedef struct {
    pthread_t thread;
    atomic_bool done;
    unsigned lifetime;
    metadata_db_az_kind_t kind;
    bool reverse, valid, available;
    int32_t generation;
    int jump[27];
} az_index_job_t;

static az_index_job_t *az_index_job;
static unsigned az_index_lifetime;
static lv_timer_t *az_index_refresh_timer;
static void az_index_refresh(lv_timer_t *timer);
static library_az_index_pointer_indev_getter_t pointer_indev_getter;
static library_az_index_strip_allowed_t strip_allowed;

static az_index_binding_t * find_az_binding_for_screen(lv_obj_t * screen) {
    for (int i = 0; i < az_index_registered_count; i++) {
        if (az_index_bindings[i].screen == screen) return &az_index_bindings[i];
    }
    return NULL;
}

/* The index and scrollbar share an edge. Save the list's own policy while
 * the index is visible and restore it on every hide/unregister path. */
static void az_index_set_visible(az_index_binding_t * b, bool visible) {
    if (visible) {
        if (!b->scrollbar_hidden) {
            b->scrollbar_mode = lv_obj_get_scrollbar_mode(b->list);
            b->scrollbar_hidden = true;
            lv_obj_set_scrollbar_mode(b->list, LV_SCROLLBAR_MODE_OFF);
        }
        lv_obj_remove_flag(b->strip, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(b->strip, LV_OBJ_FLAG_HIDDEN);
        if (b->scrollbar_hidden) {
            b->scrollbar_hidden = false;
            lv_obj_set_scrollbar_mode(b->list, b->scrollbar_mode);
        }
    }
}

void library_az_index_set_strip_visible(lv_obj_t * strip, bool visible) {
    for (int i = 0; i < az_index_registered_count; i++) {
        if (az_index_bindings[i].strip != strip) continue;
        az_index_set_visible(&az_index_bindings[i], visible);
        return;
    }
}

static void az_index_visibility_timeout_cb(lv_timer_t * timer) {
    (void) timer;
    if (az_index_dragging) {
        lv_timer_reset(az_index_visibility_timer);
        return;
    }
    if (az_index_visibility_binding && az_index_visibility_binding->strip)
        az_index_set_visible(az_index_visibility_binding, false);
    az_index_visibility_binding = NULL;
    lv_timer_pause(az_index_visibility_timer);
}

static bool az_binding_allowed(const az_index_binding_t * b) {
    if (!b->table && b->loaded && !b->available) return false;
    return b->allowed ? b->allowed() : (!strip_allowed || strip_allowed(b->list));
}

/* Jobs own only values, never widgets or binding pointers. Moving or deleting
 * a binding therefore cannot invalidate a running worker's storage. */
static void *az_index_build(void *data) {
    az_index_job_t *job = data;
    job->valid = metadata_db_build_az_table(job->kind, job->reverse, job->jump,
                                           &job->generation, &job->available);
    atomic_store_explicit(&job->done, true, memory_order_release);
    return NULL;
}

static void az_index_refresh(lv_timer_t *timer) {
    int32_t generation;
    if (!metadata_db_try_get_generation(&generation)) return;
    if (az_index_job && atomic_load_explicit(&az_index_job->done, memory_order_acquire)) {
        pthread_join(az_index_job->thread, NULL);
        for (int i = 0; i < az_index_registered_count; i++) {
            az_index_binding_t *b = &az_index_bindings[i];
            if (b->lifetime != az_index_job->lifetime || !az_index_job->valid ||
                generation != az_index_job->generation) continue;
            for (int j = 0; j < 27; j++) b->jump[j] = az_index_job->jump[j];
            b->generation = generation;
            b->available = az_index_job->available;
            b->loaded = true;
            if (!b->available) az_index_set_visible(b, false);
        }
        free(az_index_job);
        az_index_job = NULL;
    }
    for (int i = 0; i < az_index_registered_count; i++) {
        az_index_binding_t *b = &az_index_bindings[i];
        if (b->table || (b->loaded && b->generation == generation)) continue;
        b->loaded = false;
        if (az_index_job) continue;
        az_index_job_t *job = calloc(1, sizeof(*job));
        if (!job) return;
        job->lifetime = b->lifetime;
        job->kind = b->db_kind;
        job->reverse = b->reverse;
        atomic_init(&job->done, false);
        if (pthread_create(&job->thread, NULL, az_index_build, job)) {
            free(job);
            return;
        }
        az_index_job = job;
    }
    /* Runs only while a table is pending; a touch on a stale table restarts it. */
    bool pending = az_index_job != NULL;
    for (int i = 0; i < az_index_registered_count && !pending; i++)
        pending = !az_index_bindings[i].table && !az_index_bindings[i].loaded;
    if (!pending && timer) {
        lv_timer_delete(timer);
        az_index_refresh_timer = NULL;
    }
}

static void az_index_schedule(void) {
    if (!az_index_refresh_timer)
        az_index_refresh_timer = lv_timer_create(az_index_refresh, 25, NULL);
    if (az_index_refresh_timer) az_index_refresh(az_index_refresh_timer);
}

bool library_az_index_list_allowed(lv_obj_t * list) {
    for (int i = 0; i < az_index_registered_count; i++)
        if (az_index_bindings[i].list == list) return az_binding_allowed(&az_index_bindings[i]);
    return true;
}

static void az_index_scroll_visibility_cb(lv_event_t * e) {
    lv_obj_t * list = lv_event_get_target(e);
    az_index_binding_t * binding = NULL;
    for (int i = 0; i < az_index_registered_count; ++i) {
        if (az_index_bindings[i].list == list) { binding = &az_index_bindings[i]; break; }
    }
    if (!binding) return;
    if (!az_binding_allowed(binding)) {
        az_index_set_visible(binding, false);
        return;
    }
    if (az_index_visibility_binding && az_index_visibility_binding != binding)
        az_index_set_visible(az_index_visibility_binding, false);
    az_index_visibility_binding = binding;
    az_index_set_visible(binding, true);
    if (!az_index_visibility_timer) {
        az_index_visibility_timer = lv_timer_create(az_index_visibility_timeout_cb,
                                                     AZ_INDEX_HIDE_DELAY_MS, NULL);
    }
    lv_timer_set_period(az_index_visibility_timer, AZ_INDEX_HIDE_DELAY_MS);
    lv_timer_reset(az_index_visibility_timer);
    lv_timer_resume(az_index_visibility_timer);
}

/* Ends a drag whose binding is going away. Its popup may already be deleted,
 * so only the state is cleared. */
static void cancel_drag_state(void) {
    az_index_dragging = false;
    az_index_press_judged = false;
    az_index_active_binding = NULL;
    if (az_index_drag_timer) lv_timer_pause(az_index_drag_timer);
}

/* Drops the bindings of `screen`, or the library's own (db-backed) ones when
 * `screen` is NULL. The others move down; a dragged one keeps its pointer. */
static void drop_bindings(lv_obj_t * screen) {
    int kept = 0;
    for (int i = 0; i < az_index_registered_count; i++) {
        az_index_binding_t * b = &az_index_bindings[i];
        if (screen ? b->screen == screen : !b->table) {
            az_index_set_visible(b, false);
            if (b == az_index_active_binding) cancel_drag_state();
            continue;
        }
        if (b == az_index_active_binding) az_index_active_binding = &az_index_bindings[kept];
        az_index_set_visible(b, false);
        az_index_bindings[kept++] = *b;
    }
    az_index_registered_count = kept;
    az_index_visibility_binding = NULL;
}

void library_az_index_reset_bindings(void) {
    if (az_index_visibility_timer) {
        lv_timer_delete(az_index_visibility_timer);
        az_index_visibility_timer = NULL;
    }
    drop_bindings(NULL);
}

void library_az_index_unregister(lv_obj_t * screen) {
    if (!screen) return;
    if (az_index_active_binding && az_index_active_binding->screen == screen) library_az_index_reset_drag();
    drop_bindings(screen);
}

lv_obj_t * library_az_index_bubble_create(lv_obj_t * parent, lv_obj_t ** label) {
    lv_obj_t * bubble = lv_image_create(parent);
    lv_image_set_src(bubble, asset_path("touch_list/a_z_result_bg.png"));
    lv_obj_center(bubble);
    lv_obj_add_flag(bubble, LV_OBJ_FLAG_HIDDEN);
    *label = lv_label_create(bubble);
    lv_obj_set_style_text_font(*label, &app_font_28, 0);
    lv_obj_add_style(*label, &style_theme_text_primary, 0);
    lv_obj_center(*label);
    return bubble;
}

static bool register_strip(lv_obj_t * screen, lv_obj_t * list, metadata_db_az_kind_t db_kind,
                           library_az_index_table_t table, library_az_index_allowed_t allowed) {
    if (az_index_registered_count >= AZ_INDEX_BINDING_COUNT) return false;
    /* Not touch_list/a_z.png -- confirmed via pixel sampling that stock
     * asset is a fully opaque solid-black rectangle with the letters
     * painted in (alpha=255 everywhere, RGB (0,0,0) in the "empty" areas),
     * not a real transparent PNG -- invisible only against HiBy's own
     * pure-black screens, never designed to overlap anything lighter. It
     * visibly blacks out the right edge of these lists' (28,28,30) row
     * backgrounds, which a widget-level bg_opa/border style can't fix
     * since that opaque black is baked into the image's own pixels, not
     * the object's separate background layer. A plain label (genuinely
     * transparent -- only its glyph pixels paint anything) sidesteps this
     * entirely and needs no chroma-key support this LVGL build doesn't have. */
    lv_obj_t * strip = lv_label_create(screen);
    int32_t top = STATUS_BAR_CLEARANCE + TITLE_ROW_HEIGHT;
    int32_t display_h = lv_display_get_vertical_resolution(lv_display_get_default());
    int32_t available_h = display_h - top - HOME_INDICATOR_CONTENT_INSET;
#if defined(BOARD_TEMPOTEC_V1)
    const lv_font_t * strip_font = &lv_font_montserrat_12;
#elif defined(BOARD_R3II_2025)
    const lv_font_t * strip_font = &lv_font_montserrat_14;
#else
    const lv_font_t * strip_font = &lv_font_montserrat_20;
#endif
    int32_t line_h = lv_font_get_line_height(strip_font);
    lv_obj_set_style_text_font(strip, strip_font, 0);
    lv_obj_set_width(strip, BOARD_SCALE_PX_MIN(30, 24));
    lv_obj_add_style(strip, &style_theme_text_primary, 0);
    /* Centred: right-aligned glyphs of different widths make a ragged column. */
    lv_obj_set_style_text_align(strip, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_bg_opa(strip, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(strip, 0, 0);
    lv_obj_remove_flag(strip, LV_OBJ_FLAG_SCROLLABLE);
    /* Stretched with extra line spacing to span close to the full list
     * height (27 lines * app_font_16's own line height) rather than
     * sitting bunched up near the top. */
    int32_t line_space = (available_h - line_h * 27) / 26;
    /* C truncates negative division toward zero; round down so compressed
     * columns don't leave their last letter below the available area. */
    if (line_h * 27 + line_space * 26 > available_h) line_space--;
    /* Compress spacing on shorter panels while keeping board-sized glyphs.
     * Touches map to the column's final measured bounds. */
#if defined(BOARD_TEMPOTEC_V1)
    if (line_space < -9) line_space = -9;
#else
    if (line_space < -6) line_space = -6;
#endif
    if (line_space > 3) line_space = 3;
    lv_obj_set_style_text_line_space(strip, line_space, 0);
    /* Top edge (the "A") lines up with the list's own top edge; the
     * stretched height above lands the bottom ("#") close to the screen's
     * bottom corner, matching the list's own bottom edge -- the list
     * itself starts at exactly STATUS_BAR_CLEARANCE + TITLE_ROW_HEIGHT and
     * keeps HOME_INDICATOR_CONTENT_INSET clear at the bottom, matching its
     * compact-list siblings. */
    lv_obj_align(strip, LV_ALIGN_TOP_RIGHT, 0, top);
    lv_obj_add_flag(strip, LV_OBJ_FLAG_HIDDEN);
    /* The strip sits over the list's right edge while it scrolls: the scroll blit copies only what
     * lies left of it and redraws this column each step. */
    lv_obj_set_scroll_blit_fixed_column(list, strip);

    lv_obj_t * popup_label;
    lv_obj_t * popup = library_az_index_bubble_create(screen, &popup_label);

    az_index_bindings[az_index_registered_count++] =
        (az_index_binding_t){ .screen = screen, .list = list, .strip = strip, .popup = popup,
            .popup_label = popup_label, .db_kind = db_kind, .table = table, .allowed = allowed };
    library_az_index_set_reverse(screen, false);
    lv_obj_add_event_cb(list, az_index_scroll_visibility_cb, LV_EVENT_SCROLL_BEGIN, NULL);
    lv_obj_add_event_cb(list, az_index_scroll_visibility_cb, LV_EVENT_SCROLL, NULL);
    lv_obj_add_event_cb(list, az_index_scroll_visibility_cb, LV_EVENT_SCROLL_END, NULL);
    return true;
}

void library_az_index_register(lv_obj_t * screen, lv_obj_t * list, metadata_db_az_kind_t db_kind) {
    register_strip(screen, list, db_kind, NULL, NULL);
}

bool library_az_index_register_table(lv_obj_t * screen, lv_obj_t * list, library_az_index_table_t table,
                                     library_az_index_allowed_t allowed) {
    return register_strip(screen, list, METADATA_DB_AZ_ALL_SONGS, table, allowed);
}

lv_obj_t * library_az_index_strip_for_screen(lv_obj_t * screen) {
    az_index_binding_t * binding = find_az_binding_for_screen(screen);
    return binding ? binding->strip : NULL;
}

void library_az_index_rearm(lv_obj_t *list) {
    for (int i = 0; i < az_index_registered_count; i++) {
        az_index_binding_t *b = &az_index_bindings[i];
        if (b->list != list || b->table) continue;
        b->lifetime = ++az_index_lifetime;
        b->loaded = false;
        az_index_schedule();
    }
}

void library_az_index_set_reverse(lv_obj_t *screen, bool reverse) {
    az_index_binding_t *b = find_az_binding_for_screen(screen);
    if (!b) return;
    b->reverse = reverse;
    library_az_index_rearm(b->list);
    lv_label_set_text(b->strip, reverse
        ? "Z\nY\nX\nW\nV\nU\nT\nS\nR\nQ\nP\nO\nN\nM\nL\nK\nJ\nI\nH\nG\nF\nE\nD\nC\nB\nA\n#"
        : "A\nB\nC\nD\nE\nF\nG\nH\nI\nJ\nK\nL\nM\nN\nO\nP\nQ\nR\nS\nT\nU\nV\nW\nX\nY\nZ\n#");
}

bool library_az_index_overlay_visible(void) {
    return az_index_dragging ||
           (az_index_active_binding && az_index_active_binding->popup &&
            !lv_obj_has_flag(az_index_active_binding->popup, LV_OBJ_FLAG_HIDDEN));
}

void library_az_index_poll(lv_timer_t * timer) {
    lv_indev_t * indev = pointer_indev_getter ? pointer_indev_getter() : NULL;
    if (!indev) return;

    bool pressed = lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED;
    lv_point_t p;
    lv_indev_get_point(indev, &p);

    if (!az_index_dragging) {
        /* Only paused here (truly idle -- resumed on the next press-down by
         * library_az_index_resume_timer()) and in the just-released branch
         * below. */
        if (!pressed) {
            az_index_press_judged = false;
            lv_timer_pause(timer);
            return;
        }
        /* Ownership is decided ONCE, at press-down: the strip only takes a
         * drag that actually started on it.
         *
         * This used to re-test the live touch point on every tick, on
         * purpose, so that a press begun before the strip appeared could
         * still slide into it. The cost of that was GitHub #84: an ordinary
         * upward list swipe that drifts rightward lands in the strip near
         * the end of its travel, silently changes owner, and jumps the list
         * to a letter. Deciding at press-down is the same latching
         * drag_adjust_press_owned (gui_shell_gestures.c) already uses for sliders,
         * and it is what the report itself asked for. The press-begun-
         * before-the-strip-appeared case is given up deliberately: the
         * strip is not on screen to aim at then anyway, so nothing is lost
         * that the user could have been aiming for. */
        if (az_index_press_judged) return;
        az_index_press_judged = true;

        az_index_binding_t * b = find_az_binding_for_screen(lv_screen_active());
        if (!b) return;
        if (lv_obj_has_flag(b->strip, LV_OBJ_FLAG_HIDDEN)) return;
        if (!az_binding_allowed(b)) return; /* a stale strip after search or sort */

        lv_area_t area;
        lv_obj_get_coords(b->strip, &area);
        if (p.x < area.x1 || p.x > area.x2 || p.y < area.y1 || p.y > area.y2) return;

        az_index_dragging = true;
        az_index_active_binding = b;
        /* In-memory providers are UI-owned and do not access the database. */
        if (b->table) b->table(b->jump);
        lv_obj_remove_flag(b->popup, LV_OBJ_FLAG_HIDDEN);
    } else if (!pressed) {
        lv_obj_add_flag(az_index_active_binding->popup, LV_OBJ_FLAG_HIDDEN);
        az_index_dragging = false;
        az_index_active_binding = NULL;
        az_index_press_judged = false;
        lv_timer_pause(timer);
        return;
    }

    az_index_binding_t * b = az_index_active_binding;
    lv_area_t area;
    lv_obj_get_coords(b->strip, &area);
    int32_t rel_y = p.y - area.y1;
    int32_t h = area.y2 - area.y1;
    if (rel_y < 0) rel_y = 0;
    if (rel_y >= h) rel_y = h - 1;
    int letter_idx = (int) ((int64_t) rel_y * 27 / (h > 0 ? h : 1));
    if (letter_idx > 26) letter_idx = 26;

    if (b->reverse && letter_idx < 26) letter_idx = 25 - letter_idx;
    int32_t generation;
    /* A busy guard cannot establish freshness. Keep dragging and displaying
     * the letter, but never jump using an unverified generation. */
    bool known = !b->table && metadata_db_try_get_generation(&generation);
    if (known && (!b->loaded || generation != b->generation)) {
        b->loaded = false;
        az_index_schedule();
    }
    bool ready = b->table || (b->loaded && b->available && known && generation == b->generation);
    int target = ready && az_binding_allowed(b) ? b->jump[letter_idx] : -1;
    if (target >= 0) compact_list_scroll_to_index(b->list, target);

    char letter = (letter_idx < 26) ? (char) ('A' + letter_idx) : '#';
    lv_label_set_text_fmt(b->popup_label, "%c", letter);
}

void library_az_index_init(library_az_index_pointer_indev_getter_t get_pointer_indev,
                           library_az_index_strip_allowed_t allow_strip) {
    pointer_indev_getter = get_pointer_indev;
    strip_allowed = allow_strip;
    if (!az_index_drag_timer)
        az_index_drag_timer = lv_timer_create(library_az_index_poll,
                                               LV_DEF_REFR_PERIOD, NULL);
}

void library_az_index_resume_timer(void) {
    if (az_index_drag_timer && lv_timer_get_paused(az_index_drag_timer)) {
        lv_timer_resume(az_index_drag_timer);
        lv_timer_ready(az_index_drag_timer);
    }
}

void library_az_index_reset_drag(void) {
    if (az_index_dragging && az_index_active_binding) {
        lv_obj_add_flag(az_index_active_binding->popup, LV_OBJ_FLAG_HIDDEN);
        az_index_active_binding = NULL;
    }
    az_index_dragging = false;
    /* Safe to clear even mid-press: this pauses the timer below, and it is
     * only ever resumed on a raw press-DOWN edge (gui_shell_gestures.c's indev
     * hooks), so the remainder of an in-flight press cannot be re-judged at
     * a drifted position. Leaving it set would instead disable the strip
     * for the whole of the NEXT press. */
    az_index_press_judged = false;
    if (az_index_drag_timer) {
        lv_timer_pause(az_index_drag_timer);
    }
}

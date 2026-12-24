/* What one visible row of a compact list shows: text, picture, marks and spacing. */
#include "../controls/star_rating.h"
#include "compact_list_internal.h"
#include "../builders/screen_builders.h"
#include "../builders/screen_builders_internal.h"
#include "../../assets/assets.h"
#include "lv_idempotent.h"
#include <stdio.h>

/* Gives the leading image the box its picture needs, set explicitly instead of
 * letting LVGL derive it from the picture at the next layout pass. A
 * LV_SIZE_CONTENT image has no box between a picture swap and that pass (it
 * collapses with no picture), and an invalidation made then is clipped to the
 * empty or stale box and lost: on the R3 II 2025 the partly visible bottom row
 * stayed empty. The explicit size is exactly what content sizing yields for a
 * picture drawn 1:1, so nothing moves or draws differently. */
static void compact_list_fit_image_box(lv_obj_t * image) {
    const void * src = lv_image_get_src(image);
    if (src && lv_image_src_get_type(src) == LV_IMAGE_SRC_VARIABLE && lv_image_get_scale(image) == LV_SCALE_NONE) {
        const lv_image_dsc_t * dsc = (const lv_image_dsc_t *) src;
        lv_idem_set_size(image, dsc->header.w, dsc->header.h);
    } else if (lv_obj_get_style_width(image, LV_PART_MAIN) != LV_SIZE_CONTENT ||
               lv_obj_get_style_height(image, LV_PART_MAIN) != LV_SIZE_CONTENT) {
        /* A scaled stock picture sizes itself, as before. */
        lv_obj_set_size(image, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    }
}

/* Applies only the artwork/decorator portion of a bound row. Kept shared by
 * the full row bind and the cache-change fast path so both use identical
 * thumbnail padding and image geometry. */
bool compact_list_run_row_decorator(lv_obj_t * list, compact_list_virtual_data_t * data,
                                    int slot, int index, const compact_list_item_t * item) {
    lv_obj_t * row = data->rows[slot];
    lv_obj_t * image = data->leading_images[slot];
    const void * picture = lv_image_get_src(image);
    bool was_hidden = lv_obj_has_flag(image, LV_OBJ_FLAG_HIDDEN);
    if (data->row_decorator) {
        data->row_decorator(list, row, image, index, slot,
                            item->identity, item->artwork_key, item->artwork_name, data->row_decorator_ctx);
        compact_list_fit_image_box(image);
    }
    if (item->is_action) {
        lv_idem_set_pad_left(row, BOARD_SCALE_PX(100));
        lv_obj_add_flag(image, LV_OBJ_FLAG_HIDDEN);
    } else if (item->is_section_header) {
        lv_idem_set_pad_left(row, LIST_ROW_LABEL_INSET);
        lv_obj_add_flag(image, LV_OBJ_FLAG_HIDDEN);
    }
    bool hidden = lv_obj_has_flag(image, LV_OBJ_FLAG_HIDDEN);
    data->redecorate[slot] = false;
    /* The picture changed or appeared on a row that was not otherwise touched. */
    return !hidden && (was_hidden || lv_image_get_src(image) != picture);
}

void compact_list_align_row_decoration(compact_list_virtual_data_t * data,
                                       int slot, bool is_action) {
    lv_obj_t * row = data->rows[slot];
    int32_t pad_left = lv_obj_get_style_pad_left(row, LV_PART_MAIN);
    int32_t pad_right = lv_obj_get_style_pad_right(row, LV_PART_MAIN);
    int32_t pad_top = lv_obj_get_style_pad_top(row, LV_PART_MAIN);
    int32_t pad_bottom = lv_obj_get_style_pad_bottom(row, LV_PART_MAIN);
    if (is_action && !data->action_circles[slot])
        data->action_circles[slot] = decorate_play_all_row(row);
    if (data->action_circles[slot]) {
        if (is_action) {
            lv_obj_remove_flag(data->action_circles[slot], LV_OBJ_FLAG_HIDDEN);
            lv_idem_align(data->action_circles[slot], LV_ALIGN_LEFT_MID,
                          BOARD_SCALE_PX(28) - pad_left, (pad_top - pad_bottom) / -2);
        } else lv_obj_add_flag(data->action_circles[slot], LV_OBJ_FLAG_HIDDEN);
    }
    /* The only row decorator is the library thumbnail one, whose pad_left is
     * BOARD_LIBRARY_THUMB_TEXT_X; other rows use the scaled inset. */
    /* A decorator whose image extends past its box (the pre-rendered
     * placeholder) leaves that overhang in the image's user data, in px. */
    int32_t overhang = (int32_t) (intptr_t) lv_obj_get_user_data(data->leading_images[slot]);
    lv_idem_align(data->leading_images[slot], LV_ALIGN_LEFT_MID,
                  (data->row_decorator ? BOARD_LIBRARY_THUMB_INSET : BOARD_SCALE_PX(14)) - pad_left - overhang, (pad_top - pad_bottom) / -2);
    lv_idem_align(data->trailing_images[slot], LV_ALIGN_RIGHT_MID,
                  pad_right - BOARD_SCALE_PX(14), (pad_top - pad_bottom) / -2);
}

/* Helpers and pool update for visible rows: only the pool widgets are repositioned and relabeled on scroll.
 * In paged mode, check cache coverage before early-returning on an unchanged window_start. */
/* Rows rebind while scrolling, so the Breeze lookup for their trailing
 * action (title-bar art such as the menu glyph) is cached; the text color
 * picks the pre-tinted variant. */
static const char * compact_trailing_src(const char * trailing_asset) {
    static char cached_asset[64];
    static const char * cached_src;
    static lv_color_t cached_text;
    lv_style_value_t text;
    lv_color_t color = lv_style_get_prop(&style_theme_text_primary, LV_STYLE_TEXT_COLOR, &text) ==
                       LV_STYLE_RES_FOUND ? text.color : lv_color_white();
    if (cached_src && lv_color_eq(color, cached_text) && !strcmp(cached_asset, trailing_asset))
        return cached_src;
    const char * stock = asset_path(trailing_asset);
    const char * breeze = strcmp(trailing_asset, "breeze_rows/library_sorting.png") == 0
                              ? NULL : titlebar_breeze_icon(stock);
    snprintf(cached_asset, sizeof(cached_asset), "%s", trailing_asset);
    cached_text = color;
    cached_src = breeze ? breeze : stock;
    return cached_src;
}

static uint32_t compact_list_hash_str(uint32_t h, const char * str) {
    if (str) for (; *str; ++str) h = (h ^ (uint8_t) *str) * 16777619u;
    return (h ^ 0xffu) * 16777619u;
}

static void compact_list_section_rating(compact_list_virtual_data_t *data, int slot, int stars) {
    lv_obj_t *control = data->section_ratings[slot];
    if (!stars) {
        if (control) lv_obj_add_flag(control, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (!control) {
        control = star_rating_create(data->rows[slot], BOARD_SCALE_PX(28), false);
        if (!control) return;
        data->section_ratings[slot] = control;
        lv_obj_set_name(control, "rating_section");
        star_rating_set_filled_only(control);
    }
    star_rating_set_lit_color(control, lv_color_hex(gui_theme_accent_rgb()));
    star_rating_set(control, stars);
    lv_obj_remove_flag(control, LV_OBJ_FLAG_HIDDEN);
    lv_obj_align(control, LV_ALIGN_LEFT_MID, 0, 0);
}

static uint32_t compact_list_row_hash(const compact_list_virtual_data_t * data, const compact_list_item_t * item) {
    uint32_t h = 2166136261u;
    h = compact_list_hash_str(h, item->label);
    h = compact_list_hash_str(h, item->trailing_asset);
    h = compact_list_hash_str(h, item->subtitle);
    h = compact_list_hash_str(h, item->artwork_name);
    h = (h ^ (uint32_t) item->identity ^ (uint32_t) ((uint64_t) item->identity >> 32)) * 16777619u;
    h = (h ^ (uint32_t) item->artwork_key ^ (uint32_t) (item->artwork_key >> 32)) * 16777619u;
    /* What the row decorator is wired to also decides how the row is painted. */
    h = (h ^ (uint32_t) (uintptr_t) data->row_decorator) * 16777619u;
    h = (h ^ (uint32_t) (uintptr_t) data->row_decorator_ctx) * 16777619u;
    h = (h ^ (item->is_action ? 1u : 0u) ^ (item->is_section_header ? 2u : 0u)) * 16777619u;
    return h ^ (uint32_t) item->section_stars;
}

/* What row index shows. False while its page is not in the cache. */
bool compact_list_row_item(const compact_list_virtual_data_t * data, int index, compact_list_item_t * item) {
    if (!data->fetch_page) {
        *item = data->items[index];
        return true;
    }
    int cache_idx = index - data->cache_start;
    if (data->cache_start < 0 || cache_idx < 0 || cache_idx >= data->cache_count) return false;
    const compact_list_page_row_t * info = &data->cache_rows[cache_idx];
    *item = (compact_list_item_t) {
        .label = info->label,
        .identity = info->identity,
        .trailing_asset = info->trailing_asset[0] ? info->trailing_asset : NULL,
        .subtitle = info->subtitle[0] ? info->subtitle : NULL,
        .is_action = info->is_action,
        .is_section_header = info->is_section_header,
        .section_stars = info->section_stars,
        .artwork_key = info->artwork_key,
        .artwork_name = info->artwork_name[0] ? info->artwork_name : NULL
    };
    return true;
}

static void bind_selection_boxes(compact_list_virtual_data_t *data, int slot, lv_obj_t *row, lv_obj_t *trailing, int index) {
    if (data->selection_state) {
        int state = data->selection_state(index, data->selection_ctx);
        lv_obj_set_state(row, LV_STATE_CHECKED, state == 1);
        if (state >= 0) {
            lv_idem_set_pad_right(row, LV_MAX(lv_obj_get_style_pad_right(row, 0),
                                              GUI_TEXT_INSET + BOARD_SCALE_PX(48)));
            lv_obj_add_flag(trailing, LV_OBJ_FLAG_HIDDEN);
        }
        for (int checked = 0; checked < 2; checked++) {
            lv_obj_t *box = data->selection_boxes[slot][checked];
            if (!box) {
                box = build_selection_check_box(row, checked != 0);
                data->selection_boxes[slot][checked] = box;
                if (!checked) lv_obj_add_style(row, &list_row_pressed_style, LV_STATE_CHECKED);
            }
            if (state == checked) lv_obj_remove_flag(box, LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(box, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void bind_row_title(compact_list_virtual_data_t *data, int slot, lv_obj_t *row, const char *label, const char *subtitle) {
    if (data->title_ellipsis) {
        /* LVGL's dots hit-test subtracts the label's padding again. Keep
         * the fixed card as the content box and dot an unpadded child. */
        lv_obj_t *title = data->title_labels[slot];
        if (!title) {
            title = lv_label_create(row);
            lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
            lv_obj_set_width(title, lv_pct(100));
            lv_obj_remove_flag(title, LV_OBJ_FLAG_CLICKABLE);
            data->title_labels[slot] = title;
        }
        lv_obj_remove_flag(title, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(title, lv_font_get_line_height(lv_obj_get_style_text_font(row, 0)));
        lv_obj_set_pos(title, 0, 0);
        lv_label_set_text(title, label ? label : "");
        row_label_set_identity(row, data->subtitle_labels[slot], "", subtitle, data->row_height);
    } else {
        row_label_set_identity(row, data->subtitle_labels[slot], label, subtitle, data->row_height);
    }
}

static void align_selection_boxes(compact_list_virtual_data_t *data, int slot, lv_obj_t *row) {
    if (data->selection_state) {
        int32_t dy = (lv_obj_get_style_pad_bottom(row, 0) - lv_obj_get_style_pad_top(row, 0)) / 2;
        for (int checked = 0; checked < 2; checked++)
            lv_obj_align(data->selection_boxes[slot][checked], LV_ALIGN_RIGHT_MID,
                         lv_obj_get_style_pad_right(row, 0) - GUI_TEXT_INSET, dy);
    }
}

/* Gives the list the scroll range of all its rows. */
void compact_list_place_spacer(compact_list_virtual_data_t * data) {
    int32_t total_height = data->top_offset + data->item_count * data->row_stride;
    lv_obj_set_pos(data->spacer, 0, total_height > 0 ? total_height - 1 : 0);
}

void compact_list_hide_slot(compact_list_virtual_data_t * data, int slot) {
    lv_obj_add_flag(data->rows[slot], LV_OBJ_FLAG_HIDDEN);
    lv_image_set_src(data->leading_images[slot], NULL);
    data->row_logical_index[slot] = -1;
    ((compact_list_row_ctx_t *) data->row_ctx[slot])->logical_index = -1;
}

static void compact_list_bind_trailing(lv_obj_t * row, lv_obj_t * trailing, const char * trailing_asset) {
    if (trailing_asset && trailing_asset[0]) {
        lv_idem_image_set_src(trailing, compact_trailing_src(trailing_asset));
        /* The stock menu icon sits quieter than action icons; write only on change. */
        lv_opa_t trailing_opa = strcmp(trailing_asset, "navigation/more.png") == 0 ? LV_OPA_70 : LV_OPA_COVER;
        if (lv_obj_get_style_image_opa(trailing, LV_PART_MAIN) != trailing_opa)
            lv_obj_set_style_image_opa(trailing, trailing_opa, 0);
        /* Known width, no layout pass: this runs for every row while scrolling. */
        int32_t trailing_w = lv_image_get_src_width(trailing);
#if defined(BOARD_TEMPOTEC_V1)
        /* Match the header's menu size; the native 44px box steals title space on V1. */
        bool menu = strcmp(trailing_asset, "navigation/more.png") == 0;
        int32_t size = menu ? BOARD_SCALE_PX(44) : LV_SIZE_CONTENT;
        lv_idem_set_size(trailing, size, size);
        lv_image_set_inner_align(trailing, menu ? LV_IMAGE_ALIGN_CONTAIN : LV_IMAGE_ALIGN_DEFAULT);
        if (menu) trailing_w = size;
#endif
        lv_obj_remove_flag(trailing, LV_OBJ_FLAG_HIDDEN);
        lv_idem_set_pad_right(row, trailing_w + 2 * BOARD_SCALE_PX(14));
    } else {
        lv_obj_add_flag(trailing, LV_OBJ_FLAG_HIDDEN);
        lv_idem_set_pad_right(row, LIST_ROW_LABEL_INSET);
    }
}

static void compact_list_style_section_header(lv_obj_t * row, bool is_section_header, bool alternate_rows) {
    if (is_section_header) {
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_add_style(row, &style_theme_text_muted, 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);
    } else {
        lv_obj_remove_style(row, &style_theme_text_muted, 0);
        lv_obj_remove_local_style_prop(row, LV_STYLE_BG_OPA, 0);
        if (!alternate_rows) lv_obj_remove_local_style_prop(row, LV_STYLE_BORDER_WIDTH, 0);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    }
}

void compact_list_bind_row(lv_obj_t * list, compact_list_virtual_data_t * data, int slot, int index) {
    lv_obj_t * row = data->rows[slot];
    int bound_index = data->row_logical_index[slot];
    data->row_logical_index[slot] = index;
    ((compact_list_row_ctx_t *) data->row_ctx[slot])->logical_index = index;
    lv_obj_set_y(row, data->top_offset + index * data->row_stride);
    compact_list_item_t item;
    /* Hide the slot until page data arrives to avoid rendering an empty card. */
    if (!compact_list_row_item(data, index, &item)) {
        compact_list_hide_slot(data, slot);
        data->row_artwork_key[slot] = 0;
        return;
    }
    uint32_t content_hash = compact_list_row_hash(data, &item);
    /* A landed fetch repaints the whole window, but a row that already
     * shows this exact item would only be relabelled to the same text. */
    if (data->landing_rebind && !lv_obj_has_flag(row, LV_OBJ_FLAG_HIDDEN) &&
        data->row_content_hash[slot] == content_hash && bound_index == index) return;
    data->row_content_hash[slot] = content_hash;
    data->row_artwork_key[slot] = item.artwork_key;
    lv_obj_remove_flag(row, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t * trailing = data->trailing_images[slot];
    compact_list_bind_trailing(row, trailing, item.trailing_asset);
    /* Pad/image first: lv_label_set_text() measures against the current
     * content box, and the album-art decorator's pad_left=100 is what
     * keeps the title to the right of the 72px cover. Setting the text
     * before that pad made the name lay out under the image until a
     * later thumbnail refresh invalidated the label. */
    /* A decorator sets the left padding itself on every path: writing the
     * default first would only change the layout twice. */
    if (!data->row_decorator) lv_idem_set_pad_left(row, LIST_ROW_LABEL_INSET);
    compact_list_run_row_decorator(list, data, slot, index, &item);
    lv_obj_remove_style(row, &style_theme_card_bg, 0);
    if (item.is_action) lv_obj_add_style(row, &style_theme_card_bg, 0);
    style_list_row_alternate(row, index, data->alternate_rows && !item.is_action && !item.is_section_header);
    if (data->row_is_section_header[slot] != item.is_section_header) {
        data->row_is_section_header[slot] = item.is_section_header;
        compact_list_style_section_header(row, item.is_section_header, data->alternate_rows);
    }
    /* Identity details use two lines on music rows. Reset on every
     * recycled slot so the selector/single-line rows retain centering.
     * Uses data->row_height and LIST_ROW_FONT directly rather than querying
     * widget geometry before layout calculation settles. */
    bind_selection_boxes(data, slot, row, trailing, index);
    bind_row_title(data, slot, row, item.label, item.subtitle);
    align_selection_boxes(data, slot, row);

    /* The row itself is a label, so LVGL aligns child images against
     * its padded content box rather than against the visible card.
     * Accessory padding changes per row (84px for album art, 70px for
     * a quality badge); without compensating for it the image is
     * shifted inward by that same amount and overlaps the text. Keep
     * the visual insets relative to the physical row instead. The Y
     * correction likewise cancels list_row_style's asymmetric text
     * padding so both images remain vertically centred in the card. */
    compact_list_align_row_decoration(data, slot, item.is_action);
    compact_list_section_rating(data, slot, item.is_section_header ? item.section_stars : 0);
}

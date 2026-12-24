/* The accented letters a long press on the keyboard offers. */
#include "gui_text_input_internal.h"
#include <string.h>
#include "../../widgets/builders/screen_builders.h"

static lv_obj_t * text_entry_variant_owner_screen;
static const char * text_entry_variant_choices[8];
static size_t text_entry_variant_choice_count;

void text_entry_variant_close(void) {
    if (text_entry_variant_overlay) {
        lv_obj_add_flag(text_entry_variant_overlay, LV_OBJ_FLAG_HIDDEN);
        if (text_entry_variant_panel) lv_obj_add_flag(text_entry_variant_panel, LV_OBJ_FLAG_HIDDEN);
    }
    text_entry_variant_choice_count = 0;
    memset(text_entry_variant_choices, 0, sizeof(text_entry_variant_choices));
}

static void text_entry_variant_owner_event_cb(lv_event_t * e);

void text_entry_variant_set_owner(lv_obj_t * owner) {
    if (text_entry_variant_owner_screen == owner) return;
    if (text_entry_variant_owner_screen) {
        lv_obj_remove_event_cb_with_user_data(text_entry_variant_owner_screen,
                                               text_entry_variant_owner_event_cb, NULL);
    }
    text_entry_variant_owner_screen = owner;
    if (owner) {
        lv_obj_add_event_cb(owner, text_entry_variant_owner_event_cb, LV_EVENT_SCREEN_UNLOAD_START, NULL);
        lv_obj_add_event_cb(owner, text_entry_variant_owner_event_cb, LV_EVENT_DELETE, NULL);
        lv_obj_add_event_cb(owner, text_entry_variant_owner_event_cb, LV_EVENT_GESTURE, NULL);
    }
}

static void text_entry_variant_owner_event_cb(lv_event_t * e) {
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t * owner = lv_event_get_current_target(e);
    text_entry_variant_close();
    if (code == LV_EVENT_DELETE && owner == text_entry_variant_owner_screen)
        text_entry_variant_owner_screen = NULL;
}

static size_t text_entry_variant_group(const char * key, bool upper, const char * const ** choices) {
#define VARIANTS(lower_name, upper_name, lower_list, upper_list, count_) \
    if (strcmp(key, lower_name) == 0 || strcmp(key, upper_name) == 0) { \
        *choices = upper ? upper_list : lower_list; \
        return count_; \
    }
    static const char * const a_lower[] = { "a", "à", "á", "â", "ã", "ä", "å", "æ" };
    static const char * const a_upper[] = { "A", "À", "Á", "Â", "Ã", "Ä", "Å", "Æ" };
    static const char * const e_lower[] = { "e", "è", "é", "ê", "ë" };
    static const char * const e_upper[] = { "E", "È", "É", "Ê", "Ë" };
    static const char * const i_lower[] = { "i", "ì", "í", "î", "ï" };
    static const char * const i_upper[] = { "I", "Ì", "Í", "Î", "Ï" };
    static const char * const o_lower[] = { "o", "ò", "ó", "ô", "õ", "ö", "œ" };
    static const char * const o_upper[] = { "O", "Ò", "Ó", "Ô", "Õ", "Ö", "Œ" };
    static const char * const u_lower[] = { "u", "ù", "ú", "û", "ü" };
    static const char * const u_upper[] = { "U", "Ù", "Ú", "Û", "Ü" };
    static const char * const c_lower[] = { "c", "ç" };
    static const char * const c_upper[] = { "C", "Ç" };
    static const char * const n_lower[] = { "n", "ñ", "ń" };
    static const char * const n_upper[] = { "N", "Ñ", "Ń" };
    static const char * const s_lower[] = { "s", "ß" };
    static const char * const s_upper[] = { "S", "ẞ" };
    static const char * const y_lower[] = { "y", "ÿ" };
    static const char * const y_upper[] = { "Y", "Ÿ" };
    VARIANTS("a", "A", a_lower, a_upper, 8)
    VARIANTS("à", "À", a_lower, a_upper, 8)
    VARIANTS("á", "Á", a_lower, a_upper, 8)
    VARIANTS("â", "Â", a_lower, a_upper, 8)
    VARIANTS("ã", "Ã", a_lower, a_upper, 8)
    VARIANTS("ä", "Ä", a_lower, a_upper, 8)
    VARIANTS("å", "Å", a_lower, a_upper, 8)
    VARIANTS("æ", "Æ", a_lower, a_upper, 8)
    VARIANTS("e", "E", e_lower, e_upper, 5)
    VARIANTS("è", "È", e_lower, e_upper, 5)
    VARIANTS("é", "É", e_lower, e_upper, 5)
    VARIANTS("ê", "Ê", e_lower, e_upper, 5)
    VARIANTS("ë", "Ë", e_lower, e_upper, 5)
    VARIANTS("i", "I", i_lower, i_upper, 5)
    VARIANTS("ì", "Ì", i_lower, i_upper, 5)
    VARIANTS("í", "Í", i_lower, i_upper, 5)
    VARIANTS("î", "Î", i_lower, i_upper, 5)
    VARIANTS("ï", "Ï", i_lower, i_upper, 5)
    VARIANTS("o", "O", o_lower, o_upper, 7)
    VARIANTS("ò", "Ò", o_lower, o_upper, 7)
    VARIANTS("ó", "Ó", o_lower, o_upper, 7)
    VARIANTS("ô", "Ô", o_lower, o_upper, 7)
    VARIANTS("õ", "Õ", o_lower, o_upper, 7)
    VARIANTS("ö", "Ö", o_lower, o_upper, 7)
    VARIANTS("œ", "Œ", o_lower, o_upper, 7)
    VARIANTS("u", "U", u_lower, u_upper, 5)
    VARIANTS("ù", "Ù", u_lower, u_upper, 5)
    VARIANTS("ú", "Ú", u_lower, u_upper, 5)
    VARIANTS("û", "Û", u_lower, u_upper, 5)
    VARIANTS("ü", "Ü", u_lower, u_upper, 5)
    VARIANTS("c", "C", c_lower, c_upper, 2)
    VARIANTS("ç", "Ç", c_lower, c_upper, 2)
    VARIANTS("n", "N", n_lower, n_upper, 3)
    VARIANTS("ñ", "Ñ", n_lower, n_upper, 3)
    VARIANTS("ń", "Ń", n_lower, n_upper, 3)
    VARIANTS("s", "S", s_lower, s_upper, 2)
    VARIANTS("ß", "ẞ", s_lower, s_upper, 2)
    VARIANTS("y", "Y", y_lower, y_upper, 2)
    VARIANTS("ÿ", "Ÿ", y_lower, y_upper, 2)
#undef VARIANTS
    *choices = NULL;
    return 0;
}

static void text_entry_variant_select_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    lv_indev_t * indev = lv_event_get_indev(e);
    if (indev && lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
        lv_point_t point;
        lv_indev_get_point(indev, &point);
        if (!lv_obj_hit_test(lv_event_get_current_target(e), &point)) return;
    }
    size_t index = (size_t) (uintptr_t) lv_event_get_user_data(e);
    if (index >= text_entry_variant_choice_count || !text_entry_variant_choices[index]) return;
    const char * selected = text_entry_variant_choices[index];
    text_entry_finalize_pending();
    lv_textarea_add_text(text_entry_textarea, selected);
    text_entry_shift = false;
    text_entry_qwerty_show(text_entry_qwerty_page());
    text_entry_variant_close();
}

static void text_entry_variant_overlay_cb(lv_event_t * e) {
    if (lv_event_get_code(e) == LV_EVENT_DELETE) {
        text_entry_variant_overlay = NULL;
        text_entry_variant_panel = NULL;
        text_entry_variant_choice_count = 0;
        memset(text_entry_variant_choices, 0, sizeof(text_entry_variant_choices));
        memset(text_entry_variant_buttons, 0, sizeof(text_entry_variant_buttons));
        text_entry_variant_swallow_release = false;
        return;
    }
    if (lv_event_get_code(e) == LV_EVENT_CLICKED &&
        lv_event_get_target(e) == text_entry_variant_overlay)
        text_entry_variant_close();
}

static void text_entry_variant_show(const char * key, lv_indev_t * indev) {
    const char * const * choices;
    size_t count = text_entry_variant_group(key, text_entry_is_uppercase(), &choices);
    if (!count || !text_entry_variant_overlay || !text_entry_variant_panel) return;

    text_entry_variant_choice_count = count;
    const lv_font_t * popup_font = lv_obj_get_style_text_font(text_entry_qwerty_kb, LV_PART_ITEMS);
    for (size_t i = 0; i < 8; i++) {
        if (text_entry_variant_buttons[i]) {
            if (i < count) {
                text_entry_variant_choices[i] = choices[i];
                lv_obj_remove_flag(text_entry_variant_buttons[i], LV_OBJ_FLAG_HIDDEN);
                lv_obj_t * label = lv_obj_get_child(text_entry_variant_buttons[i], 0);
                lv_label_set_text(label, choices[i]);
                lv_obj_set_style_text_font(label, popup_font, 0);
            } else {
                text_entry_variant_choices[i] = NULL;
                lv_obj_add_flag(text_entry_variant_buttons[i], LV_OBJ_FLAG_HIDDEN);
            }
        }
    }

    int32_t cols = (int32_t) (count > 4 ? 4 : count);
    int32_t rows = (int32_t) ((count + 3) / 4);
    int32_t gap = BOARD_SCALE_PX(4);
    int32_t pad = BOARD_SCALE_PX(6);
    int32_t cell = BOARD_SCALE_PX(48);
    if (cell < 40) cell = 40;
    if (cell < popup_font->line_height + BOARD_SCALE_PX(8))
        cell = popup_font->line_height + BOARD_SCALE_PX(8);
    int32_t screen_w = BOARD_SCREEN_WIDTH;
    int32_t screen_h = BOARD_SCREEN_HEIGHT;
    int32_t width = cols * cell + (cols - 1) * gap + pad * 2;
    if (width > screen_w - 8) width = screen_w - 8;
    int32_t height = rows * cell + (rows - 1) * gap + pad * 2;
    lv_obj_set_size(text_entry_variant_panel, width, height);
    lv_obj_remove_flag(text_entry_variant_panel, LV_OBJ_FLAG_HIDDEN);

    lv_point_t point = { screen_w / 2, screen_h / 2 };
    if (indev) lv_indev_get_point(indev, &point);
    int32_t x = point.x - width / 2;
    int32_t y = point.y - height - BOARD_SCALE_PX(8);
    if (x < 4) x = 4;
    if (x + width > screen_w - 4) x = screen_w - width - 4;
    if (y < 4) y = 4;
    if (y + height > screen_h - 4) y = screen_h - height - 4;
    lv_obj_set_pos(text_entry_variant_panel, x, y);

    for (size_t i = 0; i < count; i++) {
        int32_t col = (int32_t) (i % 4);
        int32_t row = (int32_t) (i / 4);
        int32_t actual_cell = (width - 2 * pad - (cols - 1) * gap) / cols;
        lv_obj_set_size(text_entry_variant_buttons[i], actual_cell, cell);
        lv_obj_set_pos(text_entry_variant_buttons[i], pad + col * (actual_cell + gap), pad + row * (cell + gap));
    }
    lv_obj_remove_flag(text_entry_variant_overlay, LV_OBJ_FLAG_HIDDEN);
    /* Inline release can put the textarea above the shared keypad group.
     * Bring the transparent group forward so outside taps reach the shield. */
    lv_obj_move_foreground(text_entry_keypad_group);
    lv_obj_move_foreground(text_entry_variant_overlay);
}

void text_entry_qwerty_long_press_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_LONG_PRESSED) return;
    lv_obj_t * kb = lv_event_get_current_target(e);
    uint32_t btn = lv_buttonmatrix_get_selected_button(kb);
    if (btn == LV_BUTTONMATRIX_BUTTON_NONE) return;
    const char * txt = lv_buttonmatrix_get_button_text(kb, btn);
    if (!txt || lv_buttonmatrix_has_button_ctrl(kb, btn, LV_BUTTONMATRIX_CTRL_CUSTOM_1)) return;
    const char * const * choices;
    if (!text_entry_variant_group(txt, text_entry_is_uppercase(), &choices)) return;
    text_entry_variant_swallow_release = true;
    text_entry_variant_show(txt, lv_event_get_indev(e));
}

void text_entry_variant_cancel_event_cb(lv_event_t * e) {
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESS_LOST) {
        text_entry_variant_swallow_release = false;
        text_entry_variant_close();
    } else if (code == LV_EVENT_GESTURE) {
        text_entry_variant_close();
    }
}

void text_entry_variant_release_cb(lv_event_t * e) {
    /* Buttonmatrix sends VALUE_CHANGED from its class RELEASED handler first.
     * Clear the guard afterwards, including releases that slid off the key. */
    if (lv_event_get_code(e) == LV_EVENT_RELEASED)
        text_entry_variant_swallow_release = false;
}

/* The accented letters a long press offers. */
void text_entry_build_variant_popover(lv_obj_t * parent, const lv_font_t * font) {
    lv_obj_t * overlay = lv_obj_create(parent);
    text_entry_variant_overlay = overlay;
    lv_obj_set_size(overlay, lv_pct(100), lv_pct(100));
    lv_obj_set_pos(overlay, 0, 0);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(overlay, 0, 0);
    lv_obj_set_style_pad_all(overlay, 0, 0);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(overlay, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(overlay, text_entry_variant_overlay_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(overlay, text_entry_variant_overlay_cb, LV_EVENT_DELETE, NULL);
    lv_obj_add_event_cb(overlay, text_entry_variant_cancel_event_cb, LV_EVENT_GESTURE, NULL);

    lv_obj_t * panel = lv_obj_create(overlay);
    text_entry_variant_panel = panel;
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_add_style(panel, &style_theme_card_bg, 0);
    lv_obj_set_style_border_width(panel, BOARD_SCALE_PX(2), 0);
    lv_obj_add_style(panel, gui_theme_accent_outline_style(), 0);
    lv_obj_set_style_radius(panel, BOARD_SCALE_PX(10), 0);
    lv_obj_set_style_pad_all(panel, 0, 0);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);

    for (size_t i = 0; i < 8; i++) {
        lv_obj_t * button = lv_obj_create(panel);
        text_entry_variant_buttons[i] = button;
        lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
        lv_obj_add_style(button, &style_theme_card_bg, 0);
        lv_obj_add_style(button, &list_row_pressed_style, LV_STATE_PRESSED);
        lv_obj_set_style_radius(button, BOARD_SCALE_PX(8), 0);
        lv_obj_set_style_border_width(button, 0, 0);
        lv_obj_set_style_pad_all(button, 0, 0);
        lv_obj_remove_flag(button, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_PRESS_LOCK);
        lv_obj_add_flag(button, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_event_cb(button, text_entry_variant_select_cb, LV_EVENT_CLICKED, (void *) (uintptr_t) i);
        lv_obj_t * label = lv_label_create(button);
        lv_obj_add_style(label, &style_theme_text_primary, 0);
        lv_obj_set_style_text_font(label, font, 0);
        lv_obj_center(label);
    }
    lv_obj_add_flag(panel, LV_OBJ_FLAG_HIDDEN);
}

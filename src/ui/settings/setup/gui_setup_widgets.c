/* The building blocks of the setup pages: header, progress, cards and pictures. */
#include "gui_setup_internal.h"
#include "../../appearance/brand_marks.h"
#include "../../text/i18n/i18n.h"
#include <string.h>

void setup_add_badge_title(lv_obj_t * parent, setup_badge_t kind, const char * glyph, const char * title) {
    bool round = kind != BADGE_GLYPH || strcmp(glyph, LV_SYMBOL_WIFI) == 0;
    lv_obj_t * line = lv_obj_create(parent);
    lv_obj_set_size(line, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(line, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(line, 0, 0);
    lv_obj_set_style_pad_all(line, 0, 0);
    lv_obj_set_style_pad_column(line, BOARD_SCALE_PX(14), 0);
    lv_obj_set_flex_flow(line, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(line, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    setup_no_scrollbar(line);
    lv_obj_t * badge = lv_obj_create(line);
    lv_obj_set_size(badge, BOARD_SCALE_PX(56), BOARD_SCALE_PX(56));
    lv_obj_set_style_radius(badge, round ? LV_RADIUS_CIRCLE : SETUP_RADIUS, 0);
    lv_obj_set_style_bg_color(badge, lv_color_hex(GUI_COLOR_PANEL), 0);
    lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(badge, LV_MAX(1, SETUP_FRAME_W / 2), 0);
    lv_obj_set_style_border_color(badge, lv_color_mix(SETUP_TEXT, lv_color_hex(GUI_COLOR_PANEL), 51), 0);
    lv_obj_set_style_pad_all(badge, 0, 0);
    setup_no_scrollbar(badge);
    if (kind == BADGE_DISC) {
        /* Your music: a small record, darker than the badge, outlined. */
        lv_obj_t * disc = lv_obj_create(badge);
        lv_obj_set_size(disc, BOARD_SCALE_PX(38), BOARD_SCALE_PX(38));
        lv_obj_center(disc);
        lv_obj_set_style_radius(disc, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(disc, SETUP_BG, 0);
        lv_obj_set_style_bg_opa(disc, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(disc, LV_MAX(1, SETUP_FRAME_W / 2), 0);
        lv_obj_set_style_border_color(disc, SETUP_MUTED, 0);
        setup_no_scrollbar(disc);
        lv_obj_t * center = lv_obj_create(disc);
        lv_obj_set_size(center, BOARD_SCALE_PX(14), BOARD_SCALE_PX(14));
        lv_obj_center(center);
        lv_obj_set_style_radius(center, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(center, SETUP_TEXT, 0);
        lv_obj_set_style_bg_opa(center, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(center, 0, 0);
        setup_no_scrollbar(center);
        lv_obj_t * heading = setup_label(line, title, GUI_FONT_ROLE_TITLE, SETUP_TEXT, 0);
        lv_obj_set_flex_grow(heading, 1);
        return;
    }
    if (kind == BADGE_TILES) {
        /* Plugins: a 2x2 grid of tiles, the first one brighter. */
        lv_obj_t * grid = lv_obj_create(badge);
        lv_obj_set_size(grid, BOARD_SCALE_PX(44), BOARD_SCALE_PX(44));
        lv_obj_center(grid);
        lv_obj_set_style_bg_opa(grid, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(grid, 0, 0);
        lv_obj_set_style_pad_all(grid, 0, 0);
        lv_obj_set_style_pad_row(grid, BOARD_SCALE_PX(5), 0);
        lv_obj_set_style_pad_column(grid, BOARD_SCALE_PX(5), 0);
        lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
        lv_obj_set_flex_align(grid, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        setup_no_scrollbar(grid);
        for (int i = 0; i < 4; ++i) {
            lv_obj_t * tile = lv_obj_create(grid);
            lv_obj_set_size(tile, BOARD_SCALE_PX(18), BOARD_SCALE_PX(18));
            lv_obj_set_style_radius(tile, BOARD_SCALE_PX(5), 0);
            lv_obj_set_style_bg_color(tile, i == 0 ? SETUP_TEXT : SETUP_MUTED, 0);
            lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(tile, 0, 0);
            setup_no_scrollbar(tile);
        }
        lv_obj_t * heading = setup_label(line, title, GUI_FONT_ROLE_TITLE, SETUP_TEXT, 0);
        lv_obj_set_flex_grow(heading, 1);
        return;
    }
    lv_obj_t * mark = lv_label_create(badge);
    lv_label_set_text(mark, glyph);
    lv_obj_set_style_text_font(mark, gui_theme_font(GUI_FONT_ROLE_TITLE), 0);
    lv_obj_set_style_text_color(mark, SETUP_TEXT, 0);
    lv_obj_center(mark);
    /* The Wi-Fi glyph's box is centred, but its weight sits in the wide top
     * arcs; nudge it down so it reads as centred in the circle. */
    if (strcmp(glyph, LV_SYMBOL_WIFI) == 0) lv_obj_set_style_translate_y(mark, BOARD_SCALE_PX(3), 0);
    setup_no_scrollbar(mark);
    lv_obj_t * heading = setup_label(line, title, GUI_FONT_ROLE_TITLE, SETUP_TEXT, 0);
    lv_obj_set_flex_grow(heading, 1);
}

/* A padded card on the group surface, for buttons and captions. */
lv_obj_t * setup_card(lv_obj_t * parent) {
    lv_obj_t * card = setup_group(parent);
    lv_obj_set_style_pad_all(card, BOARD_SCALE_PX(16), 0);
    lv_obj_set_style_pad_row(card, BOARD_SCALE_PX(10), 0);
    return card;
}

void setup_add_page_title(lv_obj_t * parent, const char * title, const char * detail) {
    if (title) setup_label(parent, title, GUI_FONT_ROLE_TITLE, SETUP_TEXT, LV_PCT(100));
    if (detail) {
        lv_obj_t * sub = setup_label(parent, detail, GUI_FONT_ROLE_BODY, SETUP_MUTED, LV_PCT(100));
        lv_obj_set_style_text_line_space(sub, BOARD_SCALE_PX(3), 0);
    }
}

/* Back, the "Quick setup" title, and Skip where a setup_step may be skipped. */
void setup_add_header(void) {
    lv_obj_t * header = lv_obj_create(setup_content);
    lv_obj_set_width(header, LV_PCT(100));
    lv_obj_set_height(header, BOARD_SCALE_PX(60));
    lv_obj_set_style_bg_opa(header, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(header, 0, 0);
    lv_obj_set_style_pad_all(header, 0, 0);
    lv_obj_set_flex_flow(header, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(header, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    setup_no_scrollbar(header);
    lv_obj_t * back = lv_button_create(header);
    lv_obj_set_size(back, BOARD_SCALE_PX(56), BOARD_SCALE_PX(56));
    lv_obj_set_style_bg_opa(back, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_color(back, setup_pressed(), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(back, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_radius(back, SETUP_RADIUS, 0);
    lv_obj_set_style_border_width(back, 0, 0);
    lv_obj_set_style_shadow_width(back, 0, 0);
    lv_obj_set_style_pad_all(back, 0, 0);
    setup_no_scrollbar(back);
    if (setup_step > STEP_WELCOME) {
        lv_obj_add_event_cb(back, setup_back_cb, LV_EVENT_CLICKED, NULL);
        lv_obj_t * arrow = lv_label_create(back);
        lv_label_set_text(arrow, LV_SYMBOL_LEFT);
        lv_obj_set_style_text_font(arrow, gui_theme_font(GUI_FONT_ROLE_ROW), 0);
        lv_obj_set_style_text_color(arrow, SETUP_TEXT, 0);
        lv_obj_center(arrow);
        setup_no_scrollbar(arrow);
    } else {
        lv_obj_remove_flag(back, LV_OBJ_FLAG_CLICKABLE);
    }
    lv_obj_t * kicker = lv_label_create(header);
    lv_label_set_text(kicker, TR("Quick setup"));
    lv_obj_set_style_text_font(kicker, gui_theme_font(GUI_FONT_ROLE_ROW), 0);
    lv_obj_set_style_text_color(kicker, SETUP_TEXT, 0);
    lv_label_set_long_mode(kicker, LV_LABEL_LONG_DOT);
    lv_obj_set_size(kicker, 0, lv_font_get_line_height(gui_theme_font(GUI_FONT_ROLE_ROW)));
    lv_obj_set_flex_grow(kicker, 1);
    setup_no_scrollbar(kicker);
    if (setup_step == STEP_WIFI || setup_step == STEP_PLUGINS) {
        lv_obj_t * skip = setup_button(header, TR("Skip for now"), false, setup_skip_cb);
        lv_point_t skip_text_size;
        lv_text_get_size(&skip_text_size, TR("Skip for now"), gui_theme_font(GUI_FONT_ROLE_STATUS),
                         0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        int32_t skip_width = skip_text_size.x + BOARD_SCALE_PX(28);
        if (skip_width < BOARD_SCALE_PX(120)) skip_width = BOARD_SCALE_PX(120);
        if (skip_width > BOARD_SCALE_PX(160)) skip_width = BOARD_SCALE_PX(160);
        /* Keep the setup_step title's normal size beside Skip; only a translation
         * too long for the remaining space drops to the smaller font. */
        lv_point_t title_size;
        lv_text_get_size(&title_size, TR("Quick setup"), gui_theme_font(GUI_FONT_ROLE_ROW),
                         0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        int32_t room = lv_display_get_horizontal_resolution(NULL) - 2 * BOARD_SCALE_PX(20) -
                       BOARD_SCALE_PX(56) - skip_width - 2 * lv_obj_get_style_pad_column(header, 0);
        if (title_size.x > room) {
            lv_obj_set_style_text_font(kicker, gui_theme_font(GUI_FONT_ROLE_STATUS), 0);
            lv_obj_set_height(kicker, lv_font_get_line_height(gui_theme_font(GUI_FONT_ROLE_STATUS)));
        }
        lv_obj_set_size(skip, skip_width, BOARD_SCALE_PX(56));
        lv_obj_set_style_pad_ver(skip, 0, 0);
        lv_obj_set_style_pad_hor(skip, BOARD_SCALE_PX(8), 0);
        lv_obj_t * skip_caption = lv_obj_get_child(skip, 0);
        lv_obj_set_width(skip_caption, LV_PCT(100));
        lv_label_set_long_mode(skip_caption, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(skip_caption, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(skip_caption, gui_theme_font(GUI_FONT_ROLE_STATUS), 0);
        lv_obj_set_ext_click_area(skip, BOARD_SCALE_PX(6));
    }
}

/* One thin bar: how far through the steps this page is. */
void setup_add_progress(void) {
    const int total = setup_step_position(STEP_GESTURES);
    int done = setup_step_position(setup_step);
    if (done > total) done = total;
    lv_obj_t * track = lv_obj_create(setup_content);
    lv_obj_set_size(track, LV_PCT(100), BOARD_SCALE_PX(4));
    lv_obj_set_style_bg_color(track, setup_frame(), 0);
    lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(track, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(track, 0, 0);
    lv_obj_set_style_pad_all(track, 0, 0);
    setup_no_scrollbar(track);
    lv_obj_t * fill = lv_obj_create(track);
    lv_obj_set_size(fill, LV_PCT(total > 0 ? done * 100 / total : 0), LV_PCT(100));
    lv_obj_set_style_bg_color(fill, accent_lv_color(), 0);
    lv_obj_set_style_bg_opa(fill, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(fill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(fill, 0, 0);
    setup_no_scrollbar(fill);
}

static void welcome_wordmark_deleted_cb(lv_event_t * e) {
    (void)e;
    setup_welcome_wordmark = NULL;
}

/* One alpha-only brand image tinted with color and scaled for the panel. */
lv_obj_t * setup_brand_image(lv_obj_t * parent, const lv_image_dsc_t * src, lv_color_t color) {
    lv_obj_t * image = lv_image_create(parent);
    lv_image_set_src(image, src);
    lv_obj_set_style_image_recolor(image, color, 0);
    lv_obj_set_style_image_recolor_opa(image, LV_OPA_COVER, 0);
    if (BOARD_SCREEN_WIDTH != BOARD_REFERENCE_WIDTH) {
        lv_image_set_scale(image, LV_SCALE_NONE * BOARD_SCREEN_WIDTH / BOARD_REFERENCE_WIDTH);
        lv_obj_set_size(image, BOARD_SCALE_PX(src->header.w), BOARD_SCALE_PX(src->header.h));
    }
    lv_obj_remove_flag(image, LV_OBJ_FLAG_CLICKABLE);
    setup_no_scrollbar(image);
    return image;
}

/* The "compás" wordmark above the setup overview. */
void setup_add_brand_wordmark(lv_obj_t * parent) {
    lv_obj_t * holder = lv_obj_create(parent);
    lv_obj_set_size(holder, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(holder, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(holder, 0, 0);
    lv_obj_set_style_pad_all(holder, 0, 0);
    lv_obj_set_style_pad_top(holder, BOARD_SCALE_PX(44), 0);
    lv_obj_set_style_pad_bottom(holder, BOARD_SCALE_PX(36), 0);
    lv_obj_set_flex_flow(holder, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(holder, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    setup_no_scrollbar(holder);
    setup_welcome_wordmark = setup_brand_image(holder, &brand_wordmark, SETUP_TEXT);
    lv_obj_add_event_cb(holder, welcome_wordmark_deleted_cb, LV_EVENT_DELETE, NULL);
}

static const char * const journey_icons[] = {
    LV_SYMBOL_SETTINGS, LV_SYMBOL_GPS, LV_SYMBOL_WIFI, LV_SYMBOL_LIST,
    LV_SYMBOL_IMAGE, LV_SYMBOL_AUDIO
};
static const char * const journey_names[] = {
    N_("Language"), N_("Time zone"), N_("Wi-Fi"), N_("Plugins"),
    N_("Layout"), N_("Music")
};

static void journey_chip_size_cb(lv_event_t * event) {
    if (lv_event_get_code(event) != LV_EVENT_SIZE_CHANGED) return;
    lv_obj_t * chip = lv_event_get_current_target(event);
    lv_obj_t * icon = lv_obj_get_child(chip, 0);
    lv_obj_t * name = lv_obj_get_child(chip, 1);
    if (!icon || !name) return;

    int32_t available = lv_obj_get_width(chip) -
        lv_obj_get_style_pad_left(chip, 0) - lv_obj_get_style_pad_right(chip, 0) -
        lv_obj_get_width(icon) - lv_obj_get_style_pad_column(chip, 0);
    if (available < 1) available = 1;
    lv_point_t text_size;
    lv_text_get_size(&text_size, lv_label_get_text(name), lv_obj_get_style_text_font(name, 0),
                     0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    int32_t name_width = text_size.x < available ? text_size.x : available;
    if (name_width < 1) name_width = 1;
    if (lv_obj_get_width(name) != name_width) lv_obj_set_width(name, name_width);
}

/* The steps ahead, on the welcome page; the current one is outlined. */
void setup_add_journey(void) {
    const lv_font_t * icon_font = gui_theme_font(GUI_FONT_ROLE_ROW);
    int32_t icon_column_width = BOARD_SCALE_PX(32);
    for (size_t i = 0; i < sizeof(journey_icons) / sizeof(journey_icons[0]); ++i) {
        lv_point_t icon_size;
        lv_text_get_size(&icon_size, journey_icons[i], icon_font, 0, 0,
                         LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        if (icon_size.x > icon_column_width) icon_column_width = icon_size.x;
    }
    lv_obj_t * panel = setup_group(setup_body);
    /* The welcome overview absorbs the remaining body height so its entries
     * are spaced through the card and the action remains anchored below. */
    lv_obj_set_height(panel, 0);
    lv_obj_set_flex_grow(panel, 1);
    lv_obj_set_style_pad_all(panel, BOARD_SCALE_PX(12), 0);
    lv_obj_set_style_pad_row(panel, BOARD_SCALE_PX(8), 0);
    lv_obj_set_flex_align(panel, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    setup_no_scrollbar(panel);
    lv_obj_t * heading = lv_label_create(panel);
    lv_label_set_text(heading, TR("Your setup journey"));
    lv_obj_set_width(heading, LV_PCT(100));
    lv_label_set_long_mode(heading, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(heading, gui_theme_font(GUI_FONT_ROLE_STATUS), 0);
    lv_obj_set_style_text_color(heading, SETUP_MUTED, 0);
    lv_obj_set_style_text_align(heading, LV_TEXT_ALIGN_CENTER, 0);
    const int position = setup_step_position(setup_step);
    for (int row_index = 0; row_index < 3; ++row_index) {
        lv_obj_t * row = lv_obj_create(panel);
        lv_obj_set_width(row, LV_PCT(100));
        lv_obj_set_height(row, 0);
        lv_obj_set_flex_grow(row, 1);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_style_pad_column(row, BOARD_SCALE_PX(6), 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        setup_no_scrollbar(row);
        int start = row_index * 2;
        int end = start + 2;
        if (end > 6) end = 6;
        for (int i = start; i < end; ++i) {
            lv_obj_t * chip = lv_obj_create(row);
            lv_obj_set_height(chip, LV_PCT(100));
            lv_obj_set_flex_grow(chip, 1);
            /* Breeze buttons: Button background, rounded rectangle, frame
             * outline; the accent outlines only the current setup_step. */
            lv_obj_set_style_bg_color(chip, lv_color_hex(GUI_COLOR_PANEL), 0);
            lv_obj_set_style_bg_opa(chip, LV_OPA_COVER, 0);
            lv_obj_set_style_radius(chip, SETUP_RADIUS, 0);
            lv_obj_set_style_border_width(chip, LV_MAX(1, SETUP_FRAME_W / 2), 0);
            lv_obj_set_style_border_color(chip, i + 1 == position ? accent_lv_color()
                : lv_color_mix(SETUP_TEXT, lv_color_hex(GUI_COLOR_PANEL), 51), 0);
            setup_no_scrollbar(chip);
            lv_obj_set_style_pad_top(chip, 0, 0);
            lv_obj_set_style_pad_bottom(chip, 0, 0);
            lv_obj_set_style_pad_left(chip, BOARD_SCALE_PX(9), 0);
            lv_obj_set_style_pad_right(chip, BOARD_SCALE_PX(9), 0);
            lv_obj_set_flex_flow(chip, LV_FLEX_FLOW_ROW);
            lv_obj_set_style_pad_column(chip, BOARD_SCALE_PX(10), 0);
            lv_obj_set_flex_align(chip, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            lv_obj_add_event_cb(chip, journey_chip_size_cb, LV_EVENT_SIZE_CHANGED, NULL);
            lv_obj_t * icon = lv_label_create(chip);
            lv_label_set_text(icon, journey_icons[i]);
            lv_obj_set_width(icon, icon_column_width);
            lv_obj_set_style_text_color(icon, i + 1 <= position ? accent_lv_color() : SETUP_MUTED, 0);
            lv_obj_set_style_text_font(icon, icon_font, 0);
            lv_obj_set_style_text_align(icon, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_t * name = lv_label_create(chip);
            lv_label_set_text(name, TR(journey_names[i]));
            lv_obj_set_style_text_color(name, SETUP_TEXT, 0);
            lv_obj_set_style_text_font(name, gui_theme_font(
                BOARD_SCREEN_WIDTH < BOARD_REFERENCE_WIDTH ? GUI_FONT_ROLE_BODY : GUI_FONT_ROLE_ROW), 0);
            lv_obj_set_width(name, LV_SIZE_CONTENT);
            lv_label_set_long_mode(name, LV_LABEL_LONG_WRAP);
            setup_no_scrollbar(icon);
            setup_no_scrollbar(name);
        }
    }
}

/* A suggested plugin card: icon, name and description, and its checkbox as
 * the last child (plugin_network_refresh() and setup_style_plugin_selection()
 * rely on that). A selected card is outlined in the accent. */
lv_obj_t * setup_suggested_plugin(lv_obj_t * parent, const char * name, const char * description,
                                  const char * id, bool equalizer) {
    lv_obj_t * row = lv_obj_create(parent);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_min_height(row, BOARD_SCALE_PX(88), 0);
    lv_obj_set_style_radius(row, SETUP_RADIUS, 0);
    lv_obj_set_style_bg_color(row, SETUP_SURFACE, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(row, setup_pressed(), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(row, SETUP_FRAME_W, 0);
    lv_obj_set_style_border_color(row, setup_frame(), 0);
    lv_obj_set_style_pad_all(row, BOARD_SCALE_PX(16), 0);
    lv_obj_set_style_pad_column(row, BOARD_SCALE_PX(14), 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    setup_no_scrollbar(row);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(row, setup_suggested_plugin_cb, LV_EVENT_CLICKED, (void *)id);
    lv_obj_t * badge = lv_obj_create(row);
    lv_obj_set_size(badge, BOARD_SCALE_PX(56), BOARD_SCALE_PX(56));
    lv_obj_set_style_radius(badge, SETUP_RADIUS, 0);
    lv_obj_set_style_bg_color(badge, lv_color_hex(GUI_COLOR_PANEL), 0);
    lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(badge, LV_MAX(1, SETUP_FRAME_W / 2), 0);
    lv_obj_set_style_border_color(badge, lv_color_mix(SETUP_TEXT, lv_color_hex(GUI_COLOR_PANEL), 51), 0);
    lv_obj_set_style_pad_all(badge, 0, 0);
    setup_no_scrollbar(badge);
    lv_obj_remove_flag(badge, LV_OBJ_FLAG_CLICKABLE);
    if (equalizer) {
        static const int heights[] = { 16, 30, 22 };
        for (int i = 0; i < 3; ++i) {
            lv_obj_t * bar = lv_obj_create(badge);
            lv_obj_set_size(bar, BOARD_SCALE_PX(5), BOARD_SCALE_PX(heights[i]));
            lv_obj_align(bar, LV_ALIGN_CENTER, BOARD_SCALE_PX((i - 1) * 11), 0);
            lv_obj_set_style_radius(bar, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(bar, SETUP_TEXT, 0);
            lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(bar, 0, 0);
            setup_no_scrollbar(bar);
            lv_obj_remove_flag(bar, LV_OBJ_FLAG_CLICKABLE);
        }
    } else {
        lv_obj_t * glyph = setup_label(badge, LV_SYMBOL_VOLUME_MAX, GUI_FONT_ROLE_ROW, SETUP_TEXT, LV_SIZE_CONTENT);
        lv_obj_center(glyph);
    }
    lv_obj_t * text = lv_obj_create(row);
    lv_obj_set_size(text, 0, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(text, 1);
    lv_obj_set_style_bg_opa(text, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(text, 0, 0);
    lv_obj_set_style_pad_all(text, 0, 0);
    lv_obj_set_style_pad_row(text, BOARD_SCALE_PX(5), 0);
    lv_obj_set_flex_flow(text, LV_FLEX_FLOW_COLUMN);
    setup_no_scrollbar(text);
    lv_obj_remove_flag(text, LV_OBJ_FLAG_CLICKABLE);
    setup_label(text, name, GUI_FONT_ROLE_BODY, SETUP_TEXT, LV_PCT(100));
    lv_obj_t * desc = setup_label(text, description, GUI_FONT_ROLE_SUBTEXT, SETUP_MUTED, LV_PCT(100));
    lv_label_set_long_mode(desc, LV_LABEL_LONG_DOT);
    lv_obj_set_height(desc, 2 * lv_font_get_line_height(gui_theme_font(GUI_FONT_ROLE_SUBTEXT)));
    lv_obj_t * check = lv_checkbox_create(row);
    lv_checkbox_set_text(check, "");
    lv_obj_set_style_text_font(check, gui_theme_font(GUI_FONT_ROLE_ROW), 0);
    lv_obj_set_style_bg_opa(check, LV_OPA_TRANSP, LV_PART_INDICATOR);
    lv_obj_set_style_border_color(check, setup_frame(), LV_PART_INDICATOR);
    lv_obj_set_style_border_width(check, SETUP_FRAME_W, LV_PART_INDICATOR);
    lv_obj_set_style_radius(check, BOARD_SCALE_PX(6), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(check, accent_lv_color(), LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_bg_opa(check, LV_OPA_COVER, LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_border_color(check, accent_lv_color(), LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_bg_image_src(check, LV_SYMBOL_OK, LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_text_font(check, gui_theme_font(GUI_FONT_ROLE_ROW), LV_PART_INDICATOR);
    lv_obj_set_style_text_color(check, setup_on_accent(), LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_remove_flag(check, LV_OBJ_FLAG_EVENT_BUBBLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_ext_click_area(check, BOARD_SCALE_PX(8));
    lv_obj_add_event_cb(check, setup_suggested_checkbox_cb, LV_EVENT_VALUE_CHANGED, (void *)id);
    setup_style_plugin_selection(row, id);
    return row;
}

/* An invisible full-width box, as tall as its setup_content, that lays out its children. */
lv_obj_t * setup_plain_container(lv_obj_t * parent, lv_flex_flow_t flow) {
    lv_obj_t * box = lv_obj_create(parent);
    lv_obj_set_size(box, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_set_flex_flow(box, flow);
    setup_no_scrollbar(box);
    return box;
}

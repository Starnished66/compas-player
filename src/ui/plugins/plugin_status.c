#include "plugin_status.h"
#include "../../plugins/manager/plugin_manager.h"
#include "../appearance/gui_theme.h"
#include "../text/rendering/fallback_font.h"
#include "../widgets/builders/screen_builders.h"
#include "../widgets/builders/gui_play_bar.h"
#include "../../core/system/runtime/board_config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


typedef struct {
    lv_obj_t * column, * art, * ring, * bolt, * value, * label;
    char image[256];
} status_gauge_view_t;

typedef struct {
    lv_obj_t * column, * button, * icon, * label;
    char image[256];
    int slot, row;
} status_tab_view_t;

struct plugin_status_view {
    lv_obj_t * caption, * columns, * tabs, * tabs_title;
    status_gauge_view_t gauges[PLUGIN_STATUS_MAX];
    status_tab_view_t tab[PLUGIN_STATUS_MAX];
};

static lv_obj_t * status_box(lv_obj_t * parent, lv_flex_flow_t flow) {
    lv_obj_t * box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(box, flow);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(box, BOARD_SCALE_PX(8), 0);
    lv_obj_set_style_pad_column(box, BOARD_SCALE_PX(8), 0);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    return box;
}

static lv_obj_t * status_label(lv_obj_t * parent, gui_font_role_t role) {
    lv_obj_t * label = lv_label_create(parent);
    lv_obj_add_style(label, &style_theme_text_primary, 0);
    lv_obj_set_style_text_font(label, gui_theme_font(role), 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(label, "");
    return label;
}

/* Only replace the cosmetic image when its path changes. Missing images do
 * not leave LVGL's error placeholder in a plugin page. */
static void status_image(lv_obj_t * parent, lv_obj_t ** image, char * previous,
                         const char * path, int size, lv_color_t color) {
    if (strcmp(previous, path) != 0) {
        if (*image) lv_obj_delete(*image);
        *image = NULL;
        snprintf(previous, 256, "%s", path);
        if (path[0]) *image = plugin_icon_create(parent, path, size);
    }
    if (*image) {
        lv_obj_t * bitmap = lv_obj_get_child(*image, 0);
        lv_obj_set_style_image_recolor(bitmap, color, 0);
        lv_obj_set_style_image_recolor_opa(bitmap, LV_OPA_COVER, 0);
        lv_obj_center(*image);
    }
}

static void status_deleted(lv_event_t * e) { free(lv_event_get_user_data(e)); }
static void status_selected(lv_event_t * e) {
    status_tab_view_t * tab = lv_event_get_user_data(e);
    plugin_manager_settings_list_row_selected(tab->slot, tab->row);
}

static void status_build_gauge(status_gauge_view_t * g, lv_obj_t * parent) {
    g->column = status_box(parent, LV_FLEX_FLOW_COLUMN);
    g->art = status_box(g->column, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_height(g->art, BOARD_SCALE_PX(96));
    g->ring = lv_arc_create(g->column);
    lv_obj_set_size(g->ring, BOARD_SCALE_PX(72), BOARD_SCALE_PX(72));
    lv_arc_set_rotation(g->ring, 270);
    lv_arc_set_bg_angles(g->ring, 0, 360);
    lv_arc_set_range(g->ring, 0, 100);
    lv_obj_set_style_arc_width(g->ring, BOARD_SCALE_PX(5), LV_PART_MAIN);
    lv_obj_set_style_arc_width(g->ring, BOARD_SCALE_PX(5), LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(g->ring, LV_OPA_20, LV_PART_MAIN);
    lv_obj_remove_style(g->ring, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(g->ring, LV_OBJ_FLAG_CLICKABLE);
    g->bolt = status_label(g->ring, GUI_FONT_ROLE_SUBTEXT);
    lv_label_set_text(g->bolt, LV_SYMBOL_CHARGE);
    lv_obj_center(g->bolt);
    g->value = status_label(g->column, GUI_FONT_ROLE_BODY);
    lv_obj_set_width(g->value, LV_PCT(100));
    lv_label_set_long_mode(g->value, LV_LABEL_LONG_WRAP);
    g->label = status_label(g->column, GUI_FONT_ROLE_STATUS);
    lv_obj_set_width(g->label, LV_PCT(100));
    lv_label_set_long_mode(g->label, LV_LABEL_LONG_WRAP);
}

static void status_build_tab(status_tab_view_t * tab, lv_obj_t * parent, int slot) {
    tab->slot = slot;
    tab->column = status_box(parent, LV_FLEX_FLOW_COLUMN);
    tab->button = gui_pill_button(tab->column, BOARD_SCALE_PX(100), BOARD_SCALE_PX(72), "", false,
                                 status_selected, tab);
    tab->label = lv_obj_get_child(tab->button, 0);
    lv_obj_set_height(tab->label, LV_SIZE_CONTENT);
    lv_obj_set_style_text_font(tab->label, gui_theme_font(GUI_FONT_ROLE_STATUS), 0);
    lv_label_set_long_mode(tab->label, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(tab->label, LV_TEXT_ALIGN_CENTER, 0);
}

plugin_status_view_t * plugin_status_build(lv_obj_t * parent, int slot) {
    plugin_status_view_t * view = calloc(1, sizeof(*view));
    if (!view) return NULL;
    lv_obj_t * body = status_box(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_event_cb(body, status_deleted, LV_EVENT_DELETE, view);
    /* Keep the shared section header on the list's text inset.
     * Gauges and tabs retain their own narrower, centered column widths. */
    lv_obj_set_style_pad_ver(body, BOARD_SCALE_PX(12), 0);
    lv_obj_set_style_pad_row(body, BOARD_SCALE_PX(20), 0);
    view->caption = status_label(body, GUI_FONT_ROLE_SUBTEXT);
    lv_obj_add_style(view->caption, &style_theme_text_muted, 0);
    lv_obj_set_width(view->caption, pill_row_default_width() - BOARD_SCALE_PX(24));
    lv_label_set_long_mode(view->caption, LV_LABEL_LONG_DOT);
    view->columns = status_box(body, LV_FLEX_FLOW_ROW);
    /* Tops line up when only one gauge's label wraps. */
    lv_obj_set_flex_align(view->columns, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER);
    view->tabs_title = add_section_header(body, "");
    view->tabs = status_box(body, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(view->tabs, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER);
    for (int i = 0; i < PLUGIN_STATUS_MAX; i++) {
        status_build_gauge(&view->gauges[i], view->columns);
        status_build_tab(&view->tab[i], view->tabs, slot);
    }
    return view;
}

static void status_update_gauge(status_gauge_view_t * g, const plugin_status_gauge_t * item,
                                int width, lv_color_t foreground) {
    lv_obj_set_width(g->column, width);
    lv_obj_t * image = lv_obj_get_child(g->art, 0);
    status_image(g->art, &image, g->image, item->image, BOARD_SCALE_PX(88), foreground);
    lv_obj_set_flag(g->art, LV_OBJ_FLAG_HIDDEN, image == NULL);
    lv_color_t color = !item->no_low_warning && !item->charging && item->percent >= 0 && item->percent < 5
                           ? lv_color_hex(GUI_COLOR_BATTERY_WARNING) : foreground;
    lv_arc_set_value(g->ring, item->percent < 0 ? 0 : item->percent);
    lv_obj_set_style_arc_color(g->ring, foreground, LV_PART_MAIN);
    lv_obj_set_style_arc_color(g->ring, color, LV_PART_INDICATOR);
    lv_obj_set_style_text_color(g->bolt, color, 0);
    lv_obj_set_flag(g->bolt, LV_OBJ_FLAG_HIDDEN, !item->charging);
    bool big = item->value[0] != '\0';
    lv_obj_set_flag(g->ring, LV_OBJ_FLAG_HIDDEN, item->no_ring);
    lv_obj_set_flag(g->value, LV_OBJ_FLAG_HIDDEN, item->no_ring && !big);
    lv_obj_set_style_text_font(g->value, gui_theme_font(big ? GUI_FONT_ROLE_TITLE : GUI_FONT_ROLE_BODY), 0);
    if (big) lv_label_set_text(g->value, item->value);
    else if (item->percent < 0) lv_label_set_text(g->value, "-");
    else lv_label_set_text_fmt(g->value, "%d%%", item->percent);
    lv_label_set_text(g->label, item->label);
}

/* Measure whole space-delimited words, including unspaced CJK labels. */
static int status_word_width(const char * text, const lv_font_t * font) {
    char word[sizeof(((plugin_status_tab_t *)0)->label)];
    int widest = 0;
    while (*text) {
        size_t length = strcspn(text, " ");
        if (length >= sizeof(word)) length = sizeof(word) - 1;
        memcpy(word, text, length);
        word[length] = '\0';
        lv_point_t size;
        lv_text_get_size(&size, word, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_EXPAND);
        if (size.x > widest) widest = size.x;
        text += length;
        if (*text == ' ') text++;
    }
    return widest;
}

/* A label inside the pill keeps clear of its rounded ends; one under an icon
 * has the whole column. */
static int status_tab_text_width(const plugin_status_tab_t * item, int width) {
    return item->icon[0] ? width : width - BOARD_SCALE_PX(8);
}

static const lv_font_t * status_tab_font(const plugin_status_options_t * options, int width) {
    const lv_font_t * font = gui_theme_font(GUI_FONT_ROLE_STATUS);
    const int sizes[] = {18, 16, 12};
    for (size_t step = 0; ; step++) {
        bool fits = true;
        for (int i = 0; i < options->tab_count; i++)
            if (status_word_width(options->tabs[i].label, font) > status_tab_text_width(&options->tabs[i], width))
                fits = false;
        if (fits) return font;
        if (step == sizeof(sizes) / sizeof(sizes[0])) return NULL;
        const lv_font_t * smaller = fallback_font_fixed(sizes[step]);
        if (smaller->line_height < font->line_height) font = smaller;
    }
}

/* Insert explicit line breaks only at spaces; LVGL must not split words. */
static void status_tab_text(lv_obj_t * label, const char * text, const lv_font_t * font, int width) {
    char wrapped[sizeof(((plugin_status_tab_t *)0)->label)];
    snprintf(wrapped, sizeof(wrapped), "%s", text);
    char * line = wrapped, * space = NULL;
    for (char * end = wrapped; ; end++) {
        if (*end != ' ' && *end != '\0') continue;
        char saved = *end;
        *end = '\0';
        lv_point_t size;
        lv_text_get_size(&size, line, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_EXPAND);
        if (size.x > width && space) {
            *space = '\n';
            line = space + 1;
        }
        *end = saved;
        if (!saved) break;
        space = end;
    }
    lv_label_set_text(label, wrapped);
}

static int status_update_tab(status_tab_view_t * tab, const plugin_status_tab_t * item,
                             int width, lv_color_t foreground, const lv_font_t * font, bool keep_height) {
    tab->row = item->row;
    lv_obj_set_width(tab->column, width);
    lv_obj_set_width(tab->button, width);
    lv_color_t color = item->selected
        ? lv_color_hex(gui_theme_prefers_light_text(accent_lv_color()) ? GUI_BREEZE_TEXT_ON_DARK : GUI_BREEZE_TEXT_ON_LIGHT)
        : foreground;
    lv_obj_set_style_bg_color(tab->button, accent_lv_color(), 0);
    lv_obj_set_style_bg_opa(tab->button, item->selected ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(tab->button, item->selected ? 0 : BOARD_SCALE_PX(2), 0);
    lv_obj_set_style_text_font(tab->label, font, 0);
    status_tab_text(tab->label, item->label, font, status_tab_text_width(item, width));
    lv_obj_set_width(tab->label, width);
    status_image(tab->button, &tab->icon, tab->image, item->icon, BOARD_SCALE_PX(44), color);

    lv_point_t size;
    lv_text_get_size(&size, item->label, gui_theme_font(GUI_FONT_ROLE_STATUS),
                     0, 0, width - BOARD_SCALE_PX(2), LV_TEXT_FLAG_NONE);
    /* A smaller font must not pull subsequent content upward. */
    lv_obj_set_style_min_height(tab->label, keep_height && tab->icon ? size.y : 0, 0);
    lv_obj_t * label_parent = tab->icon ? tab->column : tab->button;
    if (lv_obj_get_parent(tab->label) != label_parent)
        lv_obj_set_parent(tab->label, label_parent);
    lv_obj_set_style_text_color(tab->label, tab->icon ? foreground : color, 0);
    if (tab->icon) return BOARD_SCALE_PX_MIN(64, BOARD_MIN_TOUCH_PX);
    lv_obj_center(tab->label);
    lv_text_get_size(&size, lv_label_get_text(tab->label), font,
                     0, 0, width, LV_TEXT_FLAG_EXPAND);
    return size.y + BOARD_SCALE_PX(20);
}

static int status_column_width(int width, int count) {
    return (width - BOARD_SCALE_PX(8) * (count - 1)) / count;
}

static void status_update_tabs(plugin_status_view_t * view, const plugin_status_options_t * options,
                               int width, lv_color_t foreground) {
    lv_obj_set_flag(view->tabs, LV_OBJ_FLAG_HIDDEN, options->tab_count == 0);
    lv_label_set_text(view->tabs_title, options->tabs_title);
    lv_obj_set_flag(view->tabs_title, LV_OBJ_FLAG_HIDDEN,
                    !options->tabs_title[0] || options->tab_count == 0);
    int tab_width = options->tab_count ? status_column_width(width, options->tab_count) : width;
    const lv_font_t * font = status_tab_font(options, tab_width);
    bool single_row = font != NULL;
    /* Wrap equally sized columns; flex centers an incomplete final row. */
    if (!single_row) {
        tab_width = status_column_width(width, options->tab_count > 1 ? 2 : 1);
        font = gui_theme_font(GUI_FONT_ROLE_STATUS);
    }
    lv_obj_set_width(view->tabs, width);
    int tab_height = BOARD_MIN_TOUCH_PX;
    for (int i = 0; i < PLUGIN_STATUS_MAX; i++) {
        status_tab_view_t * tab = &view->tab[i];
        lv_obj_set_flag(tab->column, LV_OBJ_FLAG_HIDDEN, i >= options->tab_count);
        if (i >= options->tab_count) continue;
        const plugin_status_tab_t * item = &options->tabs[i];
        int height = status_update_tab(tab, item, tab_width, foreground, font, single_row);
        if (height > tab_height) tab_height = height;
    }
    for (int i = 0; i < options->tab_count; i++) {
        lv_obj_set_height(view->tab[i].button, tab_height);
        lv_obj_update_layout(view->tab[i].button);
    }
}

void plugin_status_update(plugin_status_view_t * view, const plugin_status_options_t * options) {
    if (!view) return;
    lv_label_set_text(view->caption, options->caption);
    lv_obj_set_flag(view->caption, LV_OBJ_FLAG_HIDDEN, !options->caption[0]);
    lv_color_t foreground = lv_obj_get_style_text_color(view->gauges[0].value, 0);
    int width = pill_row_default_width() - BOARD_SCALE_PX(24);
    lv_obj_set_flag(view->columns, LV_OBJ_FLAG_HIDDEN, options->gauge_count == 0);
    for (int i = 0; i < PLUGIN_STATUS_MAX; i++) {
        status_gauge_view_t * g = &view->gauges[i];
        lv_obj_set_flag(g->column, LV_OBJ_FLAG_HIDDEN, i >= options->gauge_count);
        if (i < options->gauge_count)
            status_update_gauge(g, &options->gauges[i], status_column_width(width, options->gauge_count), foreground);
    }
    status_update_tabs(view, options, width, foreground);
}

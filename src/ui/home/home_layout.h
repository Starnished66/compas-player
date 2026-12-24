#ifndef HOME_LAYOUT_H
#define HOME_LAYOUT_H

#include <stdbool.h>
#include <stdint.h>

/* LVGL-free Home layout config shared between plugin_ui_bindings.c and
 * gui_home.c. home_layout_tile_keys[] (defined in gui_home.c) publishes the
 * 7 native tile keys; plugins may also register and reorder custom tiles. */
#define HOME_LAYOUT_TILE_COUNT 7
#define HOME_LAYOUT_DEFAULT_TILE_COUNT 6
extern const char * const home_layout_tile_keys[HOME_LAYOUT_TILE_COUNT];

/* Hard upper bound on combined native + plugin Home tiles.
 * build_icon_grid_screen() sizes row_dsc to ICON_GRID_MAX_ROWS+1 (6+1) and
 * indexes row = i / 2 unchecked, so raising this without resizing row_dsc
 * corrupts grid state. Tile mode separately rejects >6 ordered items. */
#define HOME_LAYOUT_MAX_TILES 12

/* Per-tile style override. Home layout state lives only in memory (never
 * persisted to disk); when home_layout_config.configured is false, all other
 * fields are ignored and Home uses its built-in layout. */
typedef struct {
    bool has_bg_color;   uint32_t bg_color;
    bool has_text_color; uint32_t text_color;
    bool has_radius;     int32_t radius;

    /* List mode only (PLUGINS.md); ignored in tile mode. 0/""/false-with-
     * has_*==false all mean "unset, keep this tile's native default for
     * this field" -- independent per field, so a plugin can override just
     * one tile's color without having to also specify its size. */
    int32_t height;
    int32_t width;
    char align[8];      /* "", "left", "center", "right" */
    bool has_accessory; bool accessory;
    char text_size[8];  /* "", "small", "medium", "large", "mono" */
    bool has_icon;      bool icon;
} home_tile_override_t;

typedef struct {
    bool configured;
    bool list_mode;   /* false = tile mode (today's icon grid), true = pill-list rows */
    int32_t tile_gap; /* tile mode only -- build_icon_grid_screen() clamps this to 16-64 */
    int32_t row_gap;  /* list mode only, 0 = keep the native default row gap -- home_list_row_gap() caps it at 84, build_pill_list_screen() at LIST_ROW_HEIGHT */

    /* Theme-override-relative path (e.g. "home/background.png") applied only
     * to Home's root bg_image_src (not shared screen bg). Extension selects
     * LVGL's decoder; image is drawn centered unscaled at native panel size. */
    bool has_background_image;
    char background_image[64];

    /* Tile display order of native keys or plugin tile IDs. Omitted native
     * keys are hidden; unknown IDs are skipped and logged. order_count == 0
     * falls back to the default 6-native-tile order. */
    char order[HOME_LAYOUT_MAX_TILES][40];
    int order_count;

    /* Per-tile style overrides -- keyed by name (native key or plugin tile
     * id) via linear scan, NOT by array position or by order[]'s position;
     * a tile can be styled here without appearing in order[] at all (native
     * default order applies), and reordering via order[] doesn't require
     * re-specifying style. */
    struct {
        char key[40];
        home_tile_override_t override;
    } tiles[HOME_LAYOUT_MAX_TILES];
    int tile_count;
} home_layout_config_t;

/* The live config -- defined in gui_plugins.c (written only by
 * gui_plugin_set_home_layout()), read directly by gui_home.c. Same "extern global declared in the shared header,
 * defined in the file that owns writing it" pattern as screen_builders.h's
 * own list_row_style/style_theme_* globals. */
extern home_layout_config_t home_layout_config;

#endif /* HOME_LAYOUT_H */

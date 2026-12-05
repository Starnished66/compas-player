#ifndef SCREEN_BUILDERS_INTERNAL_H
#define SCREEN_BUILDERS_INTERNAL_H

#include "lvgl/lvgl.h"
#include "../../../core/system/runtime/board_config.h"
#include <stdint.h>

/* Private bridges shared by the screen-builder and compact-list modules. */
int32_t screen_builders_active_display_width(void);
void compact_list_refresh_font_layout(lv_obj_t * list);

/* Private bridges between the screen_builders*.c files. */
/* The hairline frame of Breeze cards: tiles, rows and popup surfaces. */
#define ICON_GRID_TILE_BORDER BOARD_SCALE_PX_MIN(1, 1)
void scaled_icon_set_src(lv_obj_t * img, const char * src, int32_t target_px, int32_t fallback_native_px,
                         bool prescaled, int32_t * out_w, int32_t * out_h);
/* Re-places an icon-grid tile's icon and caption after a font change (menus). */
void icon_grid_refresh_tile(lv_obj_t * tile);

#endif /* SCREEN_BUILDERS_INTERNAL_H */

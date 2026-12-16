#pragma once
#include <lvgl/lvgl.h>
#include <stdbool.h>

#define PLUGIN_STATUS_MAX 4

typedef struct {
    char image[256];
    char label[96];
    int percent; /* -1 is unknown */
    bool charging;
    bool no_low_warning; /* below 5% keeps the normal color: not a battery */
    bool no_ring; /* image and label only: no ring, no percent */
    char value[24]; /* "" = none; a large number shown instead of the ring */
} plugin_status_gauge_t;

typedef struct {
    char icon[256];
    char label[96];
    bool selected;
    int row;
} plugin_status_tab_t;

typedef struct plugin_status_options {
    char caption[96];
    char tabs_title[96];
    int gauge_count, tab_count;
    plugin_status_gauge_t gauges[PLUGIN_STATUS_MAX];
    plugin_status_tab_t tabs[PLUGIN_STATUS_MAX];
} plugin_status_options_t;

typedef struct plugin_status_view plugin_status_view_t;
plugin_status_view_t * plugin_status_build(lv_obj_t * parent, int slot);
void plugin_status_update(plugin_status_view_t * view, const plugin_status_options_t * options);

#pragma once

/* Shared by player_layouts.c and player_layout_timeline.c. */

#include "player_layouts.h"
#include <lvgl/lvgl.h>
#include <stdbool.h>

typedef struct prepared_xml_timeline_t {
    struct prepared_xml_timeline_t * next;
    lv_anim_timeline_t * timeline;
    uint32_t original_delay;
    uint32_t original_repeat_delay;
    uint32_t anim_count;
    uint32_t style_anim_count;
    struct {
        player_layouts_timeline_observer_cb_t callback;
        void * user_data;
        uint32_t act_time;
        uint32_t registration_id;
        bool has_act_time;
    } observers[4];
    uint32_t observer_registration_id;
    bool notifying_observers;
    bool owned_style_timeline;
    struct { uint32_t start_time, duration; } originals[];
} prepared_xml_timeline_t;

#define MAX_TIMELINE_SUPPRESSIONS 64

typedef struct {
    lv_anim_timeline_t * timeline;
    lv_obj_t * obj;
    lv_style_prop_t prop;
    lv_style_selector_t selector;
} timeline_suppression_t;

extern prepared_xml_timeline_t * prepared_xml_timelines;
extern timeline_suppression_t timeline_suppressions[MAX_TIMELINE_SUPPRESSIONS];

/* In player_layout_timeline.c. */
void player_layout_delete_children_from(lv_obj_t * parent, uint32_t first);
void player_layout_timeline_exec_cb(lv_anim_t * anim, int32_t value);
bool player_layout_timeline_is_prepared(lv_anim_timeline_t * timeline);
void player_layout_prepare_timeline(lv_anim_timeline_t * timeline);

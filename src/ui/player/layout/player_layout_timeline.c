/* Animation timelines of player layouts. */
#include "player_layout_timeline.h"
#include "../../../core/system/runtime/board_config.h"
#include "lvgl/src/misc/lv_anim_timeline_private.h"
#include <string.h>

void player_layout_delete_children_from(lv_obj_t * parent, uint32_t first) {
    while (lv_obj_get_child_count(parent) > first) lv_obj_delete(lv_obj_get_child(parent, (int32_t) first));
}

static prepared_xml_timeline_t * prepared_xml_timeline_for_anim(const lv_anim_t * anim) {
    for (prepared_xml_timeline_t * p = prepared_xml_timelines; p; p = p->next) {
        for (uint32_t i = 0; i < p->timeline->anim_dsc_cnt; ++i) {
            if (&p->timeline->anim_dsc[i].anim == anim) return p;
        }
    }
    return NULL;
}

static void prepared_xml_timeline_notify(prepared_xml_timeline_t * prepared, bool force) {
    if (!prepared || prepared->notifying_observers) return;
    uint32_t act_time = prepared->timeline->act_time;
    prepared->notifying_observers = true;
    uint32_t registration_ceiling = prepared->observer_registration_id;
    for (uint32_t i = 0; i < 4; ++i) {
        /* Read each slot immediately before invoking it. A callback may detach
         * another observer; a detach/reattach gets a newer id and waits until
         * the next timeline sample. */
        player_layouts_timeline_observer_cb_t callback = prepared->observers[i].callback;
        void * user_data = prepared->observers[i].user_data;
        uint32_t registration_id = prepared->observers[i].registration_id;
        if (!callback || registration_id > registration_ceiling) continue;
        if (!force && prepared->observers[i].has_act_time &&
            prepared->observers[i].act_time == act_time) continue;
        prepared->observers[i].act_time = act_time;
        prepared->observers[i].has_act_time = true;
        callback(prepared->timeline, act_time, user_data);
    }
    prepared->notifying_observers = false;
}

/* Prepared style animations encode selector and property in user_data. Keep
 * that word untouched: the write callback and transition query depend on it. */
void player_layout_timeline_exec_cb(lv_anim_t * anim, int32_t value) {
    /* LVGL updates timeline->act_time before it executes any child. Notify on
     * the first wrapped style animation for each new time, even when this
     * object's own style write is suppressed by a visual proxy. */
    prepared_xml_timeline_notify(prepared_xml_timeline_for_anim(anim), false);
    uint32_t packed = (uint32_t) (uintptr_t) lv_anim_get_user_data(anim);
    lv_style_prop_t prop = (lv_style_prop_t) (packed >> 24);
    lv_style_selector_t selector = (lv_style_selector_t) (packed & 0x00ffffffU);
    for (uint32_t i = 0; i < MAX_TIMELINE_SUPPRESSIONS; ++i) {
        timeline_suppression_t * s = &timeline_suppressions[i];
        if (s->timeline && s->obj == anim->var && s->prop == prop && s->selector == selector) return;
    }
    lv_style_value_t current;
    if (lv_obj_get_local_style_prop((lv_obj_t *) anim->var, prop, &current, selector) == LV_STYLE_RES_FOUND &&
        current.num == value) return;
    lv_style_value_t next;
    next.num = value;
    lv_obj_set_local_style_prop((lv_obj_t *) anim->var, prop, next, selector);
}

bool player_layout_timeline_is_prepared(lv_anim_timeline_t * timeline) {
    for (prepared_xml_timeline_t * p = prepared_xml_timelines; p; p = p->next)
        if (p->timeline == timeline) return true;
    return false;
}

bool player_layouts_timeline_refresh_timing(lv_anim_timeline_t * timeline) {
    for (prepared_xml_timeline_t * p = prepared_xml_timelines; p; p = p->next) {
        if (p->timeline != timeline) continue;
        if (timeline->delay != (p->original_delay ? gui_anim_ms(p->original_delay) : 0))
            timeline->delay = p->original_delay ? gui_anim_ms(p->original_delay) : 0;
        if (timeline->repeat_delay != (p->original_repeat_delay ? gui_anim_ms(p->original_repeat_delay) : 0))
            timeline->repeat_delay = p->original_repeat_delay ? gui_anim_ms(p->original_repeat_delay) : 0;
        uint32_t limit = p->anim_count < timeline->anim_dsc_cnt ? p->anim_count : timeline->anim_dsc_cnt;
        for (uint32_t i = 0; i < limit; ++i) {
            uint32_t start = p->originals[i].start_time ? gui_anim_ms(p->originals[i].start_time) : 0;
            uint32_t duration = p->originals[i].duration ? gui_anim_ms(p->originals[i].duration) : 0;
            if (timeline->anim_dsc[i].start_time != start) timeline->anim_dsc[i].start_time = start;
            if (timeline->anim_dsc[i].anim.duration != duration) timeline->anim_dsc[i].anim.duration = duration;
        }
        return true;
    }
    return false;
}

bool player_layouts_timeline_observer_attach(lv_anim_timeline_t * timeline,
                                              player_layouts_timeline_observer_cb_t callback,
                                              void * user_data) {
    if (!timeline || !callback) return false;
    for (prepared_xml_timeline_t * p = prepared_xml_timelines; p; p = p->next) {
        if (p->timeline != timeline) continue;
        if (p->style_anim_count == 0) return false;
        for (uint32_t i = 0; i < 4; ++i) {
            if (p->observers[i].callback == callback && p->observers[i].user_data == user_data)
                return true;
        }
        for (uint32_t i = 0; i < 4; ++i) {
            if (p->observers[i].callback) continue;
            if (++p->observer_registration_id == 0) ++p->observer_registration_id;
            p->observers[i].callback = callback;
            p->observers[i].user_data = user_data;
            p->observers[i].registration_id = p->observer_registration_id;
            p->observers[i].has_act_time = false;
            return true;
        }
        return false;
    }
    return false;
}

bool player_layouts_timeline_observer_detach(lv_anim_timeline_t * timeline,
                                              player_layouts_timeline_observer_cb_t callback,
                                              void * user_data) {
    if (!timeline || !callback) return false;
    for (prepared_xml_timeline_t * p = prepared_xml_timelines; p; p = p->next) {
        if (p->timeline != timeline) continue;
        for (uint32_t i = 0; i < 4; ++i) {
            if (p->observers[i].callback != callback || p->observers[i].user_data != user_data) continue;
            memset(&p->observers[i], 0, sizeof(p->observers[i]));
            return true;
        }
        return false;
    }
    return false;
}

bool player_layouts_timeline_observer_sync(lv_anim_timeline_t * timeline) {
    if (!timeline) return false;
    for (prepared_xml_timeline_t * p = prepared_xml_timelines; p; p = p->next) {
        if (p->timeline != timeline) continue;
        bool attached = false;
        for (uint32_t i = 0; i < 4; ++i)
            if (p->observers[i].callback) attached = true;
        if (p->style_anim_count == 0 || !attached) return false;
        prepared_xml_timeline_notify(p, true);
        return true;
    }
    return false;
}

bool player_layouts_timeline_suppress_style(lv_anim_timeline_t * timeline, lv_obj_t * obj,
                                             lv_style_prop_t prop, lv_style_selector_t selector,
                                             bool suppress) {
    if (!timeline || !obj || !player_layout_timeline_is_prepared(timeline)) return false;
    timeline_suppression_t * free_slot = NULL;
    for (uint32_t i = 0; i < MAX_TIMELINE_SUPPRESSIONS; ++i) {
        timeline_suppression_t * s = &timeline_suppressions[i];
        if (!s->timeline && !free_slot) free_slot = s;
        if (s->timeline == timeline && s->obj == obj && s->prop == prop && s->selector == selector) {
            if (!suppress) memset(s, 0, sizeof(*s));
            return true;
        }
    }
    if (!suppress) return true;
    if (!free_slot) return false;
    free_slot->timeline = timeline;
    free_slot->obj = obj;
    free_slot->prop = prop;
    free_slot->selector = selector;
    return true;
}

/* Prepare only timelines actually requested by the UI. Allocate the marker
 * first so allocation failure leaves the timeline completely untouched. */
void player_layout_prepare_timeline(lv_anim_timeline_t * timeline) {
    if (!timeline || player_layout_timeline_is_prepared(timeline)) return;
    if (timeline->anim_dsc_cnt > (SIZE_MAX - sizeof(prepared_xml_timeline_t)) /
                                 sizeof(((prepared_xml_timeline_t *) 0)->originals[0])) return;
    size_t bytes = sizeof(prepared_xml_timeline_t) +
                   (size_t) timeline->anim_dsc_cnt * sizeof(((prepared_xml_timeline_t *) 0)->originals[0]);
    prepared_xml_timeline_t * marker = calloc(1, bytes);
    if (!marker) return;
    marker->timeline = timeline;
    marker->original_delay = timeline->delay;
    marker->original_repeat_delay = timeline->repeat_delay;
    marker->anim_count = timeline->anim_dsc_cnt;
    for (uint32_t i = 0; i < timeline->anim_dsc_cnt; ++i) {
        lv_anim_timeline_dsc_t * dsc = &timeline->anim_dsc[i];
        marker->originals[i].start_time = dsc->start_time;
        marker->originals[i].duration = dsc->anim.duration;
        if (dsc->anim.custom_exec_cb) {
            marker->style_anim_count++;
            lv_anim_set_custom_exec_cb(&dsc->anim, player_layout_timeline_exec_cb);
        }
    }
    /* Publish before refresh so timing is always derived from originals. */
    marker->next = prepared_xml_timelines;
    prepared_xml_timelines = marker;
    player_layouts_timeline_refresh_timing(timeline);
}

lv_anim_timeline_t * player_layouts_create_style_timeline(
    const player_layout_style_transition_t * transitions, uint32_t count) {
    if (!transitions || count == 0 ||
        (uint64_t)count * sizeof(lv_anim_timeline_dsc_t) > UINT32_MAX ||
        count > (SIZE_MAX - sizeof(prepared_xml_timeline_t)) /
                    sizeof(((prepared_xml_timeline_t *)0)->originals[0])) return NULL;

    for (uint32_t i = 0; i < count; ++i) {
        const player_layout_style_transition_t * transition = &transitions[i];
        uint32_t prop = (uint32_t)transition->prop;
        if (!transition->target || !lv_obj_is_valid(transition->target) ||
            prop == LV_STYLE_PROP_INV || prop >= LV_STYLE_PROP_ANY ||
            transition->selector > 0x00ffffffU || transition->start_time > INT32_MAX ||
            transition->duration > INT32_MAX) return NULL;
    }

    size_t marker_bytes = sizeof(prepared_xml_timeline_t) +
                          (size_t)count * sizeof(((prepared_xml_timeline_t *)0)->originals[0]);
    prepared_xml_timeline_t * marker = calloc(1, marker_bytes);
    if (!marker) return NULL;

    lv_anim_timeline_t * timeline = lv_anim_timeline_create();
    if (!timeline) {
        free(marker);
        return NULL;
    }
    uint32_t dsc_bytes = (uint32_t)((uint64_t)count * sizeof(lv_anim_timeline_dsc_t));
    lv_anim_timeline_dsc_t * descriptors = lv_malloc_zeroed(dsc_bytes);
    if (!descriptors) {
        lv_anim_timeline_delete(timeline);
        free(marker);
        return NULL;
    }

    /* lv_anim_timeline_add() increments the count then blindly assigns the
     * result of lv_realloc(). Allocate the complete descriptor array first so
     * failure is atomic and cannot leave a partially built timeline. */
    for (uint32_t i = 0; i < count; ++i) {
        const player_layout_style_transition_t * transition = &transitions[i];
        lv_anim_t * anim = &descriptors[i].anim;
        lv_anim_init(anim);
        lv_anim_set_var(anim, transition->target);
        lv_anim_set_values(anim, transition->start_value, transition->end_value);
        lv_anim_set_duration(anim, transition->duration ? gui_anim_ms(transition->duration) : 0);
        lv_anim_set_path_cb(anim, transition->path_cb ? transition->path_cb : lv_anim_path_linear);
        lv_anim_set_early_apply(anim, transition->animation.early_apply);
        uint32_t packed = ((uint32_t)transition->prop << 24) | transition->selector;
        lv_anim_set_user_data(anim, (void *)(uintptr_t)packed);
        lv_anim_set_custom_exec_cb(anim, player_layout_timeline_exec_cb);
        descriptors[i].start_time = transition->start_time ? gui_anim_ms(transition->start_time) : 0;
        marker->originals[i].start_time = transition->start_time;
        marker->originals[i].duration = transition->duration;
    }

    timeline->anim_dsc = descriptors;
    timeline->anim_dsc_cnt = count;
    marker->timeline = timeline;
    marker->anim_count = count;
    marker->style_anim_count = count;
    marker->owned_style_timeline = true;
    marker->next = prepared_xml_timelines;
    prepared_xml_timelines = marker;
    return timeline;
}

void player_layouts_destroy_style_timeline(lv_anim_timeline_t * timeline) {
    if (!timeline) return;
    prepared_xml_timeline_t ** link = &prepared_xml_timelines;
    while (*link && ((*link)->timeline != timeline || !(*link)->owned_style_timeline))
        link = &(*link)->next;
    if (!*link) return;

    prepared_xml_timeline_t * prepared = *link;
    *link = prepared->next;
    for (uint32_t i = 0; i < MAX_TIMELINE_SUPPRESSIONS; ++i) {
        if (timeline_suppressions[i].timeline == timeline)
            memset(&timeline_suppressions[i], 0, sizeof(timeline_suppressions[i]));
    }
    lv_anim_timeline_pause(timeline);
    lv_anim_timeline_delete(timeline);
    free(prepared);
}

#include "dithered_gradient.h"

#include "../../core/ui/display/rgb565_image.h"
#include "../../core/ui/display/rgb565_dither.h"
#include <lvgl/src/draw/sw/lv_draw_sw_grad.h>
#include <lvgl/src/draw/snapshot/lv_snapshot.h>
#include <lvgl/src/misc/cache/instance/lv_image_cache.h>
#include <lvgl/src/misc/lv_timer.h>
#include <stdlib.h>
#include <string.h>

/* This intentionally handles only a plain, opaque vertical gradient.  The
 * optional translucent sibling is rendered by LVGL into the same temporary
 * ARGB image, then the final composite is dithered once into RGB565. */
typedef struct {
    int32_t width, height;
    uint32_t color_start, color_end, panel_color;
    int32_t start_frac, end_frac, panel_x, panel_y, panel_w, panel_h, panel_radius;
    lv_opa_t panel_opa;
} gradient_key_t;

typedef struct {
    lv_obj_t * obj;
    lv_obj_t * panel;
    lv_obj_t * panel_watcher;
    lv_timer_t * rebuild_timer;
    dithered_gradient_idle_cb_t idle_cb;
    lv_style_t image_style;
    lv_image_dsc_t image;
    uint16_t * pixels;
    gradient_key_t key;
    bool has_key, active, updating;
    bool pending;
    lv_opa_t original_opa, panel_original_opa;
} gradient_state_t;

static lv_obj_t * find_panel(lv_obj_t * obj) {
    lv_obj_t * parent = lv_obj_get_parent(obj);
    if(!parent) return NULL;
    lv_area_t base;
    lv_obj_get_coords(obj, &base);
    uint32_t object_index = lv_obj_get_index(obj);
    for(uint32_t i = object_index + 1; i < lv_obj_get_child_count(parent); i++) {
        lv_obj_t * p = lv_obj_get_child(parent, i);
        if(lv_obj_has_flag(p, LV_OBJ_FLAG_HIDDEN) || !lv_obj_check_type(p, &lv_obj_class) ||
           lv_obj_get_child_count(p) != 0 ||
           lv_obj_get_style_bg_grad_dir(p, LV_PART_MAIN) != LV_GRAD_DIR_NONE ||
           lv_obj_get_style_bg_image_src(p, LV_PART_MAIN) != NULL ||
           lv_obj_get_style_bg_opa(p, LV_PART_MAIN) == LV_OPA_TRANSP ||
           lv_obj_get_style_bg_opa(p, LV_PART_MAIN) == LV_OPA_COVER ||
           lv_obj_get_style_border_width(p, LV_PART_MAIN) != 0 ||
           lv_obj_get_style_shadow_width(p, LV_PART_MAIN) != 0 ||
           lv_obj_get_style_outline_width(p, LV_PART_MAIN) != 0) continue;
        lv_area_t a;
        lv_obj_get_coords(p, &a);
        if(a.x1 < base.x1 || a.y1 < base.y1 || a.x2 > base.x2 || a.y2 > base.y2) continue;
        bool overlap = false;
        for(uint32_t j=object_index+1; j<i; j++) {
            lv_obj_t * between=lv_obj_get_child(parent,j);
            lv_area_t b; lv_obj_get_coords(between,&b);
            if(lv_obj_has_flag(between,LV_OBJ_FLAG_HIDDEN)) continue;
            if(b.x1<=a.x2 && b.x2>=a.x1 && b.y1<=a.y2 && b.y2>=a.y1) { overlap=true; break; }
        }
        if(overlap) continue;
        return p;
    }
    return NULL;
}

static gradient_key_t make_key(gradient_state_t * s, const lv_grad_dsc_t * grad,
                               int32_t w, int32_t h) {
    gradient_key_t k = { .width=w, .height=h,
        .color_start=lv_color_to_u32(grad->stops[0].color),
        .color_end=lv_color_to_u32(grad->stops[1].color),
        .start_frac=grad->stops[0].frac, .end_frac=grad->stops[1].frac };
    if(s->panel) {
        lv_area_t a, b;
        lv_obj_get_coords(s->obj, &a); lv_obj_get_coords(s->panel, &b);
        k.panel_x=b.x1-a.x1; k.panel_y=b.y1-a.y1;
        k.panel_w=lv_obj_get_width(s->panel); k.panel_h=lv_obj_get_height(s->panel);
        k.panel_radius=lv_obj_get_style_radius(s->panel, LV_PART_MAIN);
        k.panel_opa=s->panel_original_opa;
        k.panel_color=lv_color_to_u32(lv_obj_get_style_bg_color_filtered(s->panel, LV_PART_MAIN));
    }
    return k;
}

static bool key_equal(const gradient_key_t * a, const gradient_key_t * b) {
    return a->width==b->width && a->height==b->height && a->color_start==b->color_start &&
        a->color_end==b->color_end && a->panel_color==b->panel_color &&
        a->start_frac==b->start_frac && a->end_frac==b->end_frac &&
        a->panel_x==b->panel_x && a->panel_y==b->panel_y && a->panel_w==b->panel_w &&
        a->panel_h==b->panel_h && a->panel_radius==b->panel_radius && a->panel_opa==b->panel_opa;
}

static bool supported(gradient_state_t * s, lv_grad_dsc_t * grad, gradient_key_t * key) {
    int32_t w=lv_obj_get_width(s->obj), h=lv_obj_get_height(s->obj);
    if(w<=0 || h<=0 || w>1024 || h>1024 || s->original_opa!=LV_OPA_COVER ||
       lv_obj_get_style_radius(s->obj, LV_PART_MAIN)!=0 ||
       lv_obj_get_style_bg_grad_dir(s->obj, LV_PART_MAIN)!=LV_GRAD_DIR_VER ||
       lv_obj_get_style_bg_main_opa(s->obj, LV_PART_MAIN)!=LV_OPA_COVER ||
       lv_obj_get_style_bg_grad_opa(s->obj, LV_PART_MAIN)!=LV_OPA_COVER) return false;
    const void * bg=lv_obj_get_style_bg_image_src(s->obj, LV_PART_MAIN);
    if(bg && bg != &s->image) return false;
    memset(grad,0,sizeof(*grad)); grad->dir=LV_GRAD_DIR_VER; grad->stops_count=2;
    grad->stops[0].color=lv_obj_get_style_bg_color_filtered(s->obj,LV_PART_MAIN);
    grad->stops[1].color=lv_obj_get_style_bg_grad_color_filtered(s->obj,LV_PART_MAIN);
    grad->stops[0].frac=lv_obj_get_style_bg_main_stop(s->obj,LV_PART_MAIN);
    grad->stops[1].frac=lv_obj_get_style_bg_grad_stop(s->obj,LV_PART_MAIN);
    grad->stops[0].opa=grad->stops[1].opa=LV_OPA_COVER;
    if(grad->stops[0].frac>=grad->stops[1].frac) return false;
    if(s->panel && (lv_obj_get_child_count(s->panel)>(s->panel_watcher ? 1u : 0u) ||
       lv_obj_has_flag(s->panel,LV_OBJ_FLAG_HIDDEN) ||
       lv_obj_get_style_bg_grad_dir(s->panel,LV_PART_MAIN)!=LV_GRAD_DIR_NONE ||
       lv_obj_get_style_bg_image_src(s->panel,LV_PART_MAIN)!=NULL)) return false;
    if(s->panel) {
        lv_area_t a,b; lv_obj_get_coords(s->obj,&a); lv_obj_get_coords(s->panel,&b);
        if(b.x1<a.x1 || b.y1<a.y1 || b.x2>a.x2 || b.y2>a.y2) return false;
    }
    *key=make_key(s,grad,w,h);
    return true;
}

static lv_draw_buf_t * gradient_snapshot(const gradient_state_t * s,
                                         const lv_grad_dsc_t * grad,
                                         const gradient_key_t * key) {
    lv_obj_t * root=lv_obj_create(NULL);
    if(!root) return NULL;
    lv_obj_remove_style_all(root); lv_obj_remove_flag(root,LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t * tmp=lv_obj_create(root);
    if(!tmp) { lv_obj_delete(root); return NULL; }
    lv_obj_remove_style_all(tmp); lv_obj_remove_flag(tmp,LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(tmp,key->width,key->height);
    lv_obj_set_style_bg_color(tmp,grad->stops[0].color,0);
    lv_obj_set_style_bg_grad_color(tmp,grad->stops[1].color,0);
    lv_obj_set_style_bg_grad_dir(tmp,LV_GRAD_DIR_VER,0);
    lv_obj_set_style_bg_main_stop(tmp,grad->stops[0].frac,0);
    lv_obj_set_style_bg_grad_stop(tmp,grad->stops[1].frac,0);
    lv_obj_set_style_bg_opa(tmp,LV_OPA_COVER,0);
    if(s->panel) {
        lv_obj_t * p=lv_obj_create(tmp);
        if(!p) { lv_obj_delete(root); return NULL; }
        lv_obj_remove_style_all(p); lv_obj_remove_flag(p,LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_pos(p,key->panel_x,key->panel_y); lv_obj_set_size(p,key->panel_w,key->panel_h);
        lv_obj_set_style_bg_color(p,lv_color_hex(key->panel_color),0);
        lv_obj_set_style_bg_opa(p,key->panel_opa,0);
        lv_obj_set_style_radius(p,key->panel_radius,0);
    }
    lv_obj_update_layout(root);
    lv_draw_buf_t * snap=lv_snapshot_take(tmp,LV_COLOR_FORMAT_ARGB8888);
    lv_obj_delete(root);
    if(!snap || !snap->data || snap->header.w!=(uint32_t)key->width || snap->header.h!=(uint32_t)key->height) {
        if(snap) lv_draw_buf_destroy(snap);
        return NULL;
    }
    return snap;
}

static bool bake(gradient_state_t * s, const lv_grad_dsc_t * grad, const gradient_key_t * key) {
    lv_draw_buf_t * snap=gradient_snapshot(s,grad,key);
    if(!snap) return false;
    size_t count=(size_t)key->width*key->height;
    lv_image_cache_drop(&s->image);
    uint16_t * pixels=realloc(s->pixels,count*sizeof(*pixels));
    if(!pixels) { lv_draw_buf_destroy(snap); return false; }
    s->pixels=pixels;
    for(int32_t y=0;y<key->height;y++) {
        const lv_color32_t * row=lv_draw_buf_goto_xy(snap,0,(uint32_t)y);
        if(!row) {
            s->has_key=false;
            s->image.data=NULL;
            s->image.data_size=0;
            lv_draw_buf_destroy(snap);
            return false;
        }
        for(int32_t x=0;x<key->width;x++) {
            lv_color32_t c=row[x];
            s->pixels[(size_t)y*key->width+x]=rgb888_to_565_spatial_dithered(c.red,c.green,c.blue,x,y);
        }
    }
    lv_draw_buf_destroy(snap);
    rgb565_image_descriptor_init(&s->image,s->pixels,(uint16_t)key->width,(uint16_t)key->height);
    s->key=*key; s->has_key=true;
    return true;
}

static void deactivate(gradient_state_t * s) {
    if(!s->active) return;
    lv_style_set_bg_image_src(&s->image_style,NULL);
    lv_obj_set_style_bg_opa(s->obj,s->original_opa,LV_PART_MAIN);
    if(s->panel) lv_obj_set_style_bg_opa(s->panel,s->panel_original_opa,LV_PART_MAIN);
    s->active=false;
    lv_obj_refresh_style(s->obj,LV_PART_MAIN,LV_STYLE_BG_IMAGE_SRC);
}

static void activate(gradient_state_t * s) {
    lv_style_set_bg_image_src(&s->image_style,&s->image);
    lv_obj_set_style_bg_opa(s->obj,LV_OPA_TRANSP,LV_PART_MAIN);
    if(s->panel) lv_obj_set_style_bg_opa(s->panel,LV_OPA_TRANSP,LV_PART_MAIN);
    s->active=true;
    lv_obj_refresh_style(s->obj,LV_PART_MAIN,LV_STYLE_BG_IMAGE_SRC);
}

static void rebuild_timer_cb(lv_timer_t * timer) {
    gradient_state_t * s=lv_timer_get_user_data(timer);
    if(!s || !s->pending || !s->idle_cb()) return;
    s->updating=true;
    lv_obj_update_layout(s->obj);
    lv_grad_dsc_t grad; gradient_key_t key;
    bool valid=supported(s,&grad,&key);
    bool same=valid && s->pixels && s->has_key && key_equal(&key,&s->key);
    if(valid && (same || bake(s,&grad,&key))) {
        if(!s->active) activate(s);
        else if(!same) lv_obj_invalidate(s->obj);
        s->pending=false;
        lv_timer_pause(timer);
    } else {
        deactivate(s);
        s->pending=false;
        lv_timer_pause(timer);
    }
    s->updating=false;
}

static void schedule_rebuild(gradient_state_t * s) {
    s->pending=true;
    if(!s->rebuild_timer) {
        s->rebuild_timer=lv_timer_create(rebuild_timer_cb,100,s);
        if(!s->rebuild_timer) s->pending=false;
    }
    else {
        lv_timer_set_period(s->rebuild_timer,100);
        lv_timer_reset(s->rebuild_timer);
        lv_timer_resume(s->rebuild_timer);
    }
}

static void apply(gradient_state_t * s) {
    if(!s || s->updating) return;
    s->updating=true;
    lv_obj_update_layout(s->obj);
    lv_grad_dsc_t grad; gradient_key_t key;
    bool valid=supported(s,&grad,&key);
    bool same=valid && s->pixels && s->has_key && key_equal(&key,&s->key);
    if(!valid) {
        deactivate(s);
        s->pending=false;
        if(s->rebuild_timer) lv_timer_pause(s->rebuild_timer);
        s->updating=false;
        return;
    }
    if(s->active && same) {
        s->updating=false;
        return;
    }
    if(same) {
        if(!s->active) activate(s);
        s->pending=false;
        if(s->rebuild_timer) lv_timer_pause(s->rebuild_timer);
    } else {
        deactivate(s);
        schedule_rebuild(s);
    }
    s->updating=false;
}

static void update_event(lv_event_t * e) {
    gradient_state_t * s=lv_event_get_user_data(e);
    if(s && !s->updating) apply(s);
}
static void panel_delete(lv_event_t * e) {
    gradient_state_t * s=lv_event_get_user_data(e);
    if(s) { s->panel=NULL; s->panel_watcher=NULL; s->has_key=false; apply(s); }
}
static void cleanup(lv_event_t * e) {
    gradient_state_t * s=lv_event_get_user_data(e);
    if(!s) return;
    s->updating=true;
    if(s->rebuild_timer) { lv_timer_pause(s->rebuild_timer); lv_timer_delete(s->rebuild_timer); }
    if(s->panel) {
        lv_obj_remove_event_cb_with_user_data(s->panel,update_event,s);
        lv_obj_remove_event_cb_with_user_data(s->panel,panel_delete,s);
        if(s->active) lv_obj_set_style_bg_opa(s->panel,s->panel_original_opa,LV_PART_MAIN);
        if(s->panel_watcher) lv_obj_delete(s->panel_watcher);
    }
    lv_image_cache_drop(&s->image); free(s->pixels); lv_style_reset(&s->image_style); free(s);
}

static lv_obj_t * gradient_create_watcher(lv_obj_t * parent, gradient_state_t * s) {
    lv_obj_t * watcher=lv_obj_create(parent);
    if(!watcher) return NULL;
    lv_obj_remove_flag(watcher,LV_OBJ_FLAG_SCROLLABLE|LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(watcher,LV_OBJ_FLAG_HIDDEN); lv_obj_set_size(watcher,0,0);
    lv_obj_add_event_cb(watcher,update_event,LV_EVENT_STYLE_CHANGED,s);
    return watcher;
}

bool dithered_gradient_attach(lv_obj_t * obj, dithered_gradient_idle_cb_t idle_cb) {
    if(!obj || !idle_cb) return false;
    for(uint32_t i=0;i<lv_obj_get_event_count(obj);i++)
        if(lv_event_dsc_get_cb(lv_obj_get_event_dsc(obj,i))==update_event) return true;
    lv_obj_update_layout(obj);
    gradient_state_t * s=calloc(1,sizeof(*s)); if(!s) return false;
    s->obj=obj; s->idle_cb=idle_cb; s->updating=true;
    s->original_opa=lv_obj_get_style_bg_opa(obj,LV_PART_MAIN);
    s->panel=find_panel(obj);
    if(s->panel) s->panel_original_opa=lv_obj_get_style_bg_opa(s->panel,LV_PART_MAIN);
    lv_style_init(&s->image_style);
    lv_style_set_bg_image_src(&s->image_style,NULL);
    lv_style_set_bg_image_opa(&s->image_style,LV_OPA_COVER);
    lv_style_set_bg_image_recolor_opa(&s->image_style,LV_OPA_TRANSP);
    lv_style_set_bg_image_tiled(&s->image_style,false);
    lv_grad_dsc_t g; gradient_key_t k;
    if(!supported(s,&g,&k)) {
        lv_style_reset(&s->image_style); free(s->pixels); free(s); return false;
    }
    lv_obj_t * watcher=gradient_create_watcher(obj,s); if(!watcher) {
        lv_image_cache_drop(&s->image); lv_style_reset(&s->image_style);
        free(s->pixels); free(s); return false;
    }
    if(s->panel) {
        s->panel_watcher=gradient_create_watcher(s->panel,s);
        if(s->panel_watcher) {
            lv_obj_add_event_cb(s->panel,update_event,LV_EVENT_SIZE_CHANGED,s);
            lv_obj_add_event_cb(s->panel,panel_delete,LV_EVENT_DELETE,s);
        } else {
            lv_obj_delete(watcher);
            lv_style_reset(&s->image_style); lv_image_cache_drop(&s->image);
            free(s->pixels); free(s); return false;
        }
    }
    lv_obj_add_style(obj,&s->image_style,0);
    lv_obj_add_event_cb(obj,update_event,LV_EVENT_STYLE_CHANGED,s);
    lv_obj_add_event_cb(obj,update_event,LV_EVENT_SIZE_CHANGED,s);
    lv_obj_add_event_cb(obj,cleanup,LV_EVENT_DELETE,s);
    s->updating=false;
    apply(s);
    return true;
}

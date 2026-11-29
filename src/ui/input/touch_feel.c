#include "touch_feel.h"

/* A drag becomes a scroll after this many pixels (LVGL default is 10), so lists
 * start following the finger sooner. */
#define TOUCH_SCROLL_LIMIT_PX 4

/* After a flick, momentum loses this percent per frame (LVGL default is 10),
 * so flicks glide about 1.4 times as far. */
#define TOUCH_SCROLL_THROW_PERCENT 7

/* Lifting the finger further than this from where it landed is a drag, not a
 * tap, so the pressed object does not get the click. */
#define TOUCH_TAP_SLOP_PX 12

/* Where the current press landed. Only one pointer indev gets this guard. */
static lv_point_t press_point;

/* Drops the click when the finger ended up too far from where it pressed. With
 * the low scroll limit above, a small drag no longer scrolls, but it must not
 * count as a tap either. RELEASED still reaches the object. */
static void tap_guard_cb(lv_event_t * e) {
    lv_indev_t * indev = lv_indev_active();
    if (!indev) return;

    lv_point_t p;
    lv_indev_get_point(indev, &p);

    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        press_point = p;
        return;
    }
    if (code != LV_EVENT_SHORT_CLICKED && code != LV_EVENT_CLICKED) return;

    int32_t dx = p.x - press_point.x;
    int32_t dy = p.y - press_point.y;
    if (dx * dx + dy * dy > TOUCH_TAP_SLOP_PX * TOUCH_TAP_SLOP_PX) lv_indev_stop_processing(indev);
}

void touch_feel_apply(lv_indev_t * indev) {
    if (!indev) return;
    lv_indev_set_scroll_limit(indev, TOUCH_SCROLL_LIMIT_PX);
    lv_indev_set_scroll_throw(indev, TOUCH_SCROLL_THROW_PERCENT);
    lv_indev_add_event_cb(indev, tap_guard_cb, LV_EVENT_ALL, NULL);
}

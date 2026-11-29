#ifndef TOUCH_FEEL_H
#define TOUCH_FEEL_H

#include "lvgl/lvgl.h"

/* Tunes how a touch pointer feels: earlier scrolling, longer flick glide, and
 * no accidental taps at the end of a drag. Call once per pointer indev. */
void touch_feel_apply(lv_indev_t * indev);

#endif /* TOUCH_FEEL_H */

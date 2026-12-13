#ifndef DITHERED_GRADIENT_H
#define DITHERED_GRADIENT_H

#include <stdbool.h>
#include <lvgl/lvgl.h>

typedef bool (*dithered_gradient_idle_cb_t)(void);

/* Replace a safe opaque vertical object gradient (and one eligible plain
 * translucent sibling panel) with a cached, spatially dithered RGB565 image.
 * Background opacities and sibling geometry/stacking must remain fixed for
 * the attachment lifetime; recreate the layout to change those properties.
 * Initial baking and later key changes are deferred to an idle-gated timer.
 * idle_cb must be non-NULL.
 * Returns false without changing the object when its initial style is unsupported. */
bool dithered_gradient_attach(lv_obj_t * obj, dithered_gradient_idle_cb_t idle_cb);

#endif

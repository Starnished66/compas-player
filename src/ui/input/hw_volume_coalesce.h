#ifndef HW_VOLUME_COALESCE_H
#define HW_VOLUME_COALESCE_H

#include <stdbool.h>
#include <lvgl/lvgl.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Volume-slider drag debouncer: drag_update() records an int, a 50ms timer
 * forwards latest value to audio_request_volume() (<=20/s), and drag_end()
 * applies the final value synchronously via audio_set_volume().
 * Caller-owned storage (one per slider); initialize with `{ .pending = -1 }`
 * because 0 is a valid volume percentage. */
typedef struct {
    int pending;         /* -1 = nothing pending */
    bool drag_active;
    lv_timer_t * timer;   /* created lazily on first drag_begin(), paused when idle */
} hw_volume_coalesce_t;

/* Call from LV_EVENT_PRESSED on the slider. Lazily creates the timer on
 * first use; safe to call again on a later drag. */
void hw_volume_coalesce_drag_begin(hw_volume_coalesce_t * hv);

/* Call from LV_EVENT_VALUE_CHANGED. Cheap -- records the latest value
 * only; the timer (not this call) is what actually reaches audio.c.
 * Clamped to 0-100 internally. */
void hw_volume_coalesce_drag_update(hw_volume_coalesce_t * hv, int percent);

/* Call from LV_EVENT_RELEASED/LV_EVENT_PRESS_LOST with the slider's final
 * value. Applies it synchronously via audio_set_volume() and
 * refresh_volume_topbar(percent), regardless of whatever was (or wasn't)
 * still pending, then pauses the timer. Caller is still responsible for
 * its own extra per-screen UI sync afterward (e.g. the Player screen's
 * own volume_slider widget, or the drawer's snapshot-dirty mark) and for
 * persisting settings -- this only owns the audio-facing debounce. */
int hw_volume_coalesce_drag_end(hw_volume_coalesce_t * hv, int percent);

/* An external, authoritative volume write (not from this slider) just
 * happened -- drop any pending drag sample and stop the timer without
 * applying anything (the external write already superseded it). Cannot
 * retract a value already handed to audio_volume.c's own worker thread; that is
 * fine, since audio_set_volume()'s own generation counter (audio.h) is
 * what actually makes a later authoritative write win. */
void hw_volume_coalesce_cancel(hw_volume_coalesce_t * hv);

/* Screen teardown / UI reload cleanup. If hv->drag_active is true, caller
 * must read its slider and call drag_update() first (this struct has no widget
 * handle). Synchronously flushes any pending value via audio_set_volume() and
 * refresh_volume_topbar(), deletes the timer, and resets the struct. */
void hw_volume_coalesce_teardown(hw_volume_coalesce_t * hv);

#ifdef __cplusplus
}
#endif

#endif /* HW_VOLUME_COALESCE_H */

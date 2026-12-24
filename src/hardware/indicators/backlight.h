#ifndef BACKLIGHT_H
#define BACKLIGHT_H

#include <stdbool.h>

/* Linux sysfs backlight control (/sys/class/backlight/backlight_pwm0).
 * Public API takes logical 0-100%; internally mapped into a safe raw range
 * above BACKLIGHT_MIN_PERCENT and strictly below max_brightness (writing
 * literal max_brightness triggers a PWM glitch that blanks the R1 screen). */

/* Minimum brightness in percent. Never go lower than this in either
 * direction -- logical 0 still maps here, not to a true off;
 * dark wake preparation writes true 0 before powering the panel.
 * Values below this make the screen fully black with no visible feedback
 * to adjust back upward. */
#define BACKLIGHT_MIN_PERCENT 5

/* Current brightness as logical 0-100, or -1 if no backlight class device
 * is present (host, or a future unit with a different driver stack
 * entirely). */
int backlight_get_percent(void);

/* Sets the user's normal brightness and makes it the level restored after
 * dimming or a full screen-off cycle. */
void backlight_set_normal_percent(int percent);

/* Coalesces normal-brightness writes on a process-lifetime worker so slider
 * callbacks never wait on sysfs I/O. */
void backlight_request_normal_percent(int percent);

/* Temporarily lowers the lit screen without losing the user's configured
 * brightness. Passing false restores that normal brightness. */
void backlight_set_dimmed(bool dimmed);

/* Screen power state shared by GUI power-button and timeout handling.
 * Reports the requested state. Thread-safe. */
bool backlight_screen_is_on(void);

/* Worker acknowledgement that the requested screen brightness was applied. */
bool backlight_screen_is_visible(void);

/* Turning off remembers the real current brightness (whatever the user last
 * set via the quick-drawer slider) and restores exactly that on the next
 * turn-on, rather than resetting to a fixed level. No-op if the screen is
 * already off. Repeating an on request retries a failed hardware write. */
void backlight_set_screen_on(bool on);

/* Prepare the powered panel while keeping its PWM at true zero. The GUI
 * polls completion, presents its wake surface, then reveals it with
 * backlight_set_screen_on(true). Turning off also cancels preparation. */
void backlight_prepare_screen_on(void);
bool backlight_screen_is_prepared(void);

/* After a full-screen external session (an app) that may have changed the
 * panel blank state or the PWM behind this file's caches: forgets
 * last_written_raw and the known blank state and rewrites the current screen
 * state, so a session that crashed with the screen dark cannot leave it so. */
void backlight_resync_after_external_session(void);

#endif /* BACKLIGHT_H */

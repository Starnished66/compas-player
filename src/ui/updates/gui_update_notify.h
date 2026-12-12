#pragma once

/* Daily background check for a new Compás release or plugin updates, offered
 * in a popup (Update now / Later). Never downloads anything on its own.
 * UI thread only. The popup is built and torn down with the other update
 * popups; the poll runs from the main loop. */
void gui_update_notify_build_popup(void);
void gui_update_notify_teardown(void);
void gui_update_notify_poll(void);

#ifndef POWER_SUSPEND_H
#define POWER_SUSPEND_H

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    POWER_SUSPEND_SLEPT,         /* the sleep request was written and the SoC woke again */
    POWER_SUSPEND_FAILED,        /* never slept: the request write failed or radio preparation was cancelled */
    POWER_SUSPEND_SKIPPED_POWER  /* external power connected or unknown, before or after preparation */
} power_suspend_result_t;

/* Suspends to RAM via /sys/power/state, blanking/unblanking the framebuffer
 * to prevent display resume timeouts. Tears down active Wi-Fi and BT before
 * sleep and restores them on every exit path (BT asynchronously; Wi-Fi via
 * power_suspend_take_wifi_restore()). wake_after_s > 0 arms an RTC alarm;
 * 0 sets no alarm. */
power_suspend_result_t power_suspend_now(unsigned wake_after_s);

/* Seconds on a clock that keeps counting while asleep. */
uint32_t power_suspend_clock_s(void);

/* True when the last power_suspend_now() slept and the wake is a charger.
 * That requires axp2101_wake loaded and armed
 * (/sys/module/axp2101_wake/parameters/armed is 1). Then the R1 reads
 * AXP2101 REG00h bit 5, and a failed read falls back to the sysfs online
 * sample. Only CONNECTED counts; UNKNOWN is a button wake. No armed
 * module is a button wake, including every board that does not load it.
 * False when suspend was skipped or failed, or the wake was a button. */
bool power_suspend_woke_on_external_power(void);

/* True from the moment a Bluetooth restore is queued after a suspend until it has finished. */
bool power_suspend_bt_restore_pending(void);

/* True once, when a resumed Wi-Fi radio is waiting to be turned back on. */
bool power_suspend_take_wifi_restore(void);

/* True from queueing a Wi-Fi restore after a suspend until the shell takes it. */
bool power_suspend_wifi_restore_outstanding(void);

#endif /* POWER_SUSPEND_H */

#ifndef CHARGE_LIMITER_H
#define CHARGE_LIMITER_H

#include <stdbool.h>

/* The limit served by the voltage cap below; the others stop at the battery level. */
#define CHARGE_LIMIT_VOLTAGE_PERCENT 85

/* Applies battery charge limiting: 0 = off (restores board stock voltage target), 85 = 4.2 V voltage cap only,
 * 80 and 90 = stop charging at gauge threshold and resume a few percent lower (80 also keeps the 4.2 V cap).
 * Caps AXP2101 REG64 (I2C 0x34) to 4.2 V; on BOARD_R3PROII also caps MP2731 (I2C 0x4b) because AXP2101 does not
 * control the physical charge path. Percentage cutoffs require this process running; while off, only the voltage cap holds.
 * Self-throttles I2C via CHARGE_LIMITER_REEVALUATE_SECONDS unless force=true. */
void charge_limiter_poll(int limit_percent, bool force);

/* Before a power-off: switches charging back on, since the chip keeps the off
 * state and would ignore the next cable. false when the power-off failed.
 * Best effort: a charger that keeps failing must not keep the player on, and
 * its driver enables charging again at the next start. */
void charge_limiter_set_powering_off(bool pending);

/* R1 DAC session charger helpers serialize REG18 read/modify/write with
 * periodic limiter polling. Capture reads the baseline without disabling and
 * reserves it from polling until resume, release, or cancel_reservation
 * (which touches no hardware). Resume inhibits charging for the saved
 * baseline; release restores the saved bit and permits polling. Failed
 * transitions retain inhibition when possible for retry. These are no-ops on
 * boards without the R1 AXP2101 charge path. */
bool charge_limiter_dac_session_capture_original_enabled(bool *originally_enabled);
void charge_limiter_dac_session_cancel_reservation(void);
bool charge_limiter_dac_session_resume(bool originally_enabled);
bool charge_limiter_dac_session_release(bool originally_enabled);

/* R1 only: REG00h bit 5 (VBUS good) read now, over the same I2C helper
 * as the limiter. Returns false when the read fails or this is not the
 * R1; *present is set only on success. One transfer, no wait. The caller
 * then uses its other sample, which is how the other boards stay put. */
bool charge_limiter_vbus_present(bool *present);

/* R1 only: sets the AXP2101 PWROK delay (REG25h[1:0]) to 64 ms so a charger
 * power-on starts the SoC; the driver resets it each boot. No-op elsewhere. */
bool charge_limiter_extend_poweron_delay(void);

/* True while the limiter intends the 4.2V voltage cap to be in effect,
 * regardless of whether the last register write actually succeeded.
 * Note this is NOT tied to any specific battery percentage -- it becomes
 * true as soon as the cap is applied, however far into charging that is.
 * Suitable for callers tracking software intent (e.g. idle-shutdown checks). */
bool charge_limiter_is_holding(void);

/* True while charging is off at a percent limit, and once the voltage cap is in effect AND charging has actually tapered
 * off/completed under it (AXP2101 REG01 charge-done status on R1; on R3
 * Pro II, battery_is_full() instead, since the MP2731 -- not the AXP2101 --
 * is the chip actually driving the charge cycle there) -- i.e. "capped and
 * no longer actively charging", not merely "cap applied". Used where physical
 * confirmation is required (e.g. LED indicators). */
bool charge_limiter_is_confirmed_off(void);

/* One reading of what the battery is doing, shared by plugins and the remote status.
 * level is the status-bar percentage (-1 when unknown, not clamped); full also counts a
 * charge-limiter cap; charging is false when full or unplugged. */
typedef struct {
    int level;
    bool charging;
    bool full;
    bool external_power;
} battery_status_t;

battery_status_t battery_read_status(void);

/* Enforces the 500mA charge-current cap while enabled, on both the AXP2101
 * and the MP2731 (the AXP2101's cap has no effect on the R3Pro II, so the
 * MP2731 register is set to its closest equivalent, 480mA). The pre-cap
 * register values are captured the first time the cap is applied each run
 * and written back when disabled, restoring whatever charge-current setting
 * was in place before this module touched it. */
void safe_charging_poll(bool enabled, bool force);

#endif /* CHARGE_LIMITER_H */

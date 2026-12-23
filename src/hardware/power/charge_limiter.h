#ifndef CHARGE_LIMITER_H
#define CHARGE_LIMITER_H

#include <stdbool.h>

/* The limit served by the voltage cap below; the others stop at the battery level. */
#define CHARGE_LIMIT_VOLTAGE_PERCENT 85

/* limit_percent: 0 is no limit. 85 is the voltage cap described here. 80 and 90
 * switch charging off when the battery gauge reaches them and on again a few
 * percent lower; 80 also keeps the cap. Needs this process running: while the
 * player is off, only the cap can hold.
 *
 * Caps the AXP2101's charge-termination voltage to 4.2V (register 0x64,
 * I2C bus 0 address 0x34) while enabled, extending battery longevity by
 * capping the target voltage the same way phone/laptop "80% battery
 * health" features typically do -- rather than literally disabling the
 * charger once a percentage threshold is crossed, letting CC/CV charging
 * taper off and complete naturally at the lower ceiling. The charger
 * itself (module_en/REG18H bit 1, "chg_en") is normally kept enabled. An R1
 * USB DAC session defaults to inhibiting charging, with a user preference to
 * allow ordinary charging while the gadget remains in Sink role. The USB
 * controller journals the original role and charger bit and reconciles that
 * lease at startup before periodic charging polls begin.
 *
 * On the R3 Pro II (BOARD_R3PROII), the AXP2101's cap has no effect on the
 * physical charge path -- the dedicated MP2731 charger IC (I2C address
 * 0x4b) is capped to its own matching 4.2V encoding at the same time.
 *
 * Disabling restores each chip's true stock voltage target -- a known
 * per-board constant (AXP_VOLTAGE_BASELINE/MP_VOLTAGE_BASELINE in
 * charge_limiter.c, pulled directly from each board's own stock firmware
 * boot script), not a guessed or live-captured value.
 *
 * charge_limiter_poll(limit, false) is called periodically. It self-throttles
 * I2C accesses via CHARGE_LIMITER_REEVALUATE_SECONDS and re-asserts the desired
 * state periodically.
 *
 * Pass force=true to bypass the interval and apply state immediately. */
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

#include "charge_limiter.h"
#include "../../core/system/runtime/board_config.h"
#include "battery.h"
#include "pmic_reg.h"
#include "../../core/system/logging/debug_log.h"

#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#if defined(BOARD_TEMPOTEC_V1)
#define CHARGE_LIMITER_ACTIVE 0
#else
#define CHARGE_LIMITER_ACTIVE 1
#endif
#define CHARGE_LIMITER_REEVALUATE_SECONDS 5
#define CHARGE_RETRY_SECONDS 1
#define AXP_BUS "/dev/i2c-0"
#define AXP_ADDR 0x34
#define AXP_REG_MODULE_EN 0x18
#define AXP_CHG_EN (1u << 1)
#define AXP_REG_STATUS0 0x00
#define AXP_STATUS0_VBUS_GOOD (1u << 5)
#define AXP_REG_STATUS 0x01
#define AXP_REG_PWROK 0x25
#define AXP_PWROK_DELAY_MASK 0x03u
#define AXP_REG_VOLTAGE 0x64
#define AXP_REG_CURRENT 0x62
#define AXP_CURRENT_MASK 0x1Fu
/* REG62H[4:0] (icc) encoding, confirmed against the real X-Powers AXP2101
 * datasheet (not assumed): N<=8 selects N*25mA (0-200mA), N>8 selects
 * 200+(N-8)*100mA (200-1500mA). 0x08 (8) is therefore 200mA, NOT 500mA --
 * a pre-existing mistake this file had carried forward uncorrected. 500mA
 * is N=11: 200 + (11-8)*100 = 500. */
#define AXP_CURRENT_CAP 0x0Bu

#define MP_BUS "/dev/i2c-0"
#define MP_ADDR 0x4b
#define MP_REG_CURRENT 0x05
#define MP_REG_VOLTAGE 0x07
#define MP_CURRENT_MASK 0x7Fu
#define MP_CURRENT_CAP 0x04u
#define MP_VOLTAGE_MASK 0xFEu

/* R3 Pro II's dedicated charger IC, MP2731 -- its own stock boot script
 * (module_driver/mp2731.sh) sets "vbat_target=4400000" (4.4V), matching the
 * AXP2101's own 4.4V target on this board. 0xC8 (0b11001000) is this
 * register's documented 4.4V encoding (3.4V offset + the bit weights this
 * file's own MP_VOLTAGE_MASK selects: 640mV + 320mV + 40mV = 1.0V on top of
 * the 3.4V offset). */
#define MP_VOLTAGE_BASELINE 0xC8u

#ifndef CHARGE_LIMITER_BASELINE_PATH
#define CHARGE_LIMITER_BASELINE_PATH "/usr/data/.compas/charge_baseline.txt"
#endif
/* Bumped from 1: the persisted file used to also carry a captured voltage
 * baseline (removed -- voltage is a known per-board constant now, nothing
 * to capture or persist). A stale v1 file is safely ignored/reset rather
 * than misparsed against the new, shorter format. */
#define BASELINE_VERSION 2

#if CHARGE_LIMITER_ACTIVE
typedef struct { bool valid; uint8_t current; } chip_baseline_t;
typedef struct {
    bool loaded;
    chip_baseline_t axp;
#if HAS_MP2731
    chip_baseline_t mp;
#endif
} baseline_t;

static baseline_t baseline;
#endif
static bool voltage_limited;
#if CHARGE_LIMITER_ACTIVE
static bool percent_held; /* charging is off because the battery reached its percent limit */
static bool charging_maybe_off; /* the limit tried to switch charging off and has not confirmed it back on */
/* REG18H is shared by the periodic charge limiter and the USB DAC session.
 * Keep the inhibit state and every REG18 read/modify/write under this lock so
 * a poll cannot undo the DAC's temporary charger disable. */
static pthread_mutex_t axp_charger_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool dac_charger_inhibited;
/* A DAC session captured its baseline and is still journaling it: polling must
 * not change the bit until begin or release. */
static bool dac_charger_reserved;
static bool powering_off;
#if BOARD_R1_HARDWARE
static bool dac_saved_charger_enabled;
#endif

static bool before(const struct timespec *a, const struct timespec *b) {
    return a->tv_sec < b->tv_sec || (a->tv_sec == b->tv_sec && a->tv_nsec < b->tv_nsec);
}
static struct timespec plus_seconds(struct timespec t, int n) { t.tv_sec += n; return t; }
static void retry_at(struct timespec *deadline) {
    struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
    *deadline = plus_seconds(now, CHARGE_RETRY_SECONDS);
}
#endif

#if CHARGE_LIMITER_ACTIVE
static bool axp_read(uint8_t r, uint8_t *v) { return pmic_reg_read(AXP_BUS, AXP_ADDR, r, v); }
static bool axp_write(uint8_t r, uint8_t v) { return pmic_reg_write(AXP_BUS, AXP_ADDR, r, v); }
#if !HAS_MP2731
#define AXP_STATUS_CACHE_NS 100000000LL
static bool axp_status_cache_valid;
static bool axp_status_cache_off;
static clockid_t axp_status_cache_clock;
static struct timespec axp_status_cache_time;

static void invalidate_axp_status_cache(void) {
    axp_status_cache_valid = false;
}

/* Prefer BOOTTIME so a short status cache expires across suspend. If that
 * clock is unavailable, MONOTONIC is a timing fallback but cache reuse is
 * disabled because it does not include suspended time. */
static bool axp_status_cache_now(clockid_t * clock_id, struct timespec * now) {
#ifdef CLOCK_BOOTTIME
    if (clock_gettime(CLOCK_BOOTTIME, now) == 0) {
        *clock_id = CLOCK_BOOTTIME;
        return true;
    }
#endif
    if (clock_gettime(CLOCK_MONOTONIC, now) == 0) {
        *clock_id = CLOCK_MONOTONIC;
        return false;
    }
    return false;
}

static bool axp_status_cache_is_fresh(clockid_t clock_id, const struct timespec * now) {
    if (!axp_status_cache_valid || clock_id != axp_status_cache_clock) return false;
    if (now->tv_sec < axp_status_cache_time.tv_sec ||
        (now->tv_sec == axp_status_cache_time.tv_sec &&
         now->tv_nsec < axp_status_cache_time.tv_nsec)) {
        invalidate_axp_status_cache();
        return false;
    }
    int64_t elapsed_ns = ((int64_t) now->tv_sec - (int64_t) axp_status_cache_time.tv_sec) * 1000000000LL +
                         (int64_t) now->tv_nsec - (int64_t) axp_status_cache_time.tv_nsec;
    if (elapsed_ns >= AXP_STATUS_CACHE_NS) {
        invalidate_axp_status_cache();
        return false;
    }
    return true;
}
#endif
#if HAS_MP2731
static bool mp_read(uint8_t r, uint8_t *v) { return pmic_reg_read(MP_BUS, MP_ADDR, r, v); }
static bool mp_write(uint8_t r, uint8_t v) { return pmic_reg_write(MP_BUS, MP_ADDR, r, v); }
#endif

/* Only the charge-CURRENT registers need a captured baseline: unlike
 * voltage (see board_config.h's AXP_VOLTAGE_BASELINE and MP_VOLTAGE_BASELINE
 * above), neither
 * board's stock boot script pins a specific charge-current register value
 * -- it is whatever the chip's own factory/OTP default leaves it at, so
 * there is no known constant to hardcode and a live pre-cap read remains
 * the only source of truth. */
/* A missing, stale-version, or unparsable file is NOT a capture failure --
 * it just means there is no usable persisted baseline yet, exactly like a
 * fresh device. Always returns true; capture_baseline() falls through to a
 * live register read for whatever didn't load. Getting this wrong once
 * already happened: an earlier revision returned false on a version
 * mismatch, and capture_baseline() treated that as fatal forever (never
 * attempting a live read, so safe_charging_poll() could never apply or
 * restore the current cap for the rest of that boot) -- exactly the
 * failure mode BASELINE_VERSION's own bump from 1 to 2 would have
 * triggered on any device that had run the older format. */
static void load_baseline(void) {
    const char *path = CHARGE_LIMITER_BASELINE_PATH;
    FILE *f = fopen(path, "r");
    if (!f) return;
    unsigned ver, ai;
    bool ok = fscanf(f, "version=%u axp_current=%u", &ver, &ai) == 2 &&
              ver == BASELINE_VERSION && ai <= AXP_CURRENT_MASK;
    if (ok) { baseline.axp.valid = true; baseline.axp.current = (uint8_t)ai; }
#if HAS_MP2731
    unsigned mi;
    ok = ok && fscanf(f, " mp_current=%u", &mi) == 1 && mi <= MP_CURRENT_MASK;
    if (ok) { baseline.mp.valid = true; baseline.mp.current = (uint8_t)mi; }
#endif
    fclose(f);
    if (!ok) { memset(&baseline, 0, sizeof(baseline)); unlink(path); }
}

static bool save_baseline(void) {
    /* The shared .compas data directory may not exist until this first save. */
    char parent[sizeof(CHARGE_LIMITER_BASELINE_PATH)];
    snprintf(parent, sizeof(parent), "%s", CHARGE_LIMITER_BASELINE_PATH);
    char *parent_slash = strrchr(parent, '/');
    if (parent_slash) {
        *parent_slash = '\0';
        if (mkdir(parent, 0755) != 0 && errno != EEXIST) return false;
    }
    char tmp[sizeof(CHARGE_LIMITER_BASELINE_PATH) + 32];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", CHARGE_LIMITER_BASELINE_PATH, (long)getpid());
    FILE *f = fopen(tmp, "w"); if (!f) return false;
    fprintf(f, "version=%u axp_current=%u", BASELINE_VERSION, baseline.axp.current);
#if HAS_MP2731
    fprintf(f, " mp_current=%u", baseline.mp.current);
#endif
    fputc('\n', f);
    if (fflush(f) != 0 || fsync(fileno(f)) != 0 || fclose(f) != 0) { unlink(tmp); return false; }
    if (rename(tmp, CHARGE_LIMITER_BASELINE_PATH) != 0) { unlink(tmp); return false; }
    char path[sizeof(CHARGE_LIMITER_BASELINE_PATH)];
    strncpy(path, CHARGE_LIMITER_BASELINE_PATH, sizeof(path)); path[sizeof(path) - 1] = '\0';
    char *slash = strrchr(path, '/');
    if (slash) { *slash = '\0'; int fd = open(path, O_RDONLY | O_DIRECTORY); if (fd >= 0) { fsync(fd); close(fd); } }
    return true;
}

static bool capture_baseline(void) {
    if (baseline.loaded) return baseline.axp.valid;
    load_baseline();
    uint8_t v;
    if (!baseline.axp.valid) {
        if (!axp_read(AXP_REG_CURRENT, &v)) return false;
        baseline.axp.current = v & AXP_CURRENT_MASK; baseline.axp.valid = true;
    }
#if HAS_MP2731
    if (!baseline.mp.valid) {
        if (!mp_read(MP_REG_CURRENT, &v)) return false;
        baseline.mp.current = v & MP_CURRENT_MASK; baseline.mp.valid = true;
    }
#endif
    if (!save_baseline()) { memset(&baseline, 0, sizeof(baseline)); return false; }
    baseline.loaded = true; return true;
}

static bool set_axp_voltage(uint8_t target) {
    uint8_t v; if (!axp_read(AXP_REG_VOLTAGE, &v)) return false;
    if ((v & 7u) == target) return true;
    if (!axp_write(AXP_REG_VOLTAGE, target) || !axp_read(AXP_REG_VOLTAGE, &v)) return false;
    return (v & 7u) == target;
}
/* "Cap" never raises the current beyond target -- if some other setting
 * already left it lower than our cap, leave it alone rather than bumping
 * it up. "Exact" (restore) always converges to target regardless of
 * direction -- a captured baseline that was higher than the cap must be
 * writable back UP to that value, not just left at the still-capped one. */
static bool set_axp_current_capped(uint8_t target) {
    uint8_t v; if (!axp_read(AXP_REG_CURRENT, &v)) return false;
    if ((v & AXP_CURRENT_MASK) <= target) return true;
    uint8_t desired = (v & (uint8_t)~AXP_CURRENT_MASK) | target;
    if (!axp_write(AXP_REG_CURRENT, desired) || !axp_read(AXP_REG_CURRENT, &v)) return false;
    return (v & AXP_CURRENT_MASK) == target;
}
static bool set_axp_current_exact(uint8_t target) {
    uint8_t v; if (!axp_read(AXP_REG_CURRENT, &v)) return false;
    if ((v & AXP_CURRENT_MASK) == target) return true;
    uint8_t desired = (v & (uint8_t)~AXP_CURRENT_MASK) | target;
    if (!axp_write(AXP_REG_CURRENT, desired) || !axp_read(AXP_REG_CURRENT, &v)) return false;
    return (v & AXP_CURRENT_MASK) == target;
}
/* The caller holds axp_charger_mutex. */
static bool set_axp_charger(bool on) {
    if (dac_charger_inhibited || dac_charger_reserved) return true;
    uint8_t v;
    if (!axp_read(AXP_REG_MODULE_EN, &v)) return false;
    if (((v & AXP_CHG_EN) != 0) == on) return true;
    v ^= AXP_CHG_EN;
    return axp_write(AXP_REG_MODULE_EN, v) && axp_read(AXP_REG_MODULE_EN, &v) &&
           ((v & AXP_CHG_EN) != 0) == on;
}

#if HAS_MP2731
/* The MP2731 driver rewrites the chip's charge bit itself, so ask the driver:
 * 0 stops charging and keeps the player running from the cable. */
#define MP_CHARGING_PATH "/sys/class/power_supply/" MP2731_CHARGER_DEVICE "/step_charging_enabled"
static bool percent_limit_supported(void) { return access(MP_CHARGING_PATH, W_OK) == 0; }
static bool set_mp_charging(bool on) {
    if (!percent_limit_supported()) return on;
    int current;
    FILE *f = fopen(MP_CHARGING_PATH, "r");
    bool ok = f && fscanf(f, "%d", &current) == 1;
    if (f) fclose(f);
    if (!ok) return false;
    if ((current != 0) == on) return true;
    f = fopen(MP_CHARGING_PATH, "w");
    if (!f) return false;
    ok = fprintf(f, "%d\n", on) > 0;
    return fclose(f) == 0 && ok;
}
#else
static bool percent_limit_supported(void) { return true; }
#endif

/* The caller holds axp_charger_mutex. */
static bool set_charging(bool on) {
    if (!on) charging_maybe_off = true;
#if HAS_MP2731
    bool ok = set_axp_charger(true);
    ok = set_mp_charging(on) && ok;
#else
    bool ok = set_axp_charger(on);
#endif
    if (on && ok) charging_maybe_off = false;
    return ok;
}

/* 80% and 90% have no matching charge voltage, so charging is switched off at
 * that level. The gauge falls a few percent once charging stops: charging
 * starts again below the lowest level of the first minutes, not a fixed step
 * below the limit, or it would switch on and off. Unplugging starts over. */
#define PERCENT_RESUME_BELOW 3
#define PERCENT_SETTLE_SECONDS 300
#define PERCENT_SETTLE_DROP_MAX 10
static bool percent_limit_reached(int limit) {
    static struct { int limit, floor; bool reached; struct timespec settled_at; } state;
    if (limit != state.limit) { state.limit = limit; state.reached = false; }
    if (limit <= 0 || limit == CHARGE_LIMIT_VOLTAGE_PERCENT) return false;
    int level = battery_get_percent();
    if (!state.reached && level < limit) return false;
    if (battery_get_external_power_state() == BATTERY_EXTERNAL_POWER_DISCONNECTED) return state.reached = false;
    if (level < 0) return state.reached;

    struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
    if (!state.reached) {
        state.reached = true;
        state.floor = level;
        state.settled_at = plus_seconds(now, PERCENT_SETTLE_SECONDS);
    }
    if (before(&now, &state.settled_at)) {
        if (level < state.floor) state.floor = level;
        return true;
    }
    int floor = state.floor;
    if (floor > limit) floor = limit;
    if (floor < limit - PERCENT_SETTLE_DROP_MAX) floor = limit - PERCENT_SETTLE_DROP_MAX;
    if (level <= floor - PERCENT_RESUME_BELOW) state.reached = false;
    return state.reached;
}

/* The periodic polls never wait behind a DAC session's charger work, which
 * holds the mutex across its transfers on the same bus: a busy mutex defers
 * the whole poll, before its first transfer, to the 1 s retry. */
static bool begin_periodic_charger_work(struct timespec *retry_deadline) {
    if (pthread_mutex_trylock(&axp_charger_mutex) == 0) return true;
    retry_at(retry_deadline);
    return false;
}

bool charge_limiter_dac_session_capture_original_enabled(bool *originally_enabled) {
#if CHARGE_LIMITER_ACTIVE && BOARD_R1_HARDWARE
    if (!originally_enabled) return false;
    pthread_mutex_lock(&axp_charger_mutex);
    if (dac_charger_inhibited) {
        *originally_enabled = dac_saved_charger_enabled;
        pthread_mutex_unlock(&axp_charger_mutex);
        return true;
    }
    uint8_t current;
    bool ok = axp_read(AXP_REG_MODULE_EN, &current);
    if (ok) {
        dac_saved_charger_enabled = (current & AXP_CHG_EN) != 0;
        *originally_enabled = dac_saved_charger_enabled;
        dac_charger_reserved = true;
    }
    pthread_mutex_unlock(&axp_charger_mutex);
    return ok;
#else
    if (originally_enabled) *originally_enabled = false;
    return true;
#endif
}

void charge_limiter_dac_session_cancel_reservation(void) {
#if CHARGE_LIMITER_ACTIVE && BOARD_R1_HARDWARE
    pthread_mutex_lock(&axp_charger_mutex);
    dac_charger_reserved = false;
    pthread_mutex_unlock(&axp_charger_mutex);
#endif
}

bool charge_limiter_dac_session_resume(bool originally_enabled) {
#if CHARGE_LIMITER_ACTIVE && BOARD_R1_HARDWARE
    pthread_mutex_lock(&axp_charger_mutex);
    dac_saved_charger_enabled = originally_enabled;
    dac_charger_inhibited = true;
    dac_charger_reserved = false;
    uint8_t current;
    bool ok = axp_read(AXP_REG_MODULE_EN, &current);
    if (ok && (current & AXP_CHG_EN)) {
        current &= (uint8_t) ~AXP_CHG_EN;
        ok = axp_write(AXP_REG_MODULE_EN, current) &&
             axp_read(AXP_REG_MODULE_EN, &current) && !(current & AXP_CHG_EN);
    }
    pthread_mutex_unlock(&axp_charger_mutex);
    return ok;
#else
    (void) originally_enabled;
    return true;
#endif
}

bool charge_limiter_dac_session_release(bool originally_enabled) {
#if CHARGE_LIMITER_ACTIVE && BOARD_R1_HARDWARE
    pthread_mutex_lock(&axp_charger_mutex);
    dac_saved_charger_enabled = originally_enabled;
    dac_charger_reserved = false;
    uint8_t current;
    bool ok = axp_read(AXP_REG_MODULE_EN, &current);
    if (ok) {
        uint8_t desired = originally_enabled
            ? (uint8_t) (current | AXP_CHG_EN)
            : (uint8_t) (current & (uint8_t) ~AXP_CHG_EN);
        ok = desired == current || axp_write(AXP_REG_MODULE_EN, desired);
        if (ok) ok = axp_read(AXP_REG_MODULE_EN, &current) &&
                     (((current & AXP_CHG_EN) != 0) == originally_enabled);
    }
    if (ok) {
        dac_charger_inhibited = false;
    } else {
        /* A failed write/readback may have enabled charging before its
         * verification failed. Keep polling blocked and best-effort restore
         * the safe off bit regardless of whether this call began inhibited. */
        dac_charger_inhibited = true;
        uint8_t safe;
        if (axp_read(AXP_REG_MODULE_EN, &safe) && (safe & AXP_CHG_EN)) {
            safe &= (uint8_t) ~AXP_CHG_EN;
            if (axp_write(AXP_REG_MODULE_EN, safe))
                (void) (axp_read(AXP_REG_MODULE_EN, &safe) && !(safe & AXP_CHG_EN));
        }
    }
    pthread_mutex_unlock(&axp_charger_mutex);
    return ok;
#else
    (void) originally_enabled;
    return true;
#endif
}

#if HAS_MP2731
static bool set_mp_voltage(uint8_t target) {
    uint8_t v; if (!mp_read(MP_REG_VOLTAGE, &v)) return false;
    uint8_t desired = (v & (uint8_t)~MP_VOLTAGE_MASK) | target;
    if ((v & MP_VOLTAGE_MASK) == target) return true;
    if (!mp_write(MP_REG_VOLTAGE, desired) || !mp_read(MP_REG_VOLTAGE, &v)) return false;
    return (v & MP_VOLTAGE_MASK) == target;
}
static bool set_mp_current_capped(uint8_t target) {
    uint8_t v; if (!mp_read(MP_REG_CURRENT, &v)) return false;
    if ((v & MP_CURRENT_MASK) <= target) return true;
    uint8_t desired = (v & (uint8_t)~MP_CURRENT_MASK) | target;
    if (!mp_write(MP_REG_CURRENT, desired) || !mp_read(MP_REG_CURRENT, &v)) return false;
    return (v & MP_CURRENT_MASK) == target;
}
static bool set_mp_current_exact(uint8_t target) {
    uint8_t v; if (!mp_read(MP_REG_CURRENT, &v)) return false;
    if ((v & MP_CURRENT_MASK) == target) return true;
    uint8_t desired = (v & (uint8_t)~MP_CURRENT_MASK) | target;
    if (!mp_write(MP_REG_CURRENT, desired) || !mp_read(MP_REG_CURRENT, &v)) return false;
    return (v & MP_CURRENT_MASK) == target;
}
#endif
#endif

bool charge_limiter_vbus_present(bool *present) {
#if !CHARGE_LIMITER_ACTIVE || !BOARD_R1_HARDWARE
    (void)present;
    return false;
#else
    uint8_t status;
    if (!present || !axp_read(AXP_REG_STATUS0, &status)) return false;
    *present = (status & AXP_STATUS0_VBUS_GOOD) != 0;
    return true;
#endif
}

/* The vendor driver sets an 8 ms PWROK delay each boot; with it a charger
 * power-on never starts the SoC on the R1. Use the 64 ms setting. */
bool charge_limiter_extend_poweron_delay(void) {
#if !CHARGE_LIMITER_ACTIVE || !BOARD_R1_HARDWARE
    return false;
#else
    uint8_t v;
    if (!axp_read(AXP_REG_PWROK, &v)) return false;
    if ((v & AXP_PWROK_DELAY_MASK) == AXP_PWROK_DELAY_MASK) return true;
    return axp_write(AXP_REG_PWROK, v | AXP_PWROK_DELAY_MASK) &&
           axp_read(AXP_REG_PWROK, &v) && (v & AXP_PWROK_DELAY_MASK) == AXP_PWROK_DELAY_MASK;
#endif
}

void charge_limiter_poll(int limit_percent, bool force) {
#if !CHARGE_LIMITER_ACTIVE
    (void)limit_percent; (void)force;
#else
    static struct timespec next_run, retry_deadline;
    struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
    if (!force && next_run.tv_sec && before(&now, &next_run) && (retry_deadline.tv_sec == 0 || before(&now, &retry_deadline))) return;
    next_run = plus_seconds(now, CHARGE_LIMITER_REEVALUATE_SECONDS);
    /* Without the switch, hold the voltage cap instead of charging to full. */
    if (limit_percent > 0 && !percent_limit_supported()) limit_percent = CHARGE_LIMIT_VOLTAGE_PERCENT;
    bool reached = percent_limit_reached(limit_percent);
    if (!begin_periodic_charger_work(&retry_deadline)) return;
    if (powering_off) reached = false;
#if !HAS_MP2731
    /* A charge-voltage transition can change the status register; never let
     * a confirmation read reuse a value sampled before this programming pass. */
    invalidate_axp_status_cache();
#endif
    /* No capture_baseline() call here -- voltage restoration uses the known
     * per-board constants above, not a captured value (current-only, see
     * capture_baseline()'s own comment). */
    bool capped = limit_percent > 0 && limit_percent <= CHARGE_LIMIT_VOLTAGE_PERCENT;
    bool ok = set_axp_voltage(capped ? 3u : AXP_VOLTAGE_BASELINE); /* 3: 4.2V */
#if HAS_MP2731
    ok = set_mp_voltage(capped ? 0xA0u : MP_VOLTAGE_BASELINE) && ok; /* 0xA0: 4.2V */
#endif
    if (ok || reached) ok = set_charging(!reached) && ok;
    voltage_limited = ok && capped;
    percent_held = ok && reached;
    pthread_mutex_unlock(&axp_charger_mutex);
    if (ok) retry_deadline.tv_sec = 0; else retry_at(&retry_deadline);
#endif
}

void charge_limiter_set_powering_off(bool pending) {
#if CHARGE_LIMITER_ACTIVE
    pthread_mutex_lock(&axp_charger_mutex);
    powering_off = pending;
    const struct timespec delay = { .tv_nsec = 50000000 };
    for (int tries = 0; pending && charging_maybe_off && tries < 5; tries++) {
        if (tries > 0) nanosleep(&delay, NULL);
        (void)set_charging(true);
    }
    if (!charging_maybe_off) percent_held = false;
    pthread_mutex_unlock(&axp_charger_mutex);
#else
    (void)pending;
#endif
}

bool charge_limiter_is_holding(void) { return voltage_limited; }

bool charge_limiter_is_confirmed_off(void) {
#if CHARGE_LIMITER_ACTIVE
    if (percent_held) return true;
    if (!voltage_limited) return false;
#if HAS_MP2731
    /* On R3 Pro II, the MP2731 -- not the AXP2101 -- is the chip actually
     * driving the charge cycle (see battery.c's own comment on why its
     * "battery" status node is unreliable there for the same reason).
     * battery_is_full() already reads the MP2731-corrected status node, so
     * it is the primary, not a fallback: trusting AXP2101's own REG01 here
     * first risks a false "done" if the AXP2101's charge state machine
     * settles independently of what the MP2731 is actually doing. */
    return battery_is_full();
#else
    clockid_t clock_id = CLOCK_MONOTONIC;
    struct timespec now;
    bool cacheable = axp_status_cache_now(&clock_id, &now);
    if (cacheable && axp_status_cache_is_fresh(clock_id, &now))
        return axp_status_cache_off;

    /* A DAC session may hold the charger (and the I2C bus) for a while: the UI
     * must not wait on it, so keep the last answer, or "not off", until it is free. */
    if (pthread_mutex_trylock(&axp_charger_mutex) != 0)
        return axp_status_cache_valid && axp_status_cache_off;
    /* Any clock failure/backwards jump or fallback clock invalidates reuse. */
    invalidate_axp_status_cache();
    uint8_t status;
    /* 4: charge done under the cap. 5: not charging, which is what a battery
     * already above the cap reports (for example charged before the limiter
     * was switched on); the bolt must not stay lit for it either. */
    bool off = axp_read(AXP_REG_STATUS, &status) && ((status & 7u) == 4 || (status & 7u) == 5);
    pthread_mutex_unlock(&axp_charger_mutex);
    if (cacheable) {
        axp_status_cache_off = off; /* a failed read is cached as false too */
        axp_status_cache_clock = clock_id;
        axp_status_cache_time = now;
        axp_status_cache_valid = true;
    }
    return off;
#endif
#endif
    return false;
}

battery_status_t battery_read_status(void) {
    battery_status_t status;
    battery_external_power_state_t power_state = battery_get_external_power_state();
    bool power_disconnected = power_state == BATTERY_EXTERNAL_POWER_DISCONNECTED;
    status.level = battery_get_display_percent(); /* same value the status bar shows */
    status.external_power = power_state == BATTERY_EXTERNAL_POWER_CONNECTED;
    status.full = !power_disconnected && (battery_is_full() || charge_limiter_is_confirmed_off());
    status.charging = !status.full && !power_disconnected && battery_is_charging();
    return status;
}

void safe_charging_poll(bool enabled, bool force) {
#if !CHARGE_LIMITER_ACTIVE
    (void)enabled; (void)force;
#else
    static struct timespec next_run, retry_deadline;
    struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
    if (!force && next_run.tv_sec && before(&now, &next_run) && (retry_deadline.tv_sec == 0 || before(&now, &retry_deadline))) return;
    next_run = plus_seconds(now, CHARGE_LIMITER_REEVALUATE_SECONDS);
    if (!begin_periodic_charger_work(&retry_deadline)) return;
    if (!capture_baseline()) {
        pthread_mutex_unlock(&axp_charger_mutex);
        retry_at(&retry_deadline);
        return;
    }
#if !HAS_MP2731
    /* Current-limit programming can also alter the observed charge state. */
    invalidate_axp_status_cache();
#endif
    bool ok = true;
    if (enabled) {
        ok = set_axp_current_capped(AXP_CURRENT_CAP);
#if HAS_MP2731
        ok = set_mp_current_capped(MP_CURRENT_CAP) && ok;
#endif
    } else {
        if (baseline.axp.current > AXP_CURRENT_CAP) ok = set_axp_current_exact(baseline.axp.current) && ok;
#if HAS_MP2731
        if (baseline.mp.current > MP_CURRENT_CAP) ok = set_mp_current_exact(baseline.mp.current) && ok;
#endif
    }
    pthread_mutex_unlock(&axp_charger_mutex);
    if (ok) retry_deadline.tv_sec = 0; else retry_at(&retry_deadline);
#endif
}

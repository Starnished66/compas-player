/* SPDX-License-Identifier: GPL-3.0-only
 * Generic plugin-facing headset state. The service owns all I/O.
 */
#ifndef HEADSET_H
#define HEADSET_H

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    HEADSET_CHARGE_UNKNOWN = 0,  // reported, but the state was not said
    HEADSET_CHARGE_CHARGING,     // on the charger
    HEADSET_CHARGE_NOT_CHARGING, // running off its own battery
    HEADSET_CHARGE_ABSENT,       // in the case, or not there at all
} headset_charge_t;
typedef enum {
    HEADSET_NOISE_UNKNOWN = 0,
    HEADSET_NOISE_OFF,
    HEADSET_NOISE_CANCELLATION,
    HEADSET_NOISE_TRANSPARENCY,
    HEADSET_NOISE_ADAPTIVE,
} headset_noise_t;
#define HEADSET_CYCLE_CANCELLATION 0x02
#define HEADSET_CYCLE_TRANSPARENCY 0x04
#define HEADSET_CYCLE_ADAPTIVE 0x08
#define HEADSET_CYCLE_ALL (HEADSET_CYCLE_CANCELLATION | HEADSET_CYCLE_TRANSPARENCY | HEADSET_CYCLE_ADAPTIVE)

typedef struct {
    bool known; // the reported level is valid
    int percent;
    headset_charge_t charge;
} headset_level_t;

typedef struct {
    bool connected;         // the protocol session is up
    bool have_battery;      // at least one battery report has arrived
    int model;              // product family
    char model_number[16];  // protocol identifier, empty when unavailable
    char name[24];          // product name, never translated
    bool has_noise_control; // one or more controllable modes
    bool has_adaptive;      // adaptive mode is supported
    bool has_press_hold;    // the stem's long press can be configured
    headset_noise_t noise;  // which one is on now
    uint8_t noise_cycle;    // the HEADSET_CYCLE_* the long press steps through
    bool cycle_known;       // ... and whether that came from the headphones
    headset_level_t left;
    headset_level_t right;
    headset_level_t single; // a headset with one battery
    headset_level_t charging_case;
    uint8_t noise_modes; // bit (1 << noise enum), explicitly supported
    struct {
        char key[24];
        int value;
        bool known;
    } settings[4];
    uint32_t serial; // bumps on every change, so a poll can skip a redraw
} headset_state_t;
typedef enum { HEADSET_AAP, HEADSET_GALAXY, HEADSET_BACKEND_COUNT } headset_backend_id_t;
bool headset_acquire(headset_backend_id_t backend);
void headset_release(headset_backend_id_t backend);
void headset_set_device(const char *mac, const char *name);
bool headset_get(headset_backend_id_t backend, headset_state_t *out);
bool headset_set_noise(headset_backend_id_t backend, headset_noise_t mode);
bool headset_set_setting(headset_backend_id_t backend, const char *key, int value);
#endif

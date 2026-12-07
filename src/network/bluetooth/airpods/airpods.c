/* SPDX-License-Identifier: GPL-3.0-only
 * Public protocol research: LibrePods AAP Definitions, device-info and control
 * command documentation (89356c08cea3db0b6b54792d9329d09a87cc85fa).
 * Component IDs: MagicPodsCore AapBatteryType definition
 * (31714b419cd9b93368105d0dfb27f4b321a25818). Model facts: Apple Support
 * "Identify your AirPods", 2026-09-25. Independently written packet decoder.
 * The shared headset service owns transport, synchronization and lifetime.
 */
#include "../headset/backend.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Values consumed by the existing plugin's artwork selector. */
enum { GENERIC, FIRST, SECOND, THIRD, FOURTH, PRO, MAX };
typedef struct {
    const char *numbers, *label;
    int family;
    bool noise, adaptive, hold;
} product_t;
static const product_t products[] = {
    {"", "AirPods", GENERIC, false, false, false},
    {"A1523 A1722", "AirPods", FIRST, false, false, false},
    {"A2031 A2032", "AirPods 2", SECOND, false, false, false},
    {"A2564 A2565", "AirPods 3", THIRD, false, false, false},
    {"A3050 A3053 A3054 A3058", "AirPods 4", FOURTH, false, false, false},
    {"A3055 A3056 A3057 A3059", "AirPods 4 ANC", FOURTH, true, true, true},
    {"A2083 A2084 A2190", "AirPods Pro", PRO, true, false, false},
    {"A2096 A3184", "AirPods Max", MAX, true, false, false},
    {"A2698 A2699 A2700 A2931 A2968 A3047 A3048 A3049", "AirPods Pro 2", PRO, true, true, true},
    {"A3063 A3064 A3065 A3122", "AirPods Pro 3", PRO, true, true, true},
};
static const product_t *number_product(const char *number) {
    if (strlen(number) != 5 || number[0] != 'A')
        return NULL;
    for (size_t i = 1; i < sizeof(products) / sizeof(products[0]); i++)
        for (const char *at = products[i].numbers; *at; at += at[5] ? 6 : 5)
            if (!strncmp(at, number, 5))
                return &products[i];
    return NULL;
}
static void lower_name(char out[128], const char *name) {
    size_t n = 0;
    while (name && name[n] && n < 127) {
        out[n] = (char)tolower((unsigned char)name[n]);
        n++;
    }
    out[n] = 0;
}
static void identify(headset_state_t *s, const product_t *product) {
    s->model = product->family;
    snprintf(s->name, sizeof(s->name), "%s", product->label);
    s->has_noise_control = product->noise;
    s->has_adaptive = product->adaptive;
    s->has_press_hold = product->hold;
}
static void update_modes(headset_state_t *s) {
    s->noise_modes = s->has_noise_control ? (1 << HEADSET_NOISE_OFF) |
        (1 << HEADSET_NOISE_CANCELLATION) | (1 << HEADSET_NOISE_TRANSPARENCY) : 0;
    if (s->has_noise_control && s->has_adaptive)
        s->noise_modes |= 1 << HEADSET_NOISE_ADAPTIVE;
}
static bool matches(const char *name) {
    char lower[128];
    lower_name(lower, name);
    return strstr(lower, "airpods") != NULL;
}
static void reset(headset_protocol_t *p, const char *name) {
    char lower[128];
    lower_name(lower, name);
    memset(p, 0, sizeof(*p));
    const product_t *product = &products[0];
    if (strstr(lower, "airpods")) {
        if (strstr(lower, "max")) product = &products[7];
        else if (strstr(lower, "pro")) product = &products[6];
    }
    identify(&p->state, product);
}
static const char *uuid(const headset_protocol_t *p) {
    (void)p;
    return NULL;
}
static headset_level_t *component(headset_state_t *s, unsigned id) {
    switch (id) {
    case 1: return &s->single;
    case 2: return &s->right;
    case 4: return &s->left;
    case 8: return &s->charging_case;
    default: return NULL;
    }
}
static void assign_level(headset_level_t *level, int percent, unsigned status) {
    level->known = percent >= 0 && percent <= 100;
    level->percent = level->known ? percent : 0;
    level->charge = (status == 1 || status == 5) ? HEADSET_CHARGE_CHARGING :
                    status == 2 ? HEADSET_CHARGE_NOT_CHARGING :
                    status == 4 ? HEADSET_CHARGE_ABSENT : HEADSET_CHARGE_UNKNOWN;
}
static bool battery(headset_state_t *s, const uint8_t *d, size_t n) {
    if (!n || !d[0] || n < 1u + 5u * d[0])
        return false;
    bool found = false;
    for (size_t offset = 1; offset < 1u + 5u * d[0]; offset += 5) {
        headset_level_t *level = component(s, d[offset]);
        if (!level || d[offset + 2] > 100)
            continue;
        assign_level(level, d[offset + 2], d[offset + 3]);
        found = true;
    }
    s->have_battery |= found;
    return found;
}
/* Scan complete printable runs; embedded model-like substrings are not IDs. */
static bool metadata(headset_state_t *s, const uint8_t *d, size_t n) {
    size_t pos = 0;
    while (pos < n) {
        size_t start = pos;
        while (pos < n && d[pos] >= 0x20 && d[pos] <= 0x7e)
            pos++;
        size_t length = pos - start;
        if (pos < n) pos++;
        if (length != 5 || d[start] != 'A') continue;
        bool digits = true;
        for (size_t i = 1; i < 5; i++)
            digits &= d[start + i] >= '0' && d[start + i] <= '9';
        if (!digits) continue;
        char code[6];
        memcpy(code, d + start, 5);
        code[5] = 0;
        snprintf(s->model_number, sizeof(s->model_number), "%s", code);
        const product_t *product = number_product(code);
        if (product) {
            identify(s, product);
            if (!s->cycle_known)
                s->noise_cycle = HEADSET_CYCLE_CANCELLATION | HEADSET_CYCLE_TRANSPARENCY |
                    (s->has_adaptive ? HEADSET_CYCLE_ADAPTIVE : 0);
        }
        return true;
    }
    return false;
}
static void setting(headset_state_t *s, const uint8_t *d, size_t n) {
    if (n < 2) return;
    if (d[0] == 0x0d && d[1] >= 1 && d[1] <= 4)
        s->noise = d[1];
    if (d[0] == 0x1a) {
        s->noise_cycle = d[1] & 0x0e;
        s->cycle_known = true;
    }
}
static bool feed(headset_protocol_t *p, const uint8_t *data, size_t size) {
    if (!data) return true;
    headset_state_t next = p->state;
    bool closing = size >= 4 && !memcmp(data, "\x02\x00\x04\x00", 4);
    if (size >= 6 && !memcmp(data, "\x04\x00\x04\x00", 4)) {
        switch (data[4]) {
        case 4: battery(&next, data + 6, size - 6); break;
        case 9: setting(&next, data + 6, size - 6); break;
        case 0x1d: metadata(&next, data + 6, size - 6); break;
        default: break;
        }
    }
    update_modes(&next);
    if (memcmp(&next, &p->state, sizeof(next))) {
        next.serial++;
        p->state = next;
    }
    return !closing;
}
static size_t command(headset_protocol_t *p, const char *key, int value, uint8_t *out) {
    static const uint8_t hello[] = {0, 0, 4, 0, 1, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    static const uint8_t status[] = {4, 0, 4, 0, 15, 0, 255, 255, 255, 255};
    if (!key || !out)
        return 0;
    if (!strcmp(key, "hello")) {
        memcpy(out, hello, sizeof(hello));
        return sizeof(hello);
    }
    if (!strcmp(key, "status")) {
        memcpy(out, status, sizeof(status));
        return sizeof(status);
    }
    uint8_t selector;
    if (!strcmp(key, "noise") && value >= 1 && value <= 4 &&
        (p->state.noise_modes & (1 << value)))
        selector = 0x0d;
    else if (!strcmp(key, "cycle") && p->state.has_press_hold && value > 0 &&
             !(value & ~HEADSET_CYCLE_ALL) && (value & (value - 1)) &&
             (p->state.has_adaptive || !(value & HEADSET_CYCLE_ADAPTIVE)))
        selector = 0x1a;
    else
        return 0;
    const uint8_t message[] = {4, 0, 4, 0, 9, 0, selector, (uint8_t)value, 0, 0, 0};
    memcpy(out, message, sizeof(message));
    return sizeof(message);
}
/* Simulator grammar: model[,left,right,case,noise]. Bounded decimal parsing
 * keeps malformed environment input from invoking scanf integer overflow. */
static void fake(headset_protocol_t *p, const char *spec) {
    if (!spec) return;
    size_t length = strcspn(spec, ",");
    char model[6] = {0};
    if (length == 5) memcpy(model, spec, 5);
    if (number_product(model)) {
        uint8_t packet[11] = {4, 0, 4, 0, 0x1d, 0};
        memcpy(packet + 6, model, 5);
        feed(p, packet, sizeof(packet));
    }
    int values[] = {-1, -1, -1, 0};
    const char *cursor = spec + length;
    for (size_t i = 0; i < 4 && *cursor; i++) {
        if (*cursor++ != ',' || !*cursor) break;
        char *end;
        errno = 0;
        long value = strtol(cursor, &end, 10);
        if (errno || end == cursor || (*end && *end != ',') ||
            value < INT_MIN || value > INT_MAX) break;
        values[i] = (int)value;
        cursor = end;
    }
    headset_state_t *s = &p->state;
    headset_level_t *levels[] = {
        s->model == MAX ? &s->single : &s->left, &s->right, &s->charging_case
    };
    for (size_t i = 0; i < 3; i++)
        if (values[i] >= 0 && values[i] <= 100)
            assign_level(levels[i], values[i], 2);
    s->noise = values[3] >= 1 && values[3] <= 4 ? values[3] : HEADSET_NOISE_UNKNOWN;
    s->connected = s->have_battery = true;
}
const headset_backend_t headset_aap_backend = {
    .id = "aap", .startup_delay_ms = 300, .l2cap_psm = 0x1001,
    .matches = matches, .reset = reset, .uuid = uuid, .feed = feed,
    .command = command, .fake = fake, .confirmation_timeout_ms = 0,
};

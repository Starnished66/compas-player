/* SPDX-License-Identifier: GPL-3.0-only
 * Protocol research: GalaxyBudsClient (GPL-3.0), SppMessage/status decoders.
 * Buds3 Pro mode values cross-checked against Gadgetbridge settings tables.
 * Bounded stream decoder; no transport or thread ownership here.
 */
#include "../headset/backend.h"
#include <stdio.h>
#include <string.h>
#include <ctype.h>

enum { BUDS = 1, PLUS, LIVE, PRO, BUDS2, PRO2, FE, BUDS3, PRO3 };
static int model(const char *name) {
    char lower[128];
    size_t i = 0;
    for (; name[i] && i < sizeof(lower) - 1; i++)
        lower[i] = (char)tolower((unsigned char)name[i]);
    lower[i] = 0;
    const char *product = !strncmp(lower, "galaxy ", 7) ? lower + 7 : lower;
    static const struct {
        const char *name;
        int model;
    } models[] = {{"buds3 pro", PRO3}, {"buds3", BUDS3}, {"buds2 pro", PRO2},
                  {"buds2", BUDS2},    {"buds fe", FE},  {"buds live", LIVE},
                  {"buds pro", PRO},   {"buds+", PLUS},  {"buds", BUDS}};
    for (size_t j = 0; j < sizeof(models) / sizeof(models[0]); j++) {
        size_t n = strlen(models[j].name);
        if (!strncmp(product, models[j].name, n) &&
            (!product[n] || product[n] == '(' || product[n] == ' '))
            return models[j].model;
    }
    return 0;
}
static void set_model(headset_protocol_t *p, int m) {
    static const char *names[] = {"Galaxy Buds",
                                  "Galaxy Buds",
                                  "Galaxy Buds+",
                                  "Galaxy Buds Live",
                                  "Galaxy Buds Pro",
                                  "Galaxy Buds2",
                                  "Galaxy Buds2 Pro",
                                  "Galaxy Buds FE",
                                  "Galaxy Buds3",
                                  "Galaxy Buds3 Pro"};
    p->state.model = m;
    snprintf(p->state.name, sizeof(p->state.name), "%s", names[m]);
    p->state.noise_modes = m ? (1 << HEADSET_NOISE_OFF) : 0;
    if (m == BUDS || m == PLUS)
        p->state.noise_modes |= 1 << HEADSET_NOISE_TRANSPARENCY;
    else if (m) {
        p->state.noise_modes |= 1 << HEADSET_NOISE_CANCELLATION;
        if (m != LIVE && m != BUDS3)
            p->state.noise_modes |= 1 << HEADSET_NOISE_TRANSPARENCY;
    }
    if (m == PRO3)
        p->state.noise_modes |= 1 << HEADSET_NOISE_ADAPTIVE;
    p->state.has_adaptive = m == PRO3;
    p->state.has_noise_control = m != 0;
    snprintf(p->state.settings[0].key, 24, "touch_lock");
}
static void reset(headset_protocol_t *p, const char *name) {
    memset(p, 0, sizeof(*p));
    set_model(p, model(name));
}
static int device_model(unsigned id) {
    static const struct { unsigned first, last; int model; } ids[] = {
        {258, 266, PLUS}, {278, 284, LIVE}, {298, 301, PRO},
        {313, 321, BUDS2}, {14337, 14337, BUDS2}, {325, 328, PRO2},
        {330, 331, FE}, {333, 334, BUDS3}, {340, 341, PRO3}
    };
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++)
        if (id >= ids[i].first && id <= ids[i].last)
            return ids[i].model;
    return 0;
}
static int reported_model(const uint8_t *d, size_t n) {
    int found = 0;
    /* Buds+ IDs start at 15; later models start at 14. Require a
     * recognized, matching pair in its own layout, never a guessed range. */
    for (size_t offset = 14; offset <= 15; offset++) {
        if (n < offset + 4)
            continue;
        int left = device_model(d[offset] | (unsigned)d[offset + 1] << 8);
        int right = device_model(d[offset + 2] | (unsigned)d[offset + 3] << 8);
        if (!left || left != right || (left == PLUS) != (offset == 15))
            continue;
        if (found && found != left)
            return 0;
        found = left;
    }
    return found;
}
static const char *const services[] = {
    "2e73a4ad-332d-41fc-90e2-16bef06523f2",
    "00001101-0000-1000-8000-00805f9b34fb",
    "00001102-0000-1000-8000-00805f9b34fd", NULL
};
static const char *uuid(const headset_protocol_t *p) {
    if (p->state.model == BUDS)
        return services[2];
    if (p->state.model && p->state.model <= PRO)
        return services[1];
    return services[0];
}
static void discovered(headset_protocol_t *p, const char *service) {
    bool legacy = !strcmp(service, services[2]);
    if (legacy)
        reset(p, "Galaxy Buds");
    else if (p->state.model == BUDS)
        reset(p, ""); /* A modern service invalidates the original Buds hint. */
    p->legacy_framing = legacy;
}
static uint16_t crc16(const uint8_t *bytes, size_t n) {
    uint16_t crc = 0;
    for (size_t i = 0; i < n; i++) {
        crc ^= (uint16_t)bytes[i] << 8;
        for (int bit = 0; bit < 8; bit++)
            crc = (uint16_t)((crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0));
    }
    return crc;
}
static void level(headset_level_t *out, uint8_t value) {
    out->known = value <= 100;
    out->percent = out->known ? value : 0;
    out->charge = HEADSET_CHARGE_UNKNOWN;
}
static void charging(headset_state_t *s, uint8_t value) {
    s->left.charge = value & 16 ? HEADSET_CHARGE_CHARGING : HEADSET_CHARGE_NOT_CHARGING;
    s->right.charge = value & 4 ? HEADSET_CHARGE_CHARGING : HEADSET_CHARGE_NOT_CHARGING;
    s->charging_case.charge = value & 1 ? HEADSET_CHARGE_CHARGING : HEADSET_CHARGE_NOT_CHARGING;
}
static void noise(headset_state_t *s, unsigned value) {
    if (s->model == BUDS3 && value == 2)
        s->noise_modes |= 1 << HEADSET_NOISE_TRANSPARENCY;
    if (value <= 3 && (s->noise_modes & (1 << (value + 1))))
        s->noise = (headset_noise_t)(value + 1);
}
static void extended_status(headset_state_t *s, const uint8_t *d, size_t n) {
    int m = s->model;
    if (m <= PLUS) {
        uint8_t ambient = d[m == BUDS ? 7 : 8];
        if (ambient <= 1)
            noise(s, ambient ? 2 : 0);
    } else
        noise(s, d[12]);
    /* Simple lock is safe on the first four models. Newer firmware uses
     * per-gesture fields: retain those before exposing a write. */
    unsigned raw = d[m <= PLUS ? 12 : 10];
    bool advanced = m >= BUDS2 && !(m == BUDS2 && d[0] < 4);
    s->settings[0].known =
        m < BUDS3 && (advanced || raw <= 1); // Stem models have conflicting extended lock layouts.
    s->settings[0].value = advanced ? !(raw & 128) : raw == 1;
    snprintf(s->settings[1].key, 24, "touch_mask");
    s->settings[1].value = raw;
    s->settings[1].known = advanced;
    snprintf(s->settings[2].key, 24, "touch_calls");
    s->settings[2].value = (m == BUDS2 ? d[0] >= 7 : m == PRO2 ? d[0] >= 1 : m >= FE);
    s->settings[2].known = true;
    if (m == BUDS2 && d[0] >= 10 && n > 36)
        charging(s, d[36]);
    if (((m == PRO2 && d[0] >= 11) || m == FE) && n > 43)
        charging(s, d[43]);
    if ((m == BUDS3 || m == PRO3) && n > 42)
        charging(s, d[42]);
}
static void status(headset_protocol_t *p, uint8_t id, const uint8_t *d, size_t n) {
    headset_state_t *s = &p->state;
    bool extended = id == 0x61;
    if (extended) {
        int identified = reported_model(d, n);
        if (identified)
            set_model(p, identified);
    }
    int m = s->model;
    size_t offset = extended ? 2 : 1, minimum = m == BUDS ? 6 : 7;
    if (extended)
        minimum = m == BUDS ? 13 : 14;
    if (n < minimum)
        return;
    s->connected = true; /* Only reached for a complete, CRC-validated status. */
    level(&s->left, d[offset]);
    level(&s->right, d[offset + 1]);
    if (m != BUDS)
        level(&s->charging_case, d[extended ? 7 : 6]);
    s->have_battery = s->left.known || s->right.known || s->charging_case.known;
    if (!m)
        return; /* Unknown models: battery only, no guessed control layouts. */
    if (!extended) {
        /* Basic and extended revisions are different counters. The optional
         * eighth byte is the charging bitmap on these models. */
        if (m >= BUDS2 && n >= 8)
            charging(s, d[7]);
        return;
    }
    extended_status(s, d, n);
}

static void packet(headset_protocol_t *p, uint8_t id, const uint8_t *d, size_t n) {
    headset_state_t before = p->state;
    if (id == 0x60 || id == 0x61) {
        status(p, id, d, n);
        if (id == 0x61 && n >= 14)
            p->reply_pending = true;
    } else if (n == 1) {
        if (id == 0x77)
            noise(&p->state, d[0]);
        if (id == 0x81 && p->state.model <= PLUS && d[0] <= 1)
            noise(&p->state, d[0] ? 2 : 0);
        if (id == 0x9b && p->state.model == LIVE && d[0] <= 1)
            noise(&p->state, d[0] ? 1 : 0);
    }
    if (memcmp(&before, &p->state, sizeof(before)))
        p->state.serial++;
}
static bool feed(headset_protocol_t *p, const uint8_t *data, size_t size) {
    if (!data)
        return true;
    bool legacy = p->legacy_framing;
    uint8_t start = legacy ? 0xfe : 0xfd, end = legacy ? 0xee : 0xdd;
    for (size_t i = 0; i < size; i++) {
        if (!p->used && data[i] != start)
            continue;
        p->rx[p->used++] = data[i];
        if (p->used < 3)
            continue;
        size_t length = legacy ? p->rx[2] : (p->rx[1] | ((p->rx[2] & 3) << 8));
        if (length < 3 || length + 4 > sizeof(p->rx)) {
            p->used = 0;
            continue;
        }
        if (p->used < length + 4)
            continue;
        uint16_t crc = crc16(p->rx + 3, length - 2);
        if ((legacy || !(p->rx[2] & 0x20)) && p->rx[length + 3] == end && p->rx[length + 1] == (crc & 255) &&
            p->rx[length + 2] == (crc >> 8))
            packet(p, p->rx[3], p->rx + 4, length - 3);
        p->used = 0;
    }
    return true;
}
static size_t frame(headset_protocol_t *p, uint8_t id, const uint8_t *payload, size_t n, uint8_t *out) {
    bool legacy = p->legacy_framing;
    out[0] = legacy ? 0xfe : 0xfd;
    out[1] = legacy ? 0 : (uint8_t)(n + 3);
    out[2] = legacy ? (uint8_t)(n + 3) : 0;
    out[3] = id;
    if (n)
        memcpy(out + 4, payload, n);
    uint16_t crc = crc16(out + 3, n + 1);
    out[n + 4] = (uint8_t)crc;
    out[n + 5] = (uint8_t)(crc >> 8);
    out[n + 6] = legacy ? 0xee : 0xdd;
    return n + 7;
}
static size_t command(headset_protocol_t *p, const char *key, int value, uint8_t *out) {
    headset_state_t *s = &p->state;
    uint8_t payload[7] = {(uint8_t)value};
    uint8_t id;
    if (!strcmp(key, "reply") && p->reply_pending) {
        const uint8_t manager[] = {1, 2, 34};
        p->reply_pending = false;
        return frame(p, 0x88, manager, sizeof(manager), out);
    }
    if (!strcmp(key, "noise") && value >= 1 && value <= 4 && (s->noise_modes & (1 << value))) {
        id = s->model <= PLUS ? 0x80 : s->model == LIVE ? 0x98 : 0x78;
        payload[0] = s->model <= PLUS ? value == 3 : (uint8_t)(value - 1);
    } else if (!strcmp(key, "touch_lock") && value >= 0 && value <= 1 && s->settings[0].known) {
        id = 0x90;
        if (s->settings[1].known) {
            unsigned mask = s->settings[1].value;
            payload[0] = !value;
            payload[1] = !!(mask & 8);
            payload[2] = !!(mask & 4);
            payload[3] = !!(mask & 2);
            payload[4] = !!(mask & 1);
            payload[5] = !!(mask & 16);
            payload[6] = !!(mask & 32);
            return frame(p, id, payload, s->settings[2].value ? 7 : 5, out);
        }
    } else
        return 0;
    return frame(p, id, payload, 1, out);
}
static void fake(headset_protocol_t *p, const char *spec) {
    char name[64];
    int l = 81, r = 67, c = 44, n = 2;
    snprintf(name, sizeof(name), "%s", spec);
    char *comma = strchr(name, ',');
    if (comma)
        *comma = 0;
    reset(p, name);
    const char *values = strchr(spec, ',');
    if (values)
        sscanf(values + 1, "%d,%d,%d,%d", &l, &r, &c, &n);
    if (l >= 0 && l <= 100)
        level(&p->state.left, l);
    if (r >= 0 && r <= 100)
        level(&p->state.right, r);
    if (c >= 0 && c <= 100 && p->state.model != BUDS)
        level(&p->state.charging_case, c);
    p->state.noise = n >= 1 && n <= 4 ? n : 0;
    p->state.settings[0].known = p->state.model > 0 && p->state.model < BUDS3;
    p->state.connected = p->state.have_battery = true;
}
const headset_backend_t headset_galaxy_backend = {"galaxy", 0, 0, NULL, reset, uuid, feed, command, fake, services, discovered, 3000};

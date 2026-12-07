/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef HEADSET_BACKEND_H
#define HEADSET_BACKEND_H
#include "headset.h"
#include <stddef.h>
typedef struct {
    headset_state_t state;
    uint8_t rx[1028];
    size_t used;
    bool reply_pending;
    bool legacy_framing; /* Selected by the discovered service, not the model hint. */
} headset_protocol_t;
typedef struct {
    const char *id;
    unsigned startup_delay_ms;
    uint16_t l2cap_psm;
    bool (*matches)(const char *name);
    void (*reset)(headset_protocol_t *p, const char *name);
    const char *(*uuid)(const headset_protocol_t *p); // NULL: use l2cap_psm
    bool (*feed)(headset_protocol_t *p, const uint8_t *data, size_t size);
    size_t (*command)(headset_protocol_t *p, const char *key, int value, uint8_t *out);
    void (*fake)(headset_protocol_t *p, const char *spec);
    const char *const *service_uuids; /* NULL-terminated alternate SDP services. */
    void (*discovered)(headset_protocol_t *p, const char *uuid);
    unsigned confirmation_timeout_ms; /* Nonzero: feed must confirm connected. */
} headset_backend_t;
extern const headset_backend_t headset_aap_backend, headset_galaxy_backend;
#endif

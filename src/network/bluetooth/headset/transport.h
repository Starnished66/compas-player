/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef HEADSET_TRANSPORT_H
#define HEADSET_TRANSPORT_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef bool (*headset_cancel_fn)(void *context);
int headset_transport_open(const char *mac, const char *uuid, uint16_t psm, headset_cancel_fn cancel, void *context);
bool headset_transport_send(int fd, bool stream, const uint8_t *data, size_t size, headset_cancel_fn cancel,
                            void *context);
#endif

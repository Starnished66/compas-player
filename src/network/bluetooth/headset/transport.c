/* SPDX-License-Identifier: GPL-3.0-only
 * Bluetooth socket ABI and SDP ServiceSearchAttribute request. No libbluetooth.
 */
#include "transport.h"
#include <errno.h>
#include <ctype.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "../../../core/time/monotonic.h"
#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
struct l2_address {
    sa_family_t family;
    uint16_t psm;
    uint8_t address[6];
    uint16_t cid;
    uint8_t type;
};
struct rc_address {
    sa_family_t family;
    uint8_t address[6];
    uint8_t channel;
};
static uint16_t le16(unsigned v) {
    uint8_t b[2] = {v & 255, v >> 8};
    uint16_t r;
    memcpy(&r, b, 2);
    return r;
}
static bool mac_bytes(const char *mac, uint8_t *out) {
    if (!mac || strlen(mac) != 17)
        return false;
    for (int i = 0; i < 6; i++) {
        if (!isxdigit((unsigned char)mac[i * 3]) || !isxdigit((unsigned char)mac[i * 3 + 1]))
            return false;
        unsigned v;
        int used = 0;
        if (sscanf(mac + i * 3, "%2x%n", &v, &used) != 1 || used != 2 || (i < 5 && mac[i * 3 + 2] != ':'))
            return false;
        out[5 - i] = (uint8_t)v;
    }
    return true;
}
static bool ready(int fd, short events, headset_cancel_fn cancel, void *ctx) {
    uint64_t start = monotonic_ms();
    while (!cancel(ctx) && monotonic_ms() - start < 3000) {
        struct pollfd p = {fd, events, 0};
        int n = poll(&p, 1, 100);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 || (p.revents & (POLLERR | POLLNVAL)))
            return false;
        if (n && (p.revents & events))
            return true;
        if (p.revents & POLLHUP)
            return false;
    }
    return false;
}
static int connect_socket(const char *mac, int channel, unsigned psm, headset_cancel_fn cancel, void *ctx) {
    struct l2_address l2 = {.family = AF_BLUETOOTH, .psm = le16(psm)};
    struct rc_address rc = {.family = AF_BLUETOOTH, .channel = (uint8_t)channel};
    if (!mac_bytes(mac, channel ? rc.address : l2.address))
        return -1;
    int fd = socket(AF_BLUETOOTH, (channel ? SOCK_STREAM : SOCK_SEQPACKET) | SOCK_NONBLOCK, channel ? 3 : 0);
    if (fd < 0)
        return -1;
    if (connect(fd, channel ? (struct sockaddr *)&rc : (struct sockaddr *)&l2,
                channel ? sizeof(rc) : sizeof(l2))) {
        if (errno != EINPROGRESS || !ready(fd, POLLOUT, cancel, ctx)) {
            close(fd);
            return -1;
        }
        int error = 0;
        socklen_t length = sizeof(error);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) || error) {
            close(fd);
            return -1;
        }
    }
    return fd;
}
bool headset_transport_send(int fd, bool stream, const uint8_t *data, size_t size, headset_cancel_fn cancel,
                            void *ctx) {
    size_t sent = 0;
    while (sent < size && !cancel(ctx)) {
        ssize_t n = send(fd, data + sent, size - sent, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (ready(fd, POLLOUT, cancel, ctx))
                continue;
            return false;
        }
        if (n <= 0 || (!stream && (size_t)n != size))
            return false;
        sent += (size_t)n;
    }
    return sent == size;
}
/* Decode one SDP data element, bounded by its containing sequence. */
static bool element(const uint8_t *d, size_t n, unsigned *type, const uint8_t **body, size_t *size,
                    size_t *total) {
    if (!n)
        return false;
    unsigned code = d[0] & 7;
    *type = d[0] >> 3;
    size_t header = 1, length = 0;
    if (code < 5)
        length = (size_t)1 << code;
    else {
        size_t width = (size_t)1 << (code - 5);
        if (width > n - 1)
            return false;
        header += width;
        for (size_t i = 1; i < header; i++)
            length = (length << 8) | d[i];
    }
    if (length > n - header)
        return false;
    *body = d + header;
    *size = length;
    *total = header + length;
    return true;
}
static int protocol_channel(const uint8_t *d, size_t n, unsigned depth) {
    if (depth > 5)
        return -1;
    while (n) {
        unsigned type;
        const uint8_t *body;
        size_t size, total;
        if (!element(d, n, &type, &body, &size, &total))
            return -1;
        if (type == 6) {
            /* Protocol descriptor: sequence(UUID16 RFCOMM, uint8 channel). */
            if (size == 5 && body[0] == 0x19 && body[1] == 0 && body[2] == 3 && body[3] == 8 &&
                body[4] >= 1 && body[4] <= 30)
                return body[4];
            int channel = protocol_channel(body, size, depth + 1);
            if (channel > 0)
                return channel;
        }
        d += total;
        n -= total;
    }
    return -1;
}
static bool uuid_bytes(const char *uuid, uint8_t out[16]) {
    unsigned at = 0;
    for (size_t i = 0; uuid[i];) {
        if (uuid[i] == '-') {
            i++;
            continue;
        }
        unsigned v;
        int used = 0;
        if (at >= 16 || sscanf(uuid + i, "%2x%n", &v, &used) != 1 || used != 2)
            return false;
        out[at++] = (uint8_t)v;
        i += 2;
    }
    return at == 16;
}
static int discover(const char *mac, const char *uuid, headset_cancel_fn cancel, void *ctx) {
    uint8_t request[64] = {6, 0, 1, 0, 0, 0x35, 17, 0x1c};
    if (!uuid_bytes(uuid, request + 8))
        return -1;
    /* MaxAttributeByteCount=1024; only ProtocolDescriptorList (0x0004). */
    const uint8_t tail[] = {4, 0, 0x35, 3, 9, 0, 4};
    memcpy(request + 24, tail, sizeof(tail));
    uint8_t continuation[17] = {0}, attributes[4096];
    size_t used = 0;
    int fd = connect_socket(mac, 0, 1, cancel, ctx);
    if (fd < 0)
        return -1;
    int channel = -1;
    for (unsigned page = 0; page < 16; page++) {
        size_t length = 32 + continuation[0];
        memcpy(request + 31, continuation, 1 + continuation[0]);
        request[2] = (uint8_t)(page + 1);
        request[4] = (uint8_t)(length - 5);
        if (!headset_transport_send(fd, false, request, length, cancel, ctx) ||
            !ready(fd, POLLIN, cancel, ctx))
            break;
        uint8_t response[1100];
        ssize_t got = recv(fd, response, sizeof(response), MSG_TRUNC);
        if (got < 8 || (size_t)got > sizeof(response) || response[0] != 7 || response[1] != 0 ||
            response[2] != page + 1)
            break;
        size_t params = ((size_t)response[3] << 8) | response[4];
        size_t count = ((size_t)response[5] << 8) | response[6];
        if (params != (size_t)got - 5 || count > (size_t)got - 8 || count > sizeof(attributes) - used)
            break;
        uint8_t more = response[7 + count];
        if (more > 16 || count + 8 + more != (size_t)got)
            break;
        memcpy(attributes + used, response + 7, count);
        used += count;
        if (!more) {
            channel = protocol_channel(attributes, used, 0);
            break;
        }
        memcpy(continuation, response + 7 + count, 1 + more);
    }
    close(fd);
    return channel;
}
int headset_transport_open(const char *mac, const char *uuid, uint16_t psm, headset_cancel_fn cancel, void *ctx) {
    if (!uuid)
        return connect_socket(mac, 0, psm, cancel, ctx);
    int channel = discover(mac, uuid, cancel, ctx);
    return channel > 0 ? connect_socket(mac, channel, 0, cancel, ctx) : -1;
}

/* SPDX-License-Identifier: GPL-3.0-only
 * Plugin-owned shared worker. All protocol state and queued commands are
 * protected by lock; lifecycle serializes creation/join. No UI or audio I/O.
 */
#include "backend.h"
#include "transport.h"
#include "../control/bluetooth_control.h"
#include <pthread.h>
#include <poll.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/prctl.h>
#include "../../../core/time/monotonic.h"
static const headset_backend_t *const backends[] = {&headset_aap_backend, &headset_galaxy_backend};
static pthread_mutex_t lifecycle = PTHREAD_MUTEX_INITIALIZER, lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
static pthread_t worker;
static bool running, stopping;
static unsigned users[HEADSET_BACKEND_COUNT], generation;
static char desired_mac[18], desired_name[128];
static headset_protocol_t protocols[HEADSET_BACKEND_COUNT];
enum { COMMAND_SLOTS = 6 }; /* noise, cycle, and four backend settings */
static uint8_t pending[HEADSET_BACKEND_COUNT][COMMAND_SLOTS][64];
static size_t pending_size[HEADSET_BACKEND_COUNT][COMMAND_SLOTS];
static unsigned serial;
typedef struct {
    unsigned generation;
    int backend;
} session_t;
static bool valid(int backend) {
    return backend >= 0 && backend < HEADSET_BACKEND_COUNT;
}
/* Caller holds lock; transport callbacks use cancelled() instead. */
static bool session_cancelled(const session_t *s) {
    return stopping || generation != s->generation || !users[s->backend];
}
static bool cancelled(void *context) {
    session_t *s = context;
    pthread_mutex_lock(&lock);
    bool result = session_cancelled(s);
    pthread_mutex_unlock(&lock);
    return result;
}
static void clear_states(void) {
    for (int i = 0; i < HEADSET_BACKEND_COUNT; i++) {
        memset(&protocols[i], 0, sizeof(protocols[i]));
        protocols[i].state.serial = ++serial;
    }
    memset(pending_size, 0, sizeof(pending_size));
}
/* Caller holds lock. Wake only after publishing the cleared generation. */
static void invalidate(void) {
    generation++;
    clear_states();
    pthread_cond_signal(&wake);
}
static bool send_command(int fd, session_t *s, const char *key) {
    uint8_t data[64];
    pthread_mutex_lock(&lock);
    size_t n = backends[s->backend]->command(&protocols[s->backend], key, 0, data);
    bool stream = backends[s->backend]->uuid(&protocols[s->backend]) != NULL;
    pthread_mutex_unlock(&lock);
    return !n || headset_transport_send(fd, stream, data, n, cancelled, s);
}
static bool send_pending(int fd, session_t *s, bool stream) {
    for (int i = 0; i < COMMAND_SLOTS; i++) {
        uint8_t data[64];
        pthread_mutex_lock(&lock);
        size_t n = pending_size[s->backend][i];
        memcpy(data, pending[s->backend][i], n);
        pending_size[s->backend][i] = 0;
        pthread_mutex_unlock(&lock);
        if (n && !headset_transport_send(fd, stream, data, n, cancelled, s))
            return false;
    }
    return true;
}
static bool feed_session(session_t *s, const uint8_t *data, size_t size) {
    pthread_mutex_lock(&lock);
    bool ok = !session_cancelled(s);
    if (ok) {
        headset_protocol_t *p = &protocols[s->backend];
        uint32_t before = p->state.serial;
        ok = backends[s->backend]->feed(p, data, size);
        if (p->state.serial != before)
            p->state.serial = ++serial;
    }
    pthread_mutex_unlock(&lock);
    return ok;
}
static bool session_loop(int fd, session_t *s, bool stream) {
    uint64_t start = monotonic_ms();
    bool retried = false, confirmed = false;
    unsigned timeout = backends[s->backend]->confirmation_timeout_ms;
    while (!cancelled(s)) {
        struct pollfd pfd = {fd, POLLIN, 0};
        int ready = poll(&pfd, 1, 100);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0 || (pfd.revents & (POLLERR | POLLNVAL)))
            break;
        if (pfd.revents & POLLIN) {
            uint8_t data[2048];
            ssize_t n = recv(fd, data, sizeof(data), stream ? 0 : MSG_TRUNC);
            if (n < 0 && (errno == EINTR || errno == EAGAIN))
                continue;
            if (n <= 0 || (size_t)n > sizeof(data))
                break;
            bool ok = feed_session(s, data, (size_t)n);
            if (!ok || !send_command(fd, s, "reply"))
                break;
        }
        if (pfd.revents & POLLHUP)
            break;
        pthread_mutex_lock(&lock);
        confirmed |= protocols[s->backend].state.connected;
        pthread_mutex_unlock(&lock);
        if (!confirmed && timeout && monotonic_ms() - start >= timeout)
            break;
        if (!send_pending(fd, s, stream))
            break;
        if (!retried && monotonic_ms() - start >= 2000) {
            retried = true;
            if (!send_command(fd, s, "status"))
                break;
        }
    }
    return confirmed;
}
static int open_session(session_t *s, const char *mac, const char *name, const char **service) {
    const headset_backend_t *b = backends[s->backend];
    pthread_mutex_lock(&lock);
    if (session_cancelled(s)) {
        pthread_mutex_unlock(&lock);
        return -1;
    }
    b->reset(&protocols[s->backend], name);
    const char *uuid = b->uuid(&protocols[s->backend]);
    pthread_mutex_unlock(&lock);
    int fd = headset_transport_open(mac, uuid, b->l2cap_psm, cancelled, s);
    for (size_t i = 0; fd < 0 && b->service_uuids && b->service_uuids[i] && !cancelled(s); i++) {
        const char *candidate = b->service_uuids[i];
        if (uuid && !strcmp(uuid, candidate))
            continue;
        fd = headset_transport_open(mac, candidate, b->l2cap_psm, cancelled, s);
        if (fd >= 0)
            uuid = candidate;
    }
    if (fd < 0)
        return -1;
    pthread_mutex_lock(&lock);
    if (generation == s->generation && users[s->backend] && b->discovered)
        b->discovered(&protocols[s->backend], uuid);
    pthread_mutex_unlock(&lock);
    *service = uuid;
    return fd;
}
static bool run_session(session_t *s, const char *mac, const char *name) {
    const headset_backend_t *b = backends[s->backend];
    const char *uuid;
    int fd = open_session(s, mac, name, &uuid);
    if (fd < 0)
        return false;
    bool confirmed = false;
    if (send_command(fd, s, "hello") && !cancelled(s)) {
        if (b->startup_delay_ms) {
            struct timespec delay = {b->startup_delay_ms / 1000,
                                     (long)(b->startup_delay_ms % 1000) * 1000000L};
            nanosleep(&delay, NULL);
        }
        if (send_command(fd, s, "status") && !cancelled(s)) {
            pthread_mutex_lock(&lock);
            if (session_cancelled(s)) {
                pthread_mutex_unlock(&lock);
                close(fd);
                return true;
            }
            protocols[s->backend].state.connected = !b->confirmation_timeout_ms;
            protocols[s->backend].state.serial = ++serial;
            pthread_mutex_unlock(&lock);
            confirmed = session_loop(fd, s, uuid != NULL);
        }
    }
    close(fd);
    return confirmed;
}
/* Service-discovered backends precede direct protocol probes. Names never
 * exclude an owned backend, including when both plugins are loaded. */
static bool try_backends(unsigned current, const char *mac, const char *name) {
    for (int direct = 0; direct < 2; direct++) {
        for (int i = 0; i < HEADSET_BACKEND_COUNT; i++) {
            if (!!backends[i]->l2cap_psm != direct)
                continue;
            session_t session = {current, i};
            if (!cancelled(&session) && run_session(&session, mac, name))
                return true;
        }
    }
    return false;
}
static bool fake_session(void) {
    const char *spec = getenv("COMPAS_HEADSET_FAKE"), *aap = getenv("COMPAS_AIRPODS_FAKE");
    int backend = -1;
    const char *value = NULL;
    if (spec)
        for (int i = 0; i < HEADSET_BACKEND_COUNT; i++) {
            size_t len = strlen(backends[i]->id);
            if (!strncmp(spec, backends[i]->id, len) && spec[len] == ':') {
                backend = i;
                value = spec + len + 1;
            }
        }
    if (backend < 0 && aap && *aap) {
        backend = HEADSET_AAP;
        value = aap;
    }
    if (backend < 0 || !users[backend])
        return false;
    backends[backend]->reset(&protocols[backend], "");
    if (strcmp(value, "disconnected"))
        backends[backend]->fake(&protocols[backend], value);
    protocols[backend].state.serial = ++serial;
    return true;
}
static void *worker_main(void *unused) {
    (void)unused;
    (void)prctl(PR_SET_NAME, "headset");
    unsigned observed = ~0u;
    int attempts = 0;
    unsigned named_generation = ~0u;
    char resolved_name[128] = "";
    for (;;) {
        pthread_mutex_lock(&lock);
        if (stopping) {
            pthread_mutex_unlock(&lock);
            break;
        }
        if (observed != generation) {
            observed = generation;
            attempts = 0;
            clear_states();
        }
        if (fake_session()) {
            while (!stopping && generation == observed)
                pthread_cond_wait(&wake, &lock);
            pthread_mutex_unlock(&lock);
            continue;
        }

        char mac[18], name[128];
        snprintf(mac, sizeof(mac), "%s", desired_mac);
        snprintf(name, sizeof(name), "%s", desired_name);
        if (!mac[0] || attempts >= 3) {
            pthread_cond_wait(&wake, &lock);
            pthread_mutex_unlock(&lock);
            continue;
        }
        pthread_mutex_unlock(&lock);
        if (named_generation != observed) {
            snprintf(resolved_name, sizeof(resolved_name), "%s", name);
            if (!resolved_name[0])
                bt_control_get_device_name(mac, resolved_name, sizeof(resolved_name));
            named_generation = observed;
        }
        bool connected = try_backends(observed, mac, resolved_name);
        pthread_mutex_lock(&lock);
        clear_states();
        attempts = connected ? 0 : attempts + 1;
        if (!stopping && generation == observed) {
            struct timespec deadline;
            clock_gettime(CLOCK_REALTIME, &deadline);
            deadline.tv_sec += 4;
            pthread_cond_timedwait(&wake, &lock, &deadline);
        }
        pthread_mutex_unlock(&lock);
    }
    return NULL;
}
bool headset_acquire(headset_backend_id_t backend) {
    if (!valid(backend))
        return false;
    pthread_mutex_lock(&lifecycle);
    pthread_mutex_lock(&lock);
    if (!users[backend]++) {
        invalidate();
    }
    bool ok = true;
    if (!running) {
        stopping = false;
        ok = pthread_create(&worker, NULL, worker_main, NULL) == 0;
        if (ok)
            running = true;
        else
            users[backend]--;
    }
    pthread_mutex_unlock(&lock);
    pthread_mutex_unlock(&lifecycle);
    return ok;
}
void headset_release(headset_backend_id_t backend) {
    if (!valid(backend))
        return;
    pthread_mutex_lock(&lifecycle);
    pthread_mutex_lock(&lock);
    bool changed = users[backend] && --users[backend] == 0;
    unsigned total = 0;
    for (int i = 0; i < HEADSET_BACKEND_COUNT; i++)
        total += users[i];
    if (changed) {
        generation++;
        clear_states();
    }
    stopping = !total;
    pthread_cond_signal(&wake);
    pthread_mutex_unlock(&lock);
    if (!total && running) {
        pthread_join(worker, NULL);
        running = false;
        pthread_mutex_lock(&lock);
        clear_states();
        stopping = false;
        pthread_mutex_unlock(&lock);
    }
    pthread_mutex_unlock(&lifecycle);
}
void headset_set_device(const char *mac, const char *name) {
    if (mac && !*mac)
        mac = NULL;
    if (!mac)
        name = NULL;
    if (mac && strlen(mac) != 17)
        return;
    pthread_mutex_lock(&lock);
    if (strcmp(desired_mac, mac ? mac : "") || strcmp(desired_name, name ? name : "")) {
        snprintf(desired_mac, sizeof(desired_mac), "%s", mac ? mac : "");
        snprintf(desired_name, sizeof(desired_name), "%s", name ? name : "");
        invalidate();
    }
    pthread_mutex_unlock(&lock);
}
bool headset_get(headset_backend_id_t backend, headset_state_t *out) {
    if (!valid(backend) || !out)
        return false;
    pthread_mutex_lock(&lock);
    *out = protocols[backend].state;
    pthread_mutex_unlock(&lock);
    return out->connected;
}
bool headset_set_setting(headset_backend_id_t backend, const char *key, int value) {
    if (!valid(backend) || !key)
        return false;
    pthread_mutex_lock(&lock);
    headset_protocol_t *p = &protocols[backend];
    int slot = !strcmp(key, "noise") ? 0 : !strcmp(key, "cycle") ? 1 : -1;
    for (int i = 0; slot < 0 && i < 4; i++)
        if (p->state.settings[i].known && !strcmp(key, p->state.settings[i].key))
            slot = i + 2;
    if (slot < 0) {
        pthread_mutex_unlock(&lock);
        return false;
    }
    size_t n = p->state.connected ? backends[backend]->command(p, key, value, pending[backend][slot]) : 0;
    if (n) {
        pending_size[backend][slot] = n;
        if (slot == 0)
            p->state.noise = value;
        else if (slot == 1) {
            p->state.noise_cycle = value;
            p->state.cycle_known = true;
        } else
            p->state.settings[slot - 2].value = value;
        p->state.serial = ++serial;
    }
    pthread_mutex_unlock(&lock);
    return n != 0;
}
bool headset_set_noise(headset_backend_id_t backend, headset_noise_t mode) {
    return headset_set_setting(backend, "noise", mode);
}

#ifndef SUBSONIC_SAVED_SERVERS_H
#define SUBSONIC_SAVED_SERVERS_H

#include <stdbool.h>
#include <stdint.h>

/* Mutex-guarded, lazy-loaded TSV sidecar in /usr/data (available when SD is
 * unmounted; also mirrored by settings.c) storing URL-keyed Subsonic server
 * profiles via atomic temp+rename+fsync writes. Upserting an existing URL
 * replaces it; passwords are stored in plain text matching settings.c. */

typedef struct {
    char url[256];
    char username[128];
    char password[128];
    bool verify_tls;
} subsonic_saved_server_t;

void subsonic_saved_servers_upsert(const char * url, const char * username, const char * password, bool verify_tls);

/* Caller-owned array, sorted alphabetically by url (case-insensitive) --
 * *out_rows is NULL and *out_count is 0 if there are none. */
void subsonic_saved_servers_load(subsonic_saved_server_t ** out_rows, int * out_count);

#endif /* SUBSONIC_SAVED_SERVERS_H */

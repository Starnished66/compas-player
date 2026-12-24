#ifndef PLUGIN_STORAGE_H
#define PLUGIN_STORAGE_H

#include <stdbool.h>
#include <stddef.h>

/* Namespaced per-plugin KV store on internal storage (/usr/data/plugins on target, never SD); hashed filenames
 * keep plugin id and key out of path components. Quotas (storage + secrets combined): 256 KiB/value, 500 keys,
 * 2 MiB/plugin, 8 MiB total, tracked via an in-memory cache seeded on first touch.
 * Secrets are NOT encrypted: isolation relies on 0600/0700 permissions plus plugin_storage_path_is_reserved() on all
 * Lua io/os and native plugin.* paths (all plugins share one process/user). Does not defend against root/physical access. */

bool plugin_storage_path_is_reserved(const char * path);

bool plugin_storage_get(const char * plugin_id, const char * key, char ** out_value, size_t * out_len);
bool plugin_storage_exists(const char * plugin_id, const char * key);
bool plugin_storage_set(const char * plugin_id, const char * key, const char * value, size_t value_len);
bool plugin_storage_delete(const char * plugin_id, const char * key);
int plugin_storage_list(const char * plugin_id, const char * prefix, char *** out_keys);

bool plugin_secrets_get(const char * plugin_id, const char * key, char ** out_value, size_t * out_len);
bool plugin_secrets_set(const char * plugin_id, const char * key, const char * value, size_t value_len);
bool plugin_secrets_exists(const char * plugin_id, const char * key);
bool plugin_secrets_delete(const char * plugin_id, const char * key);

#endif /* PLUGIN_STORAGE_H */
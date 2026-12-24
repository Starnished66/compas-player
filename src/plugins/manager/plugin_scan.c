/* Plugin directory scan, over-limit bookkeeping and plugin_manager_scan_available(). */
#include "../lifecycle/plugin_disabled_list.h"
#include "../../network/store/plugins/plugin_store.h"
#include "../../ui/appearance/gui_themes.h"
#include <dirent.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <errno.h>
#include "plugin_manager_internal.h"
uint64_t plugin_over_limit[PLUGIN_OVER_LIMIT_MAX];
int plugin_over_limit_count = 0;

uint64_t plugin_filename_hash(const char * name) {
    uint64_t h = UINT64_C(14695981039346656037);
    for (const unsigned char * p = (const unsigned char *) name; *p; p++) h = (h ^ *p) * UINT64_C(1099511628211);
    return h;
}

static int plugin_filename_cmp(const void * a, const void * b) {
    return strcmp((const char *) a, (const char *) b);
}

/* Returns a caller-freed, alphabetically sorted array of all *.lua filenames in <SD>/.plugins/ (NULL if none),
 * writing the directory path to dir_path_out. Uncapped here so callers can filter disabled files before enforcing
 * PLUGIN_MAX_FILES and reclaim disabled slots. */
char (*scan_plugin_dir_sorted_names(char dir_path_out[600], int * out_count))[256] {
    *out_count = 0;
    snprintf(dir_path_out, 600, "%s/.plugins", MUSIC_ROOT_DIR);

    DIR * d = opendir(dir_path_out);
    if (!d) return NULL; /* no .plugins folder -- nothing to do, not an error */

    char (*names)[256] = NULL;
    size_t name_count = 0;
    size_t capacity = 0;
    struct dirent * ent;
    for (;;) {
        errno = 0;
        ent = readdir(d);
        if (!ent) {
            if (errno != 0) goto fail;
            break;
        }
        size_t len = strlen(ent->d_name);
        if (len < 5 || strcasecmp(ent->d_name + len - 4, ".lua") != 0) continue;
        if (gui_themes_is_legacy_theme_loader(NULL, ent->d_name)) continue;
        if (!strcasecmp(ent->d_name, "GainMode.lua") || !strcasecmp(ent->d_name, "MSEB.lua") ||
            !strcasecmp(ent->d_name, "Soundstage.lua") || !strcasecmp(ent->d_name, "PlayThrough.lua")) continue;
        if (name_count >= (size_t) INT_MAX) {
            errno = EOVERFLOW;
            goto fail;
        }
        if (name_count == capacity) {
            size_t next_capacity = capacity ? capacity * 2 : 16;
            if (next_capacity < capacity || next_capacity > (size_t) INT_MAX)
                next_capacity = (size_t) INT_MAX;
            if (next_capacity <= capacity || next_capacity > SIZE_MAX / sizeof(*names)) {
                errno = EOVERFLOW;
                goto fail;
            }
            void * grown = realloc(names, next_capacity * sizeof(*names));
            if (!grown) goto fail;
            names = grown;
            capacity = next_capacity;
        }
        snprintf(names[name_count], sizeof(names[0]), "%s", ent->d_name);
        name_count++;
    }
    if (closedir(d) != 0) {
        free(names);
        return NULL;
    }

    if (name_count == 0) {
        free(names);
        return NULL;
    }
    qsort(names, name_count, sizeof(names[0]), plugin_filename_cmp);
    *out_count = (int) name_count;
    return names;

fail:
    closedir(d);
    free(names);
    return NULL;
}

/* Whether the plugin keeps its own assets in .plugin-assets/<stem>. */
static bool plugin_has_asset_dir(const char * stem) {
    char path[600];
    struct stat st;
    int n = snprintf(path, sizeof(path), "%s/.plugin-assets/%s", MUSIC_ROOT_DIR, stem);
    return n > 0 && n < (int) sizeof(path) && lstat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* Fills `e` for `filename`, cross-referencing plugin_instances[] for its
 * loaded state and (when loaded) its real display name. */
static bool is_real_dir(const char * path) {
    struct stat st;
    return lstat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool dir_has_layout(const char * dir) {
    DIR * layouts = opendir(dir);
    if (!layouts) return false;
    bool found = false;
    struct dirent * ent;
    while (!found && (ent = readdir(layouts)) != NULL) {
        size_t len = strlen(ent->d_name);
        if (ent->d_name[0] == '.' || len <= 4 || strcasecmp(ent->d_name + len - 4, ".xml") != 0) continue;
        char path[1200];
        struct stat st;
        int pn = snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
        found = pn > 0 && pn < (int) sizeof(path) && lstat(path, &st) == 0 && S_ISREG(st.st_mode);
    }
    closedir(layouts);
    return found;
}

/* Layout-only bundles are still represented by their Lua loader file.
 * Detect their companion directory from disk so disabled and over-limit
 * plugins are classified without executing their scripts. A plugin with
 * its own .plugin-assets/<name> folder is a feature that also ships a
 * layout (Audiobooks, Podcasts) and stays in the list. */
static bool ships_only_a_layout(const char * filename) {
    char stem[256];
    size_t len = strlen(filename);
    if (len <= 4 || strcasecmp(filename + len - 4, ".lua") != 0 || len - 4 >= sizeof(stem)) return false;
    memcpy(stem, filename, len - 4);
    stem[len - 4] = '\0';

    char bundle[900], layout_dir[1000];
    snprintf(bundle, sizeof(bundle), "%s/%s", PLUGINS_DIR, stem);
    snprintf(layout_dir, sizeof(layout_dir), "%s/player_layouts", bundle);
    return is_real_dir(bundle) && is_real_dir(layout_dir) && !plugin_has_asset_dir(stem) && dir_has_layout(layout_dir);
}

static void fill_available_entry(plugin_available_entry_t * e, const char * filename) {
    snprintf(e->filename, sizeof(e->filename), "%s", filename);
    e->disabled = plugin_disabled_list_contains(filename);
    e->loaded = false;
    e->over_limit = false;
    e->theme_package = false;
    uint64_t h = plugin_filename_hash(filename);
    for (int j = 0; j < plugin_over_limit_count; j++) {
        if (plugin_over_limit[j] == h) {
            e->over_limit = true;
            break;
        }
    }
    snprintf(e->display_name, sizeof(e->display_name), "%s", filename);

    for (int j = 0; j < plugin_instance_count; j++) {
        if (strcmp(plugin_instances[j].filename, filename) == 0) {
            e->loaded = true;
            snprintf(e->display_name, sizeof(e->display_name), "%s", plugin_instances[j].name);
            break;
        }
    }

    e->player_layout = ships_only_a_layout(filename);
}

int plugin_manager_scan_available(plugin_available_entry_t * out, int max) {
    char dir_path[600];
    int name_count = 0;
    char (*names)[256] = scan_plugin_dir_sorted_names(dir_path, &name_count);
    if (!names) return 0;

    int count = 0;
    if (name_count <= max) {
        /* Common case -- every file fits, plain alphabetical order. */
        for (int i = 0; i < name_count; i++) fill_available_entry(&out[count++], names[i]);
    } else {
        /* More .lua files than `max`: emit all currently loaded plugins first (always <= max) so early disabled files
         * cannot hide an active plugin from the toggle list, then fill remaining slots alphabetically. */
        bool * included = calloc((size_t) name_count, sizeof(bool));
        if (!included) { free(names); return 0; }

        for (int i = 0; i < name_count && count < max; i++) {
            bool is_loaded = false;
            for (int j = 0; j < plugin_instance_count; j++) {
                if (strcmp(plugin_instances[j].filename, names[i]) == 0) { is_loaded = true; break; }
            }
            if (is_loaded) {
                fill_available_entry(&out[count++], names[i]);
                included[i] = true;
            }
        }
        for (int i = 0; i < name_count && count < max; i++) {
            if (!included[i]) fill_available_entry(&out[count++], names[i]);
        }
        free(included);
    }

    if (count > 0) {
        const char ** filenames = calloc((size_t) count, sizeof(*filenames));
        bool * layout_flags = calloc((size_t) count, sizeof(*layout_flags));
        bool * theme_flags = calloc((size_t) count, sizeof(*theme_flags));
        if (filenames && layout_flags) {
            for (int i = 0; i < count; i++) {
                filenames[i] = out[i].filename;
                layout_flags[i] = out[i].player_layout;
            }
            plugin_store_classify_loaders(filenames, layout_flags, theme_flags, (size_t) count);
            for (int i = 0; i < count; i++) out[i].player_layout = layout_flags[i];
        }
        if (theme_flags) for (int i = 0; i < count; i++) out[i].theme_package = theme_flags[i];
        free(filenames);
        free(layout_flags);
        free(theme_flags);
    }
    free(names);
    return count;
}

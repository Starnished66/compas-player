#include "gui_folder_actions.h"

#include "../../application/gui.h"
#include "../../shell/gui_navigation.h"
#include "../../shell/gui_notifications.h"
#include "../../player/screen/gui_player.h"
#include "../../widgets/builders/screen_builders.h"
#include "../playlists/gui_playlist_target.h"
#include "../../text/i18n/i18n.h"
#include "../../../library/browser/paths/library_paths.h"
#include "../../../library/browser/files/file_browser.h"
#include "../../../library/browser/files/file_ops.h"
#include "../../../library/metadata/db/metadata_db.h"
#include "../../../library/playlists/playlist_files.h"

#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PLAYLISTS_DIR MUSIC_ROOT_DIR "/Playlists"
#define FILE_FOLDER_QUEUE_BUDGET (512u * 1024u)
#define FILE_FOLDER_QUEUE_MAX_SONGS 4096u

typedef struct {
    file_browser_index_t * index;
    char ** paths; /* explicit song list instead of a folder index */
    char path[PATH_MAX];
    unsigned count;
    atomic_int * progress;
    atomic_bool * cancel;
} folder_playlist_provider_t;

typedef struct {
    pthread_t thread;
    atomic_bool done;
    gui_folder_action_t action;
    char source_dir[PATH_MAX];
    char ** song_paths; /* owned copy; set instead of source_dir for a song list */
    int song_path_count;
    char destination[PATH_MAX];
    char playlist_name[201];
    char created_path[PATH_MAX];
    bool ok;
    bool oversized;
    bool empty; /* listed fine, but no playable files directly inside */
    bool playback_changed;
    file_browser_index_t * index;
    unsigned playable_count;
    const char ** paths;
    size_t staging_bytes;
    atomic_bool cancel;
    atomic_int progress;
    gui_busy_handle_t busy_handle;
    lv_obj_t * return_screen;
    uint64_t playback_intent_epoch;
    uint64_t playlist_target_generation;
    bool picker_storage_invalidated;
    uint64_t picker_storage_invalidation_generation;
} file_folder_job_t;

static lv_obj_t * file_folder_menu_popup;
static lv_obj_t * file_folder_menu_backdrop;
static char file_folder_menu_path[PATH_MAX];
static void (*file_folder_select_action)(void);
static void (*file_folder_set_root_action)(void);
static void (*file_folder_update_action)(void);
static file_folder_job_t * file_folder_job;
static lv_timer_t * file_folder_job_timer;
static gui_folder_storage_invalidated_cb_t storage_invalidated_cb;
static gui_folder_open_picker_cb_t open_picker_cb;
static bool file_folder_job_storage_invalidated(void);
static void file_folder_add_playlist_cb(lv_event_t * e);
static void file_folder_hook_cb(lv_event_t * e);
static bool file_folder_job_start(gui_folder_action_t action, const char * source_dir,
                                  char ** song_paths, int song_path_count,
                                  const char * destination, const char * playlist_name,
                                  uint64_t target_generation, lv_obj_t * return_screen);
static void file_folder_job_complete(void);
static void file_folder_job_poll(lv_timer_t * timer);
static bool file_folder_start_menu_job(gui_folder_action_t action, const char *source_dir);

static bool folder_playlist_path_at(void * context, int item, const char ** path) {
    folder_playlist_provider_t * provider = context;
    if (!provider || item < 0 || (provider->cancel && atomic_load(provider->cancel))) return false;
    if (provider->paths) {
        if ((unsigned)item >= provider->count) return false;
        *path = provider->paths[item];
    } else {
        if (!file_browser_index_playable_path_at(provider->index, (unsigned)item,
                                                 provider->path, sizeof(provider->path))) return false;
        *path = provider->path;
    }
    if (provider->progress && provider->count)
        atomic_store(provider->progress, 20 + (int)(((uint64_t)(unsigned)item + 1) * 70u / provider->count));
    return true;
}

static bool folder_playlist_write(const char * source_dir, char ** song_paths, int song_path_count,
                                  const char * name, const char * existing_path,
                                  char * out_path, size_t out_size, atomic_bool * cancel,
                                  atomic_int * progress) {
    file_browser_index_t * index = NULL;
    unsigned count;
    if (song_paths) {
        count = song_path_count > 0 ? (unsigned)song_path_count : 0;
    } else {
        unsigned listed_count = 0;
        if (!source_dir || !source_dir[0] ||
            !file_browser_index_open_cancelable(source_dir, &index, &listed_count, cancel)) {
            if (index) file_browser_index_close(index);
            return false;
        }
        count = file_browser_index_playable_count(index);
    }
    if (!count || count > INT_MAX) { if (index) file_browser_index_close(index); return false; }
    if (progress) atomic_store(progress, 20);
    folder_playlist_provider_t provider = {
        .index = index, .paths = song_paths, .count = count, .progress = progress, .cancel = cancel
    };
    bool ok;
    if (existing_path) {
        ok = playlist_files_append_stream(existing_path, (int)count, folder_playlist_path_at, &provider);
        if (ok && out_path && strlen(existing_path) < out_size)
            snprintf(out_path, out_size, "%s", existing_path);
        else if (ok && out_path) ok = false;
    } else {
        ok = playlist_files_write_new_stream(PLAYLISTS_DIR, name, (int)count,
                                             folder_playlist_path_at, &provider,
                                             out_path, out_size);
    }
    if (progress && ok) atomic_store(progress, 95);
    if (index) file_browser_index_close(index);
    return ok;
}

static lv_obj_t * menu_caller;

static void hide_file_folder_menu(void) {
    file_folder_select_action = NULL;
    file_folder_set_root_action = NULL;
    file_folder_update_action = NULL;
    if (file_folder_menu_backdrop) gui_popup_backdrop_hide(file_folder_menu_backdrop);
}

static void invalidate_file_folder_menu(void) {
    hide_file_folder_menu();
    file_folder_menu_path[0] = '\0';
    menu_caller = NULL;
}

static void file_folder_job_free(file_folder_job_t * job) {
    if (!job) return;
    for (unsigned i = 0; i < job->playable_count && job->paths; i++) free((void *)job->paths[i]);
    free(job->paths);
    gui_playlist_paths_free(job->song_paths, job->song_path_count);
    if (job->index) file_browser_index_close(job->index);
    free(job);
}

static void * file_folder_job_worker(void * argument) {
    file_folder_job_t * job = argument;
    if (job->action == GUI_FOLDER_ACTION_PLAYLIST_APPEND) {
        job->ok = folder_playlist_write(job->source_dir, job->song_paths, job->song_path_count,
                                        NULL, job->destination, NULL, 0,
                                        &job->cancel, &job->progress);
        atomic_store_explicit(&job->done, true, memory_order_release);
        return NULL;
    }
    if (job->action == GUI_FOLDER_ACTION_PLAYLIST_CREATE) {
        job->ok = folder_playlist_write(job->source_dir, job->song_paths, job->song_path_count,
                                        job->playlist_name, NULL,
                                        job->created_path, sizeof(job->created_path),
                                        &job->cancel, &job->progress);
        atomic_store_explicit(&job->done, true, memory_order_release);
        return NULL;
    }
    unsigned listed_count = 0;
    if (!file_browser_index_open_cancelable(job->source_dir, &job->index, &listed_count,
                                            &job->cancel)) goto done;
    atomic_store(&job->progress, 10);
    job->playable_count = file_browser_index_playable_count(job->index);
    if (!job->playable_count) { job->empty = true; goto done; }
    if (job->playable_count > INT_MAX) goto done;

    if (job->action == GUI_FOLDER_ACTION_QUEUE) {
        if (job->playable_count > FILE_FOLDER_QUEUE_MAX_SONGS ||
            (size_t)job->playable_count > FILE_FOLDER_QUEUE_BUDGET /
                (3 * sizeof(char *) + sizeof(int))) {
            job->oversized = true;
            goto done;
        }
        size_t path_bytes = 0;
        for (unsigned i = 0; i < job->playable_count; i++) {
            if (atomic_load(&job->cancel)) goto done;
            char path[PATH_MAX];
            if (!file_browser_index_playable_path_at(job->index, i, path, sizeof(path))) goto done;
            size_t len = strlen(path) + 1;
            if (len > FILE_FOLDER_QUEUE_BUDGET / 2 || path_bytes > FILE_FOLDER_QUEUE_BUDGET / 2 - len) {
                job->oversized = true;
                goto done;
            }
            path_bytes += len;
        }
        /* Staging path pointers + queue copies/growth + lazy-order growth. */
        size_t pointers = (size_t)job->playable_count * (4 * sizeof(char *) + sizeof(int));
        if (path_bytes * 2 + pointers > FILE_FOLDER_QUEUE_BUDGET) { job->oversized = true; goto done; }
        job->staging_bytes = path_bytes + (size_t)job->playable_count * sizeof(char *);
        job->paths = calloc(job->playable_count, sizeof(*job->paths));
        if (!job->paths) goto done;
        for (unsigned i = 0; i < job->playable_count; i++) {
            if (atomic_load(&job->cancel)) goto done;
            char path[PATH_MAX];
            if (!file_browser_index_playable_path_at(job->index, i, path, sizeof(path)) ||
                !(job->paths[i] = strdup(path))) goto done;
            atomic_store(&job->progress,
                         10 + (int)(((uint64_t)(i + 1) * 80u) / job->playable_count));
        }
        job->ok = true;
    } else {
        atomic_store(&job->progress, 95);
        job->ok = true; /* Keep the retained index for the UI thread to install. */
    }
done:
    if (job->action == GUI_FOLDER_ACTION_QUEUE || !job->ok) {
        if (job->index) { file_browser_index_close(job->index); job->index = NULL; }
    }
    atomic_store_explicit(&job->done, true, memory_order_release);
    return NULL;
}

static void file_folder_run_menu_job_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    gui_folder_action_t action = (gui_folder_action_t)(intptr_t)lv_event_get_user_data(e);
    hide_file_folder_menu();
    (void)file_folder_start_menu_job(action, file_folder_menu_path);
}

static void file_folder_menu_backdrop_cb(lv_event_t * e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) hide_file_folder_menu();
}

#define FILE_FOLDER_MENU_SELECT_ROW 4u
#define FILE_FOLDER_MENU_SET_ROOT_ROW 5u
#define FILE_FOLDER_MENU_UPDATE_ROW 6u

static void file_folder_show_row(unsigned index, bool shown) {
    lv_obj_t * row = build_menu_popup_row(file_folder_menu_popup, index);
    if (!row) return;
    if (shown) lv_obj_remove_flag(row, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
}

void gui_folder_actions_build_menu(void) {
    const menu_popup_row_t rows[] = {
        { TR("Play all (sequential)"), file_folder_run_menu_job_cb, false, false, (void *)(intptr_t)GUI_FOLDER_ACTION_PLAY_SEQUENTIAL },
        { TR("Play all (shuffle)"), file_folder_run_menu_job_cb, false, false, (void *)(intptr_t)GUI_FOLDER_ACTION_PLAY_SHUFFLE },
        { TR("Add to queue"), file_folder_run_menu_job_cb, false, false, (void *)(intptr_t)GUI_FOLDER_ACTION_QUEUE },
        { TR("Add to playlist"), file_folder_add_playlist_cb, false, false, NULL },
        { TR("Select"), file_folder_hook_cb, false, false, &file_folder_select_action },
        { TR("Set as Files root"), file_folder_hook_cb, false, false, &file_folder_set_root_action },
        { TR("Update this folder"), file_folder_hook_cb, false, false, &file_folder_update_action },
        { TR("Cancel"), file_folder_menu_backdrop_cb, false, true, NULL },
    };
    file_folder_menu_popup = build_menu_popup(rows, (int)(sizeof(rows) / sizeof(rows[0])),
                                              file_folder_menu_backdrop_cb,
                                              &file_folder_menu_backdrop);
    file_folder_show_row(FILE_FOLDER_MENU_SELECT_ROW, false);
    file_folder_show_row(FILE_FOLDER_MENU_SET_ROOT_ROW, false);
    file_folder_show_row(FILE_FOLDER_MENU_UPDATE_ROW, false);
}

static void file_folder_add_playlist_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    hide_file_folder_menu();
    if (open_picker_cb) open_picker_cb(file_folder_menu_path);
}

/* Select, Set as Files root and Update this folder: run the hook the opener registered. */
static void file_folder_hook_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    void (*action)(void) = *(void (**)(void))lv_event_get_user_data(e);
    hide_file_folder_menu();
    if (action) action();
}

static bool file_folder_job_storage_invalidated(void) {
    /* USB playback does not depend on the SD mount. Playlist writes retain
     * the SD guard because the destination belongs to the library. */
    if (file_folder_job && file_folder_job->source_dir[0] &&
        !file_op_path_on_card(file_folder_job->source_dir) &&
        (file_folder_job->action == GUI_FOLDER_ACTION_PLAY_SEQUENTIAL ||
         file_folder_job->action == GUI_FOLDER_ACTION_PLAY_SHUFFLE ||
         file_folder_job->action == GUI_FOLDER_ACTION_QUEUE)) return false;
    return storage_invalidated_cb && storage_invalidated_cb();
}

static void file_folder_job_complete(void) {
    file_folder_job_t * job = file_folder_job;
    if (!job) return;
    if (file_folder_job_timer) { lv_timer_delete(file_folder_job_timer); file_folder_job_timer = NULL; }
    pthread_join(job->thread, NULL);
    bool stale = atomic_load_explicit(&job->cancel, memory_order_acquire) ||
                 file_folder_job_storage_invalidated();
    bool ok = job->ok && !stale;
    bool playlist_action = job->action == GUI_FOLDER_ACTION_PLAYLIST_APPEND ||
                           job->action == GUI_FOLDER_ACTION_PLAYLIST_CREATE;
    bool play_folder_action = job->action == GUI_FOLDER_ACTION_PLAY_SEQUENTIAL ||
                              job->action == GUI_FOLDER_ACTION_PLAY_SHUFFLE;
    gui_playlist_target_snapshot_t target;
    gui_playlist_target_copy(&target);
    bool same_picker_request = !stale && playlist_action &&
        job->playlist_target_generation == target.generation &&
        (job->song_paths ? target.kind == GUI_PLAYLIST_TARGET_PATHS
                         : strcmp(target.folder_path, job->source_dir) == 0);
    bool stale_storage_picker_request = stale && playlist_action &&
        job->picker_storage_invalidated &&
        job->picker_storage_invalidation_generation == target.generation &&
        target.kind == GUI_PLAYLIST_TARGET_NONE;
    bool dismiss_picker = (ok && same_picker_request) || stale_storage_picker_request;
    /* Covered pickers can be removed, but an active picker must use nav_pop
     * after busy dismissal; deleting the active LVGL screen is unsafe. */
    bool dismiss_active_picker = false;
    if (dismiss_picker) {
        int depth = gui_navigation_get_depth();
        for (int i = 0; i < depth; i++) {
            if (gui_navigation_get_screen_at(i) != job->return_screen) continue;
            if (i == depth - 1 && lv_screen_active() == job->return_screen) {
                dismiss_active_picker = true;
            } else if (i < depth - 1) {
                nav_remove_stack_slot(i);
            }
            break;
        }
    }
    if (play_folder_action && ok) {
        bool context_current = gui_player_playback_intent_epoch() == job->playback_intent_epoch &&
            gui_navigation_is_top(gui_busy_get_screen()) &&
            gui_navigation_contains(job->return_screen);
        if (context_current) {
            /* Load Files synchronously before pushing Player so a pending
             * busy slide cannot later reload Files over it. */
            gui_busy_hide_immediate(job->busy_handle);
            if (lv_screen_active() != job->return_screen) {
                ok = false;
                job->playback_changed = true;
            }
        } else {
            gui_busy_hide(job->busy_handle);
            ok = false;
            job->playback_changed = true;
        }
        if (ok) {
            file_browser_index_t * index = job->index;
            job->index = NULL;
            ok = gui_player_play_folder_index(index, job->playable_count,
                job->action == GUI_FOLDER_ACTION_PLAY_SHUFFLE
                    ? PLAY_MODE_SHUFFLE : PLAY_MODE_SEQUENTIAL);
        }
    } else {
        gui_busy_hide(job->busy_handle);
    }
    if (dismiss_picker && dismiss_active_picker &&
        gui_navigation_is_top(job->return_screen) &&
        lv_screen_active() == job->return_screen) {
        nav_pop();
    }
    if (ok && job->action == GUI_FOLDER_ACTION_QUEUE) {
        ok = gui_player_queue_try_add_many_bounded(job->paths, (int)job->playable_count,
                                                   job->staging_bytes,
                                                   FILE_FOLDER_QUEUE_BUDGET);
    }
    if (ok && job->action == GUI_FOLDER_ACTION_PLAYLIST_CREATE)
        metadata_db_playlist_insert_one(job->created_path);

    if (playlist_action) {
        if (!stale)
            show_error_toast(ok ? (job->action == GUI_FOLDER_ACTION_PLAYLIST_CREATE
                                      ? TR("Playlist created")
                                      : (job->song_paths ? TR("Added to playlist")
                                                         : TR("Added folder to playlist")))
                                : (job->song_paths ? TR("Failed to add to playlist")
                                                   : TR("Failed to add folder to playlist")));
        if (ok && same_picker_request)
            gui_playlist_target_clear_folder();
    } else if (!ok && !stale) {
        show_error_toast(job->empty ? TR("No playable files here")
            : job->oversized ? TR("Folder is too large to add to queue")
            : (job->playback_changed ? TR("Playback changed before folder was ready")
            : (job->action == GUI_FOLDER_ACTION_QUEUE ? TR("Cannot add folder within queue memory limit")
                                                      : TR("Cannot play this folder"))));
    }
    file_folder_job = NULL;
    file_folder_job_free(job);
}

static void file_folder_job_poll(lv_timer_t * timer) {
    (void)timer;
    if (!file_folder_job) return;
    if (file_folder_job_storage_invalidated()) {
        gui_folder_actions_invalidate_storage_targets();
        gui_folder_actions_cancel();
    }
    gui_busy_set_progress(file_folder_job->busy_handle, atomic_load(&file_folder_job->progress));
    if (atomic_load_explicit(&file_folder_job->done, memory_order_acquire) &&
        !gui_navigation_transition_in_progress()) file_folder_job_complete();
}

static bool file_folder_job_start(gui_folder_action_t action, const char * source_dir,
                                  char ** song_paths, int song_path_count,
                                  const char * destination, const char * playlist_name,
                                  uint64_t target_generation, lv_obj_t * return_screen) {
    if (file_folder_job) {
        gui_playlist_paths_free(song_paths, song_path_count);
        show_info_toast(TR("Folder action is still running"));
        return false;
    }
    file_folder_job_t * job = calloc(1, sizeof(*job));
    if (!job) { gui_playlist_paths_free(song_paths, song_path_count); show_error_toast(TR("Cannot start folder action")); return false; }
    job->action = action;
    job->song_paths = song_paths;
    job->song_path_count = song_path_count;
    snprintf(job->source_dir, sizeof(job->source_dir), "%s", source_dir ? source_dir : "");
    snprintf(job->destination, sizeof(job->destination), "%s", destination ? destination : "");
    snprintf(job->playlist_name, sizeof(job->playlist_name), "%s", playlist_name ? playlist_name : "");
    atomic_init(&job->done, false);
    atomic_init(&job->cancel, false);
    atomic_init(&job->progress, 0);
    job->playback_intent_epoch = gui_player_playback_intent_epoch();
    job->playlist_target_generation = target_generation;
    job->return_screen = return_screen;
    if (!job->source_dir[0] && !job->song_paths) {
        file_folder_job_free(job);
        show_error_toast(TR("Cannot start folder action"));
        return false;
    }
    file_folder_job = job;
    const char * busy_title = action == GUI_FOLDER_ACTION_QUEUE ? TR("Adding folder to queue")
        : song_paths ? TR("Add to playlist")
        : (action == GUI_FOLDER_ACTION_PLAYLIST_APPEND || action == GUI_FOLDER_ACTION_PLAYLIST_CREATE)
            ? TR("Adding folder to playlist") : TR("Preparing folder playback");
    job->busy_handle = gui_busy_show(busy_title, song_paths ? TR("Working...")
                                                            : TR("Scanning playable files"));
    gui_busy_set_progress(job->busy_handle, 0);
    file_folder_job_timer = lv_timer_create(file_folder_job_poll, 100, NULL);
    if (!file_folder_job_timer) {
        file_folder_job = NULL;
        gui_busy_hide(job->busy_handle);
        file_folder_job_free(job);
        show_error_toast(TR("Cannot start folder action"));
        return false;
    }
    if (pthread_create(&job->thread, NULL, file_folder_job_worker, job) != 0) {
        lv_timer_delete(file_folder_job_timer);
        file_folder_job_timer = NULL;
        file_folder_job = NULL;
        gui_busy_hide(job->busy_handle);
        file_folder_job_free(job);
        show_error_toast(TR("Cannot start folder action"));
        return false;
    }
    return true;
}

static bool file_folder_start_menu_job(gui_folder_action_t action, const char *source_dir) {
    gui_playlist_target_snapshot_t target;
    gui_playlist_target_copy(&target);
    return file_folder_job_start(action, source_dir, NULL, 0, NULL, NULL,
                                 target.generation, menu_caller ? menu_caller : lv_screen_active());
}

bool gui_folder_actions_start_playlist_job(bool create, const char *source_dir,
                                           const char *destination, const char *playlist_name,
                                           uint64_t target_generation, lv_obj_t *return_screen) {
    return file_folder_job_start(create ? GUI_FOLDER_ACTION_PLAYLIST_CREATE
                                        : GUI_FOLDER_ACTION_PLAYLIST_APPEND,
                                 source_dir, NULL, 0, destination, playlist_name,
                                 target_generation, return_screen);
}

bool gui_folder_actions_start_paths_playlist_job(bool create, const char *const *paths, int count,
                                                 const char *destination, const char *playlist_name,
                                                 uint64_t target_generation, lv_obj_t *return_screen) {
    char ** copy = gui_playlist_paths_copy(paths, count);
    if (!copy) { show_error_toast(TR("Cannot start folder action")); return false; }
    /* The job owns the copy from here, even when it fails to start. */
    return file_folder_job_start(create ? GUI_FOLDER_ACTION_PLAYLIST_CREATE
                                        : GUI_FOLDER_ACTION_PLAYLIST_APPEND,
                                 NULL, copy, count, destination, playlist_name,
                                 target_generation, return_screen);
}

void gui_folder_actions_init(gui_folder_storage_invalidated_cb_t storage_invalidated,
                             gui_folder_open_picker_cb_t open_picker) {
    storage_invalidated_cb = storage_invalidated;
    open_picker_cb = open_picker;
}

void gui_folder_actions_open_menu_with_hooks(const char *path, void (*on_select)(void),
                                             void (*on_set_root)(void), void (*on_update)(void)) {
    menu_caller = lv_screen_active();
    file_folder_select_action = on_select;
    file_folder_set_root_action = on_set_root;
    file_folder_update_action = on_update;
    snprintf(file_folder_menu_path, sizeof(file_folder_menu_path), "%s", path ? path : "");
    if (!file_folder_menu_popup || !file_folder_menu_backdrop) return;
    file_folder_show_row(FILE_FOLDER_MENU_SELECT_ROW, on_select != NULL);
    file_folder_show_row(FILE_FOLDER_MENU_SET_ROOT_ROW, on_set_root != NULL);
    file_folder_show_row(FILE_FOLDER_MENU_UPDATE_ROW, on_update != NULL);
    lv_obj_t * first = build_menu_popup_row(file_folder_menu_popup, 0);
    if (first) lv_obj_scroll_to_y(lv_obj_get_parent(first), 0, LV_ANIM_OFF);
    gui_popup_backdrop_show(file_folder_menu_backdrop);
    lv_obj_remove_flag(file_folder_menu_popup, LV_OBJ_FLAG_HIDDEN);
}

void gui_folder_actions_open_menu(const char *path) {
    gui_folder_actions_open_menu_with_hooks(path, NULL, NULL, NULL);
}

void gui_folder_actions_open_menu_for_screen(const char *path, lv_obj_t *caller) {
    if (!caller || caller != lv_screen_active()) return;
    gui_folder_actions_open_menu(path);
    menu_caller = caller;
}

void gui_folder_actions_menu_screen_unloaded_cb(lv_event_t *event) {
    if (lv_event_get_code(event) == LV_EVENT_SCREEN_UNLOADED &&
        lv_event_get_target_obj(event) == menu_caller) invalidate_file_folder_menu();
}

void gui_folder_actions_invalidate_storage_targets(void) {
    invalidate_file_folder_menu();
    gui_playlist_target_snapshot_t target;
    gui_playlist_target_copy(&target);
    if (target.kind != GUI_PLAYLIST_TARGET_FOLDER && target.kind != GUI_PLAYLIST_TARGET_PATHS) return;
    uint64_t invalidated_generation = target.generation + 1;
    if (file_folder_job &&
        (file_folder_job->action == GUI_FOLDER_ACTION_PLAYLIST_APPEND ||
         file_folder_job->action == GUI_FOLDER_ACTION_PLAYLIST_CREATE) &&
        file_folder_job->playlist_target_generation == target.generation &&
        (file_folder_job->song_paths ? target.kind == GUI_PLAYLIST_TARGET_PATHS
                                     : strcmp(target.folder_path, file_folder_job->source_dir) == 0)) {
        file_folder_job->picker_storage_invalidated = true;
        file_folder_job->picker_storage_invalidation_generation = invalidated_generation;
    }
    gui_playlist_target_clear_folder();
}

void gui_folder_actions_cancel(void) {
    if (file_folder_job)
        atomic_store_explicit(&file_folder_job->cancel, true, memory_order_release);
}

bool gui_folder_actions_busy(void) { return file_folder_job != NULL; }

bool gui_folder_actions_menu_visible(void) {
    return (file_folder_menu_popup && !lv_obj_has_flag(file_folder_menu_popup, LV_OBJ_FLAG_HIDDEN)) ||
           (file_folder_menu_backdrop && !lv_obj_has_flag(file_folder_menu_backdrop, LV_OBJ_FLAG_HIDDEN));
}

void gui_folder_actions_stop_work(void) {
    if (file_folder_job_timer) { lv_timer_delete(file_folder_job_timer); file_folder_job_timer = NULL; }
    if (file_folder_job) {
        file_folder_job_t * job = file_folder_job;
        atomic_store_explicit(&job->cancel, true, memory_order_release);
        pthread_join(job->thread, NULL);
        gui_busy_hide(job->busy_handle);
        if (job->ok && job->action == GUI_FOLDER_ACTION_PLAYLIST_CREATE)
            metadata_db_playlist_insert_one(job->created_path);
        file_folder_job = NULL;
        file_folder_job_free(job);
    }
}

void gui_folder_actions_teardown(void) {
    hide_file_folder_menu();
    if (file_folder_menu_popup) { lv_obj_delete(file_folder_menu_popup); file_folder_menu_popup = NULL; }
    if (file_folder_menu_backdrop) { lv_obj_delete(file_folder_menu_backdrop); file_folder_menu_backdrop = NULL; }
    file_folder_menu_path[0] = '\0';
    menu_caller = NULL;
}

/* The Files screen: the folder browser with its selection menu, folder
 * options, sorting and search. */
#include "gui_library_internal.h"
#include "../../../core/text/string_list.h"

#include "gui_folder_actions.h"
#include "gui_library.h"
#include "../library_search.h"
#include "../library_thumbnails.h"
#include "../playlists/gui_playlist_target.h"
#include "../playlists/gui_playlists.h"
#include "../../appearance/gui_theme.h"
#include "../../assets/assets.h"
#include "../../player/screen/gui_player.h"
#include "../../settings/gui_settings.h"
#include "../../shell/gui_navigation.h"
#include "../../shell/gui_notifications.h"
#include "../../text/i18n/i18n.h"
#include "../../widgets/builders/screen_builders.h"
#include "../../../core/persistence/settings.h"
#include "../../../library/browser/files/file_browser.h"
#include "../../../library/browser/files/file_ops.h"
#include "../../../library/browser/paths/library_paths.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static lv_obj_t * files_screen;
static lv_obj_t * files_search_list;
static file_browser_t * music_files_browser;
static lv_obj_t * files_title_label;
static lv_obj_t * files_options_btn;
static lv_obj_t * files_sort_btn;
static gui_popup_t files_menu_popup;
static bool files_search_registered; /* the Search binding outlives the screen; trust it only once re-registered */

static void file_browser_long_press(const char * path, bool is_dir) {
    if (!is_dir) {
        if (!path || strlen(path) >= GUI_PLAYLIST_TARGET_SONG_PATH_CAPACITY) {
            show_error_toast(TR("File path is too long"));
            return;
        }
        open_song_context_menu(path);
        return;
    }
    /* Match the folder menu's bounded path. */
    char menu_path[PATH_MAX];
    snprintf(menu_path, sizeof(menu_path), "%s", path);
    gui_folder_actions_open_menu(menu_path);
}

enum files_menu_action {
    FILES_MENU_ADD_TO_PLAYLIST,
    FILES_MENU_SELECT_ALL,
    FILES_MENU_DONE,
    FILES_MENU_CANCEL,
};

static void files_update_title(void) {
    if (!files_title_label) return;
    if (!music_files_browser || !file_browser_is_selecting(music_files_browser)) {
        lv_label_set_text(files_title_label, TR("Files"));
    } else {
        int count = (int)file_browser_selected_count(music_files_browser);
        lv_label_set_text_fmt(files_title_label, TR_N("%d selected", "%d selected", count), count);
    }
    screen_title_fit(files_title_label);
}

static void files_selection_changed_cb(file_browser_t * fb) {
    (void)fb;
    if (!music_files_browser || !file_browser_is_selecting(music_files_browser))
        gui_popup_hide(&files_menu_popup);
    files_update_title();
}

static void files_start_selection(void) {
    if (!music_files_browser || file_browser_at_storage_list(music_files_browser)) return;
    file_browser_set_selecting(music_files_browser, true);
    if (!file_browser_is_selecting(music_files_browser))
        show_info_toast(TR("No playable files here"));
}

static void files_menu_backdrop_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    gui_popup_hide(&files_menu_popup);
}

static void files_menu_row_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    enum files_menu_action action = (enum files_menu_action)(intptr_t)lv_event_get_user_data(e);
    gui_popup_hide(&files_menu_popup);
    if (!music_files_browser) return;
    switch (action) {
        case FILES_MENU_ADD_TO_PLAYLIST: {
            char ** paths = NULL;
            int count = 0;
            if (!file_browser_selected_paths(music_files_browser, &paths, &count)) return;
            gui_playlists_open_for_paths((const char *const *)paths, count);
            string_list_free(paths, count);
            /* The selection stays for another try when the picker did not open. */
            if (!gui_navigation_is_top(files_screen)) file_browser_set_selecting(music_files_browser, false);
            break;
        }
        case FILES_MENU_SELECT_ALL:
            file_browser_select_all(music_files_browser);
            break;
        case FILES_MENU_DONE:
            file_browser_set_selecting(music_files_browser, false);
            break;
        case FILES_MENU_CANCEL:
            break;
    }
}

static void files_open_selection_menu(void) {
    menu_popup_row_t rows[4];
    int count = 0;
    bool has_selected = file_browser_selected_count(music_files_browser) > 0;
    if (has_selected) {
        rows[count++] = (menu_popup_row_t){
            .label = TR("Add to playlist"),
            .cb = files_menu_row_cb,
            .user_data = (void *)(intptr_t)FILES_MENU_ADD_TO_PLAYLIST,
        };
    }
    rows[count++] = (menu_popup_row_t){
        .label = TR("Select all"),
        .cb = files_menu_row_cb,
        .user_data = (void *)(intptr_t)FILES_MENU_SELECT_ALL,
        .group_start = has_selected,
    };
    rows[count++] = (menu_popup_row_t){
        .label = TR("Done"),
        .cb = files_menu_row_cb,
        .user_data = (void *)(intptr_t)FILES_MENU_DONE,
    };
    rows[count++] = (menu_popup_row_t){
        .label = TR("Cancel"),
        .cb = files_menu_row_cb,
        .user_data = (void *)(intptr_t)FILES_MENU_CANCEL,
        .cancel = true,
        .group_start = true,
    };
    gui_popup_teardown(&files_menu_popup);
    files_menu_popup.popup = build_menu_popup(rows, count, files_menu_backdrop_cb,
                                              &files_menu_popup.backdrop);
    gui_popup_show(&files_menu_popup);
}

static const char * files_home_subdir(void) {
    return current_settings.files_root;
}

bool gui_library_valid_folder(const char * relative, char * valid) {
    if (!settings_validate_subfolder(relative, valid, SETTINGS_SUBFOLDER_MAX)) return false;
    if (valid[0]) {
        char path[PATH_MAX];
        struct stat st;
        if (snprintf(path, sizeof(path), "%s/%s", MUSIC_ROOT_DIR, valid) >= (int) sizeof(path) ||
            stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
    }
    return true;
}

bool gui_library_set_files_root(const char * relative) {
    char valid[SETTINGS_SUBFOLDER_MAX];
    if (!gui_library_valid_folder(relative, valid)) return false;
    memcpy(current_settings.files_root, valid, sizeof(current_settings.files_root));
    settings_save_async(&current_settings);
    file_browser_home_changed();
    return true;
}

/* The Files browser's current folder relative to the SD root ("" at the root),
 * or NULL outside the card. */
static const char * files_current_relative(void) {
    if (!music_files_browser) return NULL;
    const char * current = file_browser_current_dir(music_files_browser);
    if (!file_op_path_in_root(current, MUSIC_ROOT_DIR)) return NULL;
    const char * relative = current + strlen(MUSIC_ROOT_DIR);
    return *relative == '/' ? relative + 1 : relative;
}

/* Makes the current folder the top of the Files browser. */
static void files_set_root(void) {
    const char * relative = files_current_relative();
    if (relative && !gui_library_set_files_root(relative)) show_error_toast(TR("Cannot use this folder"));
}

/* Updates the music database for the current folder only. */
static void files_update_folder(void) {
    const char * relative = files_current_relative();
    if (!relative) return;
    if (!gui_library_folder_updatable(relative)) show_error_toast(TR("Cannot use this folder"));
    else if (!start_library_update_folder(relative)) show_info_toast(TR("Library is busy"));
}

static void files_current_folder_options_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED || !music_files_browser ||
        file_browser_at_storage_list(music_files_browser)) return;
    if (file_browser_is_selecting(music_files_browser)) {
        files_open_selection_menu();
        return;
    }
    const char * current = file_browser_current_dir(music_files_browser);
    const bool under_sd = file_op_path_in_root(current, MUSIC_ROOT_DIR);
    const bool is_home = strcmp(current, file_browser_home_dir(music_files_browser)) == 0;
    const char * relative = files_current_relative();
    gui_folder_actions_open_menu_with_hooks(current, files_start_selection,
                                            under_sd && !is_home ? files_set_root : NULL,
                                            relative && gui_library_folder_updatable(relative) ? files_update_folder : NULL);
}

static void files_screen_unloaded_cb(lv_event_t * e) {
    if (lv_event_get_code(e) == LV_EVENT_SCREEN_UNLOADED)
        gui_popup_hide(&files_menu_popup);
}

static void files_screen_delete_cb(lv_event_t * e) {
    if (lv_event_get_target(e) != files_screen) return;
    music_files_browser = NULL;
    files_title_label = NULL;
    files_options_btn = NULL;
    files_sort_btn = NULL;
    files_search_registered = false;
}

static void files_header_back_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    if (search_close_if_active_for_screen(files_screen)) return;
    if (!file_browser_go_up_for_screen(files_screen)) nav_pop();
}

/* Sorting and folder options mean nothing on the list of storages: they
 * hide, Search moves to the right edge and the title takes the room. */
static void files_storage_list_cb(bool showing) {
    if (showing) gui_popup_hide(&files_menu_popup);
    lv_obj_t * buttons[] = { files_options_btn, files_sort_btn };
    for (size_t i = 0; i < sizeof(buttons) / sizeof(buttons[0]); i++) {
        if (!buttons[i]) continue;
        if (showing) lv_obj_add_flag(buttons[i], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_remove_flag(buttons[i], LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_t * search = files_search_registered ? library_search_button(SEARCH_BINDING_FILES) : NULL;
    if (!search || !files_title_label || !files_sort_btn) return; /* register_search applies it once built */
    lv_obj_align(search, LV_ALIGN_TOP_RIGHT, showing ? 0 : -HEADER_BUTTON_WIDTH,
                 STATUS_BAR_CLEARANCE + (TITLE_ROW_HEIGHT - HEADER_BUTTON_WIDTH) / 2);
    reserve_title_width_before(files_title_label, showing ? search : files_sort_btn);
}

static bool files_options_wanted(void) {
    return !music_files_browser || !file_browser_at_storage_list(music_files_browser);
}

static void files_sort_cb(lv_event_t * e) {
    (void)e;
    gui_settings_open_sorting(GUI_LIBRARY_SORT_FILES);
}

static void files_apply_sort_settings(void) {
    file_browser_set_sort_reverse(current_settings.file_sort_reverse);
    file_browser_set_sort_mode((file_browser_sort_mode_t) current_settings.file_sort_mode);
}

void gui_library_files_build(void) {
    lv_obj_t * scr = lv_obj_create(NULL);
    lv_obj_add_style(scr, &style_theme_screen_bg, 0);
    lv_obj_add_event_cb(scr, files_screen_delete_cb, LV_EVENT_DELETE, NULL);
    lv_obj_add_event_cb(scr, files_screen_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
    lv_obj_add_event_cb(scr, gui_folder_actions_menu_screen_unloaded_cb,
                        LV_EVENT_SCREEN_UNLOADED, NULL);

    files_title_label = build_screen_header(scr, TR("Files"), files_header_back_cb, NULL, NULL);
    files_options_btn = build_top_right_icon_button(scr, asset_path("navigation/more.png"),
                                                    files_current_folder_options_cb);
    lv_obj_t * sort = build_top_right_icon_button(scr, asset_path("breeze_rows/library_sorting.png"), files_sort_cb);
    files_sort_btn = sort;
    lv_obj_align(sort, LV_ALIGN_TOP_RIGHT, -2 * HEADER_BUTTON_WIDTH,
                 STATUS_BAR_CLEARANCE + (TITLE_ROW_HEIGHT - HEADER_BUTTON_WIDTH) / 2);
    reserve_title_width_before(files_title_label, sort);

    files_apply_sort_settings();
    const file_browser_options_t options = {
        .on_select = on_file_browser_selected,
        .on_cue_select = on_cue_file_selected,
        .on_index_select = on_file_browser_index_selected,
        .on_selection = files_selection_changed_cb,
        .on_long_press = file_browser_long_press,
        .select_songs_only = true,
        .storage_roots = true,
        .on_storage_list = files_storage_list_cb,
        .home_subdir = files_home_subdir,
    };
    music_files_browser = file_browser_create(scr, MUSIC_ROOT_DIR, &options);

    finalize_screen_navigation(scr);
    files_screen = scr;
}

/* Plays the tapped result, with the results as the queue. */
static void files_search_row_click_cb(int display_index) {
    if (library_rescan_active) return;
    gui_player_seed_selection_song(NULL, NULL);
    int all_songs_display_index = library_search_showing_results(SEARCH_BINDING_FILES)
        ? search_remap_index(SEARCH_BINDING_FILES, display_index) : display_index;
    set_player_source_all_songs(all_songs_display_index);
    on_file_selected_lazy_all_songs(all_songs_display_index);
}

void gui_library_files_build_search(void) {
    files_search_list = build_compact_list_widget(files_screen, NULL, 0, files_search_row_click_cb, NULL, LIST_ROW_WIDTH_WIDE, false, NULL);
    lv_obj_set_style_bg_opa(files_search_list, LV_OPA_COVER, 0);
    lv_obj_add_style(files_search_list, &style_theme_screen_bg, 0);
    lv_obj_add_flag(files_search_list, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(files_search_list, LV_OBJ_FLAG_GESTURE_BUBBLE);
    library_thumbnails_bind_list(files_screen, files_search_list, LIBRARY_THUMB_LIST_FILES_SEARCH);
    enable_gesture_bubble_recursive(files_search_list);
    register_search(SEARCH_BINDING_FILES, files_screen, files_search_list, NULL, NULL, true,
                     true, METADATA_DB_AZ_ALL_SONGS, songs_title_fetch_page);
    files_search_registered = true;
    files_storage_list_cb(!files_options_wanted()); /* the browser was built before Search */
}

void gui_library_files_configure_search(library_search_config_t * config) {
    config->files_title = files_title_label;
    config->files_options = files_options_btn;
    config->files_options_wanted = files_options_wanted;
    config->inset_search_beside_options = true;
}

void gui_library_files_apply_sorting(void) {
    if (library_search_is_active(SEARCH_BINDING_FILES)) search_close_if_active_for_screen(files_screen);
    files_apply_sort_settings();
}

void gui_library_files_teardown(void) {
    gui_popup_teardown(&files_menu_popup);
    if (files_screen) lv_obj_delete(files_screen);
    files_screen = NULL;
    library_thumbnails_forget_list(files_search_list);
    files_search_list = NULL;
}

lv_obj_t * gui_library_get_files_screen(void) { return files_screen; }

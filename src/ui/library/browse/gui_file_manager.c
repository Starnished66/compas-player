#include "../../text/rendering/ui_label_text.h"
#include "gui_file_manager.h"
#include "lvgl/src/core/lv_obj_event_private.h"
#include "gui_folder_actions.h"
#include "gui_image_view.h"
#include "../../../library/browser/files/file_browser.h"
#include "../../../library/browser/files/file_ops.h"
#include "../../application/gui.h"
#include "../../shell/gui_navigation.h"
#include "../../shell/gui_notifications.h"
#include "../../text/rendering/gui_text_input.h"
#include "../../text/rendering/gui_text_view.h"
#include "../../text/i18n/i18n.h"
#include "../../assets/assets.h"
#include "../../widgets/builders/screen_builders.h"
#include "../../../hardware/usb/usb_mode_control.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

#ifdef HOST_BUILD
  #define FILE_MANAGER_ROOT "./music"
#else
  #define FILE_MANAGER_ROOT "/data/mnt/sd_0"
#endif

/* Playback entry points shared with Music > Files. */
extern void on_file_browser_selected(char ** new_playlist, int count, int selected_index);
extern void on_file_browser_index_selected(file_browser_index_t * index, unsigned playable_count,
                                           unsigned selected_playable);
extern void on_cue_file_selected(const char * cue_path);

static lv_obj_t * screen;
static lv_obj_t * title_label;
static file_browser_t * browser;
static lv_obj_t * clipboard_strip;
static lv_obj_t * clipboard_label;
static lv_obj_t * clipboard_paste;
static gui_popup_t paste_popup;
static void update_clipboard_strip(void);
static void ask_paste(void);

static gui_popup_t menu_popup;
static gui_popup_t details_popup;
/* Confirms Delete, and Move of the player's own folders. */
static gui_popup_t confirm_popup;
static lv_obj_t * confirm_title;
static lv_obj_t * confirm_body;
static lv_obj_t * confirm_label;
static bool confirm_is_move;
static gui_popup_t progress_popup;
static lv_obj_t * progress_body;
static lv_timer_t * progress_timer;

/* Copied or cut entries waiting for "Paste here". */
static char ** clipboard;
static int clipboard_count;
static file_op_kind_t clipboard_kind;

/* The entry being renamed. */
static char rename_path[PATH_MAX];
/* Stop was tapped; the worker finishes its current file first. */
static bool stopping;
/* file_op_status_t.id of the operation started here. Plugins share the
 * engine, and their operations are not shown or stopped from this screen. */
static unsigned own_op_id;
static file_op_kind_t own_op_kind;
static char operation_destination[PATH_MAX];
static char progress_last[PATH_MAX + 512];

static void free_paths(char ** paths, int count) {
    for (int i = 0; i < count; i++) free(paths[i]);
    free(paths);
}

static void clear_clipboard(void) {
    free_paths(clipboard, clipboard_count);
    clipboard = NULL;
    clipboard_count = 0;
    update_clipboard_strip();
}

static const char * name_of(const char * path) {
    const char * slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

/* A name for a new or renamed entry: not empty, no path separator. */
static bool valid_name(const char * name) {
    return name[0] && !strchr(name, '/') && strcmp(name, ".") != 0 && strcmp(name, "..") != 0;
}

/* A PC with the card mounted over USB storage must be the only writer, and
 * nothing may be written to the bare mount point while the card is out. */
static bool storage_writable(const char * path) {
    if (file_op_card_missing(path)) {
        show_error_toast(TR("No SD card"));
        return false;
    }
    if (!usb_mode_control_storage_write_blocked()) return true;
    show_error_toast(TR("Disconnect USB storage from the computer before changing files."));
    return false;
}

static void update_title(void) {
    if (!title_label) return;
    if (!file_browser_is_selecting(browser)) {
        lv_label_set_text(title_label, TR("File manager"));
        return;
    }
    int count = (int) file_browser_selected_count(browser);
    lv_label_set_text_fmt(title_label, TR_N("%d selected", "%d selected", count), count);
}

static void selection_changed_cb(file_browser_t * fb) {
    (void) fb;
    update_title();
}

/* ---- Opening files that are not music ---- */

static bool is_text_name(const char * name) {
    static const char * const extensions[] = {
        ".txt", ".log", ".md", ".lrc", ".json", ".ini", ".cfg", ".conf", ".csv", ".xml", ".nfo", ".srt",
    };
    const char * ext = strrchr(name, '.');
    if (!ext) return false;
    for (size_t i = 0; i < sizeof(extensions) / sizeof(extensions[0]); i++)
        if (strcasecmp(ext, extensions[i]) == 0) return true;
    return false;
}

/* Text opens in the shared text viewer, which shows at most its own limit. */
static void open_text_file(const char * path) {
    FILE * f = fopen(path, "rb");
    char * text = f ? malloc(GUI_TEXT_VIEW_MAX_BYTES) : NULL;
    size_t length = text ? fread(text, 1, GUI_TEXT_VIEW_MAX_BYTES, f) : 0;
    if (f) fclose(f);
    if (!text || !gui_text_view_show(name_of(path), text, length, NULL, NULL, NULL, NULL))
        show_error_toast(TR("Could not open this file"));
    free(text);
}

static void open_other_cb(const char * path) {
    if (is_text_name(path)) open_text_file(path);
    else if (gui_image_view_is_image_name(path)) {
        if (!gui_image_view_open(path)) show_error_toast(TR("Could not open this image"));
    } else show_info_toast(TR("This type of file cannot be opened"));
}

/* ---- File operations ---- */

static void progress_timer_cb(lv_timer_t * timer) {
    (void) timer;
    file_op_status_t status;
    file_op_get_status(&status);
    bool own = status.id == own_op_id;
    if (own && status.running) {
        if (stopping) return;
        unsigned item = status.done < status.total ? status.done + 1 : status.total;
        char text[sizeof(progress_last)];
        int n = snprintf(text, sizeof(text), TR("%u of %u\n%s"), item, status.total, status.current);
        if (operation_destination[0] && n > 0 && (size_t)n < sizeof(text))
            snprintf(text + n, sizeof(text) - (size_t)n, "\n\n%s\n%s",
                     TR("Location"), operation_destination);
        if (strcmp(text, progress_last) != 0) {
            lv_label_set_text(progress_body, text);
            snprintf(progress_last, sizeof(progress_last), "%s", text);
        }
        return;
    }
    lv_timer_delete(progress_timer);
    progress_timer = NULL;
    gui_popup_hide(&progress_popup);
    file_browser_refresh_all();
    /* A plugin's operation replaced the result before this tick saw it. */
    if (!own) return;
    if (status.storage_busy) {
        show_error_toast(TR("Disconnect USB storage from the computer before changing files."));
    } else if (status.stopped) {
        show_info_toast(TR("Stopped"));
    } else if (status.failed) {
        char message[160];
        snprintf(message, sizeof(message),
                 TR_N("%u item could not be completed", "%u items could not be completed", status.failed),
                 status.failed);
        show_error_toast(message);
    } else if (status.touched_library) {
        show_info_toast(TR("Done. Update the music database to see the changes in your library."));
    } else {
        show_info_toast(TR("Done"));
    }
}

static void progress_cancel_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    file_op_status_t status;
    file_op_get_status(&status);
    if (!status.running || status.id != own_op_id) return;
    file_op_cancel();
    stopping = true;
    lv_label_set_text(progress_body, TR("Stopping..."));
}

/* Shows progress until the running operation ends, then reports it. */
static void show_progress(void) {
    gui_popup_teardown(&progress_popup);
    lv_obj_t * title;
    build_titled_popup(&progress_popup, NULL, &title, &progress_body);
    lv_label_set_text(title, own_op_kind == FILE_OP_COPY ? TR("Copying") :
                            own_op_kind == FILE_OP_MOVE ? TR("Moving") : TR("Deleting"));
    add_popup_action_row(progress_popup.popup, TR("Stop"), accent_lv_color(), progress_cancel_cb, NULL);
    progress_last[0] = '\0';
    lv_label_set_text(progress_body, stopping ? TR("Stopping...") : TR("This may take a while"));
    gui_popup_show(&progress_popup);
    progress_timer = lv_timer_create(progress_timer_cb, 200, NULL);
}

static bool start_operation(file_op_kind_t kind, char * const * paths, int count, const char * dest_dir) {
    if (!storage_writable(dest_dir ? dest_dir : paths[0])) return false;
    if (!file_op_start(kind, paths, count, dest_dir)) {
        show_error_toast(TR("Another file operation is still running"));
        return false;
    }
    file_op_status_t status;
    file_op_get_status(&status);
    own_op_id = status.id;
    own_op_kind = kind;
    snprintf(operation_destination, sizeof(operation_destination), "%s", dest_dir ? dest_dir : "");
    stopping = false;
    show_progress();
    return true;
}

static void copy_or_move_selection(file_op_kind_t kind) {
    char ** paths;
    int count;
    if (!file_browser_selected_paths(browser, &paths, &count)) return;
    clear_clipboard();
    clipboard = paths;
    clipboard_count = count;
    clipboard_kind = kind;
    file_browser_set_selecting(browser, false);
    update_clipboard_strip();
}

static void paste_here(void) {
    if (!clipboard_count || file_browser_at_storage_list(browser)) return;
    if (start_operation(clipboard_kind, clipboard, clipboard_count, file_browser_current_dir(browser)))
        clear_clipboard();
}

static void paste_close_cb(lv_event_t * e) {
    (void)e;
    gui_popup_hide(&paste_popup);
}
static void paste_confirm_cb(lv_event_t * e) {
    (void)e;
    gui_popup_hide(&paste_popup);
    paste_here();
}
static void ask_paste(void) {
    if (!browser || !clipboard_count || file_browser_at_storage_list(browser)) return;
    gui_popup_teardown(&paste_popup);
    lv_obj_t * title, * body;
    build_titled_popup(&paste_popup, paste_close_cb, &title, &body);
    lv_label_set_text(title, clipboard_kind == FILE_OP_MOVE ? TR("Move") : TR("Copy"));
    char friendly[FILE_BROWSER_FRIENDLY_PATH_MAX];
    file_browser_friendly_path(browser, friendly, sizeof(friendly));
    lv_label_set_text(body, friendly);
    add_popup_action_row(paste_popup.popup, TR("Paste here"), accent_lv_color(), paste_confirm_cb, NULL);
    add_popup_action_row(paste_popup.popup, TR("Cancel"), accent_lv_color(), paste_close_cb, NULL);
    gui_popup_show(&paste_popup);
}
static void clipboard_paste_cb(lv_event_t * e) { (void)e; ask_paste(); }
static void clipboard_cancel_cb(lv_event_t * e) { (void)e; clear_clipboard(); }
static void clipboard_storage_cb(bool showing) { (void)showing; update_clipboard_strip(); }

static void update_clipboard_strip(void) {
    if (!screen || !browser) return;
    if (!clipboard_count) {
        if (clipboard_strip) lv_obj_add_flag(clipboard_strip, LV_OBJ_FLAG_HIDDEN);
        file_browser_reserve_bottom(browser, 0);
        return;
    }
    if (!clipboard_strip) {
        clipboard_strip = lv_obj_create(screen);
        lv_obj_add_style(clipboard_strip, &pill_row_bg_style, 0);
        lv_obj_set_width(clipboard_strip, LIST_ROW_WIDTH_WIDE);
        lv_obj_set_height(clipboard_strip, LV_SIZE_CONTENT);
        lv_obj_set_style_pad_all(clipboard_strip, BOARD_SCALE_PX(8), 0);
        lv_obj_set_style_pad_row(clipboard_strip, BOARD_SCALE_PX(4), 0);
        lv_obj_set_flex_flow(clipboard_strip, LV_FLEX_FLOW_COLUMN);
        lv_obj_remove_flag(clipboard_strip, LV_OBJ_FLAG_SCROLLABLE);
        clipboard_label = lv_label_create(clipboard_strip);
        lv_obj_add_style(clipboard_label, &style_theme_text_muted, 0);
        lv_obj_set_style_text_font(clipboard_label, gui_theme_font(GUI_FONT_ROLE_SUBTEXT), 0);
        lv_obj_set_width(clipboard_label, lv_pct(100));
        lv_label_set_long_mode(clipboard_label, LV_LABEL_LONG_DOT);
        lv_obj_t * actions = lv_obj_create(clipboard_strip);
        lv_obj_remove_style_all(actions);
        lv_obj_set_size(actions, lv_pct(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(actions, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(actions, BOARD_SCALE_PX(8), 0);
        lv_obj_remove_flag(actions, LV_OBJ_FLAG_SCROLLABLE);
        clipboard_paste = add_popup_action_row(actions, TR("Paste here"), accent_lv_color(), clipboard_paste_cb, NULL);
        lv_obj_t * cancel = add_popup_action_row(actions, TR("Cancel"), accent_lv_color(), clipboard_cancel_cb, NULL);
        lv_obj_t * buttons[] = {clipboard_paste, cancel};
        for (unsigned i = 0; i < 2; i++) {
            lv_obj_set_width(buttons[i], 0);
            lv_obj_set_flex_grow(buttons[i], 1);
            lv_obj_set_style_min_height(buttons[i], BOARD_MIN_TOUCH_PX, 0);
            lv_obj_set_style_pad_all(buttons[i], BOARD_SCALE_PX(8), 0);
            lv_obj_set_style_text_font(lv_obj_get_child(buttons[i], 0), gui_theme_font(GUI_FONT_ROLE_SUBTEXT), 0);
        }
    }
    lv_label_set_text_fmt(clipboard_label, TR("%s · %d"), clipboard_kind == FILE_OP_MOVE ? TR("Move") : TR("Copy"), clipboard_count);
    if (file_browser_at_storage_list(browser)) lv_obj_add_flag(clipboard_paste, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_remove_flag(clipboard_paste, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(clipboard_strip, LV_OBJ_FLAG_HIDDEN);
    lv_obj_align(clipboard_strip, LV_ALIGN_BOTTOM_MID, 0, -HOME_INDICATOR_CONTENT_INSET);
    lv_obj_update_layout(clipboard_strip);
    file_browser_reserve_bottom(browser, lv_obj_get_height(clipboard_strip) + GUI_ROW_GAP);
}

static bool selection_has_player_folder(void) {
    char ** paths;
    int count;
    if (!file_browser_selected_paths(browser, &paths, &count)) return false;
    bool found = false;
    for (int i = 0; i < count && !found; i++) found = file_op_is_player_folder(paths[i], FILE_MANAGER_ROOT);
    free_paths(paths, count);
    return found;
}

static void confirm_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    gui_popup_hide(&confirm_popup);
    if (confirm_is_move) {
        copy_or_move_selection(FILE_OP_MOVE);
        return;
    }
    char ** paths;
    int count;
    if (!file_browser_selected_paths(browser, &paths, &count)) return;
    start_operation(FILE_OP_DELETE, paths, count, NULL);
    free_paths(paths, count);
}

static void confirm_cancel_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    gui_popup_hide(&confirm_popup);
}

/* player_folder: the selection includes .compas or .plugins. */
static void ask_confirm(bool move, bool player_folder) {
    if (!confirm_popup.popup) {
        confirm_popup.popup = build_confirm_popup_with_labels(
            "", LV_LABEL_LONG_WRAP, &confirm_title, "", &confirm_body, "", &confirm_label,
            accent_lv_color(), confirm_cb, NULL, TR("Cancel"), accent_lv_color(), confirm_cancel_cb,
            NULL, confirm_cancel_cb, &confirm_popup.backdrop);
    }
    confirm_is_move = move;
    int count = (int) file_browser_selected_count(browser);
    if (move) lv_label_set_text_fmt(confirm_title, TR_N("Move %d item?", "Move %d items?", count), count);
    else lv_label_set_text_fmt(confirm_title, TR_N("Delete %d item?", "Delete %d items?", count), count);
    lv_label_set_text(confirm_label, move ? TR("Move") : TR("Delete"));
    lv_label_set_text(confirm_body, player_folder
        ? TR("This includes the player's own data (.compas or .plugins). Deleting or moving it can break "
             "features, lose data such as settings and installed plugins, and may require a restart.")
        : TR("This cannot be undone."));
    gui_popup_show(&confirm_popup);
}

static void rename_done_cb(const char * text, void * user_data) {
    (void) user_data;
    if (!valid_name(text)) {
        if (text[0]) show_error_toast(TR("That name cannot be used"));
        return;
    }
    if (strcmp(text, name_of(rename_path)) == 0 || !storage_writable(rename_path)) return;
    char target[PATH_MAX];
    int n = snprintf(target, sizeof(target), "%.*s/%s", (int) (name_of(rename_path) - rename_path - 1),
                     rename_path, text);
    struct stat source, existing;
    if (n <= 0 || (size_t) n >= sizeof(target) || lstat(rename_path, &source) != 0) {
        show_error_toast(TR("Could not rename"));
        return;
    }
    /* On the FAT card a change of letter case finds the item itself. */
    bool clash = lstat(target, &existing) == 0 &&
                 (existing.st_dev != source.st_dev || existing.st_ino != source.st_ino);
    if (clash) show_error_toast(TR("An item with that name already exists"));
    else if (rename(rename_path, target) != 0) show_error_toast(TR("Could not rename"));
    else {
        file_browser_refresh_all();
        if (S_ISDIR(source.st_mode) || file_browser_is_playable_name(rename_path))
            show_info_toast(TR("Done. Update the music database to see the changes in your library."));
    }
}

static void ask_rename(void) {
    char ** paths;
    int count;
    if (!file_browser_selected_paths(browser, &paths, &count)) return;
    snprintf(rename_path, sizeof(rename_path), "%s", paths[0]);
    free_paths(paths, count);
    show_text_entry(TR("Rename"), name_of(rename_path), false, false, rename_done_cb, NULL);
}

static void new_folder_done_cb(const char * text, void * user_data) {
    (void) user_data;
    if (!browser) return;
    if (!valid_name(text)) {
        if (text[0]) show_error_toast(TR("That name cannot be used"));
        return;
    }
    if (!storage_writable(file_browser_current_dir(browser))) return;
    char path[PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/%s", file_browser_current_dir(browser), text);
    if (n <= 0 || (size_t) n >= sizeof(path)) show_error_toast(TR("That name cannot be used"));
    else if (mkdir(path, 0777) != 0)
        show_error_toast(errno == EEXIST ? TR("An item with that name already exists") : TR("Could not create the folder"));
    else file_browser_refresh(browser);
}

static void details_close_cb(lv_event_t * e) {
    (void)e;
    gui_popup_hide(&details_popup);
}

static void show_details(void) {
    file_browser_details_t details;
    if (!file_browser_selected_details(browser, &details)) return;
    char text[FILE_BROWSER_FRIENDLY_PATH_MAX + 768], size[64], modified[96];
    char friendly[FILE_BROWSER_FRIENDLY_PATH_MAX];
    file_browser_friendly_path(browser, friendly, sizeof(friendly));
    snprintf(size, sizeof(size), "%s", TR("Unknown"));
    if (details.size_known) ui_format_file_size((uint64_t)details.size, size, sizeof(size));
    snprintf(modified, sizeof(modified), "%s", TR("Unknown"));
    time_t seconds = (time_t)details.mtime;
    struct tm date;
    if (details.mtime_known && localtime_r(&seconds, &date))
        strftime(modified, sizeof(modified), "%Y-%m-%d %H:%M", &date);
    int n = snprintf(text, sizeof(text), "%s\n\n%s\n%s", details.name,
                     TR("Location"), friendly);
    if (!details.is_dir && n > 0 && (size_t)n < sizeof(text))
        n += snprintf(text + n, sizeof(text) - (size_t)n, "\n\n%s\n%s", TR("Size"), size);
    if (n > 0 && (size_t)n < sizeof(text))
        snprintf(text + n, sizeof(text) - (size_t)n, "\n\n%s\n%s", TR("Modified"), modified);
    gui_popup_teardown(&details_popup);
    lv_obj_t * title, * body;
    build_titled_popup(&details_popup, details_close_cb, &title, &body);
    lv_label_set_text(title, TR("Details"));
    lv_label_set_text(body, text);
    lv_obj_set_style_text_align(body, LV_TEXT_ALIGN_LEFT, 0);
    add_popup_action_row(details_popup.popup, TR("Done"), accent_lv_color(), details_close_cb, NULL);
    popup_body_fit_content(details_popup.popup, body);
    gui_popup_show(&details_popup);
}

static void new_folder_cb(void) {
    show_text_entry(TR("New folder"), "", false, false, new_folder_done_cb, NULL);
}

static void find_done_cb(const char * text, void * user_data) {
    (void)user_data;
    if (browser && text[0]) file_browser_find(browser, text);
}

/* ---- Header menu ---- */

enum menu_action {
    MENU_PASTE, MENU_SELECT, MENU_NEW_FOLDER, MENU_TOGGLE_HIDDEN,
    MENU_COPY, MENU_MOVE, MENU_RENAME, MENU_DELETE, MENU_SELECT_ALL, MENU_FIND, MENU_NEXT_MATCH, MENU_FOLDER_ACTIONS, MENU_DETAILS, MENU_DONE, MENU_CANCEL,
};

static void run_menu_action(enum menu_action action) {
    switch (action) {
        case MENU_PASTE: ask_paste(); break;
        case MENU_SELECT:
            file_browser_set_selecting(browser, true);
            if (!file_browser_is_selecting(browser)) show_info_toast(TR("Nothing to select here"));
            break;
        case MENU_NEW_FOLDER: new_folder_cb(); break;
        case MENU_TOGGLE_HIDDEN: file_browser_set_show_hidden(browser, !file_browser_shows_hidden(browser)); break;
        case MENU_COPY: copy_or_move_selection(FILE_OP_COPY); break;
        case MENU_MOVE:
            if (selection_has_player_folder()) ask_confirm(true, true);
            else copy_or_move_selection(FILE_OP_MOVE);
            break;
        case MENU_RENAME: ask_rename(); break;
        case MENU_DELETE: ask_confirm(false, selection_has_player_folder()); break;
        case MENU_SELECT_ALL: file_browser_select_all(browser); break;
        case MENU_FIND: show_text_entry(TR("Find"), "", false, false, find_done_cb, NULL); break;
        case MENU_NEXT_MATCH: file_browser_find(browser, NULL); break;
        case MENU_FOLDER_ACTIONS: gui_folder_actions_open_menu_for_screen(file_browser_current_dir(browser), screen); break;
        case MENU_DETAILS: show_details(); break;
        case MENU_DONE: file_browser_set_selecting(browser, false); break;
        case MENU_CANCEL: break;
    }
}

/* Action of each menu row, by row position (build_menu_popup() gives every
 * row the same callback data). */
#define MENU_MAX_ROWS 16
static enum menu_action menu_actions[MENU_MAX_ROWS];

static void menu_row_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    uint32_t row = lv_obj_get_index(lv_event_get_current_target_obj(e));
    gui_popup_hide(&menu_popup);
    if (row < MENU_MAX_ROWS) run_menu_action(menu_actions[row]);
}

static void menu_backdrop_cb(lv_event_t * e) {
    (void) e;
    gui_popup_hide(&menu_popup);
}

static void add_menu_row(menu_popup_row_t * rows, int * count, const char * label, enum menu_action action) {
    rows[*count] = (menu_popup_row_t) {
        .label = label, .cb = menu_row_cb,
        .destructive = action == MENU_DELETE, .cancel = action == MENU_CANCEL,
        .checkable = action == MENU_TOGGLE_HIDDEN,
        .checked = action == MENU_TOGGLE_HIDDEN && file_browser_shows_hidden(browser),
        .group_start = *count > 0 && (action == MENU_DELETE || action == MENU_SELECT_ALL ||
                                    action == MENU_CANCEL),
    };
    menu_actions[(*count)++] = action;
}

/* The rows depend on the current state, so the menu is rebuilt each time. */
static void menu_button_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED || progress_timer) return;
    static char paste_label[96];
    menu_popup_row_t rows[MENU_MAX_ROWS];
    int count = 0;
    if (file_browser_is_selecting(browser)) {
        unsigned selected = file_browser_selected_count(browser);
        if (selected) {
            add_menu_row(rows, &count, TR("Copy"), MENU_COPY);
            add_menu_row(rows, &count, TR("Move"), MENU_MOVE);
            if (selected == 1) {
                add_menu_row(rows, &count, TR("Rename"), MENU_RENAME);
                add_menu_row(rows, &count, TR("Details"), MENU_DETAILS);
            }
            add_menu_row(rows, &count, TR("Delete"), MENU_DELETE);
        }
        add_menu_row(rows, &count, TR("Select all"), MENU_SELECT_ALL);
        add_menu_row(rows, &count, TR("Done"), MENU_DONE);
    } else if (file_browser_at_storage_list(browser)) {
        /* Storages are not files: nothing to paste into, select or create. */
        add_menu_row(rows, &count, TR("Hidden files"),
                     MENU_TOGGLE_HIDDEN);
    } else {
        if (clipboard_count) {
            snprintf(paste_label, sizeof(paste_label),
                     TR_N("Paste %d item here", "Paste %d items here", clipboard_count), clipboard_count);
            add_menu_row(rows, &count, paste_label, MENU_PASTE);
        }
        add_menu_row(rows, &count, TR("Find"), MENU_FIND);
        if (file_browser_has_find(browser)) add_menu_row(rows, &count, TR("Next match"), MENU_NEXT_MATCH);
        add_menu_row(rows, &count, TR("Folder actions"), MENU_FOLDER_ACTIONS);
        add_menu_row(rows, &count, TR("Select"), MENU_SELECT);
        add_menu_row(rows, &count, TR("New folder"), MENU_NEW_FOLDER);
        add_menu_row(rows, &count, TR("Hidden files"),
                     MENU_TOGGLE_HIDDEN);
    }
    add_menu_row(rows, &count, TR("Cancel"), MENU_CANCEL);
    gui_popup_teardown(&menu_popup);
    menu_popup.popup = build_menu_popup(rows, count, menu_backdrop_cb, &menu_popup.backdrop);
    gui_popup_show(&menu_popup);
}

/* Enlarge only the vertical target: Back and More keep their full hitboxes. */
static void selection_title_hit_cb(lv_event_t * e) {
    lv_hit_test_info_t * hit = lv_event_get_hit_test_info(e);
    lv_area_t area;
    lv_obj_get_coords(lv_event_get_current_target_obj(e), &area);
    if (hit && (!browser || !file_browser_selected_count(browser) ||
                hit->point->x < area.x1 || hit->point->x > area.x2)) hit->res = false;
}

static void selection_title_cb(lv_event_t * e) {
    if (browser && file_browser_selected_count(browser)) menu_button_cb(e);
}

/* ---- Screen ---- */

/* Share back-swipe behavior: dismiss the page picker or selection mode,
 * then step up a folder, and leave File Manager at its root. */
static void back_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    if (!file_browser_go_up_for_screen(screen)) nav_pop();
}

static void screen_delete_cb(lv_event_t * e) {
    (void) e;
    screen = NULL;
    title_label = NULL;
    browser = NULL;
    clipboard_strip = clipboard_label = clipboard_paste = NULL;
}

static void build_screen(void) {
    screen = lv_obj_create(NULL);
    lv_obj_add_style(screen, &style_theme_screen_bg, 0);
    lv_obj_add_event_cb(screen, screen_delete_cb, LV_EVENT_DELETE, NULL);
    lv_obj_add_event_cb(screen, gui_folder_actions_menu_screen_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
    title_label = build_screen_header(screen, TR("File manager"), back_cb, asset_path("navigation/more.png"),
                                      menu_button_cb);
    lv_obj_add_flag(title_label, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_ADV_HITTEST);
    lv_obj_add_event_cb(title_label, selection_title_hit_cb, LV_EVENT_HIT_TEST, NULL);
    lv_obj_add_event_cb(title_label, selection_title_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_set_ext_click_area(title_label, LV_MAX(BOARD_SCALE_PX(4),
        (BOARD_MIN_TOUCH_PX - lv_font_get_line_height(gui_theme_font(GUI_FONT_ROLE_ROW))) / 2));
    const file_browser_options_t options = {
        .on_select = on_file_browser_selected,
        .on_cue_select = on_cue_file_selected,
        .on_index_select = on_file_browser_index_selected,
        .on_open_other = open_other_cb,
        .on_selection = selection_changed_cb,
        .on_new_folder = new_folder_cb,
        .storage_roots = true,
        .on_storage_list = clipboard_storage_cb,
    };
    browser = file_browser_create(screen, FILE_MANAGER_ROOT, &options);
    update_clipboard_strip();
    finalize_screen_navigation(screen);
}

bool gui_file_manager_open(const char * folder) {
    if (!screen) build_screen();
    /* Under another screen, pushing it again would put it on the stack twice. */
    bool covered = lv_screen_active() != screen && gui_navigation_contains(screen);
    if (!browser || covered || (folder && !file_browser_open_dir(browser, folder))) return false;
    if (lv_screen_active() != screen) nav_push(screen);
    /* An operation outlives a UI reload; bring its progress back. */
    file_op_status_t status;
    file_op_get_status(&status);
    if (status.running && status.id == own_op_id && !progress_timer) show_progress();
    return true;
}

void gui_file_manager_tile_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    gui_file_manager_open(NULL);
}

void gui_file_manager_teardown(void) {
    gui_image_view_teardown();
    if (progress_timer) {
        lv_timer_delete(progress_timer);
        progress_timer = NULL;
    }
    gui_popup_teardown(&menu_popup);
    gui_popup_teardown(&confirm_popup);
    gui_popup_teardown(&details_popup);
    gui_popup_teardown(&progress_popup);
    gui_popup_teardown(&paste_popup);
    confirm_title = confirm_body = confirm_label = NULL;
    progress_body = NULL;
    if (screen) lv_obj_delete(screen);
}

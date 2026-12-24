/* Saved equalizer profiles: the list, and saving, renaming and deleting. */
#include "gui_equalizer_internal.h"
#include "../../application/gui.h" /* Legacy declaration of basename_of(). */
#include "../../text/rendering/gui_text_input.h"
#include "../../text/i18n/i18n.h"
#include "../../assets/assets.h"
#include "../../../audio/effects/peq.h"
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PEQ_PROFILES_DIR MUSIC_ROOT_DIR "/PEQ_Profiles"
/* ---- PEQ named profiles (save/load to/from the SD card) ----
 *
 * peq.c's own peq_load()/peq_save() always target one fixed, always-current
 * file (loaded at startup, saved on every change) -- these profiles are a
 * separate, explicit "keep this exact setup around under a name" action,
 * living in their own SD card folder rather than mixed in with music. */
static lv_obj_t * eq_profiles_list;
static char ** eq_profile_paths = NULL;
static int eq_profile_count = 0;
static bool eq_profiles_edit_mode = false;
/* When true, populate_eq_profiles_screen() wires rows to overwrite the
 * tapped profile with the CURRENT PEQ values instead of loading it --
 * entered only via the Save flow's "Replace Existing" choice (see
 * eq_open_save_choice_popup()), never a standalone navigation target. */
static bool eq_profiles_replace_mode = false;
static char eq_profile_pending_path[512];

void eq_profiles_free_paths(void) {
    for (int i = 0; i < eq_profile_count; i++) free(eq_profile_paths[i]);
    free(eq_profile_paths);
    eq_profile_paths = NULL;
    eq_profile_count = 0;
}

static bool eq_profile_name_is_valid(const char * text) {
    if (!text || text[0] == '\0') return false;
    if (strchr(text, '/') || strchr(text, '\\')) return false;
    return true;
}

static void eq_profile_path_from_name(char * out, size_t out_size, const char * name) {
    snprintf(out, out_size, "%s/%s.peq", PEQ_PROFILES_DIR, name);
}

static bool eq_save_named_profile(const char * name) {
    if (!eq_profile_name_is_valid(name)) {
        show_error_toast(TR("Invalid profile name"));
        return false;
    }
    mkdir(PEQ_PROFILES_DIR, 0755);
    char path[512];
    eq_profile_path_from_name(path, sizeof(path), name);
    if (!peq_save_to_path(path)) {
        show_error_toast(TR("Failed to save profile"));
        return false;
    }
    snprintf(eq_current_profile_name, sizeof(eq_current_profile_name), "%s", name);
    eq_refresh_all_widgets();
    show_info_toast(TR("Profile saved"));
    return true;
}

static void eq_profile_row_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    const char * path = (const char *) lv_event_get_user_data(e);
    if (!peq_load_from_path(path)) {
        show_error_toast(TR("Failed to load profile"));
        return;
    }
    eq_set_current_profile_from_path(path);
    eq_refresh_all_widgets();
    peq_save();
    nav_pop();
    show_info_toast(TR("Profile loaded"));
}

/* Replace-mode row tap: overwrites the tapped profile's file with the
 * CURRENT PEQ values (the opposite direction of eq_profile_row_cb's load) --
 * only reachable via the Save flow's "Replace Existing" choice, so tapping a
 * row here is already the user's one deliberate confirming action, same as
 * a normal in-place Save never asking again.
 * Writes to `path` directly (already a real, scanned, existing file -- no
 * need to re-validate a name or reconstruct it via eq_profile_path_from_name())
 * and only commits eq_current_profile_name/leaves the screen on success --
 * committing identity before the write could succeed would leave a FAILED
 * overwrite (SD full, unmount mid-write) pointing the next in-place Save at
 * the tapped file instead of whatever was actually current before this tap. */
static void eq_profile_replace_row_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    const char * path = (const char *) lv_event_get_user_data(e);
    if (!peq_save_to_path(path)) {
        show_error_toast(TR("Failed to save profile"));
        return;
    }
    eq_set_current_profile_from_path(path);
    eq_refresh_all_widgets();
    show_info_toast(TR("Profile saved"));
    nav_pop();
}

static void hide_eq_profile_delete_popup(void) {
    gui_popup_hide(&eq_profile_delete_popup);
}

static void eq_profile_delete_popup_backdrop_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    hide_eq_profile_delete_popup();
}

static void eq_profile_delete_cancel_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    hide_eq_profile_delete_popup();
}

static void populate_eq_profiles_screen(void);

static void eq_profile_delete_confirm_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    hide_eq_profile_delete_popup();
    if (eq_profile_pending_path[0] == '\0') return;
    if (unlink(eq_profile_pending_path) != 0) {
        show_error_toast(TR("Failed to delete profile"));
        return;
    }
    char stem[256];
    snprintf(stem, sizeof(stem), "%s", eq_current_profile_name);
    eq_set_current_profile_from_path(eq_profile_pending_path);
    if (strcmp(eq_current_profile_name, stem) == 0) eq_current_profile_name[0] = '\0';
    else snprintf(eq_current_profile_name, sizeof(eq_current_profile_name), "%s", stem);
    eq_profile_pending_path[0] = '\0';
    populate_eq_profiles_screen();
    eq_refresh_all_widgets();
    show_info_toast(TR("Profile deleted"));
}

static void eq_profile_delete_row_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    const char * path = (const char *) lv_event_get_user_data(e);
    snprintf(eq_profile_pending_path, sizeof(eq_profile_pending_path), "%s", path);
    gui_popup_show(&eq_profile_delete_popup);
}

static void eq_profile_rename_done_cb(const char * text, void * user_data) {
    const char * old_path = (const char *) user_data;
    if (!eq_profile_name_is_valid(text)) {
        show_error_toast(TR("Invalid profile name"));
        return;
    }
    char new_path[512];
    eq_profile_path_from_name(new_path, sizeof(new_path), text);
    if (strcmp(old_path, new_path) == 0) return;
    if (rename(old_path, new_path) != 0) {
        show_error_toast(TR("Failed to rename profile"));
        return;
    }
    char previous[256];
    snprintf(previous, sizeof(previous), "%s", eq_current_profile_name);
    eq_set_current_profile_from_path(old_path);
    if (strcmp(eq_current_profile_name, previous) == 0)
        snprintf(eq_current_profile_name, sizeof(eq_current_profile_name), "%s", text);
    else
        snprintf(eq_current_profile_name, sizeof(eq_current_profile_name), "%s", previous);
    populate_eq_profiles_screen();
    eq_refresh_all_widgets();
    show_info_toast(TR("Profile renamed"));
}

static void eq_profile_rename_row_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    const char * path = (const char *) lv_event_get_user_data(e);
    char display[256];
    snprintf(display, sizeof(display), "%s", basename_of(path));
    char * dot = strrchr(display, '.');
    if (dot && strcmp(dot, ".peq") == 0) *dot = '\0';
    show_text_entry(TR("Rename profile"), display, false, false, eq_profile_rename_done_cb, (void *) path);
}

static void populate_eq_profiles_screen(void) {
    lv_obj_clean(eq_profiles_list);
    eq_profiles_free_paths();

    if (eq_profiles_title_label)
        lv_label_set_text(eq_profiles_title_label, eq_profiles_replace_mode ? TR("Replace profile") : TR("Profiles"));
    if (eq_profiles_edit_btn) {
        lv_label_set_text(eq_profiles_edit_btn, eq_profiles_edit_mode ? TR("Done") : TR("Edit"));
        /* Rename/delete don't make sense mid-replace -- hide the entry point
         * entirely rather than let a mode switch there leave replace_mode
         * armed underneath a "Done" tap that returns to it unexpectedly. */
        if (eq_profiles_replace_mode) lv_obj_add_flag(eq_profiles_edit_btn, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_remove_flag(eq_profiles_edit_btn, LV_OBJ_FLAG_HIDDEN);
    }

    if (!peq_scan_profiles(PEQ_PROFILES_DIR, &eq_profile_paths, &eq_profile_count)) {
        lv_obj_t * label = lv_label_create(eq_profiles_list);
        lv_label_set_text(label, TR("No saved profiles"));
        lv_obj_add_style(label, &style_theme_text_muted, 0);
        lv_obj_set_style_pad_left(label, GUI_TEXT_INSET, 0);
        /* Preserve the default 16 px primary face and add multilingual fallback.
         * Constrain long translations to the list content width. */
        lv_obj_set_style_text_font(label, fallback_font_fixed(16), 0);
        lv_obj_set_width(label, LV_PCT(100));
        lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
        if (!eq_profiles_edit_mode && !eq_profiles_replace_mode &&
            eq_profiles_download_available())
            add_pill_chevron_row(eq_profiles_list, TR("Download profiles"), eq_profiles_download_cb);
        return;
    }

    for (int i = 0; i < eq_profile_count; i++) {
        lv_obj_t * row = lv_obj_create(eq_profiles_list);
        lv_obj_set_size(row, LIST_ROW_WIDTH, ui_list_row_height());
        lv_obj_add_style(row, &native_row_min_style, 0);
        lv_obj_set_style_radius(row, LIST_ROW_RADIUS, 0);
        lv_obj_add_style(row, &pill_row_bg_style, 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        char display[256], stem[256];
        snprintf(stem, sizeof(stem), "%s", basename_of(eq_profile_paths[i]));
        char * dot = strrchr(stem, '.');
        if (dot) *dot = '\0';
        eq_profile_display_name(stem, display, sizeof(display));

        lv_obj_t * label = lv_label_create(row);
        lv_label_set_text(label, display);
        lv_obj_add_style(label, &style_theme_text_primary, 0);
        lv_obj_set_style_text_font(label, gui_theme_font(GUI_FONT_ROLE_ROW), 0);
        const int32_t name_w = LIST_ROW_WIDTH - LIST_ROW_LABEL_INSET - BOARD_SCALE_PX(64);
        lv_obj_set_width(label, name_w);
        const bool tall = ui_row_fit_label(row, label, gui_theme_font(GUI_FONT_ROLE_ROW),
                                           LIST_ROW_WIDTH, LIST_ROW_LABEL_INSET, name_w);

        if (eq_profiles_edit_mode) {
            lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(row, eq_profile_rename_row_cb, LV_EVENT_CLICKED, eq_profile_paths[i]);
            lv_obj_t * delete_icon = lv_image_create(row);
            if (tall) lv_obj_add_flag(delete_icon, LV_OBJ_FLAG_FLOATING);
            lv_image_set_src(delete_icon, asset_path("touch_list/del.png"));
#if defined(BOARD_TEMPOTEC_V1)
            lv_obj_set_size(delete_icon, BOARD_SCALE_PX(34), BOARD_SCALE_PX(34));
            lv_image_set_inner_align(delete_icon, LV_IMAGE_ALIGN_CONTAIN);
            lv_obj_align(delete_icon, LV_ALIGN_RIGHT_MID, -BOARD_SCALE_PX(20), 0);
            lv_obj_set_ext_click_area(delete_icon, (BOARD_MIN_TOUCH_PX - BOARD_SCALE_PX(34) + 1) / 2);
#else
            lv_obj_align(delete_icon, LV_ALIGN_RIGHT_MID, -20, 0);
#endif
            lv_obj_add_flag(delete_icon, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(delete_icon, eq_profile_delete_row_cb, LV_EVENT_CLICKED, eq_profile_paths[i]);
        } else if (eq_profiles_replace_mode) {
            lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(row, eq_profile_replace_row_cb, LV_EVENT_CLICKED, eq_profile_paths[i]);
        } else {
            lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(row, eq_profile_row_cb, LV_EVENT_CLICKED, eq_profile_paths[i]);
        }
    }
    if (!eq_profiles_edit_mode && !eq_profiles_replace_mode &&
        eq_profiles_download_available())
        add_pill_chevron_row(eq_profiles_list, TR("Download profiles"), eq_profiles_download_cb);
}

/* Catches every way this screen can be left (back button, back-swipe, Home
 * swipe) -- not just eq_profile_replace_row_cb's own success-path nav_pop()
 * -- so replace mode can never stay armed into a later, unrelated visit to
 * this same screen via "Load Profile". */
static void eq_profiles_screen_unloaded_cb(lv_event_t * e) {
    (void) e;
    eq_profiles_replace_mode = false;
}

static void eq_profiles_screen_loaded_cb(lv_event_t * e) {
    (void) e;
    if (!eq_profiles_edit_mode && !eq_profiles_replace_mode) populate_eq_profiles_screen();
}

static void eq_profiles_edit_btn_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    eq_profiles_edit_mode = !eq_profiles_edit_mode;
    populate_eq_profiles_screen();
}

void eq_build_profile_delete_popup(void) {
    eq_profile_delete_popup.popup = build_confirm_popup(TR("Delete this profile?"), LV_LABEL_LONG_WRAP, NULL, NULL, TR("Delete"),
                                                         lv_color_hex(GUI_BREEZE_NEGATIVE), eq_profile_delete_confirm_cb, NULL,
                                                         TR("Cancel"), accent_lv_color(), eq_profile_delete_cancel_cb, NULL,
                                                         eq_profile_delete_popup_backdrop_cb, &eq_profile_delete_popup.backdrop);
}

lv_obj_t * eq_build_profiles_screen(void) {
    lv_obj_t * scr = build_subsonic_list_screen(TR("Profiles"), &eq_profiles_title_label, &eq_profiles_list);
    lv_obj_add_event_cb(scr, eq_profiles_screen_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
    lv_obj_add_event_cb(scr, eq_profiles_screen_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
    eq_profiles_edit_btn = lv_label_create(scr);
    lv_label_set_text(eq_profiles_edit_btn, TR("Edit"));
    lv_obj_add_style(eq_profiles_edit_btn, gui_theme_accent_style(), 0);
    lv_obj_set_ext_click_area(eq_profiles_edit_btn, BOARD_SCALE_PX(16));
    lv_obj_set_style_text_font(eq_profiles_edit_btn, gui_theme_font(GUI_FONT_ROLE_BODY), 0);
    align_screen_header_action(eq_profiles_edit_btn, 20);
    lv_obj_add_flag(eq_profiles_edit_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(eq_profiles_edit_btn, eq_profiles_edit_btn_cb, LV_EVENT_CLICKED, NULL);
    if (eq_profiles_title_label) reserve_title_width_before(eq_profiles_title_label, eq_profiles_edit_btn);
    return scr;
}

void eq_load_profile_btn_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    eq_profiles_edit_mode = false;
    eq_profiles_replace_mode = false;
    populate_eq_profiles_screen();
    nav_push(eq_profiles_screen);
}

/* Entered only from the Save flow's "Replace Existing" choice -- see
 * eq_open_save_choice_popup(). */
static void eq_open_profiles_for_replace(void) {
    eq_profiles_edit_mode = false;
    eq_profiles_replace_mode = true;
    populate_eq_profiles_screen();
    nav_push(eq_profiles_screen);
}

static void eq_save_profile_name_done_cb(const char * text, void * user_data) {
    (void) user_data;
    eq_save_named_profile(text);
}

/* New Profile can reuse the loaded profile name. */
gui_popup_t eq_save_choice_popup;
static bool eq_save_choice_prefill_current = false;

static void eq_hide_save_choice_popup(void) {
    gui_popup_hide(&eq_save_choice_popup);
}

static void eq_save_choice_backdrop_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    eq_hide_save_choice_popup();
}

static void eq_save_choice_new_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    eq_hide_save_choice_popup();
    const char * prefill = eq_save_choice_prefill_current ? eq_current_profile_name : "";
    const char * title = eq_save_choice_prefill_current ? TR("Save profile as") : TR("Profile name");
    show_text_entry(title, prefill, false, false, eq_save_profile_name_done_cb, NULL);
}

static void eq_save_choice_replace_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    eq_hide_save_choice_popup();
    eq_open_profiles_for_replace();
}

void eq_build_save_choice_popup(void) {
    eq_save_choice_popup.popup = build_confirm_popup(
        TR("Save profile"), LV_LABEL_LONG_WRAP, NULL,
        TR("Save as a new profile, or replace one that already exists?"),
        TR("Replace existing"), lv_color_hex(GUI_BREEZE_NEGATIVE), eq_save_choice_replace_cb, NULL,
        TR("New profile"), accent_lv_color(), eq_save_choice_new_cb, NULL,
        eq_save_choice_backdrop_cb, &eq_save_choice_popup.backdrop);
}

/* Shows the choice popup when there's at least one existing profile to
 * offer replacing; otherwise (first-ever save) goes straight to the same
 * text-entry a plain "New Profile" choice would have opened, since there's
 * nothing yet to replace. */
static void eq_open_save_choice_popup(bool prefill_current_name) {
    char ** existing_paths = NULL;
    int existing_count = 0;
    bool have_existing = peq_scan_profiles(PEQ_PROFILES_DIR, &existing_paths, &existing_count) && existing_count > 0;
    for (int i = 0; i < existing_count; i++) free(existing_paths[i]);
    free(existing_paths);

    if (!have_existing && !prefill_current_name) {
        const char * prefill = prefill_current_name ? eq_current_profile_name : "";
        const char * title = prefill_current_name ? TR("Save profile as") : TR("Profile name");
        show_text_entry(title, prefill, false, false, eq_save_profile_name_done_cb, NULL);
        return;
    }

    eq_save_choice_prefill_current = prefill_current_name;
    gui_popup_show(&eq_save_choice_popup);
}

void eq_save_profile_btn_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    eq_open_save_choice_popup(eq_current_profile_name[0] != '\0');
}

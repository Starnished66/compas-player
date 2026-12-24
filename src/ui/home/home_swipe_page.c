#include "home_swipe_page.h"
#include "../library/browse/gui_library.h"
#include "../network/gui_network.h"
#include "../player/screen/gui_queue.h"
#include "../settings/gui_settings.h"
#include "../shell/gui_navigation.h"
#include "../library/collections/gui_books.h"
#include "../text/i18n/i18n.h"
#include "../../core/persistence/settings.h"
#include "../../core/themes/ui_customization.h"
#include "../../plugins/manager/plugin_manager.h"
#include <stdio.h>
#include <string.h>

static void open_books(void) { nav_push(gui_books_get_screen()); }

/* The Music menu's entries follow these, then the plugins. */
static const struct {
    const char * key;
    const char * label;
    void (*open)(void);
} native_pages[] = {
    { "none", N_("Disabled"), NULL },
    { HOME_SWIPE_PAGE_DEFAULT, N_("Queue"), open_queue_screen },
    { "books", N_("Books"), open_books },
    { "equalizer", N_("Equalizer"), gui_settings_open_eq },
    { "sleep_timer", N_("Sleep timer"), gui_settings_open_sleep_timer },
    { "bluetooth", N_("Bluetooth"), open_bluetooth_screen },
    { "wifi", N_("Wi-Fi"), open_wifi_screen },
};
enum {
    DEFAULT_INDEX = 1,
    FIRST_MUSIC = sizeof(native_pages) / sizeof(native_pages[0]),
    FIRST_PLUGIN = FIRST_MUSIC + UI_MUSIC_COUNT,
};

int home_swipe_page_count(void) {
    return FIRST_PLUGIN + plugin_manager_get_page_count();
}

bool home_swipe_page_at(int index, home_swipe_page_t * out) {
    if (index < 0 || index >= home_swipe_page_count()) return false;
    if (index >= FIRST_PLUGIN) {
        const char * id;
        if (!plugin_manager_get_page(index - FIRST_PLUGIN, &id, &out->label)) return false;
        return snprintf(out->key, sizeof(out->key), "plugin:%s", id) < (int) sizeof(out->key);
    }
    const char * key;
    if (index >= FIRST_MUSIC) {
        int id = index - FIRST_MUSIC;
        if (!ui_order_available(UI_ORDER_MUSIC, id)) return false;
        key = ui_order_key(UI_ORDER_MUSIC, id);
        out->label = TR(ui_order_label(UI_ORDER_MUSIC, id));
    } else {
        key = native_pages[index].key;
        out->label = TR(native_pages[index].label);
    }
    snprintf(out->key, sizeof(out->key), "%s", key);
    return true;
}

static int find_page(const char * key) {
    home_swipe_page_t page;
    for (int i = 0; i < home_swipe_page_count(); i++)
        if (home_swipe_page_at(i, &page) && strcmp(page.key, key) == 0) return i;
    return -1;
}

int home_swipe_page_selected(void) {
    int index = find_page(current_settings.home_swipe_page);
    return index >= 0 ? index : DEFAULT_INDEX;
}

bool home_swipe_page_select(const char * key) {
    if (find_page(key) < 0) return false;
    snprintf(current_settings.home_swipe_page, sizeof(current_settings.home_swipe_page), "%s", key);
    settings_save_async(&current_settings);
    return true;
}

void home_swipe_page_open(void) {
    int index = home_swipe_page_selected();
    if (index >= FIRST_PLUGIN) plugin_manager_open_page(index - FIRST_PLUGIN);
    else if (index >= FIRST_MUSIC) gui_library_open_music_page(index - FIRST_MUSIC);
    else if (native_pages[index].open) native_pages[index].open();
}

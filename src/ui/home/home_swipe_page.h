#ifndef HOME_SWIPE_PAGE_H
#define HOME_SWIPE_PAGE_H

#include <stdbool.h>

/* The page a left-to-right swipe on Home opens, saved in
 * current_settings.home_swipe_page: "none", a native page, or "plugin:<id>"
 * for a plugin's own page. A page that is gone (its plugin was removed) opens
 * the queue. */
#define HOME_SWIPE_PAGE_DEFAULT "queue"

typedef struct {
    char key[80];
    const char * label; /* translated */
} home_swipe_page_t;

/* The pages to choose from. home_swipe_page_at() is false for one that is not
 * offered now. */
int home_swipe_page_count(void);
bool home_swipe_page_at(int index, home_swipe_page_t * out);

int home_swipe_page_selected(void);
/* Saves the choice; false when no such page is offered. */
bool home_swipe_page_select(const char * key);
void home_swipe_page_open(void);

#endif

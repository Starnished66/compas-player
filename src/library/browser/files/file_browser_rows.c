/* What the rows of the file browser show. */
#include "file_browser_internal.h"
#include "../../../ui/assets/assets.h"
#include "file_browser_index_internal.h"
#include "../../../ui/library/library_thumbnails.h"
#include "../../../ui/widgets/lists/lv_idempotent.h"
#include "../../../ui/text/rendering/ui_label_text.h"
#include <ctype.h>

void file_browser_retain_provider(void *ctx) {
    file_browser_index_t *index = ctx;
    atomic_fetch_add(&index->refs, 1);
}

void file_browser_release_provider(void *ctx) { file_browser_index_close(ctx); }

#ifndef FILE_BROWSER_NO_ROW_ICONS
/* The covers of one page: its playable files are looked up in the library together. */
typedef struct {
    char (*paths)[sizeof(((song_row_t *) 0)->path)];
    const char **path_ptrs;
    int *rows;
    song_row_t *found;
    int count;
} cover_batch_t;

static void cover_batch_close(cover_batch_t *batch) {
    free(batch->paths); free(batch->path_ptrs); free(batch->rows); free(batch->found);
    *batch = (cover_batch_t) {0};
}

static bool cover_batch_open(cover_batch_t *batch, int capacity) {
    *batch = (cover_batch_t) {0};
    batch->paths = calloc((size_t)capacity, sizeof(*batch->paths));
    batch->path_ptrs = calloc((size_t)capacity, sizeof(*batch->path_ptrs));
    batch->rows = calloc((size_t)capacity, sizeof(*batch->rows));
    batch->found = calloc((size_t)capacity, sizeof(*batch->found));
    if (batch->paths && batch->path_ptrs && batch->rows && batch->found) return true;
    cover_batch_close(batch);
    return false;
}

static void cover_batch_add(cover_batch_t *batch, int row, const char *directory, const char *name) {
    char *path = batch->paths[batch->count];
    if (snprintf(path, sizeof(batch->paths[0]), "%s/%s", directory, name) >= (int)sizeof(batch->paths[0])) return;
    batch->path_ptrs[batch->count] = path;
    batch->rows[batch->count++] = row;
}

/* A library file takes its song's cover key and the song id as the row identity, so the cover is
 * shared with the library lists. Any other file is keyed by its folder like an untagged song, and
 * its identity is negative (its own position), which tells the decorator it has no song id. */
static void cover_batch_apply(cover_batch_t *batch, int offset, compact_list_page_row_t rows[]) {
    if (!batch->count) return;
    /* Never wait for a scan: a busy database leaves every file keyed by its folder. */
    (void)metadata_db_try_get_songs_by_paths(batch->path_ptrs, batch->count, batch->found);
    for (int i = 0; i < batch->count; i++) {
        compact_list_page_row_t *row = &rows[batch->rows[i]];
        if (batch->found[i].id > 0) {
            row->identity = batch->found[i].id;
            row->artwork_key = song_album_thumbnail_key(&batch->found[i]);
            continue;
        }
        song_row_t file = { .id = 0 };
        snprintf(file.path, sizeof(file.path), "%s", batch->path_ptrs[i]);
        row->identity = -(int64_t)(offset + batch->rows[i]) - 1;
        row->artwork_key = song_album_thumbnail_key(&file);
    }
}
#endif

int file_browser_fetch_rows(void *ctx, int offset, int count, compact_list_page_row_t rows[]) {
    const file_browser_index_t *index = ctx;
    int n = 0;
#ifndef FILE_BROWSER_NO_ROW_ICONS
    cover_batch_t covers;
    bool covering = cover_batch_open(&covers, count);
#endif
    for (; n < count; n++) {
        dir_entry_t entry;
        if (!file_index_entry_at(index, (unsigned)(offset + n), &entry)) break;
        compact_list_page_row_t *row = &rows[n];
        snprintf(row->label, sizeof(row->label), "%s", entry.name);
        /* A filename's control characters must not become a subtitle. Details
         * and all file operations still use the unmodified index name. */
        for (char *c = row->label; *c; c++)
            if (*c == '\n' || *c == '\r' || *c == '\t') *c = ' ';
        row->identity = offset + n;
        row->aux_key = entry.is_dir ? 1 : (entry.is_playlist || entry.is_cue) ? 2 : entry.is_other ? 3 : 4;
#ifndef FILE_BROWSER_NO_ROW_ICONS
        if (covering && row->aux_key == 4) cover_batch_add(&covers, n, index->directory, entry.name);
#endif
        if (!entry.is_dir) {
            char extension[256] = "", size[64] = "";
            const char *dot = strrchr(entry.name, '.');
            if (dot) {
                size_t i = 0;
                for (dot++; *dot && i + 1 < sizeof(extension); dot++)
                    extension[i++] = (char)toupper((unsigned char)*dot);
                extension[i] = '\0';
            }
            if (entry.size_known) ui_format_file_size((uint64_t)entry.size, size, sizeof(size));
            snprintf(row->subtitle, sizeof(row->subtitle), "%.180s%s%.64s",
                     extension, extension[0] && size[0] ? " · " : "", size);
        }
    }
#ifndef FILE_BROWSER_NO_ROW_ICONS
    if (covering) {
        cover_batch_apply(&covers, offset, rows);
        cover_batch_close(&covers);
    }
#endif
    return n;
}

int file_browser_row_selection(int index, void *ctx) {
    file_browser_t *fb = ctx;
    if (!fb->selecting || index < 0) return -1;
    if (fb->callbacks.select_songs_only) {
        uint64_t kind;
        if (!compact_list_cached_aux_key(fb->list, index, &kind) || kind != 4) return -1;
    }
    return (int)file_browser_is_selected(fb, (unsigned)index);
}

#ifndef FILE_BROWSER_NO_ROW_ICONS
/* Resolve the handful of glyph assets once per theme, never per index row. */
static const char *entry_icon(file_browser_t *fb, unsigned kind) {
    lv_style_value_t text;
    lv_color_t color = lv_style_get_prop(&style_theme_text_primary, LV_STYLE_TEXT_COLOR, &text) ==
                       LV_STYLE_RES_FOUND ? text.color : lv_color_white();
    uint32_t epoch = assets_path_cache_epoch();
    if (!fb->icons_ready || fb->icon_epoch != epoch || !lv_color_eq(fb->icon_text, color)) {
        fb->icons[1] = file_browser_row_icon("touch_list/list_folder.png");
        fb->icons[2] = file_browser_row_icon("sub_back/btn_playlist.png");
        fb->icons[3] = LV_SYMBOL_FILE;
        char breeze[96];
        fb->icons[4] = breeze_row_icon("touch_list/list_song.png", breeze, sizeof(breeze))
            ? text_glyph_asset(breeze) : LV_SYMBOL_AUDIO;
        fb->icon_epoch = epoch;
        fb->icon_text = color;
        fb->icons_ready = true;
    }
    return kind < 5 ? fb->icons[kind] : NULL;
}
#endif

static void decorate_find_mark(const file_browser_t *fb, lv_obj_t *row, int index) {
    /* Decorators run again for every visible row whenever a cover lands: write only changes. */
    int32_t width = index == fb->find_mark_ordinal ? BOARD_SCALE_PX_MIN(2, 1) : 0;
    if (width) lv_obj_set_style_outline_color(row, accent_lv_color(), 0);
    if (!lv_idem_local_is(row, LV_STYLE_OUTLINE_WIDTH, width)) lv_obj_set_style_outline_width(row, width, 0);
}

#ifndef FILE_BROWSER_NO_ROW_ICONS
/* The file at a row, asked for only when its cover has to be decoded. */
static bool entry_path(void *ctx, int index, char *out, size_t size) {
    const file_browser_t *fb = ctx;
    return file_browser_index_path_at(fb->current_index, (unsigned)index, out, size);
}
#endif

void file_browser_decorate_row(lv_obj_t *list, lv_obj_t *row, lv_obj_t *image, int index,
                               int slot, int64_t identity, uint64_t artwork_key,
                               const char *artwork_name, void *ctx) {
    (void)slot; (void)artwork_name;
    file_browser_t *fb = ctx;
    compact_list_page_row_t cached;
    const char *src = NULL;
#ifndef FILE_BROWSER_NO_ROW_ICONS
    /* Only playable files carry a cover key; a negative identity is a file outside the library. */
    if (artwork_key) {
        library_thumbnails_decorate_file_row(list, row, image, index, identity > 0 ? identity : 0,
                                             artwork_key, entry_path, fb);
        decorate_find_mark(fb, row, index);
        return;
    }
    if (compact_list_copy_cached_row(list, index, &cached)) {
        src = entry_icon(fb, (unsigned)cached.aux_key);
    }
#else
    (void)cached; (void)identity; (void)artwork_key;
#endif
    lv_idem_image_set_src(image, src);
    if (src) {
        lv_idem_set_hidden(image, false);
        int32_t width = lv_image_get_src_width(image);
        bool symbol = lv_image_src_get_type(src) == LV_IMAGE_SRC_SYMBOL;
        /* LVGL draws symbols at font size. Center them in the same icon slot;
         * the decorator image's user data is its supported alignment offset. */
        /* Beside song covers, the icon sits centred in the cover column and the name lines up
         * with the song titles. */
        bool cover_column = fb->current_index && fb->current_index->playable_count > 0;
        int32_t shift = cover_column ? (BOARD_LIBRARY_THUMB_PX - LIST_ROW_ICON_SIZE) / 2 : 0;
        lv_obj_set_user_data(image, (void *)(intptr_t)((symbol ? (width - LIST_ROW_ICON_SIZE) / 2 : 0) - shift));
        if (width > 0) lv_idem_image_set_scale(image, symbol ? LV_SCALE_NONE :
            (uint32_t)LIST_ROW_ICON_SIZE * LV_SCALE_NONE / width);
        lv_idem_set_pad_left(row, cover_column ? BOARD_LIBRARY_THUMB_TEXT_X : LIST_ROW_LABEL_WITH_ICON_INSET);
    } else {
        lv_idem_set_hidden(image, true);
        lv_idem_set_pad_left(row, LIST_ROW_LABEL_INSET);
    }
    decorate_find_mark(fb, row, index);
}

#include "player_artwork_cache.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "../../../library/artwork/coordinator/artwork_priority.h"
#include "../../../library/artwork/coordinator/artwork_memory.h"
#include "../../../library/artwork/albumart/albumart.h"
#include "../../../library/artwork/support/library_player_art.h"
extern size_t system_get_mem_available_bytes(void);
static atomic_uint player_reflection_cache_epoch_value;

bool cover_file_id_same(const cover_file_id_t * a, const cover_file_id_t * b) {
    return a->valid && b->valid && a->dev == b->dev && a->ino == b->ino &&
           a->mtime_sec == b->mtime_sec && a->mtime_nsec == b->mtime_nsec &&
           a->ctime_sec == b->ctime_sec && a->ctime_nsec == b->ctime_nsec &&
           a->size == b->size;
}

static int player_cover_raster_edge = COVER_ART_WIDTH;

int player_cover_raster_px(void) { return player_cover_raster_edge; }

void player_cover_raster_set_card(int card_w, int card_h) {
    int edge = card_w > card_h ? card_w : card_h;
    if (edge < COVER_ART_WIDTH) edge = COVER_ART_WIDTH;
    if (edge > ALBUMART_PLAYER_CACHE_SIZE) edge = ALBUMART_PLAYER_CACHE_SIZE;
    /* Reflections are cached per file, not per source edge: drop them so a
     * re-decode at the new edge builds its reflection from the new raster. */
    if (edge != player_cover_raster_edge) player_reflection_cache_clear();
    player_cover_raster_edge = edge;
}

size_t player_raster_cache_memory_floor(void) {
    return artwork_reserve_bytes_for_priority(ARTWORK_PRIO_WARMER) + 1024u * 1024u;
}
unsigned int player_reflection_cache_epoch(void) {
    return atomic_load_explicit(&player_reflection_cache_epoch_value, memory_order_relaxed);
}

#define PLAYER_REFLECTION_CACHE_ENTRIES 1
typedef struct {
    bool valid;
    cover_file_id_t file;
    int width, height;
    int blur_radius, blur_passes, darken_num, darken_den;
    uint32_t tint_rgb;
    int tint_weight;
    uint32_t overlay_rgb;
    int overlay_weight;
    uint8_t * pixels;
} player_reflection_cache_entry_t;
static player_reflection_cache_entry_t player_reflection_cache[PLAYER_REFLECTION_CACHE_ENTRIES];
static unsigned player_reflection_cache_next;
static pthread_mutex_t player_reflection_cache_mutex = PTHREAD_MUTEX_INITIALIZER;
size_t player_reflection_bytes(void) {
    return (size_t) REFLECTION_WIDTH * BOARD_SCREEN_HEIGHT * 2;
}

void player_reflection_cache_clear(void) {
    pthread_mutex_lock(&player_reflection_cache_mutex);
    atomic_fetch_add_explicit(&player_reflection_cache_epoch_value, 1u, memory_order_relaxed);
    for (unsigned i = 0; i < PLAYER_REFLECTION_CACHE_ENTRIES; ++i) {
        free(player_reflection_cache[i].pixels);
        memset(&player_reflection_cache[i], 0, sizeof(player_reflection_cache[i]));
    }
    player_reflection_cache_next = 0;
    pthread_mutex_unlock(&player_reflection_cache_mutex);
}

uint8_t * player_reflection_cache_get(const cover_file_id_t * file,
                                              const player_frost_params_t * params) {
    if (!file || !file->valid) return NULL;
    pthread_mutex_lock(&player_reflection_cache_mutex);
    for (unsigned i = 0; i < PLAYER_REFLECTION_CACHE_ENTRIES; ++i) {
        player_reflection_cache_entry_t * entry = &player_reflection_cache[i];
        if (!entry->valid || !entry->pixels || !cover_file_id_same(&entry->file, file) ||
            entry->width != REFLECTION_WIDTH || entry->height != BOARD_SCREEN_HEIGHT ||
            entry->blur_radius != params->blur_radius || entry->blur_passes != params->blur_passes ||
            entry->darken_num != params->darken_num || entry->darken_den != params->darken_den ||
            entry->tint_rgb != params->tint_rgb || entry->tint_weight != params->tint_weight ||
            entry->overlay_rgb != params->overlay_rgb || entry->overlay_weight != params->overlay_weight)
            continue;
        uint8_t * pixels = entry->pixels;
        memset(entry, 0, sizeof(*entry));
        pthread_mutex_unlock(&player_reflection_cache_mutex);
        return pixels;
    }
    pthread_mutex_unlock(&player_reflection_cache_mutex);
    return NULL;
}

void player_reflection_cache_put(const cover_file_id_t * file,
                                         const player_frost_params_t * params,
                                         uint8_t * pixels,
                                         unsigned int expected_epoch,
                                         unsigned int generation,
                                         player_artwork_cache_stale_policy_fn stale_policy) {
    if (!pixels) return;
    /* Keep the live base/display pair for the player and drawer, but do not
     * retain another full pair in this optional reuse cache. */
    if (!params || params->overlay_weight > 0 || !file || !file->valid ||
        system_get_mem_available_bytes() < player_raster_cache_memory_floor()) {
        free(pixels);
        return;
    }
    pthread_mutex_lock(&player_reflection_cache_mutex);
    if (atomic_load_explicit(&player_reflection_cache_epoch_value, memory_order_relaxed) != expected_epoch ||
        (generation && stale_policy && stale_policy(generation))) {
        pthread_mutex_unlock(&player_reflection_cache_mutex);
        free(pixels);
        return;
    }
    unsigned i = player_reflection_cache_next++ % PLAYER_REFLECTION_CACHE_ENTRIES;
    free(player_reflection_cache[i].pixels);
    player_reflection_cache[i] = (player_reflection_cache_entry_t) {
        .valid = true, .file = *file, .width = REFLECTION_WIDTH, .height = BOARD_SCREEN_HEIGHT,
        .blur_radius = params->blur_radius, .blur_passes = params->blur_passes,
        .darken_num = params->darken_num, .darken_den = params->darken_den,
        .tint_rgb = params->tint_rgb, .tint_weight = params->tint_weight,
        .overlay_rgb = params->overlay_rgb, .overlay_weight = params->overlay_weight, .pixels = pixels
    };
    pthread_mutex_unlock(&player_reflection_cache_mutex);
}

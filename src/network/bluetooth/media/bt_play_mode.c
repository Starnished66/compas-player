#include "bt_play_mode.h"

#include <string.h>

bool bt_play_mode_shuffle(play_mode_t mode) {
    return mode == PLAY_MODE_SHUFFLE || mode == PLAY_MODE_SHUFFLE_ONCE;
}

const char * bt_play_mode_loop_status(play_mode_t mode) {
    switch (mode) {
        case PLAY_MODE_REPEAT_ONE: return "Track";
        case PLAY_MODE_REPEAT_ALL:
        case PLAY_MODE_SHUFFLE:    return "Playlist";
        default:                   return "None";
    }
}

play_mode_t bt_play_mode_with_shuffle(play_mode_t mode, bool shuffle) {
    if (shuffle == bt_play_mode_shuffle(mode)) return mode;
    if (shuffle) return mode == PLAY_MODE_SEQUENTIAL ? PLAY_MODE_SHUFFLE_ONCE : PLAY_MODE_SHUFFLE;
    return mode == PLAY_MODE_SHUFFLE_ONCE ? PLAY_MODE_SEQUENTIAL : PLAY_MODE_REPEAT_ALL;
}

play_mode_t bt_play_mode_with_loop_status(play_mode_t mode, const char * loop_status) {
    bool shuffle = bt_play_mode_shuffle(mode);
    if (strcmp(loop_status, "None") == 0) return shuffle ? PLAY_MODE_SHUFFLE_ONCE : PLAY_MODE_SEQUENTIAL;
    if (strcmp(loop_status, "Playlist") == 0) return shuffle ? PLAY_MODE_SHUFFLE : PLAY_MODE_REPEAT_ALL;
    if (strcmp(loop_status, "Track") == 0) return PLAY_MODE_REPEAT_ONE;
    return mode;
}

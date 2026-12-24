#ifndef BT_PLAY_MODE_H
#define BT_PLAY_MODE_H

#include "../../../core/system/runtime/play_mode.h"
#include <stdbool.h>

/* The player has one play mode; Bluetooth accessories have a shuffle switch
 * and a repeat setting (MPRIS LoopStatus: "None", "Track", "Playlist"). */
bool bt_play_mode_shuffle(play_mode_t mode);
const char * bt_play_mode_loop_status(play_mode_t mode);

/* The mode after the accessory changes one of them. The other is kept, except
 * that repeating one track and shuffling exclude each other: the last wins.
 * An unknown loop status changes nothing. */
play_mode_t bt_play_mode_with_shuffle(play_mode_t mode, bool shuffle);
play_mode_t bt_play_mode_with_loop_status(play_mode_t mode, const char * loop_status);

#endif /* BT_PLAY_MODE_H */

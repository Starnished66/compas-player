#ifndef CODE_LOCK_H
#define CODE_LOCK_H

#include <stdbool.h>

/* Pins the pages covering [start, end) in RAM so they are never paged back in
 * from flash. Prints one line with the name, size and result. */
bool code_lock_range(const void * start, const void * end, const char * name);

/* Pins the audio playback code, which the linker script
 * audio_code_lock.ld groups into one range. */
bool code_lock_audio(void);

#endif

#ifndef CODE_LOCK_H
#define CODE_LOCK_H

#include <stdbool.h>

/* Pins the audio playback code, which the linker script
 * audio_code_lock.ld groups into one range. */
bool code_lock_audio(void);

#endif

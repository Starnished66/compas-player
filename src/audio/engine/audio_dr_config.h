#ifndef AUDIO_DR_CONFIG_H
#define AUDIO_DR_CONFIG_H

/* Every translation unit that sees dr_flac types must include this before
 * dr_flac.h: the value changes the layout of struct drflac. */
/* 16 KiB (over dr_flac's 4 KiB default) reduces synchronous SD reads on the
 * audio thread for high-bitrate (e.g. 24-bit/96kHz) FLAC files. Must be a
 * multiple of 8 per dr_flac.h. */
#define DR_FLAC_BUFFER_SIZE 16384

#endif

#ifndef SONG_RATING_H
#define SONG_RATING_H

#include <stdint.h>

/* Ratings are grouped into the ordinary 0..5 star buckets; zero means
 * unrated. Keep the section count derived so database and UI stay aligned. */
#define SONG_RATING_MAX_STARS 5
#define SONG_RATING_SECTION_COUNT (SONG_RATING_MAX_STARS + 1)

/* Stored 0 = unrated, 1 = 5 stars (legacy favourite), 2..5 = 4..1 stars.
 * This encoding lets old cards work without migration. */
static inline int song_rating_stars(int32_t stored) {
    return stored <= 0 ? 0 : stored >= SONG_RATING_MAX_STARS ? 1 : SONG_RATING_MAX_STARS + 1 - stored;
}

static inline int32_t song_rating_stored(int stars) {
    return stars <= 0 ? 0 : stars > SONG_RATING_MAX_STARS ? 1 : SONG_RATING_MAX_STARS + 1 - stars;
}

#endif /* SONG_RATING_H */

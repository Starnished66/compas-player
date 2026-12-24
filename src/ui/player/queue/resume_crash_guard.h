#ifndef RESUME_CRASH_GUARD_H
#define RESUME_CRASH_GUARD_H

#include <stdbool.h>

/* Boot-resume crash guard (decided once per boot; saved setting untouched).
 * Mode 1 (autoplay) writes a marker cleared after 5 min of safe playback or
 * clean shutdown; if already present, downgrades to mode 2 (paused), clears
 * it, and writes a second marker. Paused/disabled boots also set the second
 * marker with the same 5-minute clear. */
int resume_crash_guard_filter(int resume_mode);

/* Second stage: true when the last boot was a guard-paused boot that did not
 * finish safely (its marker was still there). Then this boot restores no queue
 * or track at all. Decided once per boot; the marker is cleared for the next. */
bool resume_crash_guard_skip_restore(void);

/* True when this boot paused its resume because the marker was there. */
bool resume_crash_guard_tripped(void);

/* Removes both markers (clean shutdown or restart). */
void resume_crash_guard_clear(void);

#endif /* RESUME_CRASH_GUARD_H */

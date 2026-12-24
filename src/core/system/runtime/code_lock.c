#include "code_lock.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* Defined by audio_code_lock.ld. Weak so a link without the script just skips
 * the lock. */
extern char __audio_lock_start[] __attribute__((weak));
extern char __audio_lock_end[] __attribute__((weak));

/* Pins the pages covering [start, end) in RAM so they are never paged back in
 * from flash. Prints one line with the name, size and result. */
static bool code_lock_range(const void * start, const void * end, const char * name) {
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) page = 4096;
    uintptr_t lo = (uintptr_t) start & ~((uintptr_t) page - 1);
    uintptr_t hi = ((uintptr_t) end + (uintptr_t) page - 1) & ~((uintptr_t) page - 1);
    if (hi <= lo) return false;
    bool ok = mlock((const void *) lo, hi - lo) == 0;
    printf("code lock %s: %lu kB %s\n", name, (unsigned long) ((hi - lo) / 1024),
           ok ? "locked" : strerror(errno));
    return ok;
}

/* Only the audio path is locked, not the whole binary: locking everything was
 * measured to thrash the UI once memory runs out, while the audio code alone
 * is small and is what must never stall on a flash read. */
bool code_lock_audio(void) {
    if (!__audio_lock_start || !__audio_lock_end || __audio_lock_end <= __audio_lock_start) return false;
    return code_lock_range(__audio_lock_start, __audio_lock_end, "audio");
}

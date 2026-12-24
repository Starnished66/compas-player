#ifndef TIMEZONE_APPLY_H
#define TIMEZONE_APPLY_H

#include <stdbool.h>

/* Applies IANA timezone `iana_id` (matching TIMEZONE_TABLE / zoneinfo) via
 * setenv("TZ") + tzset() for immediate effect, and copies the zoneinfo file
 * to /usr/data/localtime (/etc/localtime symlink) for persistence on target.
 * HOST_BUILD only sets TZ in-process. Returns false if the target copy fails. */
bool timezone_apply(const char * iana_id);

#endif /* TIMEZONE_APPLY_H */

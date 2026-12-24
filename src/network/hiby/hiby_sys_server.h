#ifndef HIBY_SYS_SERVER_H
#define HIBY_SYS_SERVER_H

#include <stdbool.h>

/* Target-only outbound AVRCP reporting to /var/run/sys_server (relayed as D-Bus PropertiesChanged; errors ignored).
 * Safe from any thread: updates are copied into bounded latest-value slots (coalescing intermediates),
 * while socket I/O and Bluetooth queries run on a background worker. */

void hiby_sys_server_report_playback_status(bool playing);

/* Reports track metadata. length_ms may be 0 if unknown. */
void hiby_sys_server_report_metadata(const char * title, const char * artist,
                                      const char * album, const char * genre, long length_ms);

void hiby_sys_server_report_position(long position_ms);

/* Reports playback volume. percent: 0-100, scaled internally to 0-127.
 * No-ops if no Bluetooth accessory is currently connected. */
void hiby_sys_server_report_volume(int percent);

#endif /* HIBY_SYS_SERVER_H */

#ifndef CHARGE_BOOT_H
#define CHARGE_BOOT_H
#include <stdbool.h>

/* These calls are inert outside R1 hardware builds. */
bool charge_boot_begin(void);
bool charge_boot_mark_running(void);
bool charge_boot_mark_off(void);
bool charge_boot_request_shutdown(void);
#endif

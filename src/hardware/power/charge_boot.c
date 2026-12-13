#include "charge_boot.h"
#include "pmic_reg.h"
#include "battery.h"
#include "../../core/system/runtime/board_config.h"

#if BOARD_R1_HARDWARE && !defined(HOST_BUILD)
static bool write_mark(unsigned char mark) {
    unsigned char actual;
    return pmic_reg_write("/dev/i2c-0", 0x34, 0x06, mark) &&
           pmic_reg_read("/dev/i2c-0", 0x34, 0x06, &actual) && actual == mark;
}
#else
static bool write_mark(unsigned char mark) { (void)mark; return false; }
#endif

bool charge_boot_mark_running(void) { return write_mark(1); }
bool charge_boot_mark_off(void) { return write_mark(0); }

bool charge_boot_begin(void) {
#if BOARD_R1_HARDWARE && !defined(HOST_BUILD)
    unsigned char mark, cause;
    bool charge = battery_get_external_power_state() == BATTERY_EXTERNAL_POWER_CONNECTED &&
        pmic_reg_read("/dev/i2c-0", 0x34, 0x06, &mark) &&
        pmic_reg_read("/dev/i2c-0", 0x34, 0x20, &cause) &&
        (mark == 2 || (mark == 0 && (cause & 4) && !(cause & 1)));
    if (charge && charge_boot_mark_off()) return true;
    (void)charge_boot_mark_running();
#endif
    return false;
}

bool charge_boot_request_shutdown(void) {
#if BOARD_R1_HARDWARE && !defined(HOST_BUILD)
    if (battery_get_external_power_state() == BATTERY_EXTERNAL_POWER_CONNECTED && write_mark(2))
        return true;
    (void)charge_boot_mark_off();
#endif
    return false;
}

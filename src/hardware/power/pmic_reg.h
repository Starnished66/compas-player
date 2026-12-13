#ifndef PMIC_REG_H
#define PMIC_REG_H

#include <stdbool.h>
#include <stdint.h>

/* One-byte register access to a power chip over i2c-dev (for example bus
 * "/dev/i2c-0", AXP2101 address 0x34). No LVGL or threads, so the early
 * splash links it too. Return false when the bus, address or transfer fails. */
bool pmic_reg_read(const char * bus, uint8_t addr, uint8_t reg, uint8_t * out);
bool pmic_reg_write(const char * bus, uint8_t addr, uint8_t reg, uint8_t value);

#endif /* PMIC_REG_H */

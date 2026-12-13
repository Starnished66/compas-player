#include "pmic_reg.h"

#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <sys/ioctl.h>
#include <unistd.h>

static bool xfer(const char * bus, uint8_t addr, uint8_t reg, uint8_t * value, bool write) {
    int fd = open(bus, O_RDWR); if (fd < 0) return false;
    bool ok = false;
    if (ioctl(fd, I2C_SLAVE_FORCE, addr) >= 0) {
        union i2c_smbus_data data;
        if (write) data.byte = *value;
        struct i2c_smbus_ioctl_data args = {
            .read_write = write ? I2C_SMBUS_WRITE : I2C_SMBUS_READ,
            .command = reg, .size = I2C_SMBUS_BYTE_DATA, .data = &data
        };
        if (ioctl(fd, I2C_SMBUS, &args) >= 0) {
            if (!write) *value = data.byte;
            ok = true;
        }
    }
    close(fd); return ok;
}

bool pmic_reg_read(const char * bus, uint8_t addr, uint8_t reg, uint8_t * out) {
    return out && xfer(bus, addr, reg, out, false);
}

bool pmic_reg_write(const char * bus, uint8_t addr, uint8_t reg, uint8_t value) {
    return xfer(bus, addr, reg, &value, true);
}

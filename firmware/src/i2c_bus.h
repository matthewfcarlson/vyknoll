#pragma once

// Shared I2C bus (GT911 touch, Grove/Mabee connectors with the PN532).

#include "driver/i2c_master.h"

i2c_master_bus_handle_t i2c_bus();

#include "i2c_bus.h"

#include "board.h"
#include "esp_log.h"

static const char *TAG = "i2c";

i2c_master_bus_handle_t i2c_bus()
{
    static i2c_master_bus_handle_t bus;
    if (!bus) {
        i2c_master_bus_config_t cfg = {};
        cfg.i2c_port = I2C_NUM_0;
        cfg.sda_io_num = static_cast<gpio_num_t>(BOARD_I2C_SDA);
        cfg.scl_io_num = static_cast<gpio_num_t>(BOARD_I2C_SCL);
        cfg.clk_source = I2C_CLK_SRC_DEFAULT;
        cfg.glitch_ignore_cnt = 7;
        cfg.flags.enable_internal_pullup = true;
        esp_err_t err = i2c_new_master_bus(&cfg, &bus);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "bus init failed: %s", esp_err_to_name(err));
            bus = nullptr;
        }
    }
    return bus;
}

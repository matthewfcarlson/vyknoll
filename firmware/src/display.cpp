#include "display.h"

#include "board.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_cache.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_rgb.h"
#include "esp_lcd_touch_gt911.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "i2c_bus.h"
#include "lvgl.h"

static const char *TAG = "display";

namespace {

constexpr int WIDTH = 480;
constexpr int HEIGHT = 480;

esp_lcd_panel_handle_t s_panel;
esp_lcd_touch_handle_t s_touch;
SemaphoreHandle_t s_lvgl_lock;
SemaphoreHandle_t s_vsync;
volatile uint32_t s_vsync_count;

// ---------------------------------------------------------------- ST7701 init
//
// The ST7701 takes its configuration over a 3-wire SPI bus (9-bit words: a
// D/C bit then 8 bits, MSB first). It is only used once at boot, so it is
// bit-banged here. Sequence: "st7701_type1_init_operations" from
// moononournation/Arduino_GFX (BSD), the one Makerfabs uses for this panel.

constexpr uint8_t DELAY = 0xFE; // pseudo command: delay in ms
constexpr uint8_t END = 0xFF;   // never a real command in this sequence

const uint8_t ST7701_INIT[] = {
    // cmd, len, data...
    0xFF, 5, 0x77, 0x01, 0x00, 0x00, 0x10,
    0xC0, 2, 0x3B, 0x00,
    0xC1, 2, 0x0D, 0x02,
    0xC2, 2, 0x31, 0x05,
    0xCD, 1, 0x08,
    0xB0, 16, 0x00, 0x11, 0x18, 0x0E, 0x11, 0x06, 0x07, 0x08, 0x07, 0x22, 0x04, 0x12, 0x0F,
    0xAA, 0x31, 0x18,
    0xB1, 16, 0x00, 0x11, 0x19, 0x0E, 0x12, 0x07, 0x08, 0x08, 0x08, 0x22, 0x04, 0x11, 0x11,
    0xA9, 0x32, 0x18,
    0xFF, 5, 0x77, 0x01, 0x00, 0x00, 0x11,
    0xB0, 1, 0x60,
    0xB1, 1, 0x32,
    0xB2, 1, 0x07,
    0xB3, 1, 0x80,
    0xB5, 1, 0x49,
    0xB7, 1, 0x85,
    0xB8, 1, 0x21,
    0xC1, 1, 0x78,
    0xC2, 1, 0x78,
    0xE0, 3, 0x00, 0x1B, 0x02,
    0xE1, 11, 0x08, 0xA0, 0x00, 0x00, 0x07, 0xA0, 0x00, 0x00, 0x00, 0x44, 0x44,
    0xE2, 12, 0x11, 0x11, 0x44, 0x44, 0xED, 0xA0, 0x00, 0x00, 0xEC, 0xA0, 0x00, 0x00,
    0xE3, 4, 0x00, 0x00, 0x11, 0x11,
    0xE4, 2, 0x44, 0x44,
    0xE5, 16, 0x0A, 0xE9, 0xD8, 0xA0, 0x0C, 0xEB, 0xD8, 0xA0, 0x0E, 0xED, 0xD8, 0xA0, 0x10,
    0xEF, 0xD8, 0xA0,
    0xE6, 4, 0x00, 0x00, 0x11, 0x11,
    0xE7, 2, 0x44, 0x44,
    0xE8, 16, 0x09, 0xE8, 0xD8, 0xA0, 0x0B, 0xEA, 0xD8, 0xA0, 0x0D, 0xEC, 0xD8, 0xA0, 0x0F,
    0xEE, 0xD8, 0xA0,
    0xEB, 7, 0x02, 0x00, 0xE4, 0xE4, 0x88, 0x00, 0x40,
    0xEC, 2, 0x3C, 0x00,
    0xED, 16, 0xAB, 0x89, 0x76, 0x54, 0x02, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x20, 0x45,
    0x67, 0x98, 0xBA,
    0xFF, 5, 0x77, 0x01, 0x00, 0x00, 0x13,
    0xE5, 1, 0xE4,
    0xFF, 5, 0x77, 0x01, 0x00, 0x00, 0x00,
    0x3A, 1, 0x60, // RGB666 interface; the low bits are tied off for RGB565
    0x11, 0,       // sleep out
    DELAY, 120,
    0x29, 0, // display on
    0x21, 0, // display inversion on (IPS), sent last as Arduino_GFX does
    END,
};

// SPI mode 0, like Arduino_GFX's Arduino_SWSPI: clock idles low, the bit is
// set while it is low and latched on the rising edge.
void spi9_write(bool data, uint8_t byte)
{
    uint16_t word = (data ? 0x100 : 0) | byte;
    for (int bit = 8; bit >= 0; bit--) {
        gpio_set_level(static_cast<gpio_num_t>(BOARD_LCD_SDA), (word >> bit) & 1);
        esp_rom_delay_us(1);
        gpio_set_level(static_cast<gpio_num_t>(BOARD_LCD_SCK), 1);
        esp_rom_delay_us(1);
        gpio_set_level(static_cast<gpio_num_t>(BOARD_LCD_SCK), 0);
    }
}

// Reads a one-byte register (e.g. 0x0A power mode, 0xDA-0xDC ID): the
// panel drives SDA after the command, changing it on falling edges.
uint8_t spi9_read(uint8_t cmd)
{
    gpio_set_level(static_cast<gpio_num_t>(BOARD_LCD_CS), 0);
    spi9_write(false, cmd);
    gpio_set_direction(static_cast<gpio_num_t>(BOARD_LCD_SDA), GPIO_MODE_INPUT);
    uint8_t v = 0;
    for (int bit = 7; bit >= 0; bit--) {
        gpio_set_level(static_cast<gpio_num_t>(BOARD_LCD_SCK), 1);
        esp_rom_delay_us(1);
        v = (uint8_t)(v << 1 | gpio_get_level(static_cast<gpio_num_t>(BOARD_LCD_SDA)));
        gpio_set_level(static_cast<gpio_num_t>(BOARD_LCD_SCK), 0);
        esp_rom_delay_us(1);
    }
    gpio_set_level(static_cast<gpio_num_t>(BOARD_LCD_CS), 1);
    gpio_set_direction(static_cast<gpio_num_t>(BOARD_LCD_SDA), GPIO_MODE_OUTPUT);
    return v;
}

void st7701_init()
{
    gpio_config_t io = {};
    io.pin_bit_mask = (1ULL << BOARD_LCD_CS) | (1ULL << BOARD_LCD_SCK) | (1ULL << BOARD_LCD_SDA);
    io.mode = GPIO_MODE_OUTPUT;
    gpio_config(&io);
    gpio_set_level(static_cast<gpio_num_t>(BOARD_LCD_CS), 1);
    gpio_set_level(static_cast<gpio_num_t>(BOARD_LCD_SCK), 0);
    ESP_LOGI(TAG, "ST7701 before init: power mode 0x%02X, ID %02X %02X %02X", spi9_read(0x0A),
             spi9_read(0xDA), spi9_read(0xDB), spi9_read(0xDC));

    // Like Arduino_GFX 1.2.8: CS stays low for the whole batch, released
    // only around the delay.
    gpio_set_level(static_cast<gpio_num_t>(BOARD_LCD_CS), 0);
    const uint8_t *p = ST7701_INIT;
    while (*p != END) {
        uint8_t cmd = *p++;
        uint8_t len = *p++;
        if (cmd == DELAY) {
            gpio_set_level(static_cast<gpio_num_t>(BOARD_LCD_CS), 1);
            vTaskDelay(pdMS_TO_TICKS(len));
            gpio_set_level(static_cast<gpio_num_t>(BOARD_LCD_CS), 0);
            continue;
        }
        spi9_write(false, cmd);
        for (int i = 0; i < len; i++) {
            spi9_write(true, *p++);
        }
    }
    gpio_set_level(static_cast<gpio_num_t>(BOARD_LCD_CS), 1);
    // CS stays high so SD card traffic on the shared pins is ignored.
    // 0x9C = booster on, sleep out, normal mode, display on.
    ESP_LOGI(TAG, "ST7701 after init: power mode 0x%02X (0x9C expected)", spi9_read(0x0A));
}

// ---------------------------------------------------------------- RGB panel

IRAM_ATTR bool on_vsync(esp_lcd_panel_handle_t, const esp_lcd_rgb_panel_event_data_t *, void *)
{
    BaseType_t woken = pdFALSE;
    s_vsync_count++;
    xSemaphoreGiveFromISR(s_vsync, &woken);
    return woken == pdTRUE;
}

bool rgb_panel_init()
{
    esp_lcd_rgb_panel_config_t cfg = {};
    cfg.clk_src = LCD_CLK_SRC_DEFAULT;
    // Timing from the Arduino_GFX 1.2.8 that Makerfabs' examples pin (the
    // LovyanGFX demo's 14 MHz / 10-8-50 porches left the panel blank).
    cfg.timings.pclk_hz = 12 * 1000 * 1000;
    cfg.timings.h_res = WIDTH;
    cfg.timings.v_res = HEIGHT;
    cfg.timings.hsync_pulse_width = 18;
    cfg.timings.hsync_back_porch = 24;
    cfg.timings.hsync_front_porch = 6;
    cfg.timings.vsync_pulse_width = 10;
    cfg.timings.vsync_back_porch = 16;
    cfg.timings.vsync_front_porch = 4;
    cfg.timings.flags.de_idle_high = 0;
    cfg.timings.flags.pclk_active_neg = 0;
    cfg.data_width = 16;
    cfg.bits_per_pixel = 16;
    // One framebuffer, no bounce buffer: the setup Makerfabs' examples use.
    cfg.num_fbs = 1;
    cfg.bounce_buffer_size_px = 0;
    cfg.hsync_gpio_num = BOARD_LCD_HSYNC;
    cfg.vsync_gpio_num = BOARD_LCD_VSYNC;
    cfg.de_gpio_num = BOARD_LCD_DE;
    cfg.pclk_gpio_num = BOARD_LCD_PCLK;
    cfg.disp_gpio_num = -1;
    const int pins[16] = BOARD_LCD_DATA_PINS;
    for (int i = 0; i < 16; i++) {
        cfg.data_gpio_nums[i] = pins[i];
    }
    cfg.flags.fb_in_psram = 1;

    esp_err_t err = esp_lcd_new_rgb_panel(&cfg, &s_panel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "RGB panel: %s", esp_err_to_name(err));
        return false;
    }
    esp_lcd_rgb_panel_event_callbacks_t cbs = {};
    cbs.on_vsync = on_vsync;
    esp_lcd_rgb_panel_register_event_callbacks(s_panel, &cbs, nullptr);
    esp_lcd_panel_reset(s_panel);
    esp_lcd_panel_init(s_panel);
    return true;
}

// ---------------------------------------------------------------- touch

bool touch_init()
{
    i2c_master_bus_handle_t bus = i2c_bus();
    if (!bus) {
        return false;
    }
    // Without an INT line the GT911 may come up on either address.
    // The reset line was pulsed before the panel init (see display_start).
    uint8_t addr = ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS;
    if (i2c_master_probe(bus, addr, 50) != ESP_OK) {
        addr = ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS_BACKUP;
        if (i2c_master_probe(bus, addr, 50) != ESP_OK) {
            ESP_LOGW(TAG, "GT911 touch controller not found");
            return false;
        }
    }

    esp_lcd_panel_io_handle_t io;
    // ESP_LCD_TOUCH_IO_I2C_GT911_CONFIG() is C-only (designator order).
    esp_lcd_panel_io_i2c_config_t io_cfg = {};
    io_cfg.dev_addr = addr;
    io_cfg.scl_speed_hz = 100000;
    io_cfg.control_phase_bytes = 1;
    io_cfg.dc_bit_offset = 0;
    io_cfg.lcd_cmd_bits = 16;
    io_cfg.flags.disable_control_phase = 1;
    if (esp_lcd_new_panel_io_i2c_v2(bus, &io_cfg, &io) != ESP_OK) {
        return false;
    }
    esp_lcd_touch_io_gt911_config_t gt_cfg = {.dev_addr = addr};
    esp_lcd_touch_config_t tp = {};
    tp.x_max = WIDTH;
    tp.y_max = HEIGHT;
    tp.rst_gpio_num = GPIO_NUM_NC; // reset done above
    tp.int_gpio_num = GPIO_NUM_NC;
    tp.driver_data = &gt_cfg;
    // Makerfabs' kit maps both axes 480 -> 0.
    tp.flags.mirror_x = 1;
    tp.flags.mirror_y = 1;
    if (esp_lcd_touch_new_i2c_gt911(io, &tp, &s_touch) != ESP_OK) {
        ESP_LOGW(TAG, "GT911 init failed");
        return false;
    }
    ESP_LOGI(TAG, "GT911 touch at 0x%02X", addr);
    return true;
}

// ---------------------------------------------------------------- LVGL

void flush_cb(lv_display_t *disp, const lv_area_t *, uint8_t *px_map)
{
    if (lv_display_flush_is_last(disp)) {
        // In direct mode px_map is one of the panel's framebuffers: this
        // switches to it at the next vsync.
        xSemaphoreTake(s_vsync, 0);
        esp_lcd_panel_draw_bitmap(s_panel, 0, 0, WIDTH, HEIGHT, px_map);
        xSemaphoreTake(s_vsync, pdMS_TO_TICKS(40));
    }
    lv_display_flush_ready(disp);
}

void touch_read_cb(lv_indev_t *, lv_indev_data_t *data)
{
    esp_lcd_touch_point_data_t pt[1];
    uint8_t count = 0;
    esp_lcd_touch_read_data(s_touch);
    if (esp_lcd_touch_get_data(s_touch, pt, &count, 1) == ESP_OK && count > 0) {
        data->point.x = pt[0].x;
        data->point.y = pt[0].y;
        data->state = LV_INDEV_STATE_PRESSED;
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
    }
}

uint32_t tick_cb()
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

void lvgl_task(void *)
{
    for (;;) {
        display_lock();
        uint32_t next = lv_timer_handler();
        display_unlock();
        if (next > 30) {
            next = 30;
        }
        vTaskDelay(pdMS_TO_TICKS(next < 5 ? 5 : next));
    }
}

// ---------------------------------------------------------------- backlight

constexpr ledc_mode_t BL_MODE = LEDC_LOW_SPEED_MODE;
constexpr ledc_channel_t BL_CHANNEL = LEDC_CHANNEL_0;

void backlight_init()
{
    ledc_timer_config_t timer = {};
    timer.speed_mode = BL_MODE;
    timer.duty_resolution = LEDC_TIMER_8_BIT;
    timer.timer_num = LEDC_TIMER_0;
    timer.freq_hz = 20000; // above hearing, like Makerfabs' 50 kHz
    timer.clk_cfg = LEDC_AUTO_CLK;
    ledc_timer_config(&timer);
    ledc_channel_config_t ch = {};
    ch.gpio_num = BOARD_LCD_BACKLIGHT;
    ch.speed_mode = BL_MODE;
    ch.channel = BL_CHANNEL;
    ch.timer_sel = LEDC_TIMER_0;
    ch.duty = 0;
    ch.flags.output_invert = 1; // active low: duty is the "on" fraction
    ledc_channel_config(&ch);
}

} // namespace

uint32_t display_vsync_count()
{
    return s_vsync_count;
}

void display_test_pattern()
{
    // Eight vertical colour bars in both framebuffers, bypassing LVGL.
    static const uint16_t BARS[8] = {0xFFFF, 0xF800, 0x07E0, 0x001F,
                                     0xFFE0, 0x07FF, 0xF81F, 0x0000};
    display_lock();
    void *fbs[1] = {};
    esp_lcd_rgb_panel_get_frame_buffer(s_panel, 1, &fbs[0]);
    for (void *fb : fbs) {
        uint16_t *px = static_cast<uint16_t *>(fb);
        for (int y = 0; y < HEIGHT; y++) {
            for (int x = 0; x < WIDTH; x++) {
                px[y * WIDTH + x] = BARS[x * 8 / WIDTH];
            }
        }
        // The bounce buffers copy through the cache, but write back anyway.
        esp_cache_msync(fb, WIDTH * HEIGHT * 2, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    }
    // The LVGL lock stays held on purpose: nothing draws over the bars until
    // the next reboot.
}

void display_set_brightness(int pct)
{
    pct = pct < 0 ? 0 : pct > 100 ? 100 : pct;
    ledc_set_duty(BL_MODE, BL_CHANNEL, (uint32_t)pct * 255 / 100);
    ledc_update_duty(BL_MODE, BL_CHANNEL);
}

void display_lock()
{
    xSemaphoreTakeRecursive(s_lvgl_lock, portMAX_DELAY);
}

void display_unlock()
{
    xSemaphoreGiveRecursive(s_lvgl_lock);
}

bool display_start()
{
    s_lvgl_lock = xSemaphoreCreateRecursiveMutex();
    s_vsync = xSemaphoreCreateBinary();

    // IO38 resets the touch controller and, it appears, the LCD too: every
    // Makerfabs example pulses it before the panel init. Pulsing it after
    // the init (as touch setup did) put the panel back to sleep.
    gpio_config_t rst = {};
    rst.pin_bit_mask = 1ULL << BOARD_TOUCH_RST;
    rst.mode = GPIO_MODE_OUTPUT;
    gpio_config(&rst);
    gpio_set_level(static_cast<gpio_num_t>(BOARD_TOUCH_RST), 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(static_cast<gpio_num_t>(BOARD_TOUCH_RST), 1);
    vTaskDelay(pdMS_TO_TICKS(150));

    st7701_init();
    if (!rgb_panel_init()) {
        return false;
    }
    // Backlight on only once the panel is streaming, to avoid a flash of noise.
    backlight_init();
    display_set_brightness(100);
    bool has_touch = touch_init();

    lv_init();
    lv_tick_set_cb(tick_cb);
    lv_display_t *disp = lv_display_create(WIDTH, HEIGHT);
    void *fb0 = nullptr;
    void *fb1 = nullptr;
    esp_lcd_rgb_panel_get_frame_buffer(s_panel, 1, &fb0);
    lv_display_set_buffers(disp, fb0, fb1, WIDTH * HEIGHT * 2, LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(disp, flush_cb);

    if (has_touch) {
        lv_indev_t *indev = lv_indev_create();
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(indev, touch_read_cb);
    }

    // LVGL runs on core 0, away from the audio task on core 1.
    xTaskCreatePinnedToCore(lvgl_task, "lvgl", 8 * 1024, nullptr, 2, nullptr, 0);
    ESP_LOGI(TAG, "display ready");
    return true;
}

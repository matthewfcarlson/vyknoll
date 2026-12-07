#include "display.h"

#include "board.h"
#include "driver/gpio.h"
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
bool s_touch_log;

// ---------------------------------------------------------------- ST7701 init
//
// The ST7701 takes its configuration over a 3-wire SPI bus (9-bit words: a
// D/C bit then 8 bits, MSB first). It is only used once at boot, so it is
// bit-banged here. Sequence: "st7701_type1_init_operations" from
// moononournation/Arduino_GFX (BSD), the one Makerfabs uses for this panel.

constexpr uint8_t DELAY = 0xFE; // pseudo command: delay in ms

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

void st7701_init()
{
    gpio_config_t io = {};
    io.pin_bit_mask = (1ULL << BOARD_LCD_CS) | (1ULL << BOARD_LCD_SCK) | (1ULL << BOARD_LCD_SDA);
    io.mode = GPIO_MODE_OUTPUT;
    gpio_config(&io);
    gpio_set_level(static_cast<gpio_num_t>(BOARD_LCD_CS), 1);
    gpio_set_level(static_cast<gpio_num_t>(BOARD_LCD_SCK), 0);

    // Like Arduino_GFX 1.2.8: CS stays low for the whole batch, released
    // only around the delay.
    gpio_set_level(static_cast<gpio_num_t>(BOARD_LCD_CS), 0);
    // Walk the table by length: 0xFF is a real command (page select), so no
    // byte value can serve as an end marker.
    const uint8_t *p = ST7701_INIT;
    const uint8_t *end = ST7701_INIT + sizeof(ST7701_INIT);
    while (p + 2 <= end) {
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
}

// ---------------------------------------------------------------- RGB panel

IRAM_ATTR bool on_vsync(esp_lcd_panel_handle_t, const esp_lcd_rgb_panel_event_data_t *, void *)
{
    s_vsync_count++;
    return false;
}

// With bounce buffers the driver starts reading a newly drawn framebuffer
// only when it finishes copying a frame, which is a little before vsync.
// Waiting for vsync instead let LVGL draw into the buffer still being
// shown (tearing, uneven flicker).
IRAM_ATTR bool on_frame_done(esp_lcd_panel_handle_t, const esp_lcd_rgb_panel_event_data_t *,
                             void *)
{
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_vsync, &woken);
    return woken == pdTRUE;
}

bool rgb_panel_init()
{
    esp_lcd_rgb_panel_config_t cfg = {};
    cfg.clk_src = LCD_CLK_SRC_DEFAULT;
    // Timing from the Arduino_GFX 1.2.8 that Makerfabs' examples pin.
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
    cfg.num_fbs = 2;
    cfg.bounce_buffer_size_px = WIDTH * 10;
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
    cbs.on_frame_buf_complete = on_frame_done;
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
    // The kit's 480 -> 0 mapping is for its rotated LovyanGFX setup; with this
    // panel orientation the GT911's coordinates are used as is.
    tp.flags.mirror_x = 0;
    tp.flags.mirror_y = 0;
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
        // makes it current, and the driver switches to it once the frame
        // being copied out is done (s_vsync is given by on_frame_done).
        xSemaphoreTake(s_vsync, 0);
        esp_lcd_panel_draw_bitmap(s_panel, 0, 0, WIDTH, HEIGHT, px_map);
        xSemaphoreTake(s_vsync, pdMS_TO_TICKS(50));
    }
    lv_display_flush_ready(disp);
}

void touch_read_cb(lv_indev_t *, lv_indev_data_t *data)
{
    esp_lcd_touch_point_data_t pt[1];
    uint8_t count = 0;
    esp_lcd_touch_read_data(s_touch);
    static bool was_pressed;
    if (esp_lcd_touch_get_data(s_touch, pt, &count, 1) == ESP_OK && count > 0) {
        data->point.x = pt[0].x;
        data->point.y = pt[0].y;
        data->state = LV_INDEV_STATE_PRESSED;
        if (!was_pressed && s_touch_log) {
            ESP_LOGI(TAG, "touch at %u,%u", pt[0].x, pt[0].y);
        }
        was_pressed = true;
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
        was_pressed = false;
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

} // namespace

void display_touch_log(bool on)
{
    s_touch_log = on;
}

uint32_t display_vsync_count()
{
    return s_vsync_count;
}

void display_panel_command(uint8_t cmd)
{
    gpio_config_t io = {};
    io.pin_bit_mask = (1ULL << BOARD_LCD_CS) | (1ULL << BOARD_LCD_SCK) | (1ULL << BOARD_LCD_SDA);
    io.mode = GPIO_MODE_OUTPUT;
    gpio_config(&io);
    gpio_set_level(static_cast<gpio_num_t>(BOARD_LCD_SCK), 0);
    gpio_set_level(static_cast<gpio_num_t>(BOARD_LCD_CS), 0);
    spi9_write(false, cmd);
    gpio_set_level(static_cast<gpio_num_t>(BOARD_LCD_CS), 1);
}

void display_reinit_panel()
{
    st7701_init();
}

void display_test_pattern()
{
    // Eight vertical colour bars in both framebuffers, bypassing LVGL.
    static const uint16_t BARS[8] = {0xFFFF, 0xF800, 0x07E0, 0x001F,
                                     0xFFE0, 0x07FF, 0xF81F, 0x0000};
    display_lock();
    void *fbs[2] = {};
    esp_lcd_rgb_panel_get_frame_buffer(s_panel, 2, &fbs[0], &fbs[1]);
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

    // IO38 resets the GT911 only (the panel's reset is tied to EN, so a
    // reset over native USB leaves the panel as it was).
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
    bool has_touch = touch_init();

    lv_init();
    lv_tick_set_cb(tick_cb);
    lv_display_t *disp = lv_display_create(WIDTH, HEIGHT);
    void *fb0 = nullptr;
    void *fb1 = nullptr;
    esp_lcd_rgb_panel_get_frame_buffer(s_panel, 2, &fb0, &fb1);
    lv_display_set_buffers(disp, fb0, fb1, WIDTH * HEIGHT * 2, LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(disp, flush_cb);
    // The backlight is always on (see board.h), so the first thing LVGL
    // draws is visible: black, not the default theme's white, until the UI
    // is built.
    lv_obj_set_style_bg_color(lv_screen_active(), lv_color_black(), 0);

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

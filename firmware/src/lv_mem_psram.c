/* LVGL heap in PSRAM (CONFIG_LV_USE_CUSTOM_MALLOC). LVGL's built-in heap is
 * a static array in internal RAM, which Wi-Fi and the AirPlay sender need. */
#include "esp_heap_caps.h"
#include "lvgl.h"

#define LV_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)

void lv_mem_init(void) {}
void lv_mem_deinit(void) {}
lv_mem_pool_t lv_mem_add_pool(void *mem, size_t bytes)
{
    (void)mem;
    (void)bytes;
    return NULL;
}
void lv_mem_remove_pool(lv_mem_pool_t pool) { (void)pool; }
void *lv_malloc_core(size_t size) { return heap_caps_malloc(size, LV_CAPS); }
void *lv_realloc_core(void *p, size_t new_size) { return heap_caps_realloc(p, new_size, LV_CAPS); }
void lv_free_core(void *p) { heap_caps_free(p); }
void lv_mem_monitor_core(lv_mem_monitor_t *mon_p)
{
    lv_memzero(mon_p, sizeof(*mon_p));
    mon_p->free_size = heap_caps_get_free_size(LV_CAPS);
}
lv_result_t lv_mem_test_core(void) { return LV_RESULT_OK; }

#pragma once

// Tasks whose stacks live in PSRAM, to keep internal RAM for Wi-Fi, lwIP
// and the decoders (it bottomed out at 12 KB with two rooms and prefill).
// Only for tasks that never touch flash (NVS, OTA): flash operations
// disable the cache, and with it PSRAM. A task made here must end with
// vTaskDeleteWithCaps(nullptr), not vTaskDelete.

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

inline BaseType_t psram_task(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                             UBaseType_t prio, TaskHandle_t *handle, BaseType_t core)
{
    return xTaskCreatePinnedToCoreWithCaps(fn, name, stack, arg, prio, handle, core,
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

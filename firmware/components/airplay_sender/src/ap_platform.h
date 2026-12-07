#pragma once

/* Small platform layer so the sender core builds both under ESP-IDF and as a
 * host (macOS/Linux) program for testing against real HomePods. */

#include <stddef.h>
#include <stdint.h>

#ifdef ESP_PLATFORM
#include "esp_log.h"
#include "esp_random.h"
#define AP_LOGE(tag, ...) ESP_LOGE(tag, __VA_ARGS__)
#define AP_LOGW(tag, ...) ESP_LOGW(tag, __VA_ARGS__)
#define AP_LOGI(tag, ...) ESP_LOGI(tag, __VA_ARGS__)
#define AP_LOGD(tag, ...) ESP_LOGD(tag, __VA_ARGS__)
static inline void ap_random(void *buf, size_t len) { esp_fill_random(buf, len); }
#else
#include <stdio.h>
#include <stdlib.h>
extern int ap_host_debug;
#define AP_LOG_(lvl, tag, fmt, ...) fprintf(stderr, lvl " (%s) " fmt "\n", tag, ##__VA_ARGS__)
#define AP_LOGE(tag, fmt, ...) AP_LOG_("E", tag, fmt, ##__VA_ARGS__)
#define AP_LOGW(tag, fmt, ...) AP_LOG_("W", tag, fmt, ##__VA_ARGS__)
#define AP_LOGI(tag, fmt, ...) AP_LOG_("I", tag, fmt, ##__VA_ARGS__)
#define AP_LOGD(tag, fmt, ...) do { if (ap_host_debug) AP_LOG_("D", tag, fmt, ##__VA_ARGS__); } while (0)
#ifdef __linux__
#include <sys/random.h>
static inline void ap_random(void *buf, size_t len)
{
    /* getrandom only returns short for requests over 256 bytes. */
    for (size_t off = 0; off < len;) {
        ssize_t n = getrandom((char *)buf + off, len - off, 0);
        if (n > 0) {
            off += (size_t)n;
        }
    }
}
#else
static inline void ap_random(void *buf, size_t len) { arc4random_buf(buf, len); }
#endif
#endif

#include <time.h>

/* Monotonic time in microseconds. */
static inline int64_t ap_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

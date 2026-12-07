// SD card measurements for the cache design (documents/architecture.md):
// raw throughput, and reading a file while another task appends to it.
#include "sd_test.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "storage.h"

namespace {

constexpr const char *PATH = STORAGE_ROOT "/vyktest.bin";
constexpr size_t CHUNK = 16 * 1024;
constexpr size_t SYNC_EVERY = 256 * 1024;

uint8_t pattern(size_t pos)
{
    return (uint8_t)((pos * 2654435761u) >> 24);
}

void fill(uint8_t *buf, size_t pos, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        buf[i] = pattern(pos + i);
    }
}

double mbps(size_t bytes, int64_t us)
{
    return us > 0 ? bytes / (double)us : 0; // bytes/us == MB/s
}

struct Shared {
    size_t total;
    std::atomic<size_t> committed{0}; // bytes written and synced
    std::atomic<bool> done{false};
    std::atomic<bool> failed{false};
    int64_t max_write_us = 0;
    int64_t max_sync_us = 0;
    int64_t elapsed_us = 0;
    TaskHandle_t waiter;
};

void writer_task(void *arg)
{
    auto *sh = static_cast<Shared *>(arg);
    uint8_t *buf = static_cast<uint8_t *>(heap_caps_malloc(CHUNK, MALLOC_CAP_DMA));
    int fd = open(PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int64_t t0 = esp_timer_get_time();
    size_t pos = 0, since_sync = 0;
    while (fd >= 0 && buf && pos < sh->total) {
        fill(buf, pos, CHUNK);
        int64_t w0 = esp_timer_get_time();
        if (write(fd, buf, CHUNK) != (ssize_t)CHUNK) {
            sh->failed = true;
            break;
        }
        int64_t w = esp_timer_get_time() - w0;
        if (w > sh->max_write_us) {
            sh->max_write_us = w;
        }
        pos += CHUNK;
        since_sync += CHUNK;
        if (since_sync >= SYNC_EVERY || pos >= sh->total) {
            int64_t s0 = esp_timer_get_time();
            fsync(fd);
            int64_t s = esp_timer_get_time() - s0;
            if (s > sh->max_sync_us) {
                sh->max_sync_us = s;
            }
            since_sync = 0;
            sh->committed = pos;
        }
    }
    sh->elapsed_us = esp_timer_get_time() - t0;
    if (fd >= 0) {
        close(fd);
    } else {
        sh->failed = true;
    }
    heap_caps_free(buf);
    sh->done = true;
    xTaskNotifyGive(sh->waiter);
    vTaskDelete(nullptr);
}

} // namespace

void sd_test(int megabytes, sd_test_print_t print)
{
    if (!storage_mounted()) {
        print("no SD card mounted\n");
        return;
    }
    uint64_t vol_total = 0, vol_free = 0;
    if (esp_vfs_fat_info(STORAGE_ROOT, &vol_total, &vol_free) == ESP_OK) {
        print("volume: %llu MB, %llu MB free\n", (unsigned long long)(vol_total >> 20),
              (unsigned long long)(vol_free >> 20));
    }
    size_t total = (size_t)megabytes * 1024 * 1024;
    uint8_t *buf = static_cast<uint8_t *>(heap_caps_malloc(CHUNK, MALLOC_CAP_DMA));
    if (!buf) {
        print("out of memory\n");
        return;
    }

    // 1. Sequential write then read, nothing else touching the card.
    int fd = open(PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int64_t t0 = esp_timer_get_time();
    size_t pos = 0;
    while (fd >= 0 && pos < total) {
        fill(buf, pos, CHUNK);
        if (write(fd, buf, CHUNK) != (ssize_t)CHUNK) {
            break;
        }
        pos += CHUNK;
    }
    if (fd >= 0) {
        fsync(fd);
        close(fd);
    }
    int64_t wus = esp_timer_get_time() - t0;
    if (pos < total) {
        print("write failed at %u (errno %d)\n", (unsigned)pos, errno);
        heap_caps_free(buf);
        unlink(PATH);
        return;
    }
    fd = open(PATH, O_RDONLY);
    t0 = esp_timer_get_time();
    pos = 0;
    ssize_t n;
    while (fd >= 0 && (n = read(fd, buf, CHUNK)) > 0) {
        pos += (size_t)n;
    }
    if (fd >= 0) {
        close(fd);
    }
    int64_t rus = esp_timer_get_time() - t0;
    print("sequential: write %.2f MB/s, read %.2f MB/s (%u bytes)\n", mbps(total, wus),
          mbps(pos, rus), (unsigned)pos);

    // 2. Read while another task appends: the cache's play-while-downloading
    // case. The reader is paced at 176 KB/s (CD-quality PCM rate, more than
    // any FLAC) and reopens the file when it reaches the synced end.
    unlink(PATH);
    auto *sh = new Shared();
    sh->total = total;
    sh->waiter = xTaskGetCurrentTaskHandle();
    ulTaskNotifyTake(pdTRUE, 0);
    xTaskCreatePinnedToCore(writer_task, "sdwriter", 4096, sh, 5, nullptr, 0);

    constexpr size_t READ = 4096;
    constexpr int64_t READ_INTERVAL_US = READ * 1000000LL / (176 * 1024);
    while (sh->committed < 64 * 1024 && !sh->done) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    pos = 0;
    int reopens = 0;
    size_t mismatches = 0;
    int64_t max_read_us = 0;
    int64_t max_wait_us = 0;
    int64_t start = esp_timer_get_time();
    fd = open(PATH, O_RDONLY);
    if (fd < 0) {
        print("second open of a file being written failed (errno %d)\n", errno);
    }
    while (fd >= 0) {
        // Pace like playback, but never wait once the writer is done.
        int64_t due = start + (int64_t)(pos / READ) * READ_INTERVAL_US;
        int64_t now = esp_timer_get_time();
        if (due > now && !sh->done) {
            vTaskDelay(pdMS_TO_TICKS((due - now) / 1000 + 1));
        }
        size_t limit = sh->committed;
        if (pos >= limit) {
            if (sh->done && pos >= sh->committed) {
                break;
            }
            int64_t w0 = esp_timer_get_time();
            while (pos >= sh->committed && !sh->done) {
                vTaskDelay(pdMS_TO_TICKS(2));
            }
            int64_t w = esp_timer_get_time() - w0;
            if (w > max_wait_us) {
                max_wait_us = w;
            }
            continue;
        }
        size_t want = READ < limit - pos ? READ : limit - pos;
        int64_t r0 = esp_timer_get_time();
        n = read(fd, buf, want);
        int64_t r = esp_timer_get_time() - r0;
        if (r > max_read_us) {
            max_read_us = r;
        }
        if (n <= 0) {
            // The open handle stops at the size it saw: reopen to see more.
            close(fd);
            fd = open(PATH, O_RDONLY);
            if (fd < 0 || lseek(fd, (off_t)pos, SEEK_SET) != (off_t)pos) {
                print("reopen/seek failed at %u\n", (unsigned)pos);
                break;
            }
            reopens++;
            continue;
        }
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] != pattern(pos + (size_t)i)) {
                mismatches++;
            }
        }
        pos += (size_t)n;
    }
    if (fd >= 0) {
        close(fd);
    }
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY); // writer finished
    print("concurrent: writer %.2f MB/s (max write %lld ms, max fsync %lld ms)%s\n",
          mbps(total, sh->elapsed_us), sh->max_write_us / 1000, sh->max_sync_us / 1000,
          sh->failed ? " WRITE FAILED" : "");
    print("concurrent: reader got %u/%u bytes, %u mismatches, %d reopens, max read %lld ms, "
          "max wait for data %lld ms\n",
          (unsigned)pos, (unsigned)total, (unsigned)mismatches, reopens, max_read_us / 1000,
          max_wait_us / 1000);
    delete sh;
    heap_caps_free(buf);
    unlink(PATH);
}

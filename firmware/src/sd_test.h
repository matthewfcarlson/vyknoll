#pragma once

typedef void (*sd_test_print_t)(const char *fmt, ...);

// Writes and reads a scratch file of the given size on the SD card and prints
// throughput and read-while-writing results. The file is deleted afterwards.
void sd_test(int megabytes, sd_test_print_t print);

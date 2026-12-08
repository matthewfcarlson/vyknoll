#pragma once

#include <cstdint>

// MicroSD card mounted with FAT at STORAGE_ROOT.

#define STORAGE_ROOT "/sdcard"

// Mounts the card, resetting it first (a reset mid-transfer leaves it
// confused); three attempts. True if mounted.
bool storage_mount();
// After a failed storage_mount: keeps trying every 30 s for ten minutes in
// a background task, never while busy() (may be null) is true, and calls
// on_mounted() from that task once the card is mounted.
void storage_retry_in_background(bool (*busy)(), void (*on_mounted)());
bool storage_mounted();

// Erases the whole card: one partition, FAT32, 64 KB clusters (the largest
// FAT32 allows: fewest FAT lookups for big audio files). Remounts after.
bool storage_format();

// Volume size and free space in bytes; false if no card.
bool storage_info(uint64_t *total, uint64_t *free_bytes);

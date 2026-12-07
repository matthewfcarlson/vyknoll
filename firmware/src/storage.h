#pragma once

#include <cstdint>

// MicroSD card mounted with FAT at STORAGE_ROOT.

#define STORAGE_ROOT "/sdcard"

bool storage_mount();
bool storage_mounted();

// Erases the whole card: one partition, FAT32, 64 KB clusters (the largest
// FAT32 allows: fewest FAT lookups for big audio files). Remounts after.
bool storage_format();

// Volume size and free space in bytes; false if no card.
bool storage_info(uint64_t *total, uint64_t *free_bytes);

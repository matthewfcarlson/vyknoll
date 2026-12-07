#pragma once

// MicroSD card mounted with FAT at STORAGE_ROOT.

#define STORAGE_ROOT "/sdcard"

bool storage_mount();
bool storage_mounted();

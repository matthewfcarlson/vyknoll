#pragma once

// Prefill: while the board is idle, download albums onto the SD card ahead
// of time so a tap plays from the card. Albums assigned to tags come first,
// then the Plex library's most recently added (CONFIG_VYKNOLL_PREFILL_RECENT,
// the same albums the on-screen list shows). It stops while the card is more
// than 80% full, and the album being played always goes first.

void prefill_start();

// Starts a pass now instead of at the next hourly one.
void prefill_now();

// One line of state, for the console.
void prefill_print(void (*print)(const char *fmt, ...));

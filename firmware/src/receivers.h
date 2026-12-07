#pragma once

// Discovery of AirPlay receivers (HomePods, Apple TVs, AirPlay speakers) over mDNS.

#include <cstddef>
#include <cstdint>

struct Receiver {
    char name[64];   // mDNS instance name, e.g. "OfficePod"
    char ip[16];     // IPv4 dotted
    uint16_t port;   // AirPlay port, normally 7000
    char model[32];  // TXT "model", e.g. "AudioAccessory11,1"
    bool playable;   // pairing not required (transient pairing allowed)
};

// Starts the mDNS service. Call once after the network is up.
bool receivers_init();

// Browses _airplay._tcp for timeout_ms. Returns the number of receivers
// written to out (at most max), sorted by name.
size_t receivers_scan(Receiver *out, size_t max, uint32_t timeout_ms);

// Finds a receiver by name (case-insensitive) or IP among list.
const Receiver *receivers_find(const Receiver *list, size_t count, const char *name_or_ip);

// Address of a receiver by name or IP. Uses the address remembered from
// earlier scans (in RAM and NVS) unless fresh is set; otherwise browses for
// up to timeout_ms. A dotted IP is returned as is, on port 7000.
bool receivers_resolve(const char *name_or_ip, Receiver *out, bool fresh, uint32_t timeout_ms);

// Records a receiver that was connected to successfully (kept across reboots).
void receivers_remember(const Receiver &r);

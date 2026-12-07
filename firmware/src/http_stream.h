#pragma once

// Music over HTTP (e.g. a NAS web share): streaming a track into the decoder,
// and listing an album.

#include <string>
#include <vector>

struct audio_file;

bool is_http_url(const char *path);

// Opens url and returns a decoder reading from it; a download task keeps a
// PSRAM buffer ahead of the decoder. nullptr on failure.
audio_file *http_audio_open(const char *url);

// Track URLs for an album URL: a directory listing (".../album/", any
// server that returns HTML links, such as nginx autoindex or
// `python3 -m http.server`) or an .m3u/.m3u8 playlist. Sorted for listings,
// in playlist order otherwise.
std::vector<std::string> http_list_tracks(const char *url);

// Percent-decodes the last path segment of a URL for display.
std::string url_display_name(const std::string &url);

#pragma once

// Music from a Plex Media Server (CONFIG_VYKNOLL_PLEX_URL / _TOKEN).
//
// An album is referred to as "plex:<ratingKey>" (what a tag stores); its
// tracks are the server's file URLs (/library/parts/...), which the HTTP
// code fetches with the token sent as a header. The token never appears in
// URLs or logs.

#include <cstdint>
#include <string>
#include <vector>

// Title, artist and album of a track as Plex has them (converted streams
// carry no tags, and Plex's are usually the better ones anyway).
struct TrackInfo {
    std::string title;
    std::string artist;
    std::string album;
    std::string thumb; // the album's art (/library/metadata/<key>/thumb/<v>), or ""
    uint32_t duration_ms = 0; // 0 if unknown (converted streams carry no length)
};

struct PlexAlbum {
    std::string key; // ratingKey
    std::string title;
    std::string artist;
    // Cover: /library/metadata/<key>/thumb/<v> for an album,
    // /playlists/<key>/composite/<v> for a playlist, or "".
    std::string thumb;
};

bool plex_configured();

// Test hook (console "plex off"): act as if the server were unreachable.
void plex_set_offline(bool offline);
bool plex_offline();

// "plex:<key>" references.
bool is_plex_ref(const char *ref);
std::string plex_ref(const std::string &key);

// The music library's most recently added albums (at most count).
std::vector<PlexAlbum> plex_recent_albums(int count);

// Audio playlists ("playlist:<ratingKey>" keys; artist holds "N tracks").
std::vector<PlexAlbum> plex_playlists();
// True for "plex:playlist:<key>": played shuffled.
bool plex_is_playlist(const char *ref);

// Track file URLs of an album, in disc and track order, or of a playlist
// (all of a small one, 100 from random places in a large one, in playlist
// order: the player shuffles). Empty on failure.
// If info is given, it gets one entry per returned URL.
std::vector<std::string> plex_album_tracks(const char *ref_or_key,
                                           std::vector<TrackInfo> *info = nullptr);

// True if url is on the Plex server (the HTTP code then sends the token).
bool plex_owns_url(const char *url);
const char *plex_token();

// Sets the token (and, for the transcoder, client headers) on a request
// to url on the Plex server.
typedef struct esp_http_client *esp_http_client_handle_t;
void plex_add_headers(esp_http_client_handle_t client, const char *url);

// Call before fetching a track URL: a Plex transcode needs a decision
// request first. Does nothing for other URLs.
void plex_before_open(const char *url);

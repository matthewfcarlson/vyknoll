#pragma once

// Music from a Plex Media Server (CONFIG_VYKNOLL_PLEX_URL / _TOKEN).
//
// An album is referred to as "plex:<ratingKey>" (what a tag stores); its
// tracks are the server's file URLs (/library/parts/...), which the HTTP
// code fetches with the token sent as a header. The token never appears in
// URLs or logs.

#include <string>
#include <vector>

struct PlexAlbum {
    std::string key; // ratingKey
    std::string title;
    std::string artist;
};

bool plex_configured();

// "plex:<key>" references.
bool is_plex_ref(const char *ref);
std::string plex_ref(const std::string &key);

// The music library's most recently added albums (at most count).
std::vector<PlexAlbum> plex_recent_albums(int count);

// Track file URLs of an album, in disc and track order. Empty on failure.
std::vector<std::string> plex_album_tracks(const char *ref_or_key);

// True if url is on the Plex server (the HTTP code then sends the token).
bool plex_owns_url(const char *url);
const char *plex_token();

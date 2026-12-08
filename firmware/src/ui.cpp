#include "ui.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <strings.h>
#include <vector>

#include "psram_task.h"
#include "display.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "app.h"
#include "art.h"
#include "esp_heap_caps.h"
#include "player.h"
#include "plex.h"
#include "receivers.h"
#include "settings.h"

extern "C" {
// Montserrat with Latin-1 and Latin Extended-A (fonts/, see the header there).
extern const lv_font_t vk_font_14, vk_font_20, vk_font_28;
extern const lv_image_dsc_t icon_homepod, icon_homepod_mini, icon_hub, icon_apple_tv, icon_tv,
    icon_computer, icon_speaker;
}

namespace {

// Palette: warm record-sleeve tones on near black.
constexpr uint32_t BG = 0x14110F;
constexpr uint32_t SURFACE = 0x26211D;
constexpr uint32_t ACCENT = 0xE8A33D;
constexpr uint32_t TEXT = 0xF3EDE4;
constexpr uint32_t MUTED = 0x9C9188;

lv_obj_t *s_main;
lv_obj_t *s_room_btn_label;
lv_obj_t *s_title;
lv_obj_t *s_artist;
lv_obj_t *s_subtitle;
lv_obj_t *s_hint;
lv_obj_t *s_play_label;
lv_obj_t *s_volume;
lv_obj_t *s_progress;
lv_obj_t *s_transport; // prev / play / next: shown only with a record on
lv_obj_t *s_browse;    // "Browse albums": shown when idle
lv_obj_t *s_album;     // album name (now playing only)
lv_obj_t *s_art_box;   // rounded frame for the cover
lv_obj_t *s_room_btn;  // room selector (narrower while the eject button shows)
lv_obj_t *s_eject;     // stop: "lift the record"
lv_obj_t *s_art;       // the cover image
lv_image_dsc_t s_art_dsc;
uint16_t *s_art_pixels;
int s_layout = -1;     // Layout
enum Layout { IDLE, CONNECTING, PLAYING };

lv_obj_t *s_rooms;      // room picker screen
lv_obj_t *s_room_list;

int s_last_volume = -1;

// Quiet mode: with nothing playing and no touch for a while, a black layer
// covers the screen. The backlight cannot be switched on this board (R28
// is not fitted), so dark is black pixels: lit, but nearly invisible. A
// touch on the layer only wakes the screen; it does not reach the button
// under it. Playback (a record placed) wakes it too.
lv_obj_t *s_quiet;
int s_quiet_seconds = 60;

void wake()
{
    if (s_quiet && !lv_obj_has_flag(s_quiet, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_add_flag(s_quiet, LV_OBJ_FLAG_HIDDEN);
        lv_display_trigger_activity(nullptr);
    }
}

void build_quiet()
{
    s_quiet = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_quiet);
    lv_obj_set_size(s_quiet, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_quiet, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_quiet, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_quiet, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_quiet, LV_OBJ_FLAG_HIDDEN);
    // Pressed, not clicked: wake at once; the press then ends on this layer.
    lv_obj_add_event_cb(s_quiet, [](lv_event_t *) { wake(); }, LV_EVENT_PRESSED, nullptr);
}

void update_quiet(PlayerState state)
{
    bool busy = state == PlayerState::Playing || state == PlayerState::Paused ||
                state == PlayerState::Connecting;
    if (busy) {
        wake();
        return;
    }
    if (s_quiet_seconds > 0 && lv_obj_has_flag(s_quiet, LV_OBJ_FLAG_HIDDEN) &&
        lv_display_get_inactive_time(nullptr) > (uint32_t)s_quiet_seconds * 1000) {
        lv_obj_remove_flag(s_quiet, LV_OBJ_FLAG_HIDDEN);
        lv_screen_load(s_main); // wake to the main screen, not a half-used picker
    }
}

// Text as the label's font can draw it: characters the font has no glyph
// for (CJK, emoji, combining accents of decomposed text) are left out rather
// than drawn as boxes, and the spaces around them collapse.
std::string drawable(const char *text, const lv_font_t *font)
{
    std::string out;
    const auto *p = reinterpret_cast<const unsigned char *>(text ? text : "");
    while (*p) {
        uint32_t cp;
        int len;
        if (p[0] < 0x80) {
            cp = p[0], len = 1;
        } else if ((p[0] & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
            cp = (p[0] & 0x1Fu) << 6 | (p[1] & 0x3Fu), len = 2;
        } else if ((p[0] & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
            cp = (p[0] & 0x0Fu) << 12 | (p[1] & 0x3Fu) << 6 | (p[2] & 0x3Fu), len = 3;
        } else if ((p[0] & 0xF8) == 0xF0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 &&
                   (p[3] & 0xC0) == 0x80) {
            cp = (p[0] & 0x07u) << 18 | (p[1] & 0x3Fu) << 12 | (p[2] & 0x3Fu) << 6 |
                 (p[3] & 0x3Fu);
            len = 4;
        } else {
            p++; // invalid byte
            continue;
        }
        lv_font_glyph_dsc_t g;
        bool keep = cp == ' ' || (cp >= 0x20 && lv_font_get_glyph_dsc(font, &g, cp, 0) &&
                                  g.resolved_font == font);
        if (keep && !(cp == ' ' && (out.empty() || out.back() == ' '))) {
            out.append(reinterpret_cast<const char *>(p), len);
        }
        p += len;
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

void set_text(lv_obj_t *label, const char *text)
{
    std::string t = drawable(text, lv_obj_get_style_text_font(label, LV_PART_MAIN));
    if (strcmp(lv_label_get_text(label), t.c_str()) != 0) {
        lv_label_set_text(label, t.c_str());
    }
}

lv_obj_t *make_button(lv_obj_t *parent, const char *symbol, int size, lv_event_cb_t cb)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, size, size);
    lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(SURFACE), 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(ACCENT), LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, symbol);
    lv_obj_set_style_text_font(l, &vk_font_28, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(TEXT), 0);
    lv_obj_center(l);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, nullptr);
    return b;
}

void style_screen(lv_obj_t *scr)
{
    lv_obj_set_style_bg_color(scr, lv_color_hex(BG), 0);
    lv_obj_set_style_text_color(scr, lv_color_hex(TEXT), 0);
    lv_obj_set_style_pad_all(scr, 24, 0);
    lv_obj_set_style_text_font(scr, &vk_font_14, 0);
}

// ---------------------------------------------------------------- room picker
//
// A 3x3 grid of tiles, one per speaker, each toggled on or off. It shows
// the receivers module's known list at once and rebuilds when a background
// scan changes it.

constexpr int TILE_W = 142;
constexpr int TILE_H = 124;
constexpr int TILE_GAP = 10;

const lv_image_dsc_t *kind_icon(ReceiverKind kind)
{
    switch (kind) {
    case ReceiverKind::HomePod: return &icon_homepod;
    case ReceiverKind::HomePodMini: return &icon_homepod_mini;
    case ReceiverKind::Hub: return &icon_hub;
    case ReceiverKind::AppleTV: return &icon_apple_tv;
    case ReceiverKind::Computer: return &icon_computer;
    default: return &icon_speaker;
    }
}

bool room_selected(const std::vector<std::string> &rooms, const char *name)
{
    for (const auto &r : rooms) {
        if (strcasecmp(r.c_str(), name) == 0) {
            return true;
        }
    }
    return false;
}

void update_room_label()
{
    auto rooms = settings_rooms();
    if (rooms.empty()) {
        lv_label_set_text(s_room_btn_label, LV_SYMBOL_AUDIO "  Choose rooms");
    } else if (rooms.size() == 1) {
        set_text(s_room_btn_label, (LV_SYMBOL_AUDIO "  " + rooms[0]).c_str());
    } else {
        set_text(s_room_btn_label, (LV_SYMBOL_AUDIO "  " + rooms[0] + " + " +
                                    std::to_string(rooms.size() - 1))
                                       .c_str());
    }
}

// Colours follow the tile's checked state (children do not inherit it).
void paint_tile(lv_obj_t *tile)
{
    bool on = lv_obj_has_state(tile, LV_STATE_CHECKED);
    lv_color_t fg = lv_color_hex(on ? BG : TEXT);
    lv_obj_set_style_bg_color(tile, lv_color_hex(on ? ACCENT : SURFACE), 0);
    for (uint32_t i = 0; i < lv_obj_get_child_count(tile); i++) {
        lv_obj_t *c = lv_obj_get_child(tile, (int32_t)i);
        lv_obj_set_style_image_recolor(c, fg, 0);
        lv_obj_set_style_text_color(c, fg, 0);
    }
}

void tile_toggled(lv_event_t *e)
{
    lv_obj_t *tile = static_cast<lv_obj_t *>(lv_event_get_target(e));
    const char *name = static_cast<const char *>(lv_event_get_user_data(e));
    auto rooms = settings_rooms();
    bool on = lv_obj_has_state(tile, LV_STATE_CHECKED);
    std::vector<std::string> next;
    for (const auto &r : rooms) {
        if (strcasecmp(r.c_str(), name) != 0) {
            next.push_back(r);
        }
    }
    if (on) {
        next.push_back(name);
    }
    settings_set_rooms(next);
    player_set_rooms(settings_rooms_joined().c_str());
    paint_tile(tile);
    update_room_label();
}

void add_tile(lv_obj_t *grid, const Receiver &rx, bool on)
{
    lv_obj_t *tile = lv_obj_create(grid);
    lv_obj_set_size(tile, TILE_W, TILE_H);
    lv_obj_set_style_radius(tile, 20, 0);
    lv_obj_set_style_border_width(tile, 0, 0);
    lv_obj_set_style_pad_all(tile, 8, 0);
    lv_obj_remove_flag(tile, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(tile, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(tile, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(tile, 4, 0);

    lv_obj_t *icon = lv_image_create(tile);
    lv_image_set_src(icon, kind_icon(receiver_kind(rx.model)));
    lv_obj_set_style_image_recolor_opa(icon, LV_OPA_COVER, 0);

    lv_obj_t *name = lv_label_create(tile);
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(name, &vk_font_20, 0);
    set_text(name, rx.name);
    // One line, cut with "..." (LONG_DOT needs a fixed height).
    lv_obj_set_size(name, TILE_W - 16, lv_font_get_line_height(&vk_font_20));

    lv_obj_add_flag(tile, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(tile, LV_OBJ_FLAG_CHECKABLE);
    if (on) {
        lv_obj_add_state(tile, LV_STATE_CHECKED);
    }
    char *copy = strdup(rx.name);
    lv_obj_add_event_cb(tile, tile_toggled, LV_EVENT_VALUE_CHANGED, copy);
    lv_obj_add_event_cb(
        tile, [](lv_event_t *e) { free(lv_event_get_user_data(e)); }, LV_EVENT_DELETE, copy);
    paint_tile(tile);
}

void fill_grid()
{
    static Receiver list[24];
    size_t n = receivers_known(list, 24);
    lv_obj_clean(s_room_list);
    auto rooms = settings_rooms();
    // Speakers that need a PIN or HomeKit pairing are left out: Vyknoll
    // only does transient pairing.
    size_t shown = 0;
    for (size_t i = 0; i < n; i++) {
        if (list[i].playable) {
            add_tile(s_room_list, list[i], room_selected(rooms, list[i].name));
            shown++;
        }
    }
    if (shown == 0) {
        lv_obj_t *l = lv_label_create(s_room_list);
        lv_label_set_text(l, "Looking for speakers...");
        lv_obj_set_style_text_color(l, lv_color_hex(MUTED), 0);
    }
}

void refresh_task(void *)
{
    // An empty list may just mean Wi-Fi is not up yet: try a few times.
    for (int attempt = 0; attempt < 3; attempt++) {
        Receiver probe;
        bool changed = receivers_refresh(2500);
        bool empty = receivers_known(&probe, 1) == 0;
        if (changed || empty) {
            DisplayLock lock;
            if (lv_screen_active() == s_rooms) {
                fill_grid();
            }
        }
        if (!empty) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    vTaskDelete(nullptr);
}

void open_rooms(lv_event_t *)
{
    fill_grid();
    lv_screen_load(s_rooms);
    xTaskCreate(refresh_task, "rooms", 6 * 1024, nullptr, 3, nullptr);
}

void build_rooms()
{
    s_rooms = lv_obj_create(nullptr);
    style_screen(s_rooms);
    lv_obj_set_style_pad_all(s_rooms, 16, 0);
    lv_obj_remove_flag(s_rooms, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *title = lv_label_create(s_rooms);
    lv_label_set_text(title, "Rooms");
    lv_obj_set_style_text_font(title, &vk_font_28, 0);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 4, 8);

    lv_obj_t *back = lv_button_create(s_rooms);
    lv_obj_set_size(back, 48, 48);
    lv_obj_set_style_bg_color(back, lv_color_hex(SURFACE), 0);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_shadow_width(back, 0, 0);
    lv_obj_align(back, LV_ALIGN_TOP_RIGHT, 0, 0);
    lv_obj_t *x = lv_label_create(back);
    lv_label_set_text(x, LV_SYMBOL_OK);
    lv_obj_center(x);
    lv_obj_add_event_cb(
        back, [](lv_event_t *) { lv_screen_load(s_main); }, LV_EVENT_CLICKED, nullptr);

    s_room_list = lv_obj_create(s_rooms);
    lv_obj_set_size(s_room_list, 3 * TILE_W + 2 * TILE_GAP, 3 * TILE_H + 2 * TILE_GAP);
    lv_obj_align(s_room_list, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_opa(s_room_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_room_list, 0, 0);
    lv_obj_set_style_pad_all(s_room_list, 0, 0);
    lv_obj_set_style_pad_gap(s_room_list, TILE_GAP, 0);
    lv_obj_set_flex_flow(s_room_list, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_scroll_dir(s_room_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_room_list, LV_SCROLLBAR_MODE_OFF);
}

// ---------------------------------------------------------------- albums
//
// Sample albums from Plex: tapping one does what placing its record does.

lv_obj_t *s_albums;      // browse screen: albums or playlists
lv_obj_t *s_album_list;
lv_obj_t *s_tab_albums, *s_tab_playlists;
bool s_show_playlists;
// Owned by the LVGL side (under DisplayLock).
std::vector<PlexAlbum> s_album_cache, s_playlist_cache;
bool s_browse_loaded;
constexpr int ALBUM_COUNT = 40;

// A row's user data: the key, a NUL, then the title (one allocation).
char *row_data(const std::string &key, const std::string &title)
{
    char *d = static_cast<char *>(malloc(key.size() + title.size() + 2));
    if (d) {
        memcpy(d, key.c_str(), key.size() + 1);
        memcpy(d + key.size() + 1, title.c_str(), title.size() + 1);
    }
    return d;
}

void album_chosen(lv_event_t *e)
{
    const char *key = static_cast<const char *>(lv_event_get_user_data(e));
    if (!key) {
        return;
    }
    const char *title = key + strlen(key) + 1;
    lv_screen_load(s_main);
    if (!app_play_album(plex_ref(key).c_str(), title)) {
        open_rooms(nullptr); // no room yet: pick one first
    }
}

void paint_tabs()
{
    for (lv_obj_t *t : {s_tab_albums, s_tab_playlists}) {
        bool on = (t == s_tab_playlists) == s_show_playlists;
        lv_obj_set_style_bg_color(t, lv_color_hex(on ? ACCENT : SURFACE), 0);
        lv_obj_set_style_text_color(lv_obj_get_child(t, 0), lv_color_hex(on ? BG : TEXT), 0);
    }
}

// Covers at the left of the rows, loaded one at a time by a background
// task while the list is on screen (rows in view first), from the SD card
// or Plex (art_load). Each is 56x56 RGB565 with an alpha plane that rounds
// its corners (LVGL's software renderer ignores an image's radius), 9.4 KB
// of PSRAM, freed when the list is rebuilt or closed.
constexpr int THUMB = 56;
constexpr int THUMB_RADIUS = 10;
constexpr int ROW_H = 72, ROW_GAP = 8;
constexpr int MAX_THUMBS = 64; // the playlist count has no limit

enum : uint8_t { THUMB_PENDING, THUMB_LOADING, THUMB_DONE };
struct ThumbRow {
    lv_obj_t *box; // placeholder frame
    lv_obj_t *img; // the cover, once loaded
    uint8_t state;
};
// Under DisplayLock. The rows array is in PSRAM; s_thumb_gen changes
// whenever it is replaced, so a load that finishes late is dropped.
ThumbRow *s_thumb_rows;
int s_thumb_count;
uint32_t s_thumb_gen;
bool s_thumb_task;

struct ThumbImage { // owned by its lv_image, freed when that is deleted
    lv_image_dsc_t dsc;
    uint8_t *px;
};

const std::vector<PlexAlbum> &shown_list()
{
    return s_show_playlists ? s_playlist_cache : s_album_cache;
}

// The list's rows are about to go (rebuilt or closed): forget them.
void thumbs_reset()
{
    s_thumb_gen++;
    heap_caps_free(s_thumb_rows);
    s_thumb_rows = nullptr;
    s_thumb_count = 0;
}

// The list closed: free the covers (the rows keep their placeholders; the
// list is filled again when it opens).
void thumbs_close()
{
    for (int i = 0; i < s_thumb_count; i++) {
        if (s_thumb_rows[i].img) {
            lv_obj_delete(s_thumb_rows[i].img);
        }
    }
    thumbs_reset();
}

// Next row to load: the first pending one from the top of the view,
// wrapping round. -1 when there is none or the list is not on screen.
int next_thumb()
{
    if (!s_thumb_rows || lv_screen_active() != s_albums) {
        return -1;
    }
    int first = lv_obj_get_scroll_y(s_album_list) / (ROW_H + ROW_GAP);
    first = first < 0 ? 0 : first >= s_thumb_count ? s_thumb_count - 1 : first;
    for (int k = 0; k < s_thumb_count; k++) {
        int i = (first + k) % s_thumb_count;
        if (s_thumb_rows[i].state == THUMB_PENDING) {
            return i;
        }
    }
    return -1;
}

// RGB565 THUMB x THUMB -> RGB565A8 with rounded, antialiased corners.
uint8_t *round_corners(uint16_t *px)
{
    constexpr size_t N = (size_t)THUMB * THUMB;
    auto *buf = static_cast<uint8_t *>(heap_caps_realloc(px, N * 3, MALLOC_CAP_SPIRAM));
    if (!buf) {
        heap_caps_free(px);
        return nullptr;
    }
    uint8_t *alpha = buf + N * 2;
    for (int y = 0; y < THUMB; y++) {
        for (int x = 0; x < THUMB; x++) {
            float cx = x + 0.5f, cy = y + 0.5f;
            float dx = cx < THUMB_RADIUS ? THUMB_RADIUS - cx
                       : cx > THUMB - THUMB_RADIUS ? cx - (THUMB - THUMB_RADIUS) : 0;
            float dy = cy < THUMB_RADIUS ? THUMB_RADIUS - cy
                       : cy > THUMB - THUMB_RADIUS ? cy - (THUMB - THUMB_RADIUS) : 0;
            float a = THUMB_RADIUS + 0.5f - sqrtf(dx * dx + dy * dy);
            alpha[y * THUMB + x] = a >= 1 ? 255 : a <= 0 ? 0 : (uint8_t)(a * 255);
        }
    }
    return buf;
}

void show_thumb(ThumbRow &row, uint8_t *px)
{
    auto *ti = static_cast<ThumbImage *>(heap_caps_calloc(1, sizeof(ThumbImage), MALLOC_CAP_SPIRAM));
    if (!ti) {
        heap_caps_free(px);
        return;
    }
    ti->px = px;
    ti->dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    ti->dsc.header.cf = LV_COLOR_FORMAT_RGB565A8;
    ti->dsc.header.w = THUMB;
    ti->dsc.header.h = THUMB;
    ti->dsc.header.stride = THUMB * 2; // of the RGB565 plane
    ti->dsc.data_size = (uint32_t)THUMB * THUMB * 3;
    ti->dsc.data = px;
    row.img = lv_image_create(row.box);
    lv_image_set_src(row.img, &ti->dsc);
    lv_obj_add_event_cb(
        row.img,
        [](lv_event_t *e) {
            auto *ti = static_cast<ThumbImage *>(lv_event_get_user_data(e));
            lv_image_cache_drop(&ti->dsc);
            heap_caps_free(ti->px);
            heap_caps_free(ti);
        },
        LV_EVENT_DELETE, ti);
}

void thumbs_task(void *)
{
    for (;;) {
        std::string thumb;
        int idx;
        uint32_t gen;
        {
            DisplayLock lock;
            idx = next_thumb();
            if (idx < 0) {
                s_thumb_task = false; // decided under the lock: thumbs_start sees it
                break;
            }
            s_thumb_rows[idx].state = THUMB_LOADING;
            thumb = shown_list()[idx].thumb;
            gen = s_thumb_gen;
        }
        uint16_t *px = art_load(thumb.c_str(), THUMB);
        uint8_t *rgba = px ? round_corners(px) : nullptr;
        DisplayLock lock;
        if (gen == s_thumb_gen && s_thumb_rows) {
            s_thumb_rows[idx].state = THUMB_DONE; // failed ones keep the placeholder
            if (rgba) {
                show_thumb(s_thumb_rows[idx], rgba);
            }
        } else {
            heap_caps_free(rgba);
        }
    }
    vTaskDeleteWithCaps(nullptr);
}

void thumbs_start()
{
    if (s_thumb_task || next_thumb() < 0) {
        return;
    }
    s_thumb_task = true;
    if (psram_task(thumbs_task, "thumbs", 6 * 1024, nullptr, 2, nullptr, 0) != pdPASS) {
        s_thumb_task = false;
    }
}

// A row's placeholder, which the cover covers once loaded.
lv_obj_t *thumb_box(lv_obj_t *row)
{
    lv_obj_t *box = lv_obj_create(row);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, THUMB, THUMB);
    lv_obj_set_pos(box, (ROW_H - THUMB) / 2, (ROW_H - THUMB) / 2);
    lv_obj_set_style_radius(box, THUMB_RADIUS, 0);
    lv_obj_set_style_bg_color(box, lv_color_hex(BG), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE); // taps go to the row
    lv_obj_t *note = lv_label_create(box);
    lv_label_set_text(note, s_show_playlists ? LV_SYMBOL_LIST : LV_SYMBOL_AUDIO);
    lv_obj_set_style_text_font(note, &vk_font_20, 0);
    lv_obj_set_style_text_color(note, lv_color_hex(MUTED), 0);
    lv_obj_center(note);
    return box;
}

void fill_albums()
{
    thumbs_reset(); // before the rows (and their covers) go
    paint_tabs();
    lv_obj_clean(s_album_list);
    const auto &list = s_show_playlists ? s_playlist_cache : s_album_cache;
    if (list.empty()) {
        lv_obj_t *l = lv_label_create(s_album_list);
        lv_label_set_text(l, !plex_configured() ? "Plex is not set up (menuconfig: Vyknoll)"
                             : !s_browse_loaded ? "Loading..."
                             : s_show_playlists ? "No playlists"
                                                : "Could not reach Plex");
        lv_obj_set_style_text_color(l, lv_color_hex(MUTED), 0);
        return;
    }
    int thumbs = (int)list.size() < MAX_THUMBS ? (int)list.size() : MAX_THUMBS;
    s_thumb_rows =
        static_cast<ThumbRow *>(heap_caps_calloc(thumbs, sizeof(ThumbRow), MALLOC_CAP_SPIRAM));
    s_thumb_count = s_thumb_rows ? thumbs : 0;
    int index = 0;
    for (const auto &a : list) {
        lv_obj_t *row = lv_obj_create(s_album_list);
        lv_obj_set_size(row, lv_pct(100), ROW_H);
        lv_obj_set_style_radius(row, 16, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(SURFACE), 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(ACCENT), LV_STATE_PRESSED);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *box = thumb_box(row);
        if (index < s_thumb_count) {
            s_thumb_rows[index] = {box, nullptr, a.thumb.empty() ? THUMB_DONE : THUMB_PENDING};
        }
        index++;

        // Text beside the cover.
        constexpr int TX = ROW_H + 4, TW = 448 - TX - 16;
        lv_obj_t *title = lv_label_create(row);
        lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
        lv_obj_set_size(title, TW, lv_font_get_line_height(&vk_font_20));
        lv_obj_set_style_text_font(title, &vk_font_20, 0);
        set_text(title, a.title.c_str());
        lv_obj_set_style_text_color(title, lv_color_hex(TEXT), 0);
        lv_obj_set_pos(title, TX, 12);
        lv_obj_t *artist = lv_label_create(row);
        lv_label_set_long_mode(artist, LV_LABEL_LONG_DOT);
        lv_obj_set_size(artist, TW, lv_font_get_line_height(&vk_font_14));
        lv_obj_set_style_text_font(artist, &vk_font_14, 0);
        set_text(artist, s_show_playlists ? (a.artist + "  " LV_SYMBOL_SHUFFLE "  shuffled").c_str()
                                          : a.artist.c_str());
        lv_obj_set_style_text_color(artist, lv_color_hex(MUTED), 0);
        lv_obj_set_pos(artist, TX, 42);

        char *key = row_data(a.key, a.title);
        lv_obj_add_event_cb(row, album_chosen, LV_EVENT_CLICKED, key);
        lv_obj_add_event_cb(
            row, [](lv_event_t *e) { free(lv_event_get_user_data(e)); }, LV_EVENT_DELETE, key);
    }
    if (lv_screen_active() == s_albums) {
        thumbs_start(); // else when the screen loads
    }
}

void albums_task(void *)
{
    auto *albums = new std::vector<PlexAlbum>(plex_recent_albums(ALBUM_COUNT));
    auto *playlists = new std::vector<PlexAlbum>(plex_playlists());
    {
        DisplayLock lock;
        // Rebuild only for a change: a rebuild drops the covers loaded so far.
        auto same = [](const std::vector<PlexAlbum> &a, const std::vector<PlexAlbum> &b) {
            if (a.size() != b.size()) {
                return false;
            }
            for (size_t i = 0; i < a.size(); i++) {
                if (a[i].key != b[i].key || a[i].title != b[i].title ||
                    a[i].artist != b[i].artist || a[i].thumb != b[i].thumb) {
                    return false;
                }
            }
            return true;
        };
        bool changed = !s_browse_loaded;
        if (!albums->empty() && !same(*albums, s_album_cache)) {
            s_album_cache = std::move(*albums);
            changed = true;
        }
        if (!playlists->empty() && !same(*playlists, s_playlist_cache)) {
            s_playlist_cache = std::move(*playlists);
            changed = true;
        }
        s_browse_loaded = true;
        if (changed && lv_screen_active() == s_albums) {
            fill_albums();
        }
    }
    delete albums;
    delete playlists;
    vTaskDeleteWithCaps(nullptr);
}

void open_albums(lv_event_t *)
{
    fill_albums();
    lv_screen_load(s_albums);
    if (plex_configured()) {
        psram_task(albums_task, "albums", 6 * 1024, nullptr, 3, nullptr, tskNO_AFFINITY);
    }
}

void build_albums()
{
    s_albums = lv_obj_create(nullptr);
    style_screen(s_albums);
    lv_obj_set_style_pad_all(s_albums, 16, 0);
    lv_obj_remove_flag(s_albums, LV_OBJ_FLAG_SCROLLABLE);
    // Albums | Playlists
    auto tab = [](const char *text, int x, bool playlists) {
        lv_obj_t *b = lv_button_create(s_albums);
        lv_obj_set_size(b, 168, 48);
        lv_obj_set_pos(b, x, 0);
        lv_obj_set_style_radius(b, 24, 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_t *l = lv_label_create(b);
        lv_label_set_text(l, text);
        lv_obj_set_style_text_font(l, &vk_font_20, 0);
        lv_obj_center(l);
        lv_obj_add_event_cb(
            b,
            [](lv_event_t *e) {
                s_show_playlists = lv_event_get_user_data(e) != nullptr;
                fill_albums();
                lv_obj_scroll_to_y(s_album_list, 0, LV_ANIM_OFF);
            },
            LV_EVENT_CLICKED, playlists ? (void *)1 : nullptr);
        return b;
    };
    s_tab_albums = tab("Albums", 0, false);
    s_tab_playlists = tab("Playlists", 176, true);

    lv_obj_t *back = lv_button_create(s_albums);
    lv_obj_set_size(back, 48, 48);
    lv_obj_set_style_bg_color(back, lv_color_hex(SURFACE), 0);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_shadow_width(back, 0, 0);
    lv_obj_align(back, LV_ALIGN_TOP_RIGHT, 0, 0);
    lv_obj_t *x = lv_label_create(back);
    lv_label_set_text(x, LV_SYMBOL_CLOSE);
    lv_obj_center(x);
    lv_obj_add_event_cb(
        back, [](lv_event_t *) { lv_screen_load(s_main); }, LV_EVENT_CLICKED, nullptr);

    s_album_list = lv_obj_create(s_albums);
    lv_obj_set_size(s_album_list, 448, 392);
    lv_obj_align(s_album_list, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_opa(s_album_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_album_list, 0, 0);
    lv_obj_set_style_pad_all(s_album_list, 0, 0);
    lv_obj_set_style_pad_row(s_album_list, 8, 0);
    lv_obj_set_flex_flow(s_album_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(s_album_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_album_list, LV_SCROLLBAR_MODE_OFF);

    // Covers load only while the list is on screen.
    lv_obj_add_event_cb(s_albums, [](lv_event_t *) { thumbs_start(); }, LV_EVENT_SCREEN_LOADED,
                        nullptr);
    lv_obj_add_event_cb(
        s_albums,
        [](lv_event_t *) {
            if (lv_screen_active() != s_albums) { // not a reload of the same screen
                thumbs_close();
            }
        },
        LV_EVENT_SCREEN_UNLOADED, nullptr);
}

// ---------------------------------------------------------------- now playing

void build_main()
{
    s_main = lv_obj_create(nullptr);
    style_screen(s_main);
    lv_obj_remove_flag(s_main, LV_OBJ_FLAG_SCROLLABLE);

    // Room selector
    lv_obj_t *room = s_room_btn = lv_button_create(s_main);
    lv_obj_set_size(room, 432, 56);
    lv_obj_set_pos(room, 0, 0);
    lv_obj_set_style_bg_color(room, lv_color_hex(SURFACE), 0);
    lv_obj_set_style_radius(room, 28, 0);
    lv_obj_set_style_shadow_width(room, 0, 0);
    s_room_btn_label = lv_label_create(room);
    lv_obj_set_style_text_font(s_room_btn_label, &vk_font_20, 0);
    lv_obj_center(s_room_btn_label);
    update_room_label();
    lv_obj_add_event_cb(room, open_rooms, LV_EVENT_CLICKED, nullptr);

    // Stop (what lifting the record will do), beside the room selector
    // while something plays.
    s_eject = lv_button_create(s_main);
    lv_obj_set_size(s_eject, 56, 56);
    lv_obj_set_pos(s_eject, 432 - 56, 0);
    lv_obj_set_style_bg_color(s_eject, lv_color_hex(SURFACE), 0);
    lv_obj_set_style_bg_color(s_eject, lv_color_hex(ACCENT), LV_STATE_PRESSED);
    lv_obj_set_style_radius(s_eject, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_shadow_width(s_eject, 0, 0);
    lv_obj_t *ej = lv_label_create(s_eject);
    lv_label_set_text(ej, LV_SYMBOL_STOP);
    lv_obj_set_style_text_font(ej, &vk_font_20, 0);
    lv_obj_center(ej);
    lv_obj_add_event_cb(s_eject, [](lv_event_t *) { player_stop(); }, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_flag(s_eject, LV_OBJ_FLAG_HIDDEN);

    // Cover (left) and track info (right of it while playing; centred
    // alone when idle, see apply_layout).
    s_art_box = lv_obj_create(s_main);
    lv_obj_set_size(s_art_box, ART_SIZE, ART_SIZE);
    lv_obj_set_pos(s_art_box, 0, 72);
    lv_obj_set_style_radius(s_art_box, 12, 0);
    lv_obj_set_style_clip_corner(s_art_box, true, 0);
    lv_obj_set_style_border_width(s_art_box, 0, 0);
    lv_obj_set_style_pad_all(s_art_box, 0, 0);
    lv_obj_set_style_bg_color(s_art_box, lv_color_hex(SURFACE), 0);
    lv_obj_remove_flag(s_art_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *note = lv_label_create(s_art_box);
    lv_label_set_text(note, LV_SYMBOL_AUDIO);
    lv_obj_set_style_text_font(note, &vk_font_28, 0);
    lv_obj_set_style_text_color(note, lv_color_hex(MUTED), 0);
    lv_obj_center(note);
    s_art = lv_image_create(s_art_box);
    lv_obj_center(s_art);
    lv_obj_add_flag(s_art, LV_OBJ_FLAG_HIDDEN);

    s_title = lv_label_create(s_main);
    s_artist = lv_label_create(s_main);
    lv_obj_set_style_text_color(s_artist, lv_color_hex(ACCENT), 0);
    s_album = lv_label_create(s_main);
    lv_obj_set_style_text_color(s_album, lv_color_hex(MUTED), 0);
    s_subtitle = lv_label_create(s_main);
    lv_obj_set_style_text_color(s_subtitle, lv_color_hex(MUTED), 0);

    s_progress = lv_bar_create(s_main);
    lv_obj_set_size(s_progress, 432, 6);
    lv_obj_set_pos(s_progress, 0, 284);
    lv_obj_set_style_bg_color(s_progress, lv_color_hex(SURFACE), 0);
    lv_obj_set_style_bg_color(s_progress, lv_color_hex(ACCENT), LV_PART_INDICATOR);
    lv_bar_set_range(s_progress, 0, 1000);

    s_hint = lv_label_create(s_main);
    lv_obj_set_style_text_color(s_hint, lv_color_hex(MUTED), 0);

    // Transport, in a transparent row so it hides as one.
    s_transport = lv_obj_create(s_main);
    lv_obj_set_size(s_transport, 432, 100);
    lv_obj_set_pos(s_transport, 0, 296);
    lv_obj_set_style_bg_opa(s_transport, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_transport, 0, 0);
    lv_obj_remove_flag(s_transport, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *prev =
        make_button(s_transport, LV_SYMBOL_PREV, 72, [](lv_event_t *) { player_prev(); });
    lv_obj_align(prev, LV_ALIGN_CENTER, -112, 0);
    lv_obj_t *play =
        make_button(s_transport, LV_SYMBOL_PLAY, 96, [](lv_event_t *) { player_pause(); });
    lv_obj_align(play, LV_ALIGN_CENTER, 0, 0);
    s_play_label = lv_obj_get_child(play, 0);
    lv_obj_t *next =
        make_button(s_transport, LV_SYMBOL_NEXT, 72, [](lv_event_t *) { player_next(); });
    lv_obj_align(next, LV_ALIGN_CENTER, 112, 0);

    // With no record on: a way to play one without a tag.
    s_browse = lv_button_create(s_main);
    lv_obj_set_size(s_browse, 280, 64);
    lv_obj_align(s_browse, LV_ALIGN_CENTER, 0, 60);
    lv_obj_set_style_bg_color(s_browse, lv_color_hex(SURFACE), 0);
    lv_obj_set_style_bg_color(s_browse, lv_color_hex(ACCENT), LV_STATE_PRESSED);
    lv_obj_set_style_radius(s_browse, 32, 0);
    lv_obj_set_style_shadow_width(s_browse, 0, 0);
    lv_obj_t *bl = lv_label_create(s_browse);
    lv_label_set_text(bl, LV_SYMBOL_LIST "  Browse music");
    lv_obj_set_style_text_font(bl, &vk_font_20, 0);
    lv_obj_center(bl);
    lv_obj_add_event_cb(s_browse, open_albums, LV_EVENT_CLICKED, nullptr);

    // Volume
    lv_obj_t *vol_icon = lv_label_create(s_main);
    lv_label_set_text(vol_icon, LV_SYMBOL_VOLUME_MID);
    lv_obj_set_style_text_color(vol_icon, lv_color_hex(MUTED), 0);
    lv_obj_align(vol_icon, LV_ALIGN_BOTTOM_LEFT, 0, -14);
    s_volume = lv_slider_create(s_main);
    lv_obj_set_size(s_volume, 360, 14);
    lv_obj_align(s_volume, LV_ALIGN_BOTTOM_RIGHT, -8, -18);
    lv_slider_set_range(s_volume, 0, 100);
    lv_obj_set_style_bg_color(s_volume, lv_color_hex(SURFACE), 0);
    lv_obj_set_style_bg_color(s_volume, lv_color_hex(ACCENT), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_volume, lv_color_hex(TEXT), LV_PART_KNOB);
    lv_obj_add_event_cb(
        s_volume,
        [](lv_event_t *e) {
            int v = lv_slider_get_value(static_cast<lv_obj_t *>(lv_event_get_target(e)));
            player_set_volume(v);
            settings_set_volume(v);
        },
        LV_EVENT_RELEASED, nullptr);
}

void label_style(lv_obj_t *l, const lv_font_t *font, int x, int y, int w, int lines,
                 lv_text_align_t align)
{
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_align(l, align, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_set_size(l, w, lv_font_get_line_height(font) * lines);
    lv_obj_set_pos(l, x, y);
}

// Idle: "Place a record" centred, with a hint (connecting, errors) under
// it. Connecting and playing: cover on the left, title, artist, album and
// a status line beside it; transport and progress only while playing.
void apply_layout(Layout layout)
{
    if (s_layout == layout) {
        return;
    }
    s_layout = layout;
    bool active = layout != IDLE;
    if (active) {
        constexpr int X = ART_SIZE + 16, W = 432 - ART_SIZE - 16;
        label_style(s_title, &vk_font_28, X, 72, W, 3, LV_TEXT_ALIGN_LEFT);
        label_style(s_artist, &vk_font_20, X, 182, W, 1, LV_TEXT_ALIGN_LEFT);
        label_style(s_album, &vk_font_14, X, 210, W, 2, LV_TEXT_ALIGN_LEFT);
        label_style(s_subtitle, &vk_font_14, X, 250, W, 1, LV_TEXT_ALIGN_LEFT);
        lv_obj_remove_flag(s_art_box, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_browse, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_hint, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_eject, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_width(s_room_btn, 432 - 56 - 12);
    } else {
        label_style(s_title, &vk_font_28, 0, 96, 432, 1, LV_TEXT_ALIGN_CENTER);
        label_style(s_hint, &vk_font_20, 0, 140, 432, 2, LV_TEXT_ALIGN_CENTER);
        lv_obj_add_flag(s_art_box, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_browse, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_hint, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_eject, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_width(s_room_btn, 432);
        lv_label_set_text(s_artist, "");
        lv_label_set_text(s_album, "");
        lv_label_set_text(s_subtitle, "");
    }
    if (layout == PLAYING) {
        lv_obj_remove_flag(s_transport, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_transport, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_progress, LV_OBJ_FLAG_HIDDEN);
    }
}

void fmt_time(char *out, size_t len, uint32_t ms)
{
    snprintf(out, len, "%lu:%02lu", (unsigned long)(ms / 60000), (unsigned long)(ms / 1000 % 60));
}

void refresh(lv_timer_t *)
{
    PlayerStatus st = player_status();
    update_quiet(st.state);
    bool active = st.state == PlayerState::Playing || st.state == PlayerState::Paused;
    // Connecting shows what is coming: "Loading" (and the title, if the
    // play came from the screen) while the track list is fetched, then the
    // album once it is known.
    bool connecting = st.state == PlayerState::Connecting;
    Layout layout = active ? PLAYING : connecting ? CONNECTING : IDLE;

    apply_layout(layout);
    art_request(layout != IDLE ? st.art : "");
    if (layout == CONNECTING) {
        const char *title = st.album[0] ? st.album : st.pending_title;
        std::string placeholder =
            st.loading ? "Loading..." : std::string("Connecting to ") + st.receiver + "...";
        set_text(s_title, title[0] ? title : placeholder.c_str());
        set_text(s_artist, st.artist);
        lv_label_set_text(s_album, "");
        std::string line;
        if (title[0]) {
            line = std::string(st.shuffled ? LV_SYMBOL_SHUFFLE "  " : "") +
                   (st.loading ? std::string("Loading...")
                               : std::string("Connecting to ") + st.receiver + "...");
        }
        set_text(s_subtitle, line.c_str());
    } else if (active) {
        set_text(s_title, st.track);
        set_text(s_artist, st.artist);
        set_text(s_album, st.album);
        char line[96], pos[16], dur[16];
        fmt_time(pos, sizeof(pos), st.position_ms);
        fmt_time(dur, sizeof(dur), st.duration_ms);
        const char *shuffle = st.shuffled ? LV_SYMBOL_SHUFFLE "  " : "";
        if (st.loading) {
            snprintf(line, sizeof(line), "%sLoading track %d of %d...", shuffle,
                     st.track_index + 1, st.track_count);
        } else if (st.state == PlayerState::Paused) {
            snprintf(line, sizeof(line), "%sPaused  -  %d of %d  -  %s", shuffle,
                     st.track_index + 1, st.track_count, pos);
        } else if (st.duration_ms > 0) {
            snprintf(line, sizeof(line), "%s%d of %d  -  %s / %s", shuffle, st.track_index + 1,
                     st.track_count, pos, dur);
        } else {
            snprintf(line, sizeof(line), "%s%d of %d  -  %s", shuffle, st.track_index + 1,
                     st.track_count, pos);
        }
        set_text(s_subtitle, line);
    } else if (st.state == PlayerState::Error) {
        lv_label_set_text(s_title, "Could not play");
        set_text(s_hint, st.message[0] ? st.message : "");
    } else {
        lv_label_set_text(s_title, "Place a record");
        set_text(s_hint, st.state == PlayerState::Connecting ? "Connecting..." : "");
    }

    if (active && st.duration_ms > 0) {
        int permille = (int)((uint64_t)st.position_ms * 1000 / st.duration_ms);
        lv_bar_set_value(s_progress, permille > 1000 ? 1000 : permille, LV_ANIM_OFF);
        lv_obj_remove_flag(s_progress, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_progress, LV_OBJ_FLAG_HIDDEN);
    }
    lv_label_set_text(s_play_label,
                      st.state == PlayerState::Playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);

    if (st.volume != s_last_volume && !lv_obj_has_state(s_volume, LV_STATE_PRESSED)) {
        lv_slider_set_value(s_volume, st.volume, LV_ANIM_OFF);
        s_last_volume = st.volume;
    }
}

} // namespace

void ui_start()
{
    DisplayLock lock;
    build_main();
    build_rooms();
    build_albums();
    build_quiet();
    s_quiet_seconds = settings_quiet_seconds();
    lv_screen_load(s_main);
    refresh(nullptr);
    lv_timer_create(refresh, 500, nullptr);
}

void ui_set_art(uint16_t *pixels, int w, int h)
{
    DisplayLock lock;
    uint16_t *old = s_art_pixels;
    if (pixels) {
        s_art_dsc = {};
        s_art_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        s_art_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
        s_art_dsc.header.w = w;
        s_art_dsc.header.h = h;
        s_art_dsc.header.stride = w * 2;
        s_art_dsc.data_size = (uint32_t)w * h * 2;
        s_art_dsc.data = reinterpret_cast<const uint8_t *>(pixels);
        lv_image_cache_drop(&s_art_dsc);
        lv_image_set_src(s_art, &s_art_dsc);
        lv_obj_remove_flag(s_art, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_art, LV_OBJ_FLAG_HIDDEN); // its old source is not drawn again
    }
    s_art_pixels = pixels;
    heap_caps_free(old);
}

void ui_set_quiet_seconds(int seconds)
{
    DisplayLock lock;
    s_quiet_seconds = seconds;
    wake();
}

void ui_wake()
{
    DisplayLock lock;
    wake();
}

void ui_open_albums()
{
    DisplayLock lock;
    open_albums(nullptr);
}

void ui_open_rooms()
{
    DisplayLock lock;
    open_rooms(nullptr);
}

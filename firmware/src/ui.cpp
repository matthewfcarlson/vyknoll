#include "ui.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <strings.h>
#include <vector>

#include "display.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "player.h"
#include "receivers.h"
#include "settings.h"

extern "C" {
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

lv_obj_t *s_rooms;      // room picker screen
lv_obj_t *s_room_list;

int s_last_volume = -1;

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
    lv_obj_set_style_text_font(l, &lv_font_montserrat_28, 0);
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
        lv_label_set_text_fmt(s_room_btn_label, LV_SYMBOL_AUDIO "  %s", rooms[0].c_str());
    } else {
        lv_label_set_text_fmt(s_room_btn_label, LV_SYMBOL_AUDIO "  %s + %u", rooms[0].c_str(),
                              (unsigned)(rooms.size() - 1));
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
    lv_label_set_text(name, rx.name);
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(name, &lv_font_montserrat_20, 0);
    // One line, cut with "..." (LONG_DOT needs a fixed height).
    lv_obj_set_size(name, TILE_W - 16, lv_font_get_line_height(&lv_font_montserrat_20));

    if (!rx.playable) {
        // Needs a PIN or HomeKit pairing, which Vyknoll does not do.
        lv_obj_t *note = lv_label_create(tile);
        lv_label_set_text(note, "Needs pairing");
        lv_obj_set_style_text_font(note, &lv_font_montserrat_14, 0);
        lv_obj_set_style_opa(tile, LV_OPA_40, 0);
        paint_tile(tile);
        return;
    }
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
    // Playable speakers first, then the ones that need pairing.
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < n; i++) {
            if (list[i].playable == (pass == 0)) {
                add_tile(s_room_list, list[i], room_selected(rooms, list[i].name));
            }
        }
    }
    if (n == 0) {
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
    lv_obj_set_style_text_font(title, &lv_font_montserrat_28, 0);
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

// ---------------------------------------------------------------- now playing

void build_main()
{
    s_main = lv_obj_create(nullptr);
    style_screen(s_main);
    lv_obj_remove_flag(s_main, LV_OBJ_FLAG_SCROLLABLE);

    // Room selector
    lv_obj_t *room = lv_button_create(s_main);
    lv_obj_set_size(room, 432, 56);
    lv_obj_align(room, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(room, lv_color_hex(SURFACE), 0);
    lv_obj_set_style_radius(room, 28, 0);
    lv_obj_set_style_shadow_width(room, 0, 0);
    s_room_btn_label = lv_label_create(room);
    lv_obj_set_style_text_font(s_room_btn_label, &lv_font_montserrat_20, 0);
    lv_obj_center(s_room_btn_label);
    update_room_label();
    lv_obj_add_event_cb(room, open_rooms, LV_EVENT_CLICKED, nullptr);

    // Track info
    s_title = lv_label_create(s_main);
    lv_obj_set_width(s_title, 432);
    lv_label_set_long_mode(s_title, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_font(s_title, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_align(s_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_title, LV_ALIGN_TOP_MID, 0, 96);

    s_artist = lv_label_create(s_main);
    lv_obj_set_width(s_artist, 432);
    lv_label_set_long_mode(s_artist, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(s_artist, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_align(s_artist, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_artist, lv_color_hex(ACCENT), 0);
    lv_obj_align(s_artist, LV_ALIGN_TOP_MID, 0, 134);

    s_subtitle = lv_label_create(s_main);
    lv_obj_set_style_text_color(s_subtitle, lv_color_hex(MUTED), 0);
    lv_obj_set_style_text_font(s_subtitle, &lv_font_montserrat_20, 0);
    lv_obj_align(s_subtitle, LV_ALIGN_TOP_MID, 0, 166);

    s_progress = lv_bar_create(s_main);
    lv_obj_set_size(s_progress, 360, 6);
    lv_obj_align(s_progress, LV_ALIGN_TOP_MID, 0, 202);
    lv_obj_set_style_bg_color(s_progress, lv_color_hex(SURFACE), 0);
    lv_obj_set_style_bg_color(s_progress, lv_color_hex(ACCENT), LV_PART_INDICATOR);
    lv_bar_set_range(s_progress, 0, 1000);

    s_hint = lv_label_create(s_main);
    lv_obj_set_style_text_color(s_hint, lv_color_hex(MUTED), 0);
    lv_obj_align(s_hint, LV_ALIGN_TOP_MID, 0, 220);

    // Transport
    lv_obj_t *prev = make_button(s_main, LV_SYMBOL_PREV, 72, [](lv_event_t *) { player_prev(); });
    lv_obj_align(prev, LV_ALIGN_CENTER, -112, 60);
    lv_obj_t *play =
        make_button(s_main, LV_SYMBOL_PLAY, 96, [](lv_event_t *) { player_pause(); });
    lv_obj_align(play, LV_ALIGN_CENTER, 0, 60);
    s_play_label = lv_obj_get_child(play, 0);
    lv_obj_t *next = make_button(s_main, LV_SYMBOL_NEXT, 72, [](lv_event_t *) { player_next(); });
    lv_obj_align(next, LV_ALIGN_CENTER, 112, 60);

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

void refresh(lv_timer_t *)
{
    PlayerStatus st = player_status();
    bool active = st.state == PlayerState::Playing || st.state == PlayerState::Paused;

    if (active) {
        lv_label_set_text(s_title, st.track);
        lv_label_set_text(s_artist, st.artist);
        char pos[24];
        snprintf(pos, sizeof(pos), "%lu:%02lu", (unsigned long)(st.position_ms / 60000),
                 (unsigned long)(st.position_ms / 1000 % 60));
        if (st.duration_ms > 0) {
            size_t n = strlen(pos);
            snprintf(pos + n, sizeof(pos) - n, " / %lu:%02lu",
                     (unsigned long)(st.duration_ms / 60000),
                     (unsigned long)(st.duration_ms / 1000 % 60));
        }
        lv_label_set_text_fmt(s_subtitle, "Track %d of %d  -  %s", st.track_index + 1,
                              st.track_count, pos);
        lv_label_set_text(s_hint, st.state == PlayerState::Paused ? "Paused" : "");
    } else {
        lv_label_set_text(s_title, "Place a record");
        lv_label_set_text(s_artist, "");
        lv_label_set_text(s_subtitle, "");
        lv_label_set_text(s_hint, st.state == PlayerState::Connecting ? "Connecting..."
                                  : st.state == PlayerState::Error    ? "Could not play"
                                                                      : "");
    }
    int permille = 0;
    if (active && st.duration_ms > 0) {
        permille = (int)((uint64_t)st.position_ms * 1000 / st.duration_ms);
    }
    lv_bar_set_value(s_progress, permille > 1000 ? 1000 : permille, LV_ANIM_OFF);
    if (active && st.duration_ms == 0) {
        lv_obj_add_flag(s_progress, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(s_progress, LV_OBJ_FLAG_HIDDEN);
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
    lv_screen_load(s_main);
    refresh(nullptr);
    lv_timer_create(refresh, 500, nullptr);
}

void ui_open_rooms()
{
    DisplayLock lock;
    open_rooms(nullptr);
}

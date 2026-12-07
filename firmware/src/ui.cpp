#include "ui.h"

#include <cstdio>
#include <cstring>
#include <string>

#include "display.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "player.h"
#include "receivers.h"
#include "settings.h"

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

struct ScanResult {
    Receiver list[24];
    size_t count;
};

void open_rooms(lv_event_t *);

void room_chosen(lv_event_t *e)
{
    const char *name = static_cast<const char *>(lv_event_get_user_data(e));
    settings_set_room(name);
    lv_label_set_text_fmt(s_room_btn_label, LV_SYMBOL_AUDIO "  %s", name);
    lv_screen_load(s_main);
}

void show_scan_results(ScanResult *r)
{
    DisplayLock lock;
    lv_obj_clean(s_room_list);
    std::string current = settings_room();
    for (size_t i = 0; i < r->count; i++) {
        if (!r->list[i].playable) {
            continue;
        }
        lv_obj_t *b = lv_list_add_button(s_room_list, LV_SYMBOL_AUDIO, r->list[i].name);
        lv_obj_set_height(b, 64);
        lv_obj_set_style_text_font(b, &lv_font_montserrat_20, 0);
        if (current == r->list[i].name) {
            lv_obj_set_style_text_color(b, lv_color_hex(ACCENT), 0);
        }
        // Names live as long as the list: copy them onto the heap with the button.
        char *name = strdup(r->list[i].name);
        lv_obj_add_event_cb(b, room_chosen, LV_EVENT_CLICKED, name);
        lv_obj_add_event_cb(
            b, [](lv_event_t *ev) { free(lv_event_get_user_data(ev)); }, LV_EVENT_DELETE, name);
    }
    if (lv_obj_get_child_count(s_room_list) == 0) {
        lv_obj_t *b = lv_list_add_button(s_room_list, LV_SYMBOL_REFRESH,
                                         "No speakers found. Tap to search again.");
        lv_obj_set_height(b, 64);
        lv_obj_add_event_cb(b, open_rooms, LV_EVENT_CLICKED, nullptr);
    }
    delete r;
}

void scan_task(void *)
{
    auto *r = new ScanResult();
    // Right after boot Wi-Fi may not be up yet: try a few times.
    for (int attempt = 0; attempt < 3; attempt++) {
        r->count = receivers_scan(r->list, 24, 2500);
        bool any = false;
        for (size_t i = 0; i < r->count; i++) {
            any |= r->list[i].playable;
        }
        if (any) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    show_scan_results(r);
    vTaskDelete(nullptr);
}

void open_rooms(lv_event_t *)
{
    lv_obj_clean(s_room_list);
    lv_obj_t *t = lv_list_add_text(s_room_list, "Looking for speakers...");
    lv_obj_set_style_bg_opa(t, LV_OPA_TRANSP, 0);
    lv_obj_set_style_text_color(t, lv_color_hex(TEXT), 0);
    lv_screen_load(s_rooms);
    xTaskCreate(scan_task, "scan", 6 * 1024, nullptr, 3, nullptr);
}

void build_rooms()
{
    s_rooms = lv_obj_create(nullptr);
    style_screen(s_rooms);
    lv_obj_t *title = lv_label_create(s_rooms);
    lv_label_set_text(title, "Choose a room");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_28, 0);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 0);

    lv_obj_t *back = lv_button_create(s_rooms);
    lv_obj_set_size(back, 56, 56);
    lv_obj_set_style_bg_color(back, lv_color_hex(SURFACE), 0);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    lv_obj_align(back, LV_ALIGN_TOP_RIGHT, 0, -8);
    lv_obj_t *x = lv_label_create(back);
    lv_label_set_text(x, LV_SYMBOL_CLOSE);
    lv_obj_center(x);
    lv_obj_add_event_cb(
        back, [](lv_event_t *) { lv_screen_load(s_main); }, LV_EVENT_CLICKED, nullptr);

    s_room_list = lv_list_create(s_rooms);
    lv_obj_set_size(s_room_list, 432, 360);
    lv_obj_align(s_room_list, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(s_room_list, lv_color_hex(BG), 0);
    lv_obj_set_style_border_width(s_room_list, 0, 0);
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
    std::string r = settings_room();
    lv_label_set_text_fmt(s_room_btn_label, LV_SYMBOL_AUDIO "  %s",
                          r.empty() ? "Choose a room" : r.c_str());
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

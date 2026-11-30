#include "dashboard.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <string>

#include <esp_log.h>
#include <esp_netif.h>
#include <esp_sntp.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lvgl.h>

#include "application.h"
#include "board.h"
#include "device_state.h"
#include "display/lvgl_display/lvgl_theme.h"
#include "face/face_portrait.h"
#include "music/music_tester.h"

#define TAG "Dashboard"

LV_FONT_DECLARE(BUILTIN_TEXT_FONT);

namespace {

// ---------------------------------------------------------------- palette
constexpr uint32_t kBg = 0x0b2226;
constexpr uint32_t kBarBg = 0x081a1d;
constexpr uint32_t kCardBg = 0x103034;
constexpr uint32_t kCardLine = 0x2d6f78;
constexpr uint32_t kCyan = 0x7fe3e8;
constexpr uint32_t kDim = 0x4f9aa3;
constexpr uint32_t kWhite = 0xf2fbfc;
constexpr uint32_t kGreen = 0x63d69b;
constexpr uint32_t kWarm = 0xffb066;
constexpr uint32_t kBlue = 0x4fa3ff;

// ---------------------------------------------------------------- geometry
// Screen is 320x240: top bar 0..26, content 28..208, bottom strip 210..240.
constexpr int kScreenW = 320;
constexpr int kScreenH = 240;

constexpr int kLeftX = 4;
constexpr int kLeftY = 28;
constexpr int kLeftW = 150;
constexpr int kLeftH = 180;
constexpr int kPortraitInset = 6;
constexpr int kPortraitW = kLeftW - 2 * kPortraitInset;
constexpr int kPortraitH = kLeftH - 2 * kPortraitInset;

constexpr int kRightX = 158;
constexpr int kRightW = 158;
// «Сейчас играет» has the height the wind row used to take, so a long
// «исполнитель — название» can wrap instead of being cut at the card edge.
constexpr int kMediaY = 28;
constexpr int kMediaH = 180;

// ---------------------------------------------------------------- state
struct Ui {
    lv_obj_t* root = nullptr;

    lv_obj_t* wifi[3] = {};
    lv_obj_t* state_text = nullptr;
    lv_obj_t* clock_text = nullptr;
    lv_obj_t* volume_text = nullptr;

    lv_obj_t* frame = nullptr;
    lv_obj_t* picture = nullptr;
    int frame_index = 0;
    const lv_font_t* font = nullptr;

    lv_obj_t* station_text = nullptr;
    lv_obj_t* header_text = nullptr;
    lv_obj_t* city_text = nullptr;

    lv_obj_t* degree = nullptr;
    lv_obj_t* minus = nullptr;

    lv_obj_t* sun = nullptr;
    lv_obj_t* ray[4] = {};
    lv_obj_t* cloud[4] = {};
    lv_obj_t* drop[3] = {};
    lv_obj_t* flake[3] = {};
    lv_obj_t* fog[3] = {};
    lv_obj_t* bolt[2] = {};

    int last_volume = -1;
    int last_rssi = 1000;
    int last_state = -1;
    std::string last_clock;
    std::string last_station;
    std::string last_city;
    bool title_known = false;
    bool last_playing = false;
    int tick = 0;
    bool built = false;
};

Ui g_ui;

// ---------------------------------------------------------------- helpers
lv_obj_t* Panel(lv_obj_t* parent, int x, int y, int w, int h, uint32_t bg, int radius,
                uint32_t border, int border_width) {
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_style_bg_color(o, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, radius, 0);
    if (border_width > 0) {
        lv_obj_set_style_border_width(o, border_width, 0);
        lv_obj_set_style_border_color(o, lv_color_hex(border), 0);
        lv_obj_set_style_border_opa(o, LV_OPA_COVER, 0);
    }
    return o;
}

lv_obj_t* Rect(lv_obj_t* parent, int x, int y, int w, int h, uint32_t color, int radius = 0) {
    return Panel(parent, x, y, w, h, color, radius, 0, 0);
}

lv_obj_t* Ring(lv_obj_t* parent, int x, int y, int size, uint32_t color, int width) {
    lv_obj_t* o = Panel(parent, x, y, size, size, color, LV_RADIUS_CIRCLE, 0, 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(o, width, 0);
    lv_obj_set_style_border_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_border_opa(o, LV_OPA_COVER, 0);
    return o;
}

lv_obj_t* Poly(lv_obj_t* parent, int x, int y, const lv_point_precise_t* points, int count,
               uint32_t color, int width) {
    lv_obj_t* o = lv_line_create(parent);
    lv_line_set_points(o, points, count);
    lv_obj_set_style_line_width(o, width, 0);
    lv_obj_set_style_line_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_line_rounded(o, true, 0);
    lv_obj_set_pos(o, x, y);
    return o;
}

lv_obj_t* Text(lv_obj_t* parent, int x, int y, int w, const char* text, uint32_t color,
               lv_text_align_t align = LV_TEXT_ALIGN_LEFT) {
    lv_obj_t* l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, g_ui.font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(l, align, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
    lv_obj_set_pos(l, x, y);
    if (w > 0) {
        lv_obj_set_width(l, w);
    }
    lv_label_set_text(l, text);
    return l;
}

// The theme font is the one the whole UI draws Russian with: it is loaded from assets at boot
// (font_noto_sans_common_*) and carries the full Cyrillic set, while the compiled-in
// BUILTIN_TEXT_FONT subset is missing letters — it rendered «РАДИО» as «РАИО».
const lv_font_t* ThemeFont() {
    auto* display = Board::GetInstance().GetDisplay();
    if (display != nullptr) {
        auto* theme = static_cast<LvglTheme*>(display->GetTheme());
        if (theme != nullptr && theme->text_font() != nullptr) {
            const lv_font_t* font = theme->text_font()->font();
            if (font != nullptr && font->dsc != BUILTIN_TEXT_FONT.dsc) {
                return font;
            }
        }
    }
    // Before the assets are applied the theme still wraps the compiled-in font in a heap object
    // that SetTextFont later destroys; hand out the static font instead of a dangling wrapper.
    return &BUILTIN_TEXT_FONT;
}

// ---------------------------------------------------------------- top bar
void BuildTopBar(lv_obj_t* root) {
    lv_obj_t* bar = Panel(root, 0, 0, kScreenW, 26, kBarBg, 0, 0, 0);
    Rect(root, 0, 25, kScreenW, 1, kCardLine);

    // signal bars, lit from the RSSI the Wi-Fi driver reports
    for (int i = 0; i < 3; ++i) {
        int h = 4 + i * 2;
        g_ui.wifi[i] = Rect(bar, 6 + i * 5, 19 - h, 3, h, kCardLine, 1);
    }

    g_ui.state_text = Text(bar, 24, 0, 140, "\xd0\x93\xd0\xbe\xd1\x82\xd0\xbe\xd0\xb2", kGreen);
    g_ui.clock_text = Text(bar, 186, 0, 56, "--:--", kWhite, LV_TEXT_ALIGN_RIGHT);

    // speaker glyph: body plus two sound chevrons
    Rect(bar, 250, 10, 4, 6, kCyan, 1);
    static const lv_point_precise_t kWave1[] = {{255, 9}, {257, 13}, {255, 17}};
    static const lv_point_precise_t kWave2[] = {{259, 7}, {262, 13}, {259, 19}};
    Poly(bar, 0, 0, kWave1, 3, kCyan, 1);
    Poly(bar, 0, 0, kWave2, 3, kCyan, 1);
    g_ui.volume_text = Text(bar, 280, 0, 32, "0", kWhite, LV_TEXT_ALIGN_RIGHT);
}

// ---------------------------------------------------------------- portrait
void BuildPortrait(lv_obj_t* root) {
    lv_obj_t* card = Panel(root, kLeftX, kLeftY, kLeftW, kLeftH, kCardBg, 10, kCardLine, 1);

    lv_obj_t* holder = Panel(card, kPortraitInset, kPortraitInset, kPortraitW, kPortraitH, kBg, 8,
                             0, 0);
    lv_obj_set_style_clip_corner(holder, true, 0);

    lv_obj_t* picture = lv_image_create(holder);
    lv_image_set_src(picture, &face_frames[0]);
    lv_obj_set_pos(picture, 0, 0);
    g_ui.picture = picture;

    // border drawn after the picture so it stays on top; its colour tracks the device state
    g_ui.frame = Panel(card, kPortraitInset, kPortraitInset, kPortraitW, kPortraitH, kBg, 8,
                       kCardLine, 2);
    lv_obj_set_style_bg_opa(g_ui.frame, LV_OPA_TRANSP, 0);
}

// ---------------------------------------------------------------- media card
void BuildMedia(lv_obj_t* root) {
    lv_obj_t* card = Panel(root, kRightX, kMediaY, kRightW, kMediaH, kCardBg, 8, kCardLine, 1);

    g_ui.header_text = Text(card, 8, 2, kRightW - 16,
                            "\xd0\xa1\xd0\xb5\xd0\xb9\xd1\x87\xd0\xb0\xd1\x81 "
                            "\xd0\xb8\xd0\xb3\xd1\x80\xd0\xb0\xd0\xb5\xd1\x82",
                            kDim);

    g_ui.station_text = lv_label_create(card);
    lv_obj_set_style_text_font(g_ui.station_text, g_ui.font, 0);
    lv_obj_set_style_text_color(g_ui.station_text, lv_color_hex(kDim), 0);
    lv_obj_set_style_text_align(g_ui.station_text, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_line_space(g_ui.station_text, 2, 0);
    lv_label_set_long_mode(g_ui.station_text, LV_LABEL_LONG_WRAP);
    lv_obj_set_pos(g_ui.station_text, 8, 30);
    lv_obj_set_width(g_ui.station_text, kRightW - 16);
    lv_label_set_text(g_ui.station_text,
                      "\xd0\x9d\xd0\xb5 \xd0\xb8\xd0\xb3\xd1\x80\xd0\xb0\xd0\xb5\xd1\x82");
    g_ui.last_station.clear();
}

// ---------------------------------------------------------------- bottom strip
// Seven status lamps rather than buttons: the panel has no touch, so each icon simply lights up
// while its condition is true and stays dim otherwise.
constexpr uint32_t kIconOff = 0x24505a;
constexpr int kIconLamps = 6;

lv_obj_t* g_icon_parts[kIconLamps][8];
int g_icon_part_count[kIconLamps];
int g_icon_state[kIconLamps];  // -1 means "not set yet"

void IconPart(int index, lv_obj_t* object) {
    if (object == nullptr) {
        return;
    }
    if (g_icon_part_count[index] < 8) {
        g_icon_parts[index][g_icon_part_count[index]++] = object;
    }
}

void SetIconActive(int index, bool active) {
    if (index < 0 || index >= kIconLamps) {
        return;
    }
    int wanted = active ? 1 : 0;
    if (g_icon_state[index] == wanted) {
        return;
    }
    g_icon_state[index] = wanted;
    uint32_t color = active ? kCyan : kIconOff;
    for (int i = 0; i < g_icon_part_count[index]; ++i) {
        lv_obj_t* object = g_icon_parts[index][i];
        lv_obj_set_style_line_color(object, lv_color_hex(color), 0);
        lv_obj_set_style_bg_color(object, lv_color_hex(color), 0);
        lv_obj_set_style_border_color(object, lv_color_hex(color), 0);
    }
}

void BuildNavIcon(lv_obj_t* root, int center, int index) {
    const int x = center - 8;
    const int y = 217;

    switch (index) {
        case 0: {  // assistant at rest
            static const lv_point_precise_t kRoof[] = {{2, 8}, {8, 2}, {14, 8}};
            static const lv_point_precise_t kBody[] = {{4, 8}, {4, 14}, {12, 14}, {12, 8}};
            IconPart(index, Poly(root, x, y, kRoof, 3, kCyan, 2));
            IconPart(index, Poly(root, x, y, kBody, 4, kCyan, 2));
            break;
        }
        case 1: {  // music playing
            static const lv_point_precise_t kCase[] = {{2, 13}, {2, 6}, {14, 6}, {14, 13}, {2, 13}};
            static const lv_point_precise_t kAntenna[] = {{10, 6}, {15, 1}};
            IconPart(index, Poly(root, x, y, kCase, 5, kCyan, 2));
            IconPart(index, Poly(root, x, y, kAntenna, 2, kCyan, 1));
            IconPart(index, Ring(root, x + 4, y + 8, 4, kDim, 1));
            IconPart(index, Rect(root, x + 10, y + 9, 2, 2, kDim, 1));
            break;
        }
        case 2: {  // track title known
            static const lv_point_precise_t kStem[] = {{6, 12}, {6, 3}, {13, 1}};
            IconPart(index, Poly(root, x, y, kStem, 3, kCyan, 2));
            IconPart(index, Rect(root, x + 2, y + 11, 5, 4, kCyan, 2));
            break;
        }
        case 3: {  // network up
            static const lv_point_precise_t kFrame[] = {{2, 4}, {14, 4}, {14, 14}, {2, 14}, {2, 4}};
            static const lv_point_precise_t kPlay[] = {{6, 7}, {6, 12}, {10, 9}, {6, 7}};
            IconPart(index, Poly(root, x, y, kFrame, 5, kCyan, 1));
            IconPart(index, Poly(root, x, y, kPlay, 4, kCyan, 1));
            break;
        }
        case 4: {  // clock synchronised
            static const lv_point_precise_t kHour[] = {{8, 5}, {8, 9}};
            static const lv_point_precise_t kMinute[] = {{8, 9}, {12, 11}};
            IconPart(index, Ring(root, x + 2, y + 2, 12, kCyan, 2));
            IconPart(index, Poly(root, x, y, kHour, 2, kCyan, 1));
            IconPart(index, Poly(root, x, y, kMinute, 2, kCyan, 1));
            break;
        }
        default: {  // speaker volume above zero
            static const lv_point_precise_t kWave1[] = {{9, 4}, {12, 8}, {9, 12}};
            static const lv_point_precise_t kWave2[] = {{12, 2}, {16, 8}, {12, 14}};
            IconPart(index, Rect(root, x + 2, y + 5, 5, 6, kCyan, 1));
            IconPart(index, Poly(root, x, y, kWave1, 3, kCyan, 1));
            IconPart(index, Poly(root, x, y, kWave2, 3, kCyan, 1));
            break;
        }
    }
}

void BuildNav(lv_obj_t* root) {
    Panel(root, 0, 210, kScreenW, 30, kBarBg, 0, 0, 0);
    Rect(root, 0, 210, kScreenW, 1, kCardLine);
    for (int i = 0; i < kIconLamps; ++i) {
        g_icon_state[i] = -1;
        g_icon_part_count[i] = 0;
    }
    for (int i = 0; i < kIconLamps; ++i) {
        BuildNavIcon(root, 23 + i * 54, i);
    }
}

// ---------------------------------------------------------------- clock
// SNTP is started from a task that waits for the station address, so the poll cannot run
// against an interface that does not exist yet.
void ClockTask(void*) {
    for (int attempt = 0; attempt < 150; ++attempt) {
        esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        esp_netif_ip_info_t info = {};
        if (netif != nullptr && esp_netif_get_ip_info(netif, &info) == ESP_OK &&
            info.ip.addr != 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_init();
    vTaskDelete(nullptr);
}

void StartClock() {
    setenv("TZ", "YEKT-5", 1);
    tzset();
    if (xTaskCreate(ClockTask, "clock", 4096, nullptr, 2, nullptr) != pdPASS) {
        ESP_LOGW(TAG, "clock task could not be created");
    }
}

std::string ClockText() {
    time_t now = time(nullptr);
    struct tm local = {};
    localtime_r(&now, &local);
    if (local.tm_year + 1900 < 2024) {
        return "--:--";
    }
    char buf[8];
    snprintf(buf, sizeof(buf), "%02d:%02d", local.tm_hour, local.tm_min);
    return std::string(buf);
}

// ---------------------------------------------------------------- build
void Build() {
    g_ui.font = ThemeFont();

    g_ui.root = Panel(lv_layer_top(), 0, 0, kScreenW, kScreenH, kBg, 0, 0, 0);

    BuildTopBar(g_ui.root);
    BuildPortrait(g_ui.root);
    BuildMedia(g_ui.root);
    BuildNav(g_ui.root);

    lv_obj_add_flag(g_ui.tens.box, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(g_ui.units.box, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(g_ui.degree, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(g_ui.minus, LV_OBJ_FLAG_HIDDEN);

    g_ui.built = true;
    ESP_LOGI(TAG, "dashboard built");
}

// ---------------------------------------------------------------- update
const char* StateText(DeviceState state) {
    switch (state) {
        case kDeviceStateIdle:
            return "\xd0\x93\xd0\xbe\xd1\x82\xd0\xbe\xd0\xb2";  // Готов
        case kDeviceStateConnecting:
            return "\xd0\xa1\xd0\xb2\xd1\x8f\xd0\xb7\xd1\x8c";  // Связь
        case kDeviceStateListening:
            return "\xd0\xa1\xd0\xbb\xd1\x83\xd1\x88\xd0\xb0\xd1\x8e";  // Слушаю
        case kDeviceStateSpeaking:
            return "\xd0\x93\xd0\xbe\xd0\xb2\xd0\xbe\xd1\x80\xd1\x8e";  // Говорю
        case kDeviceStateNotifying:
            return "\xd0\x97\xd0\xb2\xd0\xbe\xd0\xbd\xd0\xbe\xd0\xba";  // Звонок
        case kDeviceStateUpgrading:
            return "\xd0\x9e\xd0\xb1\xd0\xbd\xd0\xbe\xd0\xb2\xd0\xbb\xd0\xb5\xd0\xbd\xd0\xb8\xd0\xb5";
        case kDeviceStateActivating:
            return "\xd0\x9d\xd0\xb0\xd1\x81\xd1\x82\xd1\x80\xd0\xbe\xd0\xb9\xd0\xba\xd0\xb0";
        case kDeviceStateWifiConfiguring:
            return "Wi-Fi";
        case kDeviceStateFatalError:
            return "\xd0\x9e\xd1\x88\xd0\xb8\xd0\xb1\xd0\xba\xd0\xb0";  // Ошибка
        default:
            return "...";
    }
}

void UpdateState() {
    DeviceState state = Application::GetInstance().GetDeviceState();
    if (static_cast<int>(state) == g_ui.last_state) {
        return;
    }
    g_ui.last_state = static_cast<int>(state);

    lv_label_set_text(g_ui.state_text, StateText(state));

    uint32_t color = kCardLine;
    if (state == kDeviceStateListening || state == kDeviceStateConnecting) {
        color = kBlue;
    } else if (state == kDeviceStateSpeaking) {
        color = kWarm;
    } else if (state == kDeviceStateIdle) {
        color = kCyan;
    }
    lv_obj_set_style_border_color(g_ui.frame, lv_color_hex(color), 0);
    lv_obj_set_style_text_color(g_ui.state_text,
                                lv_color_hex(color == kCardLine ? kDim : color), 0);
}

void UpdateSignal() {
    wifi_ap_record_t ap = {};
    int rssi = 0;
    bool linked = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
    if (linked) {
        rssi = ap.rssi;
    }
    if (rssi == g_ui.last_rssi) {
        return;
    }
    g_ui.last_rssi = rssi;

    int lit = 0;
    if (linked) {
        lit = rssi > -60 ? 3 : (rssi > -75 ? 2 : 1);
    }
    for (int i = 0; i < 3; ++i) {
        lv_obj_set_style_bg_color(g_ui.wifi[i], lv_color_hex(i < lit ? kCyan : kCardLine), 0);
    }
}

void UpdateVolume() {
    auto* codec = Board::GetInstance().GetAudioCodec();
    if (codec == nullptr) {
        return;
    }
    int volume = codec->output_volume();
    if (volume == g_ui.last_volume) {
        return;
    }
    g_ui.last_volume = volume;
    lv_label_set_text(g_ui.volume_text, std::to_string(volume).c_str());
}

void UpdateClock() {
    std::string now = ClockText();
    if (now == g_ui.last_clock) {
        return;
    }
    bool first = g_ui.last_clock.size() != 5 || g_ui.last_clock == "--:--";
    g_ui.last_clock = now;
    lv_label_set_text(g_ui.clock_text, now.c_str());
    if (first) {
        // OTA also sets the clock at boot, shifted by the offset its server reports, so print the
        // raw epoch next to the rendered time to tell a real sync from that shifted value.
        ESP_LOGI(TAG, "clock: epoch=%ld local=%s", static_cast<long>(time(nullptr)), now.c_str());
    }
}

void UpdateMedia() {
    std::string status = MusicTester::GetInstance().Status();
    bool playing = status != "idle";

    // the card names the track that is on the air; «Моя волна» stands in until a title arrives
    std::string line;
    if (playing) {
        line = MusicTester::GetInstance().CurrentTitle();
        if (line.empty()) {
            line = "\xd0\x9c\xd0\xbe\xd1\x8f \xd0\xb2\xd0\xbe\xd0\xbb\xd0\xbd\xd0\xb0";
        }
    } else {
        line = "\xd0\x9d\xd0\xb5 \xd0\xb8\xd0\xb3\xd1\x80\xd0\xb0\xd0\xb5\xd1\x82";
    }

    if (playing != g_ui.last_playing) {
        g_ui.last_playing = playing;
        g_ui.last_station.clear();  // force the label below to be rewritten
    }
    g_ui.title_known = playing && !MusicTester::GetInstance().CurrentTitle().empty();
    if (line != g_ui.last_station) {
        g_ui.last_station = line;
        lv_label_set_text(g_ui.station_text, line.c_str());
        lv_obj_set_style_text_color(g_ui.station_text, lv_color_hex(playing ? kWhite : kDim), 0);
    }
}

void Tick(lv_timer_t*) {
    DeviceState state = Application::GetInstance().GetDeviceState();

    if (!g_ui.built) {
        // The setup and activation screens belong to the firmware UI: stay out of the way until
        // the device is actually running, otherwise the Wi-Fi QR code would be covered.
        if (state == kDeviceStateStarting || state == kDeviceStateWifiConfiguring ||
            state == kDeviceStateActivating) {
            return;
        }
        Build();
        return;
    }

    g_ui.tick++;

    if (state == kDeviceStateWifiConfiguring || state == kDeviceStateActivating ||
        state == kDeviceStateUpgrading) {
        lv_obj_add_flag(g_ui.root, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_clear_flag(g_ui.root, LV_OBJ_FLAG_HIDDEN);

    // the dashboard is built before Application installs the assets font, so follow the theme
    // until the full-Cyrillic one is in place
    const lv_font_t* font = ThemeFont();
    if (font != g_ui.font) {
        g_ui.font = font;
        lv_obj_set_style_text_font(g_ui.state_text, font, 0);
        lv_obj_set_style_text_font(g_ui.clock_text, font, 0);
        lv_obj_set_style_text_font(g_ui.volume_text, font, 0);
        lv_obj_set_style_text_font(g_ui.station_text, font, 0);
        lv_obj_set_style_text_font(g_ui.header_text, font, 0);
        lv_obj_set_style_text_font(g_ui.city_text, font, 0);
        ESP_LOGI(TAG, "dashboard font refreshed");
    }

    UpdateState();
    UpdateSignal();
    UpdateVolume();
    UpdateClock();
    UpdateMedia();

    SetIconActive(0, state == kDeviceStateIdle);
    SetIconActive(1, g_ui.last_playing);
    SetIconActive(2, g_ui.last_playing && g_ui.title_known);
    SetIconActive(3, g_ui.last_rssi != 0 && g_ui.last_rssi != 1000);
    SetIconActive(4, !g_ui.last_clock.empty() && g_ui.last_clock != "--:--");
    SetIconActive(5, g_ui.last_volume > 0);

    // the portrait is a short loop of stills cut from the clip; two swaps a second is enough
    // and each swap costs a 46 KB redraw, which the board feels while decoding music
    if (g_ui.picture != nullptr && face_frame_count > 1 && (g_ui.tick % 2) == 0) {
        g_ui.frame_index = (g_ui.frame_index + 1) % face_frame_count;
        lv_image_set_src(g_ui.picture, &face_frames[g_ui.frame_index]);
    }
}

}  // namespace

void InitializeDashboard() {
    StartClock();
    // 250 ms is plenty: the panels only change when new data arrives
    lv_timer_create(Tick, 250, nullptr);
    ESP_LOGI(TAG, "dashboard timer started");
}

#include "weather.h"

#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>

#include <cJSON.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "board.h"

#define TAG "Weather"

namespace {

// Keyless: ipinfo.io answers {"city":"Yekaterinburg","loc":"56.8389,60.6057",...} for the
// address the router presents, and open-meteo then takes those coordinates directly.
constexpr const char* kGeoUrl = "https://ipinfo.io/json";
constexpr const char* kForecastPrefix = "https://api.open-meteo.com/v1/forecast?";
constexpr const char* kForecastArgs =
    "&current=temperature_2m,weather_code,wind_speed_10m&wind_speed_unit=ms&timezone=auto";

constexpr int64_t kHourUs = 3600LL * 1000 * 1000;
constexpr int64_t kRetryUs = 5LL * 60 * 1000 * 1000;

volatile int g_temp = 0;
volatile int g_code = -1;
volatile int g_wind10 = 0;
volatile bool g_ready = false;

std::mutex g_city_mutex;
std::string g_city;

std::string HttpGet(const std::string& url, int timeout_ms) {
    auto http = Board::GetInstance().GetNetwork()->CreateHttp(3);
    if (!http) {
        return std::string();
    }
    http->SetTimeout(timeout_ms);
    http->SetHeader("Accept", "application/json");
    http->SetHeader("Accept-Encoding", "identity");
    http->SetHeader("User-Agent", "xiaozhi-esp32");

    auto opened = http->Open("GET", url);
    if (!opened) {
        ESP_LOGW(TAG, "open failed: %s", opened.error().ToString().c_str());
        http->Close();
        return std::string();
    }
    auto status = http->GetStatusCode();
    if (!status || *status < 200 || *status >= 300) {
        ESP_LOGW(TAG, "http status %d for %s", status ? *status : -1, url.c_str());
        http->Close();
        return std::string();
    }

    std::string body;
    char buffer[512];
    while (body.size() < 8192) {
        auto read = http->Read(buffer, sizeof(buffer));
        if (!read || *read == 0) {
            break;
        }
        body.append(buffer, *read);
    }
    http->Close();
    return body;
}

// A padded address, so a short body can be parsed by the length-taking parser.
cJSON* Parse(const std::string& body) {
    if (body.empty()) {
        return nullptr;
    }
    return cJSON_ParseWithLength(body.c_str(), body.size());
}

std::string CurrentIp() {
    esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif == nullptr) {
        return std::string();
    }
    esp_netif_ip_info_t info = {};
    if (esp_netif_get_ip_info(netif, &info) != ESP_OK || info.ip.addr == 0) {
        return std::string();
    }
    char buffer[20];
    snprintf(buffer, sizeof(buffer), IPSTR, IP2STR(&info.ip));
    return std::string(buffer);
}

// Fills latitude/longitude and the city name from the public address.
bool DetectLocation(double& latitude, double& longitude, std::string& city,
                    std::string& public_ip) {
    std::string body = HttpGet(kGeoUrl, 15000);
    cJSON* root = Parse(body);
    if (root == nullptr) {
        ESP_LOGW(TAG, "location: no answer");
        return false;
    }

    const cJSON* loc = cJSON_GetObjectItem(root, "loc");
    const cJSON* name = cJSON_GetObjectItem(root, "city");
    const cJSON* address = cJSON_GetObjectItem(root, "ip");
    if (cJSON_IsString(address) && address->valuestring != nullptr) {
        public_ip = address->valuestring;
    }
    bool ok = false;
    if (cJSON_IsString(loc) && loc->valuestring != nullptr) {
        double lat = 0.0;
        double lon = 0.0;
        if (sscanf(loc->valuestring, "%lf,%lf", &lat, &lon) == 2) {
            latitude = lat;
            longitude = lon;
            ok = true;
        }
    }
    if (cJSON_IsString(name) && name->valuestring != nullptr) {
        city = name->valuestring;
    }
    cJSON_Delete(root);

    if (ok) {
        ESP_LOGI(TAG, "location: %s (%.4f, %.4f)", city.c_str(), latitude, longitude);
    } else {
        ESP_LOGW(TAG, "location: no coordinates in the answer");
    }
    return ok;
}

bool FetchWeather(double latitude, double longitude) {
    char url[256];
    snprintf(url, sizeof(url), "%slatitude=%.4f&longitude=%.4f%s", kForecastPrefix, latitude,
             longitude, kForecastArgs);

    std::string body = HttpGet(url, 15000);
    cJSON* root = Parse(body);
    if (root == nullptr) {
        ESP_LOGW(TAG, "forecast: bad json");
        return false;
    }

    const cJSON* current = cJSON_GetObjectItem(root, "current");
    const cJSON* temp = cJSON_GetObjectItem(current, "temperature_2m");
    const cJSON* code = cJSON_GetObjectItem(current, "weather_code");
    const cJSON* wind = cJSON_GetObjectItem(current, "wind_speed_10m");
    bool ok = cJSON_IsNumber(temp) && cJSON_IsNumber(code);
    if (ok) {
        g_temp = static_cast<int>(std::lround(temp->valuedouble));
        g_code = code->valueint;
        g_wind10 = cJSON_IsNumber(wind) ? static_cast<int>(std::lround(wind->valuedouble * 10.0))
                                        : 0;
        g_ready = true;
        ESP_LOGI(TAG, "%d C, wmo %d, wind %d.%d m/s", g_temp, g_code, g_wind10 / 10, g_wind10 % 10);
    }
    cJSON_Delete(root);
    return ok;
}


void WeatherTask(void*) {
    // The local address proved unreliable to read, and it is not what matters anyway: the public
    // address is what decides the place. It is checked every five minutes, and the forecast is
    // fetched when it changes (a new network) or when the hour is up.
    std::string last_public_ip;
    int64_t next_fetch_us = 0;
    double latitude = 56.8389;
    double longitude = 60.6057;

    ESP_LOGI(TAG, "weather task started");
    vTaskDelay(pdMS_TO_TICKS(5000));

    while (true) {
        int64_t now = esp_timer_get_time();
        std::string public_ip;
        std::string city;
        double lat = latitude;
        double lon = longitude;

        bool located = DetectLocation(lat, lon, city, public_ip);
        bool new_network = located && !public_ip.empty() && public_ip != last_public_ip;
        bool hour_up = now >= next_fetch_us;

        if (located) {
            latitude = lat;
            longitude = lon;
            last_public_ip = public_ip;
            if (!city.empty()) {
                std::lock_guard<std::mutex> lock(g_city_mutex);
                g_city = city;
            }
        }

        if (located && (new_network || hour_up || !g_ready)) {
            ESP_LOGI(TAG, "refresh for %s (%s)", city.c_str(), public_ip.c_str());
            bool ok = FetchWeather(latitude, longitude);
            ESP_LOGI(TAG, "refresh %s", ok ? "ok" : "failed");
            next_fetch_us = now + (ok ? kHourUs : kRetryUs);
        } else if (!located) {
            next_fetch_us = now + kGeoRetryUs;
        }

        // five minutes: cheap enough for the free location service, quick enough to notice a new network
        vTaskDelay(pdMS_TO_TICKS(5 * 60 * 1000));
    }
}

}  // namespace

bool GetWeather(int& temp_c, int& wmo_code, float& wind_mps) {
    if (!g_ready) {
        return false;
    }
    temp_c = g_temp;
    wmo_code = g_code;
    wind_mps = static_cast<float>(g_wind10) / 10.0f;
    return true;
}

std::string GetWeatherCity() {
    std::lock_guard<std::mutex> lock(g_city_mutex);
    return g_city;
}

void InitializeWeather() {
    if (xTaskCreate(WeatherTask, "weather", 24576, nullptr, 2, nullptr) != pdPASS) {
        ESP_LOGW(TAG, "weather task could not be created");
    }
}

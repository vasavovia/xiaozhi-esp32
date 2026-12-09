#include "music_tester.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include <esp_heap_caps.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include "driver/usb_serial_jtag.h"
#include <fcntl.h>
#include <unistd.h>
#include "esp_audio_dec.h"
#include "esp_audio_dec_default.h"
#include "esp_audio_enc.h"
#include "esp_audio_types.h"
#include "esp_opus_enc.h"

#include "application.h"
#include "audio/audio_service.h"
#include "board.h"
#include "device_state.h"
#include "mcp_server.h"
#include "music/radio_stations.h"
#include "music/yandex_music.h"
#include "protocols/protocol.h"

#define TAG "MusicPlayer"

namespace {

constexpr int kOutputRate = ESP_AUDIO_SAMPLE_RATE_24K;
constexpr int kFrameSamples = kOutputRate * OPUS_FRAME_DURATION_MS / 1000;
// The stream stalls, and a long wait is what empties the buffer. Measured: the larger the cushion,
// the longer the socket sits unread and the more often the server drops it (15 reconnects at 8 s,
// 25 at 12 s). So read almost continuously and reopen quickly: 1.5 s to notice, 0.6 s to reopen.
constexpr int kHttpTimeoutMs = 1500;

int16_t ToMono(const int16_t* frame, int channels) {    if (channels <= 1) {
        return frame[0];
    }
    if (channels == 2) {
        int sum = static_cast<int>(frame[0]) + static_cast<int>(frame[1]);
        return static_cast<int16_t>(sum / 2);
    }
    return frame[0];
}

// Yandex closes a stream that is read only at playback speed: once the cushion is full the TCP
// window is shut, the server sits idle and drops the connection, and every drop costs a TLS
// handshake heard as a gap. So the body is consumed as fast as the link gives it and the encoded
// frames wait in PSRAM, where a minute of audio fits without touching the internal heap that
// LVGL and the audio pipeline share. When the ring fills, the connection is closed on purpose
// with tens of seconds still in hand, and reopened once half of it has been played.
class FrameRing {
public:
    bool Allocate(size_t bytes) {
        data_ = static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (data_ == nullptr) {
            return false;
        }
        capacity_ = bytes;
        return true;
    }

    void Release() {
        if (data_ != nullptr) {
            heap_caps_free(data_);
            data_ = nullptr;
        }
    }

    size_t Free() const { return capacity_ - used_; }
    size_t Used() const { return used_; }
    size_t Capacity() const { return capacity_; }
    size_t Frames() const { return frames_; }

    // Length-prefixed so frames of different sizes share one buffer: two bytes of little-endian
    // length, then the payload.
    bool Put(const uint8_t* src, size_t len) {
        if (len > 0xFFFF || Free() < len + 2) {
            return false;
        }
        const uint8_t header[2] = {static_cast<uint8_t>(len & 0xFF),
                                   static_cast<uint8_t>((len >> 8) & 0xFF)};
        CopyIn(header, 2);
        CopyIn(src, len);
        used_ += len + 2;
        frames_++;
        return true;
    }

    bool Pop(std::vector<uint8_t>& out) {
        if (frames_ == 0) {
            return false;
        }
        uint8_t header[2];
        CopyOut(header, 2);
        const size_t len = header[0] | (static_cast<size_t>(header[1]) << 8);
        out.resize(len);
        CopyOut(out.data(), len);
        used_ -= len + 2;
        frames_--;
        return true;
    }

private:
    void CopyIn(const uint8_t* src, size_t len) {
        const size_t first = std::min(len, capacity_ - head_);
        std::memcpy(data_ + head_, src, first);
        if (len > first) {
            std::memcpy(data_, src + first, len - first);
        }
        head_ = (head_ + len) % capacity_;
    }

    void CopyOut(uint8_t* dst, size_t len) {
        const size_t first = std::min(len, capacity_ - tail_);
        std::memcpy(dst, data_ + tail_, first);
        if (len > first) {
            std::memcpy(dst + first, data_, len - first);
        }
        tail_ = (tail_ + len) % capacity_;
    }

    uint8_t* data_ = nullptr;
    size_t capacity_ = 0;
    size_t head_ = 0;
    size_t tail_ = 0;
    size_t used_ = 0;
    size_t frames_ = 0;
};

// Music plays only while the assistant is not talking or listening: those states share the
// decode queue with TTS. Booting states (starting, activating, wifi configuring) are fine.
bool AssistantBusy() {
    switch (Application::GetInstance().GetDeviceState()) {
        case kDeviceStateConnecting:
        case kDeviceStateListening:
        case kDeviceStateSpeaking:
        case kDeviceStateNotifying:
        case kDeviceStateUpgrading:
        case kDeviceStateAudioTesting:
            return true;
        default:
            return false;
    }
}

// Lower-cases ASCII and the Russian Cyrillic block, so «Европа» and «европа» compare equal.
std::string LowerUtf8(const std::string& input) {
    std::string out = input;
    for (size_t i = 0; i + 1 < out.size(); ++i) {
        unsigned char lead = static_cast<unsigned char>(out[i]);
        unsigned char tail = static_cast<unsigned char>(out[i + 1]);
        if (lead == 0xD0) {
            if (tail >= 0x90 && tail <= 0x9F) {  // А..П -> а..п
                out[i + 1] = static_cast<char>(tail + 0x20);
            } else if (tail >= 0xA0 && tail <= 0xAF) {  // Р..Я -> р..я
                out[i] = static_cast<char>(0xD1);
                out[i + 1] = static_cast<char>(tail - 0x20);
            } else if (tail == 0x81) {  // Ё -> ё
                out[i] = static_cast<char>(0xD1);
                out[i + 1] = static_cast<char>(0x91);
            }
        }
    }
    for (char& ch : out) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return out;
}

int FindStation(const std::string& name) {
    if (name.empty()) {
        return -1;
    }
    std::string wanted = LowerUtf8(name);
    for (int i = 0; i < kRadioStationCount; ++i) {
        std::string candidate = LowerUtf8(kRadioStations[i].name);
        if (candidate.find(wanted) != std::string::npos ||
            wanted.find(candidate) != std::string::npos) {
            return i;
        }
    }
    return -1;
}

}  // namespace

MusicTester& MusicTester::GetInstance() {
    static MusicTester instance;
    return instance;
}

bool MusicTester::StopRequested() {
    std::lock_guard<std::mutex> lock(mutex_);
    return stop_requested_;
}

bool MusicTester::StartUrl(const std::string& url, std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (task_handle_ != nullptr) {
        stop_requested_ = true;
        error = "already playing, stop requested";
        return false;
    }
    url_ = url;
    playlist_.clear();
    playlist_mode_ = false;
    shuffle_mode_ = false;
    radio_mode_ = false;
    stop_requested_ = false;
    if (xTaskCreate(WorkerEntry, "music_player", 24576, this, 3, &task_handle_) != pdPASS) {
        task_handle_ = nullptr;
        error = "task create failed";
        return false;
    }
    return true;
}

bool MusicTester::StartRadio(const std::string& name, std::string& error) {
    int index = FindStation(name);
    // An unrecognised name must not silently start whatever station happens to be current:
    // the caller (voice tool or /play?radio=) needs to hear that the station is unknown.
    if (index < 0 && !name.empty()) {
        error = "unknown station: " + name;
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (task_handle_ != nullptr) {
        if (radio_mode_) {
            // «включи Ретро» while the radio is already on is a switch, not an error: the worker
            // drops the current stream and re-reads the index, so the new station starts at once.
            if (index >= 0) {
                radio_index_ = index;
            }
            skip_requested_ = true;
            switch_requested_ = true;
            ESP_LOGI(TAG, "Radio switch: %s", kRadioStations[radio_index_].name);
            return true;
        }
        stop_requested_ = true;
        error = "already playing, stop requested";
        return false;
    }
    if (index >= 0) {
        radio_index_ = index;
    }
    radio_mode_ = true;
    playlist_mode_ = false;
    shuffle_mode_ = false;
    url_.clear();
    playlist_.clear();
    stop_requested_ = false;
    skip_requested_ = false;
    switch_requested_ = false;
    if (xTaskCreate(WorkerEntry, "music_player", 24576, this, 3, &task_handle_) != pdPASS) {
        task_handle_ = nullptr;
        error = "task create failed";
        return false;
    }
    ESP_LOGI(TAG, "Radio start: %s", kRadioStations[radio_index_].name);
    return true;
}

void MusicTester::NextStation() {
    std::lock_guard<std::mutex> lock(mutex_);
    skip_requested_ = true;
}

std::string MusicTester::CurrentStation() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (radio_index_ < 0 || radio_index_ >= kRadioStationCount) {
        return std::string();
    }
    return std::string(kRadioStations[radio_index_].name);
}

bool MusicTester::StartPlaylist(const std::string& playlist, std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (task_handle_ != nullptr) {
        stop_requested_ = true;
        error = "already playing, stop requested";
        return false;
    }
    playlist_ = playlist;
    url_.clear();
    playlist_mode_ = true;
    shuffle_mode_ = false;
    radio_mode_ = false;
    stop_requested_ = false;
    if (xTaskCreate(WorkerEntry, "music_player", 24576, this, 3, &task_handle_) != pdPASS) {
        task_handle_ = nullptr;
        error = "task create failed";
        return false;
    }
    return true;
}

bool MusicTester::StartMusic(std::string& error) {
    // Streaming needs the radio awake: with modem sleep (the log's «Set ps type: 2») the board
    // pulled about 20 KB/s while 192 kbps needs 24, so the I2S starved and the music gap-gapped.
    esp_err_t ps = esp_wifi_set_ps(WIFI_PS_NONE);
    if (ps != ESP_OK) {
        ESP_LOGW(TAG, "Could not turn off Wi-Fi power save: %d", static_cast<int>(ps));
    } else {
        ESP_LOGI(TAG, "Wi-Fi power save off for streaming");
    }

    if (IsPlaying()) {
        bool stopping = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping = stop_requested_;
            if (!stopping) {
                stop_requested_ = true;
            }
        }
        if (!stopping) {
            error = "already playing, stop requested";
            return false;
        }
        // the previous stop is still winding down: let it finish, then start
        if (!WaitForWorkerExit(5000)) {
            error = "still stopping, try again";
            return false;
        }
    }
    std::lock_guard<std::mutex> lock(mutex_);
    playlist_.clear();
    url_.clear();
    playlist_mode_ = false;
    shuffle_mode_ = true;
    radio_mode_ = false;
    stop_requested_ = false;
    if (xTaskCreate(WorkerEntry, "music_player", 24576, this, 3, &task_handle_) != pdPASS) {
        task_handle_ = nullptr;
        error = "task create failed";
        return false;
    }
    return true;
}

bool MusicTester::Toggle(std::string& error) {
    int64_t now = esp_timer_get_time();
    // a bouncing contact must not start and stop the wave inside one press
    if (now - last_toggle_us_ < 700000) {
        ESP_LOGI(TAG, "Toggle ignored (debounce)");
        return true;
    }
    last_toggle_us_ = now;

    if (IsPlaying()) {
        bool stopping = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping = stop_requested_;
            if (!stopping) {
                stop_requested_ = true;
                ESP_LOGI(TAG, "Toggle: stop requested");
            }
        }
        if (!stopping) {
            return true;
        }
        // already stopping, so this press means "start again"
        if (!WaitForWorkerExit(5000)) {
            error = "still stopping, try again";
            return false;
        }
    }
    return StartMusic(error);
}

bool MusicTester::WaitForWorkerExit(int timeout_ms) {
    for (int waited = 0; waited < timeout_ms; waited += 100) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (task_handle_ == nullptr) {
                return true;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    std::lock_guard<std::mutex> lock(mutex_);
    return task_handle_ == nullptr;
}

void MusicTester::NextTrack() {
    std::lock_guard<std::mutex> lock(mutex_);
    skip_requested_ = true;
    ESP_LOGI(TAG, "Next track requested");
}

void MusicTester::Stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    stop_requested_ = true;
}

std::string MusicTester::CurrentTitle() {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_title_;
}

bool MusicTester::IsPlaying() {
    std::lock_guard<std::mutex> lock(mutex_);
    return task_handle_ != nullptr;
}

std::string MusicTester::Status() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (task_handle_ == nullptr) {
        return "idle";
    }
    if (radio_mode_) {
        if (radio_index_ >= 0 && radio_index_ < kRadioStationCount) {
            return "playing radio: " + std::string(kRadioStations[radio_index_].name);
        }
        return "playing radio";
    }
    if (shuffle_mode_) {
        return "playing liked music";
    }
    if (playlist_mode_) {
        return "playing playlist '" + playlist_ + "'";
    }
    return "playing " + url_;
}

void MusicTester::WorkerEntry(void* arg) {
    static_cast<MusicTester*>(arg)->WorkerTask();
    vTaskDelete(nullptr);
}

void MusicTester::WorkerTask() {
    std::string url;
    std::string playlist;
    bool playlist_mode = false;
    bool shuffle_mode = false;
    bool radio_mode = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        url = url_;
        playlist = playlist_;
        playlist_mode = playlist_mode_;
        shuffle_mode = shuffle_mode_;
        radio_mode = radio_mode_;
    }

    // A voice request arrives while the assistant is still saying "playing": wait for it to
    // fall silent instead of aborting the request.
    for (int attempt = 0; attempt < 150 && !StopRequested() && AssistantBusy(); attempt++) {
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (StopRequested()) {
        std::lock_guard<std::mutex> lock(mutex_);
        task_handle_ = nullptr;
        stop_requested_ = false;
        ESP_LOGI(TAG, "Playback cancelled before start");
        return;
    }

    if (radio_mode) {
        PlayRadio();
    } else if (shuffle_mode) {
        YandexMusic client;
        PlayShuffledLikes(client);
    } else if (playlist_mode) {
        YandexMusic client;
        std::vector<YmTrack> tracks;
        std::string error;
        if (client.ResolvePlaylist(playlist, tracks, error)) {
            ESP_LOGI(TAG, "Playlist has %u tracks", static_cast<unsigned>(tracks.size()));
            int consecutive_skips = 0;
            for (const auto& track : tracks) {
                if (StopRequested() || AssistantBusy()) {
                    break;
                }
                std::string stream_url;
                std::string stream_codec;
                if (!client.ResolveTrackUrl(track.id, stream_url, stream_codec, error)) {
                    ESP_LOGW(TAG, "Skip %s: %s", track.title.c_str(), error.c_str());
                    if (++consecutive_skips >= 3) {
                        vTaskDelay(pdMS_TO_TICKS(5000));
                        if (consecutive_skips >= 6) {
                            ESP_LOGW(TAG, "Several lookups failed in a row, giving up on the list");
                            break;
                        }
                    }
                    continue;
                }
                consecutive_skips = 0;
                ESP_LOGI(TAG, "Track: %s", track.title.c_str());
                StreamOne(stream_url, stream_codec);
            }
        } else {
            ESP_LOGE(TAG, "Playlist resolve failed: %s", error.c_str());
        }
    } else {
        StreamOne(url, "mp3");
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        task_handle_ = nullptr;
        stop_requested_ = false;
    }
    ESP_LOGI(TAG, "Playback finished");
}

// Internet radio: each station plays until it fails or the listener asks for the next one,
// then the player moves down the list and wraps around — the stream never ends by itself.
void MusicTester::PlayRadio() {
    while (!StopRequested() && !AssistantBusy()) {
        std::string station_name;
        std::string station_url;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (radio_index_ < 0 || radio_index_ >= kRadioStationCount) {
                radio_index_ = 0;
            }
            station_name = kRadioStations[radio_index_].name;
            station_url = kRadioStations[radio_index_].url;
            skip_requested_ = false;
        }
        ESP_LOGI(TAG, "Radio: %s", station_name.c_str());
        StreamOne(station_url, "mp3");
        if (StopRequested() || AssistantBusy()) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            // A named request already moved radio_index_ to the wanted station, so the loop must
            // not step past it; only «next» and a dead stream advance the list.
            if (switch_requested_) {
                switch_requested_ = false;
            } else {
                radio_index_ = (radio_index_ + 1) % kRadioStationCount;
            }
        }
    }
}

// Every liked track once, in a fresh random order each pass: the whole «Мне нравится» library is
// fetched as bare ids (a few kilobytes), shuffled, played through, then fetched and shuffled
// again so songs added meanwhile are picked up.
void MusicTester::PlayShuffledLikes(YandexMusic& client) {
    std::string error;
    std::string last_played;

    while (!StopRequested() && !AssistantBusy()) {
        std::vector<std::string> ids;
        if (!client.FetchLikedTracks(ids, error)) {
            ESP_LOGE(TAG, "Likes fetch failed: %s", error.c_str());
            break;
        }

        for (size_t i = ids.size() - 1; i > 0; --i) {
            size_t j = esp_random() % (i + 1);
            std::swap(ids[i], ids[j]);
        }
        // a new pass must not open with the track that just finished
        if (!last_played.empty() && ids.size() > 1 && ids.front() == last_played) {
            std::swap(ids.front(), ids[1 + esp_random() % (ids.size() - 1)]);
        }
        ESP_LOGI(TAG, "Shuffled %u liked tracks", static_cast<unsigned>(ids.size()));

        bool interrupted = false;
        int consecutive_skips = 0;
        for (const auto& id : ids) {
            if (StopRequested() || AssistantBusy()) {
                interrupted = true;
                break;
            }

            std::string title;
            std::string info_error;
            if (client.FetchTrackInfo(id, title, info_error)) {
                std::lock_guard<std::mutex> lock(mutex_);
                current_title_ = title;
            }

            std::string stream_url;
            std::string stream_codec;
            if (!client.ResolveTrackUrl(id, stream_url, stream_codec, error)) {
                ESP_LOGW(TAG, "Skip %s: %s", id.c_str(), error.c_str());
                // With the network down every lookup fails, and hammering 224 ids floods the
                // log and the socket pool without any chance of a track. Back off, then give up.
                if (++consecutive_skips >= 3) {
                    ESP_LOGW(TAG, "Several lookups failed in a row, waiting for the network");
                    vTaskDelay(pdMS_TO_TICKS(5000));
                    if (consecutive_skips >= 6) {
                        interrupted = true;
                        break;
                    }
                }
                continue;
            }
            consecutive_skips = 0;
            ESP_LOGI(TAG, "Liked track: %s", title.empty() ? id.c_str() : title.c_str());
            last_played = id;
            StreamOne(stream_url, stream_codec);
        }
        if (interrupted) {
            break;
        }
    }

    std::lock_guard<std::mutex> lock(mutex_);
    current_title_.clear();
}

void MusicTester::StreamOne(const std::string& url, const std::string& codec) {
    ESP_LOGI(TAG, "Open %s", url.c_str());

    // streaming needs the radio awake; with modem sleep the board pulled ~20 KB/s where
    // 192 kbps needs 24, so the queue starved and the music gap-gapped
    esp_wifi_set_ps(WIFI_PS_NONE);

    // a «next track» request is consumed by this call, so clear it here or every following
    // track would break on entry
    {
        std::lock_guard<std::mutex> lock(mutex_);
        skip_requested_ = false;
    }

    auto& audio = Application::GetInstance().GetAudioService();

    // Yandex answers byte ranges with 206 Partial Content, so a stalled connection can be
    // resumed from the last received byte instead of dropping the track a few percent in and
    // either restarting it or jumping to another song.
    int64_t received = 0;   // body bytes consumed so far — the resume point
    size_t skip_bytes = 0;  // dropped when the server ignores Range and rewinds to the start
    int reconnects = 0;
    // The link to Yandex stalls for whole seconds, so keep reconnecting for about a minute
    // before giving the track up: the user hears a pause, not a jump to another song.
    constexpr int kMaxReconnects = 30;
    constexpr int kResumeDelayMs = 500;
    bool resumed_from_start = false;

    auto open_stream = [&](int64_t from) -> std::unique_ptr<Http> {
        auto client = Board::GetInstance().GetNetwork()->CreateHttp(3);
        if (!client) {
            ESP_LOGE(TAG, "No HTTP client");
            return nullptr;
        }
        client->SetTimeout(kHttpTimeoutMs);
        client->SetHeader("Accept", "audio/mpeg, audio/mp3, application/octet-stream, */*");
        client->SetHeader("Accept-Encoding", "identity");
        client->SetHeader("Icy-MetaData", "0");
        if (from > 0) {
            client->SetHeader("Range", "bytes=" + std::to_string(from) + "-");
        }
        auto opened = client->Open("GET", url);
        if (!opened) {
            ESP_LOGE(TAG, "Open failed: %s", opened.error().ToString().c_str());
            client->Close();
            return nullptr;
        }
        auto status = client->GetStatusCode();
        if (!status) {
            ESP_LOGE(TAG, "Status failed: %s", status.error().ToString().c_str());
            client->Close();
            return nullptr;
        }
        if (*status < 200 || *status >= 300) {
            ESP_LOGE(TAG, "HTTP status %d", *status);
            client->Close();
            return nullptr;
        }
        // 200 means the Range header was ignored and the body starts at byte zero.
        resumed_from_start = from > 0 && *status == 200;
        ESP_LOGI(TAG, "Streaming, status %d", *status);
        return client;
    };

    auto http = open_stream(0);
    if (!http) {
        return;
    }

    esp_audio_dec_cfg_t dec_cfg = {};
    dec_cfg.type = codec == "aac" ? ESP_AUDIO_TYPE_AAC : ESP_AUDIO_TYPE_MP3;
    esp_audio_dec_handle_t decoder = nullptr;
    if (esp_audio_dec_open(&dec_cfg, &decoder) != ESP_AUDIO_ERR_OK || decoder == nullptr) {
        ESP_LOGE(TAG, "%s decoder open failed", codec.c_str());
        http->Close();
        return;
    }

    esp_opus_enc_config_t enc_cfg = AS_OPUS_ENC_CONFIG();
    enc_cfg.sample_rate = kOutputRate;
    enc_cfg.bitrate = ESP_OPUS_BITRATE_AUTO;
    void* encoder = nullptr;
    esp_audio_err_t enc_err = esp_opus_enc_open(&enc_cfg, sizeof(enc_cfg), &encoder);
    if (enc_err != ESP_AUDIO_ERR_OK || encoder == nullptr) {
        ESP_LOGE(TAG, "Opus encoder open failed: %d", static_cast<int>(enc_err));
        esp_audio_dec_close(decoder);
        http->Close();
        return;
    }

    int enc_frame_size = 0;
    int enc_out_size = 0;
    esp_opus_enc_get_frame_size(encoder, &enc_frame_size, &enc_out_size);
    ESP_LOGI(TAG, "Opus frame %d bytes (%d samples), out buffer %d bytes", enc_frame_size,
             enc_frame_size / static_cast<int>(sizeof(int16_t)), enc_out_size);

    std::vector<uint8_t> opus_buf(enc_out_size > 0 ? enc_out_size : 1024);
    std::vector<int16_t> mono_frame(kFrameSamples);
    int mono_fill = 0;
    double resample_pos = 0.0;
    int last_src_rate = 0;

    // 4 KB reads instead of 16: the server would stall after one big read (measured: 32 KB then
    // 14 s of silence and a timeout), and smaller chunks keep the receive window moving.
    // One 4 KB read per pushed frame advanced the socket exactly at the bitrate of the track
    // (24 KB/s), and Yandex closes a connection that is read that slowly — the reader then sees
    // 16–300 KB and a premature close, over and over. The block is read in PSRAM so 12 KB costs
    // nothing that LVGL needs, and one pass now pulls four times the playback rate; the ring
    // fills ahead of the speaker and the server sees an ordinary client.
    constexpr size_t kInputPref = 12288;
    uint8_t* input = static_cast<uint8_t*>(heap_caps_malloc(kInputPref, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    size_t input_size = kInputPref;
    if (input == nullptr) {
        input_size = 4096;
        input = static_cast<uint8_t*>(heap_caps_malloc(input_size, MALLOC_CAP_8BIT));
    }
    if (input == nullptr) {
        ESP_LOGE(TAG, "No buffer for the stream");
        esp_opus_enc_close(encoder);
        esp_audio_dec_close(decoder);
        http->Close();
        return;
    }
    std::vector<uint8_t> pending;
    pending.reserve(32768);
    bool id3_checked = false;
    std::vector<int16_t> pcm(4096 * 4);
    esp_audio_dec_info_t info = {};

    // Encoded frames wait in PSRAM, not in the internal heap: the Yandex body is read
    // continuously, and a minute of Opus fits here while LVGL and the audio pipeline keep the
    // internal RAM they need.
    FrameRing ring;
    for (size_t bytes : {static_cast<size_t>(1536) * 1024, static_cast<size_t>(1024) * 1024,
                         static_cast<size_t>(512) * 1024}) {
        if (ring.Allocate(bytes)) {
            break;
        }
    }
    if (ring.Free() == 0) {
        ESP_LOGE(TAG, "No PSRAM for the stream ring");
        esp_opus_enc_close(encoder);
        esp_audio_dec_close(decoder);
        http->Close();
        heap_caps_free(input);
        return;
    }
    ESP_LOGI(TAG, "Stream ring: %u KB of PSRAM", static_cast<unsigned>(ring.Free() / 1024));

    // Start fast, keep a deep cushion. Waiting for the full 6 s before the first sound made
    // every track change a six-second silence; 2 s is enough to start, and the rest fills as
    // the song plays, so the cushion is there when a read stalls.
    constexpr size_t kStartPackets = 33;   // 2 s before the first sound
    constexpr size_t kKeepPackets = 66;    // 4 s cushion; the ring behind it holds much more
    bool output_started = false;
    bool stream_ended = false;
    std::vector<uint8_t> opus_frame;

    audio.ResetDecoder();

    while (true) {
        if (StopRequested()) {
            ESP_LOGI(TAG, "Stop requested");
            break;
        }
        if (AssistantBusy()) {
            ESP_LOGI(TAG, "Assistant is active, stopping music");
            break;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (skip_requested_) {
                ESP_LOGI(TAG, "Next station requested");
                break;
            }
        }

        const size_t target =
            stream_ended ? 1 : (output_started ? kKeepPackets : kStartPackets);
        if (ring.Frames() >= target) {
            if (ring.Pop(opus_frame)) {
                auto packet = std::make_unique<AudioStreamPacket>();
                packet->sample_rate = kOutputRate;
                packet->frame_duration = OPUS_FRAME_DURATION_MS;
                packet->payload = std::move(opus_frame);
                if (!audio.PushPacketToDecodeQueue(std::move(packet), true)) {
                    ESP_LOGW(TAG, "Decode queue full, dropping frame");
                }
                if (!output_started && ring.Frames() + 1 >= kStartPackets) {
                    output_started = true;
                    ESP_LOGI(TAG, "Buffered %u packets, starting playback",
                             static_cast<unsigned>(ring.Frames()));
                }
            }
            if (stream_ended) {
                continue;
            }
            // Fall through to the read instead of looping back. Feeding the player and reading
            // the body were coupled: one push per pass, so the socket advanced at playback speed
            // (24 KB/s), Yandex saw a slow reader and closed the stream after 10–15 s — that was
            // the constant reconnecting. One read per push keeps the ring filling ahead.
        } else if (stream_ended) {
            ESP_LOGI(TAG, "Buffer drained");
            break;
        }

        // The ring is full: close the connection ourselves while a minute of music is still
        // waiting, instead of letting the server drop an idle one mid-song.
        if (http && ring.Free() < input_size) {
            ESP_LOGI(TAG, "Ring full (%u KB), closing the stream on purpose",
                     static_cast<unsigned>(ring.Used() / 1024));
            http->Close();
            http.reset();
        }
        if (!http) {
            // Wait until a quarter of the ring has been played: the TLS handshake needs a second
            // and there are tens of seconds of audio left, so it is never heard.
            if (ring.Used() * 4 > ring.Capacity() * 3) {
                vTaskDelay(pdMS_TO_TICKS(200));
                continue;
            }
            http = open_stream(received);
            if (!http) {
                ESP_LOGW(TAG, "Reopen failed, retrying in %d ms", kResumeDelayMs);
                vTaskDelay(pdMS_TO_TICKS(kResumeDelayMs));
                continue;
            }
            skip_bytes = resumed_from_start ? static_cast<size_t>(received) : 0;
            ESP_LOGI(TAG, "Reopened at %lld bytes", static_cast<long long>(received));
        }

        auto read = http->Read(reinterpret_cast<char*>(input), input_size);
        if (!read) {
            ESP_LOGW(TAG, "Read failed: %s", read.error().ToString().c_str());
            if (received > 0 && reconnects < kMaxReconnects) {
                reconnects++;
                http->Close();
                auto resumed = open_stream(received);
                if (resumed) {
                    http = std::move(resumed);
                    skip_bytes = resumed_from_start ? static_cast<size_t>(received) : 0;
                    ESP_LOGW(TAG, "Resuming at %lld bytes, attempt %d",
                             static_cast<long long>(received), reconnects);
                    continue;
                }
                // The server or the link is still down. Hold the track instead of skipping it:
                // the jitter buffer plays through the pause, and the reconnect lands mid-song.
                ESP_LOGW(TAG, "Resume failed, attempt %d, retrying in %d ms", reconnects,
                         kResumeDelayMs);
                vTaskDelay(pdMS_TO_TICKS(kResumeDelayMs));
                continue;
            }
            ESP_LOGW(TAG, "Giving up on this track after %d attempts", reconnects);
            stream_ended = true;
            continue;
        }
        if (*read == 0) {
            ESP_LOGI(TAG, "Stream finished");
            stream_ended = true;
            continue;
        }
        received += *read;

        size_t offset = 0;
        size_t length = *read;

        if (skip_bytes > 0) {
            size_t drop = std::min(skip_bytes, length);
            offset = drop;
            skip_bytes -= drop;
        }

        if (!id3_checked && offset == 0) {
            if (length >= 10 && std::memcmp(input, "ID3", 3) == 0) {
                size_t tag_size = ((input[6] & 0x7f) << 21) | ((input[7] & 0x7f) << 14) |
                                  ((input[8] & 0x7f) << 7) | (input[9] & 0x7f);
                size_t total = 10 + tag_size;
                ESP_LOGI(TAG, "Skipping ID3v2 tag, %u bytes", static_cast<unsigned>(total));
                offset = std::min(total, length);
            }
            id3_checked = true;
        }

        pending.insert(pending.end(), input + offset, input + length);

        size_t consumed_total = 0;
        while (consumed_total < pending.size()) {
            esp_audio_dec_in_raw_t raw = {};
            raw.buffer = pending.data() + consumed_total;
            raw.len = pending.size() - consumed_total;
            raw.frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE;

            esp_audio_dec_out_frame_t out = {};
            out.buffer = reinterpret_cast<uint8_t*>(pcm.data());
            out.len = pcm.size() * sizeof(int16_t);

            esp_audio_err_t err = esp_audio_dec_process(decoder, &raw, &out);
            if (raw.consumed > 0) {
                consumed_total += raw.consumed;
            }
            if (err != ESP_AUDIO_ERR_OK) {
                if (out.needed_size > out.len) {
                    pcm.resize((out.needed_size + sizeof(int16_t) - 1) / sizeof(int16_t));
                    continue;
                }
                // Leave the frame in «pending»: the decoder wanted more bytes than the buffer had.
                // Scanning for 0xFF 0xEx here was a mistake — MP3 payloads are full of those
                // bytes, so the reader jumped into the middle of frames and decoded noise.
                break;
            }
            if (out.decoded_size == 0) {
                if (raw.consumed == 0) {
                    break;
                }
                continue;
            }

            esp_audio_dec_get_info(decoder, &info);
            int channels = info.channel > 0 ? info.channel : 1;
            int rate = info.sample_rate > 0 ? info.sample_rate : 44100;
            if (rate != last_src_rate) {
                ESP_LOGI(TAG, "Decoded stream: %d Hz, %d ch", rate, channels);
                last_src_rate = rate;
                resample_pos = 0.0;
            }

            int frames = out.decoded_size / (sizeof(int16_t) * channels);
            if (frames < 2) {
                continue;
            }
            const int16_t* src = pcm.data();
            double step = static_cast<double>(rate) / kOutputRate;

            while (resample_pos < frames - 1) {
                int idx = static_cast<int>(resample_pos);
                double frac = resample_pos - idx;
                int16_t s0 = ToMono(src + idx * channels, channels);
                int16_t s1 = ToMono(src + (idx + 1) * channels, channels);
                int16_t value = static_cast<int16_t>(s0 + (s1 - s0) * frac);

                mono_frame[mono_fill++] = value;
                if (mono_fill == kFrameSamples) {
                    esp_audio_enc_in_frame_t in = {};
                    in.buffer = reinterpret_cast<uint8_t*>(mono_frame.data());
                    in.len = kFrameSamples * sizeof(int16_t);
                    esp_audio_enc_out_frame_t enc_out = {};
                    enc_out.buffer = opus_buf.data();
                    enc_out.len = opus_buf.size();
                    enc_out.encoded_bytes = 0;

                    if (esp_opus_enc_process(encoder, &in, &enc_out) == ESP_AUDIO_ERR_OK &&
                        enc_out.encoded_bytes > 0) {
                        if (!ring.Put(opus_buf.data(), enc_out.encoded_bytes)) {
                            ESP_LOGW(TAG, "Ring full, dropping an encoded frame");
                        }
                    }
                    mono_fill = 0;
                }
                resample_pos += step;
            }
            resample_pos -= frames;
        }

        if (consumed_total > 0) {
            pending.erase(pending.begin(), pending.begin() + consumed_total);
        }
        if (pending.size() > 65536) {
            ESP_LOGW(TAG, "Decoder stalled, dropping %u bytes",
                     static_cast<unsigned>(pending.size()));
            pending.clear();
        }
    }

    esp_opus_enc_close(encoder);
    esp_audio_dec_close(decoder);
    if (http) {
        http->Close();
    }
    ring.Release();
    heap_caps_free(input);
}


// ---------------------------------------------------------------- USB control channel
// The panel has no touch, so the laptop drives it over the same USB cable that carries the
// console: one command per line in, one `PANEL:` line out every two seconds.
namespace {

#define PANEL_TAG "PANEL"

void PanelReport() {
    // The firmware turns modem sleep back on after every connect, and with it the cloud's audio
    // packets arrive out of sequence and Yandex drops the stream, which is heard as swallowed
    // word endings and constant music dropouts. The driver's own report cannot be trusted here:
    // asking esp_wifi_get_ps and skipping the call when it answers «none» stopped the hammer
    // that kept the radio awake, and the losses came back the same evening. Re-assert it every
    // report; it is a cheap call.
    esp_wifi_set_ps(WIFI_PS_NONE);

    auto& music = MusicTester::GetInstance();
    ESP_LOGI(PANEL_TAG, "%s|%s", music.Status().c_str(), music.CurrentTitle().c_str());

    // The speech dropouts come with «wrong sequence» on the UDP audio channel, so the link itself
    // has to be watched: RSSI every 20 s, and the driver's counters on demand (panel: «stats»).
    static int report_count = 0;
    if (++report_count % 10 == 0) {
        wifi_ap_record_t ap = {};
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            ESP_LOGI(PANEL_TAG, "rssi %d dBm, channel %d", ap.rssi, ap.primary);
        }
    }
}

void PanelCommand(const char* text) {
    std::string command(text);
    std::string error;
    if (command == "toggle") {
        bool ok = MusicTester::GetInstance().Toggle(error);
        ESP_LOGI(PANEL_TAG, "toggle %s", ok ? "ok" : error.c_str());
    } else if (command == "play") {
        bool ok = MusicTester::GetInstance().StartMusic(error);
        ESP_LOGI(PANEL_TAG, "play %s", ok ? "ok" : error.c_str());
    } else if (command == "stop") {
        MusicTester::GetInstance().Stop();
        ESP_LOGI(PANEL_TAG, "stop ok");
    } else if (command == "next") {
        MusicTester::GetInstance().NextTrack();
        ESP_LOGI(PANEL_TAG, "next ok");
    } else if (command.rfind("vol ", 0) == 0) {
        int level = std::atoi(command.c_str() + 4);
        if (level < 0) {
            level = 0;
        } else if (level > 100) {
            level = 100;
        }
        auto* codec = Board::GetInstance().GetAudioCodec();
        if (codec != nullptr) {
            codec->SetOutputVolume(level);
            ESP_LOGI(PANEL_TAG, "vol ok %d", level);
        } else {
            ESP_LOGI(PANEL_TAG, "vol no codec");
        }
    } else if (command.rfind("gain ", 0) == 0) {
        float gain = static_cast<float>(std::atof(command.c_str() + 5));
        if (gain < 0.0f) {
            gain = 0.0f;
        } else if (gain > 42.0f) {
            gain = 42.0f;
        }
        auto* codec = Board::GetInstance().GetAudioCodec();
        if (codec != nullptr) {
            codec->SetInputGain(gain);
            ESP_LOGI(PANEL_TAG, "gain ok %.0f", gain);
        } else {
            ESP_LOGI(PANEL_TAG, "gain no codec");
        }
    } else if (command == "state") {
        PanelReport();
    }
}

void PanelSerialTask(void*) {
    char line[96];
    size_t filled = 0;
    int64_t last_report = 0;
    int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);
    }
    ESP_LOGI(PANEL_TAG, "serial control ready");

    while (true) {
        uint8_t ch = 0;
        int got = 0;
        // stdin must be non-blocking: a blocking read on the console VFS holds the USB lock, so
        // the board stops printing anything (the laptop panel then looks dead) until more input
        // arrives.
        int n = static_cast<int>(read(STDIN_FILENO, &ch, 1));
        if (n == 1) {
            got = 1;
        } else {
            vTaskDelay(pdMS_TO_TICKS(20));
        }

        if (got == 1) {
            if (ch == '\n' || ch == '\r') {
                if (filled > 0) {
                    line[filled] = '\0';
                    PanelCommand(line);
                    filled = 0;
                }
            } else if (filled + 1 < sizeof(line)) {
                line[filled++] = static_cast<char>(ch);
            }
        }

        int64_t now = esp_timer_get_time();
        if (now - last_report > 2000000) {
            last_report = now;
            PanelReport();
        }
    }
}

}  // namespace

namespace {

httpd_handle_t g_token_server = nullptr;

esp_err_t PlayHandler(httpd_req_t* req) {
    std::string error;
    bool started = MusicTester::GetInstance().StartMusic(error);

    httpd_resp_set_type(req, "text/plain");
    if (started) {
        httpd_resp_sendstr(req, "ok: playing liked tracks");
    } else if (!error.empty()) {
        httpd_resp_sendstr(req, ("error: " + error).c_str());
    } else {
        httpd_resp_sendstr(req,
                           "usage: /play (Моя волна) | /toggle | /status | /vol?value=NN | /mic?db=NN");
    }
    return ESP_OK;
}

esp_err_t NextHandler(httpd_req_t* req) {
    MusicTester::GetInstance().NextTrack();
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, "ok: next");
    return ESP_OK;
}

// One line for the laptop panel: state, then the track title.
esp_err_t StateHandler(httpd_req_t* req) {
    auto& music = MusicTester::GetInstance();
    std::string body = music.Status() + "\n" + music.CurrentTitle();
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, body.c_str());
    return ESP_OK;
}

esp_err_t ToggleHandler(httpd_req_t* req) {
    std::string error;
    bool ok = MusicTester::GetInstance().Toggle(error);
    httpd_resp_set_type(req, "text/plain");
    if (!ok) {
        httpd_resp_sendstr(req, ("error: " + error).c_str());
    } else {
        httpd_resp_sendstr(req, MusicTester::GetInstance().Status().c_str());
    }
    return ESP_OK;
}

esp_err_t StatusHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, MusicTester::GetInstance().Status().c_str());
    return ESP_OK;
}

esp_err_t VolumeHandler(httpd_req_t* req) {
    char query[128] = {};
    char value[16] = {};
    int level = -1;
    if (httpd_req_get_url_query_len(req) + 1 <= sizeof(query) &&
        httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "value", value, sizeof(value)) == ESP_OK) {
        level = std::atoi(value);
    }
    if (level < 0) {
        level = 0;
    }
    if (level > 100) {
        level = 100;
    }
    auto* codec = Board::GetInstance().GetAudioCodec();
    if (codec != nullptr) {
        codec->SetOutputVolume(level);
        ESP_LOGI(TAG, "Volume set to %d over LAN", level);
    }
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, ("ok: volume " + std::to_string(level)).c_str());
    return ESP_OK;
}

esp_err_t MicHandler(httpd_req_t* req) {
    char query[128] = {};
    char value[16] = {};
    auto& audio = Application::GetInstance().GetAudioService();
    if (httpd_req_get_url_query_len(req) + 1 <= sizeof(query) &&
        httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "db", value, sizeof(value)) == ESP_OK) {
        float db = static_cast<float>(std::atof(value));
        if (db < 0.0f) {
            db = 0.0f;
        } else if (db > 24.0f) {
            db = 24.0f;
        }
        audio.SetInputGainDb(db);
        ESP_LOGI(TAG, "Mic gain set to %.0f dB over LAN", db);
    }
    char reply[96];
    snprintf(reply, sizeof(reply), "ok: mic gain %.0f dB, level %.0f dBFS", audio.input_gain_db(),
             audio.last_mic_dbfs());
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, reply);
    return ESP_OK;
}

}  // namespace

namespace {

void StartTokenHttpd() {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 8080;
    config.ctrl_port = 32769;
    config.lru_purge_enable = true;
    if (httpd_start(&g_token_server, &config) != ESP_OK) {
        ESP_LOGW(TAG, "Token provisioning server failed to start");
        g_token_server = nullptr;
        return;
    }
    httpd_uri_t play = {};
    play.uri = "/play";
    play.method = HTTP_GET;
    play.handler = PlayHandler;
    httpd_register_uri_handler(g_token_server, &play);

    httpd_uri_t next = {};
    next.uri = "/next";
    next.method = HTTP_GET;
    next.handler = NextHandler;
    httpd_register_uri_handler(g_token_server, &next);

    httpd_uri_t state = {};
    state.uri = "/state";
    state.method = HTTP_GET;
    state.handler = StateHandler;
    httpd_register_uri_handler(g_token_server, &state);

    httpd_uri_t toggle = {};
    toggle.uri = "/toggle";
    toggle.method = HTTP_GET;
    toggle.handler = ToggleHandler;
    httpd_register_uri_handler(g_token_server, &toggle);

    httpd_uri_t status = {};
    status.uri = "/status";
    status.method = HTTP_GET;
    status.handler = StatusHandler;
    httpd_register_uri_handler(g_token_server, &status);

    httpd_uri_t volume = {};
    volume.uri = "/vol";
    volume.method = HTTP_GET;
    volume.handler = VolumeHandler;
    httpd_register_uri_handler(g_token_server, &volume);

    httpd_uri_t mic = {};
    mic.uri = "/mic";
    mic.method = HTTP_GET;
    mic.handler = MicHandler;
    httpd_register_uri_handler(g_token_server, &mic);

    ESP_LOGI(TAG, "Music HTTP control on port 8080: /play, /toggle, /status, /vol?value=NN, /mic?db=NN");
}

// lwIP must be up before httpd_start(), so wait for the station to get an address.
void TokenServerTask(void*) {
    for (int attempt = 0; attempt < 90; attempt++) {
        esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        esp_netif_ip_info_t info = {};
        if (netif != nullptr && esp_netif_get_ip_info(netif, &info) == ESP_OK &&
            info.ip.addr != 0) {
            StartTokenHttpd();
            vTaskDelete(nullptr);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
    ESP_LOGW(TAG, "No station IP within 180 s, token provisioning server not started");
    vTaskDelete(nullptr);
}

}  // namespace

void StartTokenProvisioning() {
    if (xTaskCreate(TokenServerTask, "ym_token", 4096, nullptr, 2, nullptr) != pdPASS) {
        ESP_LOGW(TAG, "Music HTTP task could not be created");
    }
}

void InitializeMusicTester() {
    esp_audio_dec_register_default();

    // No usb_serial_jtag_driver_install here: taking the peripheral away from the console also
    // disables the DTR/RTS control lines, and the board then stops answering esptool. Commands
    // are read from the console VFS on stdin instead.
    if (xTaskCreate(PanelSerialTask, "panel_usb", 4096, nullptr, 2, nullptr) != pdPASS) {
        ESP_LOGW(TAG, "Panel serial task could not be created");
    }

    StartTokenProvisioning();

    auto& server = McpServer::GetInstance();

    server.AddTool(
        "self.music.play_music",
        "Start the user's music on the device speaker: every track from the Yandex Music "
        "«Мне нравится» (liked) library, shuffled into a fresh random order and played one after "
        "another, then reshuffled. Use it for «включи музыку», «включи мои любимые песни», "
        "«поставь что-нибудь», «включи радио». It stops any previous playback first.",
        PropertyList(), [](const PropertyList&) -> ToolResult {
            std::string error;
            if (!MusicTester::GetInstance().StartMusic(error)) {
                return std::unexpected(error);
            }
            // Hang up: the request is done, and the player is told to wait for a calm device
            // before it streams. Left in «listening» the answer never counts as finished, so the
            // player waits its 30 s out and nothing is heard.
            Application::GetInstance().Schedule([]() {
                Application::GetInstance().SetDeviceState(kDeviceStateIdle);
            });
            return std::string("playing liked tracks in random order");
        });

    server.AddTool("self.music.toggle", "Start or stop the music: stops it if the wave is playing, "
                                       "otherwise starts «Моя волна».",
                   PropertyList(), [](const PropertyList&) -> ToolResult {
                       std::string error;
                       if (!MusicTester::GetInstance().Toggle(error)) {
                           return std::unexpected(error);
                       }
                       Application::GetInstance().Schedule([]() {
                           Application::GetInstance().SetDeviceState(kDeviceStateIdle);
                       });
                       return MusicTester::GetInstance().Status();
                   });

    server.AddTool("self.music.stop", "Stop music playback on the device.",
                   PropertyList(), [](const PropertyList&) -> ToolResult {
                       MusicTester::GetInstance().Stop();
                       return std::string("stopped");
                   });

    server.AddTool("self.music.status",
                   "Report whether the device is playing music and what track is on the air.",
                   PropertyList(), [](const PropertyList&) -> ToolResult {
                       std::string status = MusicTester::GetInstance().Status();
                       std::string title = MusicTester::GetInstance().CurrentTitle();
                       if (!title.empty()) {
                           status += ": " + title;
                       }
                       return status;
                   });

    ESP_LOGI(TAG, "Music tools registered");
}

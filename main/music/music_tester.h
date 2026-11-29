#ifndef MUSIC_TESTER_H
#define MUSIC_TESTER_H

#include <cstdint>
#include <mutex>
#include <string>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

class YandexMusic;

// Playback path: HTTP(S) -> MP3 -> PCM -> Opus -> AudioService.
// The device plays Yandex «Моя волна»; a direct URL and the radio helpers are still compiled.
class MusicTester {
public:
    static MusicTester& GetInstance();

    bool StartUrl(const std::string& url, std::string& error);
    bool StartRadio(const std::string& name, std::string& error);
    void NextStation();
    std::string CurrentStation();
    bool StartPlaylist(const std::string& playlist, std::string& error);
    bool StartMusic(std::string& error);
    // One button press: stop if something is playing, otherwise start the shuffled likes.
    bool Toggle(std::string& error);
    // Drop the current track and move on to the next one in the shuffled order.
    void NextTrack();
    void Stop();
    bool IsPlaying();
    std::string Status();
    // Title of the wave track that is on the air right now, empty when none is known yet.
    std::string CurrentTitle();

private:
    MusicTester() = default;
    static void WorkerEntry(void* arg);
    void WorkerTask();
    void PlayRadio();
    void PlayShuffledLikes(YandexMusic& client);
    void StreamOne(const std::string& url, const std::string& codec);
    bool StopRequested();
    // Waits for a stopping worker to finish, so a press or a spoken request that arrives while
    // the previous stop is still winding down starts the wave instead of being swallowed.
    bool WaitForWorkerExit(int timeout_ms);

    std::mutex mutex_;
    TaskHandle_t task_handle_ = nullptr;
    bool stop_requested_ = false;
    bool skip_requested_ = false;
    bool switch_requested_ = false;
    bool playlist_mode_ = false;
    bool shuffle_mode_ = false;
    bool radio_mode_ = false;
    int radio_index_ = 0;
    std::string url_;
    std::string playlist_;
    std::string current_title_;
    int64_t last_toggle_us_ = 0;
};

void InitializeMusicTester();

// Serves the music control endpoints on port 8080 once the station has an IP.
void StartTokenProvisioning();

#endif  // MUSIC_TESTER_H

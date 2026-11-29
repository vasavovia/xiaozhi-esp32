#ifndef YANDEX_MUSIC_H
#define YANDEX_MUSIC_H

#include <string>
#include <vector>

struct YmTrack {
    std::string id;
    std::string title;
};

// Minimal client for the unofficial Yandex Music API, verified 2026-11-24 and 2026-11-28:
//   GET /account/status                       -> result.account.uid
//   GET /users/<uid>/playlists/list           -> playlists (kind, title)
//   GET /users/<uid>/playlists/<kind>?rich-tracks=false -> tracks[].track.id (UUID)
//   GET /tracks/<id>/download-info            -> variants (codec, bitrateInKbps, downloadInfoUrl)
//   GET <downloadInfoUrl>                     -> XML host/path/ts/s -> signed /get-mp3/ URL
//   GET /rotor/station/user:onyourwave/tracks?settings2=true[&batchId=...] -> radio batch
//   POST /rotor/station/user:onyourwave/feedback {type,trackId,batchId,timestamp}
class YandexMusic {
public:
    // Playlist name as spoken by the user: "мне нравится"/"likes"/"моя музыка",
    // or a substring of a playlist title, or "" for the likes playlist.
    bool ResolvePlaylist(const std::string& name, std::vector<YmTrack>& tracks, std::string& error);
    // codec comes back as "mp3" or "aac" so the player can pick the right decoder.
    bool ResolveTrackUrl(const std::string& track_id, std::string& url, std::string& codec,
                         std::string& error);

    // «Моя волна»: each call returns the next batch and advances the stored batch id.
    bool FetchWaveBatch(std::vector<YmTrack>& tracks, std::string& error);
    void SendWaveFeedback(const std::string& type, const std::string& track_id);

    // «Мне нравится» as bare track ids, cheap enough to keep the whole library in RAM.
    bool FetchLikedTracks(std::vector<std::string>& ids, std::string& error);
    // Title and first artist of one track, for the screen and for the assistant's answer.
    bool FetchTrackInfo(const std::string& track_id, std::string& title, std::string& error);

    static std::string GetToken();
    static void SetToken(const std::string& token);

private:
    bool EnsureUid(std::string& error);
    bool Get(const std::string& url, std::string& body, std::string& error);
    bool PostJson(const std::string& url, const std::string& body, std::string& response,
                  std::string& error, int timeout_ms = 20000);

    long uid_ = 0;
    std::string wave_batch_id_;
    int feedback_failures_ = 0;
};

#endif  // YANDEX_MUSIC_H

#pragma once

#include "catalog/Models.h"
#include <YoutubeExplode/Common/Cancellation.hpp>
#include <optional>
#include <string>
#include <vector>

namespace st::player {
class AudioCache;

namespace archive {
// The bearer credential stays bound to this single HTTPS origin. It is never put in a playback URL.
inline constexpr char origin[] = "https://music.a-net.one";

struct Stream {
    std::string url, bearer, mime, video;
    int64_t id = 0, bytes = 0;
    bool disliked = false;
};
struct Update {
    catalog::Track track;
    bool disliked = false, favorite = false, changeBlock = false, changeLike = false;
};
struct Batch {
    int64_t cursor = 0;
    std::vector<Update> updates;
    bool more = false;
    bool ok = false;
};

// Worker threads only. Network failures are isolated from normal playback.
void load();
bool pair(std::string code);
void disconnect();
std::optional<Stream> resolve(const catalog::Track& track, const std::string& video, const YoutubeExplode::CancellationToken& ct);
Batch synchronize(AudioCache* cache);

// UI thread. Qualifying plays and preferences are persisted across restarts.
bool connected();
bool needsPairing();
size_t pending();
void setPrivate(bool active);
void played(const catalog::Track& t, const std::string& video, const std::string& genre);
void preference(const catalog::Track& t, bool dislike, bool value);
void acknowledge(int64_t cursor);
bool pendingPreference(const std::string& id, bool dislike);
} // namespace archive
} // namespace st::player

#pragma once

#include "core/Log.h"
#include "player/AudioCache.h"

#include <YoutubeExplode/Http/HttpClient.hpp>
#include <nlohmann/json.hpp>

#include <charconv>

namespace st::app::cachemodel {

// The user supplies only a port and model name. Keep the listening history on this machine.
inline int portOf(const std::string& spec) {
    const auto slash = spec.find('/');
    if (slash == std::string::npos || slash + 1 == spec.size()) return 0;
    int port = 0;
    const auto end = spec.data() + slash;
    auto [ptr, ec] = std::from_chars(spec.data(), end, port);
    return ec == std::errc{} && ptr == end && port > 0 && port <= 65535 ? port : 0;
}

inline void fill(const std::string& spec, player::SongTags& tags) {
    using namespace YoutubeExplode::Http;
    using json = nlohmann::json;
    const int port = portOf(spec);
    if (!port || (!tags.genre.empty() && !tags.album.empty() && !tags.artist.empty() && !tags.title.empty())) return;
    try {
        HttpClientOptions options;
        options.proxy = "direct";
        options.followRedirects = false;
        options.timeout = std::chrono::seconds(5);
        const json input{{"title", tags.title}, {"artist", tags.artist}, {"album", tags.album}, {"genre", tags.genre}};
        const json messages = json::array({
            {{"role", "system"}, {"content", "Complete missing music metadata. Return only a JSON object with string fields "
                                            "title, artist, album and genre (one broad genre). Leave unknown values empty."}},
            {{"role", "user"}, {"content", input.dump()}}
        });
        const json body{{"model", spec.substr(spec.find('/') + 1)}, {"messages", messages}, {"stream", false},
                        {"temperature", 0}, {"max_tokens", 160}};
        const auto url = std::format("http://127.0.0.1:{}/v1/chat/completions", port);
        const auto r = createDefaultHttpClient(options)->send({"POST", url, {{"Content-Type", "application/json"}}, body.dump()}, {});
        if (!r.isSuccessStatusCode()) {
            ST_LOG_WARN("songcache", "local model returned HTTP {}", r.statusCode);
            return;
        }
        const auto content = json::parse(r.body).at("choices").at(0).at("message").at("content").get<std::string>();
        const auto result = json::parse(content);
        auto complete = [&](const char* key, std::string& value) {
            if (value.empty() && result.contains(key) && result.at(key).is_string()) value = result.at(key).get<std::string>();
        };
        complete("genre", tags.genre);
        complete("artist", tags.artist);
        complete("album", tags.album);
        complete("title", tags.title);
    } catch (const std::exception&) {
        ST_LOG_WARN("songcache", "local model unavailable or invalid response");
    }
}

} // namespace st::app::cachemodel

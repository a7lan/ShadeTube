#include "player/Archive.h"

#include "audio/FileIo.h"
#include "core/Paths.h"
#include "core/SafeFile.h"
#include "core/Secret.h"
#include "player/AudioCache.h"
#include <YoutubeExplode/Http/HttpClient.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <format>
#include <fstream>
#include <mutex>
#include <random>
#include <unordered_set>

namespace st::player::archive {
namespace {
namespace fs = std::filesystem;
using namespace YoutubeExplode::Http;
using json = nlohmann::json;
using catalog::Track;
using CT = YoutubeExplode::CancellationToken;

struct State {
    std::mutex auth, queue, worker;
    std::atomic<bool> enabled{}, expired{}, privacy{};
    std::string access, refresh;
    std::string origin; // writers hold auth + queue, readers hold either
    std::string queueOrigin;
    int64_t until = 0;
    int64_t cursor = 0;
    json jobs = json::array();
};
State& state() {
    static State s;
    return s;
}
void dropFile(const json& job);
fs::path sessionFile() {
    return paths::appData() / "archive.session";
}
fs::path queueFile() {
    return paths::appData() / "archive-queue.json";
}
int64_t now() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}
std::string nonce() {
    std::random_device random;
    return std::format("{:08x}{:08x}{:08x}{:08x}", random(), random(), random(), random());
}
std::string str(const json& obj, const char* key) {
    auto it = obj.find(key);
    return it != obj.end() && it->is_string() ? it->get<std::string>() : std::string{};
}
bool validToken(const std::string& s) {
    return s.size() == 43 &&
           s.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == std::string::npos;
}
void saveLocked() {
    auto& s = state();
    safefile::write(queueFile(), json{{"origin", s.queueOrigin}, {"cursor", s.cursor}, {"jobs", s.jobs}}.dump(), {.keepOld = false});
}
bool acceptSession(const json& data, bool save, const std::string& origin) {
    auto& s = state();
    auto access = str(data, "access_token"), refresh = str(data, "refresh_token");
    if (origin.empty() || !validToken(access) || !validToken(refresh))
        return false;
    int64_t until = data.value("until", int64_t{0});
    if (save) {
        until = now() + data.value("expires_in", 900);
        const auto blob =
            secret::protect(json{{"origin", origin}, {"access_token", access}, {"refresh_token", refresh}, {"until", until}}.dump(), L"ShadeTube Server");
        if (!blob || !safefile::write(sessionFile(), *blob, {.keepOld = false}))
            return false;
    }
    {
        std::lock_guard q(s.queue);
        if (s.queueOrigin != origin) {
            for (const auto& job : s.jobs) dropFile(job);
            s.jobs = json::array();
            s.cursor = 0;
            s.queueOrigin = origin;
            saveLocked();
        }
        s.origin = origin;
    }
    s.access = std::move(access);
    s.refresh = std::move(refresh);
    s.until = until;
    s.expired = false;
    s.enabled = true;
    return true;
}
HttpResponse send(const HttpRequest& request, int seconds, const CT& ct = {}) {
    HttpClientOptions opt;
#ifdef __ANDROID__
    // main_android writes the app CA bundle. OpenSSL may ignore environment defaults on Android.
    if (const char* ca = std::getenv("SSL_CERT_FILE"))
        opt.caBundlePath = ca;
#endif
    opt.proxy = "direct";
    opt.followRedirects = false;
    opt.timeout = std::chrono::seconds(seconds);
    return createDefaultHttpClient(opt)->send(request, ct);
}
HttpRequest request(const std::string& path, const json& body = nullptr) {
    return {body.is_null() ? "GET" : "POST",
            "/api/v1/" + path,
            {{"Content-Type", "application/json"}},
            body.is_null() ? "" : body.dump()};
}
std::string authorize(const std::string& origin, const std::string& stale) {
    auto& s = state();
    std::lock_guard lock(s.auth);
    if (!s.enabled || s.origin != origin)
        return {};
    if (s.access != stale && s.until > now() + 60)
        return s.access;
    auto req = request("auth/refresh", {{"refresh_token", s.refresh}});
    req.url = origin + req.url;
    auto r = send(req, 5);
    if (r.statusCode == 401 || (r.statusCode == 200 && !acceptSession(json::parse(r.body), true, origin))) {
        s.expired = true;
        s.enabled = false;
        return {};
    }
    return r.statusCode == 200 ? s.access : std::string{};
}
HttpResponse api(HttpRequest req, int timeout, const CT& ct = {}, Stream* used = nullptr) {
    const auto origin = serverUrl();
    req.url = origin + req.url;
    std::string token;
    for (int attempt = 0; attempt < 2; ++attempt) {
        token = authorize(origin, token);
        if (token.empty())
            return {};
        req.headers.emplace_back("Authorization", "Bearer " + token);
        auto r = send(req, timeout, ct);
        if (r.statusCode != 401) {
            if (used) {
                used->bearer = token;
                used->url = origin;
            }
            return r;
        }
        req.headers.pop_back();
    }
    return {};
}
std::string videoId(const Track& t) {
    return !t.videoId.empty() ? t.videoId : t.id.starts_with("yt:") ? t.id.substr(3) : "";
}
json metadata(const Track& t, std::string video = {}, const std::string& genre = {}) {
    if (video.empty())
        video = videoId(t);
    json ids = json::array();
    if (!t.id.empty()) {
        ids.push_back({{"provider", "shadetube"}, {"id", t.id}});
        if (t.id.size() == 22 &&
            t.id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") == std::string::npos)
            ids.push_back({{"provider", "spotify"}, {"id", t.id}});
        if (t.id.size() == 36 && t.id[8] == '-' && t.id[13] == '-' && t.id[18] == '-' && t.id[23] == '-')
            ids.push_back({{"provider", "musicbrainz"}, {"id", t.id}});
    }
    if (!video.empty() && !video.starts_with("archive_"))
        ids.push_back({{"provider", "youtube"}, {"id", video}});
    return {{"ids", ids},
            {"title", t.name},
            {"artist", t.artistLine()},
            {"album", t.album.name},
            {"genre", genre},
            {"duration_ms", std::max(0, t.durationMs)},
            {"track_number", std::clamp(t.trackNumber, 0, 9999)}};
}
std::string alias(const json& data, const char* provider) {
    if (data.contains("ids"))
        for (const auto& a : data.at("ids"))
            if (str(a, "provider") == provider)
                return str(a, "id");
    return {};
}
Track asTrack(const json& data) {
    Track t;
    t.id = alias(data, "shadetube");
    t.videoId = alias(data, "youtube");
    if (t.id.empty())
        t.id = alias(data, "spotify");
    if (t.id.empty())
        t.id = alias(data, "musicbrainz");
    if (t.id.empty() && !t.videoId.empty())
        t.id = "yt:" + t.videoId;
    t.name = str(data, "title");
    t.durationMs = data.value("duration_ms", 0);
    t.album.name = str(data, "album");
    if (auto artist = str(data, "artist"); !artist.empty())
        t.artists.push_back({{}, artist});
    return t;
}
} // namespace

std::string normalizeServerUrl(std::string url) {
    const auto start = url.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return {};
    url = url.substr(start, url.find_last_not_of(" \t\r\n") - start + 1);
    while (!url.empty() && url.back() == '/') url.pop_back();
    for (auto& ch : url) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
    const bool https = url.starts_with("https://");
    if (!https && !url.starts_with("http://")) return {};
    auto host = url.substr(https ? 8 : 7);
    if (auto pos = host.find(':'); pos != std::string::npos) {
        auto port = host.substr(pos + 1);
        if (port.empty() || port.size() > 5 || port.find_first_not_of("0123456789") != std::string::npos) return {};
        int n = std::stoi(port);
        if (n < 1 || n > 65535) return {};
        host.resize(pos);
    }
    if (!https && host != "127.0.0.1") return {};
    if (host.empty() || host.size() > 253 || host.back() == '.' ||
        host.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-.") != std::string::npos) return {};
    for (size_t i = 0; i < host.size();) {
        auto end = host.find('.', i);
        if (end == std::string::npos) end = host.size();
        if (end == i || end - i > 63 || host[i] == '-' || host[end - 1] == '-') return {};
        i = end + 1;
    }
    return url;
}

std::string serverUrl() {
    auto& s = state();
    std::lock_guard lock(s.queue);
    return s.origin;
}

bool connected() {
    return state().enabled;
}
bool needsPairing() {
    return state().expired;
}
void setPrivate(bool active) {
    state().privacy = active;
}
size_t pending() {
    auto& s = state();
    std::lock_guard lock(s.queue);
    return s.jobs.size();
}
void load() {
    auto& s = state();
    std::lock_guard worker(s.worker);
    std::lock_guard lock(s.auth);
    if (s.enabled)
        return;
    try {
        if (auto saved = safefile::readJson(queueFile()); saved && saved->contains("jobs") && saved->at("jobs").is_array()) {
            std::lock_guard q(s.queue);
            s.queueOrigin = str(*saved, "origin");
            s.jobs = saved->at("jobs");
            s.cursor = saved->value("cursor", int64_t{0});
        }
        const auto saved = safefile::read(sessionFile());
        if (!saved.data || saved.data->empty())
            return;
        const auto plain = secret::unprotect(*saved.data);
        auto data = plain ? json::parse(*plain) : json::object();
        if (!acceptSession(data, false, normalizeServerUrl(str(data, "origin"))))
            s.expired = true;
    } catch (...) {
        s.expired = true;
    }
}
bool pair(std::string url, std::string code) {
    const auto origin = normalizeServerUrl(std::move(url));
    if (origin.empty()) return false;
    auto& s = state();
    std::lock_guard worker(s.worker);
    std::lock_guard lock(s.auth);
    if (s.enabled || code.empty())
        return false;
#ifdef __ANDROID__
    const char* device = "ShadeTube Android";
#elif defined(_WIN32)
    const char* device = "ShadeTube Windows";
#else
    const char* device = "ShadeTube Linux";
#endif
    try {
        auto req = request("auth/pair", {{"code", code}, {"device_name", device}});
        req.url = origin + req.url;
        const auto r = send(req, 10);
        return r.statusCode == 201 && acceptSession(json::parse(r.body), true, origin);
    } catch (...) {
        return false;
    }
}
void disconnect() {
    auto& s = state();
    std::lock_guard worker(s.worker);
    try {
        if (connected())
            api(request("auth/logout", json::object()), 5);
    } catch (...) {
    }
    std::lock_guard lock(s.auth);
    s.enabled = false;
    s.expired = false;
    s.access.clear();
    s.refresh.clear();
    safefile::write(sessionFile(), "", {.keepOld = false});
    std::lock_guard q(s.queue);
    s.origin.clear();
    s.queueOrigin.clear();
    for (const auto& job : s.jobs)
        dropFile(job);
    s.jobs = json::array();
    s.cursor = 0;
    saveLocked();
}
std::optional<Stream> resolve(const Track& t, const std::string& video, const CT& ct) {
    if (!connected() || state().privacy || t.id.empty() || t.id.starts_with("local:"))
        return {};
    try {
        Stream result;
        auto r = api(request("tracks/resolve", metadata(t, video)), 3, ct, &result);
        if (r.statusCode != 200)
            return {};
        auto data = json::parse(r.body);
        if (!data.value("found", false))
            return {};
        if (data.value("disliked", false)) {
            result.disliked = true;
            return result;
        }
        if (!data.value("cached", false))
            return {};
        result.id = data.at("track_id").get<int64_t>();
        result.bytes = data.at("size").get<int64_t>();
        if (result.id <= 0 || result.bytes <= 0 || result.bytes > (128LL << 20))
            return {};
        result.mime = str(data, "mime");
        result.video = alias(data, "youtube");
        if (!video.empty() && !result.video.empty() && result.video != video)
            return {};
        result.url += "/api/v1/tracks/" + std::to_string(result.id) + "/stream";
        return result;
    } catch (...) {
        return {};
    }
}

namespace {
bool same(const json& job, const std::string& id, const char* kind) {
    return str(job, "id") == id && str(job, "kind") == kind;
}
fs::path pendingPath(const json& job) {
    const auto key = str(job, "event");
    if (key.size() != 32 || key.find_first_not_of("0123456789abcdef") != std::string::npos)
        return {};
    return paths::cacheDir() / "archive-outbox" / (key + ".audio");
}
void dropFile(const json& job) {
    std::error_code ec;
    const auto p = pendingPath(job);
    if (!p.empty())
        fs::remove(p, ec);
}
void removeJob(const json& job) {
    auto& s = state();
    std::lock_guard lock(s.queue);
    auto it = std::find(s.jobs.begin(), s.jobs.end(), job);
    if (it != s.jobs.end()) {
        s.jobs.erase(it);
        saveLocked();
    }
    dropFile(job);
}
bool stillQueued(const json& job) {
    auto& s = state();
    std::lock_guard lock(s.queue);
    return s.enabled && !s.privacy && std::find(s.jobs.begin(), s.jobs.end(), job) != s.jobs.end();
}
// A private outbox (up to 256 MiB) outlives local LRU eviction. Only use verified cache entries.
void stage(const json& job, AudioCache* cache) {
    if (!cache || str(job, "kind") != "play" || !cache->loaded())
        return;
    const auto file = pendingPath(job);
    std::error_code ec;
    if (file.empty() || fs::exists(file, ec))
        return;
    const auto& meta = job.at("track");
    const auto video = alias(meta, "youtube");
    auto hit = cache->findAny(video, str(job, "id"), true);
    if (hit && !video.empty() && hit->song.videoId != video)
        return;
    if (!hit || hit->song.source == "archive" || hit->song.length > (128LL << 20))
        return;
    fs::create_directories(file.parent_path(), ec);
    if (ec)
        return;
    auto size = hit->song.length;
    for (const auto& item : fs::directory_iterator(file.parent_path(), ec)) {
        if (item.is_regular_file(ec))
            size += static_cast<int64_t>(item.file_size(ec));
        if (ec || size > (256LL << 20))
            return;
    }
    const auto source = audio::plat::fsPath(hit->path);
    fs::create_hard_link(source, file, ec);
    if (ec) {
        auto tmp = file;
        tmp += ".part";
        if (!fs::copy_file(source, tmp, fs::copy_options::overwrite_existing, ec)) {
            fs::remove(tmp, ec);
            return;
        }
        fs::rename(tmp, file, ec);
        if (ec)
            fs::remove(tmp, ec);
    }
    if (!stillQueued(job))
        dropFile(job);
}
HttpResponse upload(const json& job) {
    const auto file = pendingPath(job);
    std::error_code ec;
    if (file.empty() || !fs::is_regular_file(fs::symlink_status(file, ec)))
        return {};
    const auto size = fs::file_size(file, ec);
    if (ec || !size || size > (128LL << 20))
        return {};
    const auto boundary = "ShadeTube" + nonce();
    HttpRequest req{
        "POST", "/api/v1/tracks/upload", {{"Content-Type", "multipart/form-data; boundary=" + boundary}}, {}};
    req.body.reserve(size + 4096);
    req.body =
        "--" + boundary + "\r\nContent-Disposition: form-data; name=\"metadata\"\r\n\r\n" + job.at("track").dump() + "\r\n--" +
        boundary +
        "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"stream\"\r\nContent-Type: application/octet-stream\r\n\r\n";
    const auto start = req.body.size();
    req.body.resize(start + size);
    std::ifstream in(file, std::ios::binary);
    if (!in.read(req.body.data() + start, static_cast<std::streamsize>(size)) || !stillQueued(job))
        return {};
    req.body += "\r\n--" + boundary + "--\r\n";
    return api(std::move(req), 210);
}
bool process(const json& job) {
    const auto kind = str(job, "kind");
    const auto& meta = job.at("track");
    if (kind == "favorites" || kind == "dislikes") {
        const auto r = api(request(kind, {{"track", meta}, {"value", job.at("value")}}), 6);
        return r.statusCode == 200 || r.statusCode == 404 || r.statusCode == 409;
    }
    if (kind != "play")
        return true;
    auto r = api(request("tracks/resolve", meta), 5);
    if (r.statusCode == 409)
        return true;
    if (r.statusCode != 200)
        return false;
    auto item = json::parse(r.body);
    if (item.value("disliked", false))
        return true;
    if (!item.value("cached", false)) {
        if (!stillQueued(job))
            return false;
        r = upload(job);
        if (r.statusCode == 0)
            return now() - job.at("played").get<int64_t>() > 86400;
        if (r.statusCode == 409 || r.statusCode == 415 || r.statusCode == 400 || r.statusCode == 413)
            return true;
        if (!r.isSuccessStatusCode())
            return false;
        item = json::parse(r.body);
    }
    if (!stillQueued(job))
        return false;
    const auto id = item.at("track_id").get<int64_t>();
    auto h = api(request("history", {{"event_id", job.at("event")}, {"played_at", job.at("played")}, {"track_id", id}}), 5);
    return h.statusCode == 204;
}
} // namespace

void played(const Track& t, const std::string& video, const std::string& genre) {
    auto& s = state();
    if (!connected() || s.privacy || t.id.empty())
        return;
    std::lock_guard lock(s.queue);
    if (s.jobs.size() >= 512)
        return;
    s.jobs.push_back({{"id", t.id}, {"kind", "play"}, {"track", metadata(t, video, genre)}, {"played", now()}, {"event", nonce()}});
    saveLocked();
}
void preference(const Track& t, bool dislike, bool value) {
    auto& s = state();
    if (!connected() || t.id.empty())
        return;
    std::lock_guard lock(s.queue);
    const char* kind = dislike ? "dislikes" : "favorites";
    for (auto it = s.jobs.begin(); it != s.jobs.end();) {
        if (same(*it, t.id, kind) || (dislike && value && str(*it, "id") == t.id)) {
            dropFile(*it);
            it = s.jobs.erase(it);
        } else
            ++it;
    }
    s.jobs.push_back({{"id", t.id}, {"kind", kind}, {"track", metadata(t)}, {"value", value}, {"event", nonce()}});
    saveLocked();
}
bool pendingPreference(const std::string& id, bool dislike) {
    auto& s = state();
    std::lock_guard lock(s.queue);
    return std::any_of(s.jobs.begin(), s.jobs.end(), [&](const json& j) { return same(j, id, dislike ? "dislikes" : "favorites"); });
}
void acknowledge(int64_t cursor) {
    auto& s = state();
    std::lock_guard lock(s.queue);
    if (s.enabled && cursor > s.cursor) {
        s.cursor = cursor;
        saveLocked();
    }
}
Batch synchronize(AudioCache* cache) {
    auto& s = state();
    std::lock_guard worker(s.worker);
    Batch result;
    if (!s.enabled || s.privacy)
        return result;
    try {
        json jobs;
        {
            std::lock_guard lock(s.queue);
            jobs = s.jobs;
            result.cursor = s.cursor;
        }
        for (const auto& j : jobs)
            stage(j, cache);
        // Deliver explicit choices before any queued uploads. Never replay a stale preference over a local change.
        for (const auto& j : jobs)
            if (str(j, "kind") != "play" && stillQueued(j)) {
                if (!process(j))
                    return result;
                removeJob(j);
            }
        auto r = api(request("sync?after=" + std::to_string(result.cursor)), 8);
        if (r.statusCode != 200)
            return result;
        auto data = json::parse(r.body);
        result.cursor = data.at("next").get<int64_t>();
        result.more = data.value("more", false);
        std::unordered_set<int64_t> likes, blocks;
        for (const auto& e : data.at("events")) {
            const auto id = e.at("track_id").get<int64_t>();
            if (str(e, "kind") == "favorite")
                likes.insert(id);
            if (str(e, "kind") == "dislike")
                blocks.insert(id);
        }
        for (const auto& item : data.at("tracks")) {
            const auto id = item.at("track_id").get<int64_t>();
            const bool blocked = item.value("disliked", false), liked = item.value("favorite", false);
            if (!blocked && !liked && !blocks.contains(id) && !likes.contains(id))
                continue;
            auto t = asTrack(item);
            if (!t.id.empty())
                result.updates.push_back({t, blocked, liked, blocked || blocks.contains(id), liked || blocked || likes.contains(id)});
        }
        result.ok = true;
        if (!result.more) {
            int count = 0;
            for (const auto& j : jobs)
                if (str(j, "kind") == "play" && stillQueued(j)) {
                    if (++count > 4) {
                        result.more = true;
                        break;
                    }
                    if (process(j))
                        removeJob(j);
                }
        }
    } catch (...) {
        result.ok = false;
    }
    return result;
}
} // namespace st::player::archive

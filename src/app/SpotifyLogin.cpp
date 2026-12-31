#ifdef _WIN32
#include <winsock2.h>
#else
#include "app/SocketCompat_linux.h"
#endif
#include "app/RemoteAuth.h"
#include "app/RemoteHttp.h"
#include "app/SpotifyLogin.h"
#include "core/Paths.h"
#include "core/SafeFile.h"
#include "core/Secret.h"
#include <chrono>
#include <cstdlib>
#include <mutex>

namespace st::app::spotify {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using json = nlohmann::json;
using CT = http::CancellationToken;
using Form = std::vector<std::pair<std::string, std::string>>;
constexpr char alphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
auto file() { return paths::appData() / "spotify-oauth.dat"; }

struct Socket {
    SOCKET fd;
    ~Socket() {
        if (fd != INVALID_SOCKET) closesocket(fd);
    }
};
#ifdef _WIN32
struct Winsock {
    WSADATA data{};
    Winsock() {
        if (WSAStartup(MAKEWORD(2, 2), &data)) throw Status::PortBusy;
    }
    ~Winsock() { WSACleanup(); }
};
#endif

// Only consume the one request for this attempt. Browsers can open speculative
// connections or request /favicon.ico, neither should interrupt sign-in.
std::string callback(std::string_view request, std::string_view state) {
    remote::Request parsed;
    if (remote::parseRequest(request, parsed, {16384, 64, 8192, 0}).status != remote::ParseStatus::Done || parsed.method != "GET" ||
        parsed.path != "/spotify/callback" || parsed.headerValue("host") != "127.0.0.1:43821" ||
        !remote::constantTimeEquals(parsed.param("state"), state))
        return {};
    if (!parsed.param("error").empty()) throw Status::Denied;
    return parsed.param("code");
}

std::string consent(const std::string& client, const std::string& verifier, const Open& open, const CT& ct) {
#ifdef _WIN32
    Winsock wsa;
#endif
    Socket listener{socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    local.sin_port = htons(43821);
#ifdef _WIN32
    BOOL exclusive = TRUE;
    setsockopt(listener.fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof exclusive);
#else
    int reuse = 1;
    setsockopt(listener.fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse);
#endif
    if (listener.fd == INVALID_SOCKET || ::bind(listener.fd, reinterpret_cast<sockaddr*>(&local), sizeof local) != 0 ||
        listen(listener.fd, 5) != 0)
        throw Status::PortBusy;
    const auto state = remote::randomToken(32);
    open("https://accounts.spotify.com/authorize?" + http::formEncode({{"client_id", client},
                                                                       {"redirect_uri", redirect},
                                                                       {"response_type", "code"},
                                                                       {"state", state},
                                                                       {"scope", "user-library-read playlist-read-private "
                                                                                 "playlist-read-collaborative"},
                                                                       {"code_challenge_method", "S256"},
                                                                       {"code_challenge", remote::sha256Base64Url(verifier)}}));
    const auto deadline = Clock::now() + 180s;
    while (Clock::now() < deadline) {
        if (ct.isCancellationRequested()) throw Status::Cancelled;
        WSAPOLLFD poller{listener.fd, POLLRDNORM, 0};
        if (WSAPoll(&poller, 1, 200) <= 0) continue;
        Socket peer{accept(listener.fd, nullptr, nullptr)};
        if (peer.fd == INVALID_SOCKET) continue;
#ifdef _WIN32
        DWORD ms = 800;
        setsockopt(peer.fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ms), sizeof ms);
        constexpr int flags = 0;
#else
        setTimeouts(peer.fd, 800, 800);
        constexpr int flags = MSG_NOSIGNAL;
#endif
        std::string request;
        const auto until = Clock::now() + 2s;
        while (request.size() < 16384 && Clock::now() < until && !ct.isCancellationRequested()) {
            char buf[2048];
            auto n = recv(peer.fd, buf, sizeof buf, 0);
            if (n <= 0) break;
            request.append(buf, n);
            if (request.find("\r\n\r\n") != request.npos) break;
        }
        std::string code;
        bool denied = false;
        try {
            code = callback(request, state);
        } catch (Status) {
            denied = true;
        }
        const bool ok = !code.empty() || denied;
        auto response = remote::serialize(
            remote::Response::text(ok ? 200 : 400, ok ? "Return to ShadeTube to see the result." : "Invalid Spotify callback."),
            false);
        ::send(peer.fd, response.data(), static_cast<int>(response.size()), flags);
        if (denied) throw Status::Denied;
        if (!code.empty()) return code;
    }
    throw Status::Timeout;
}

std::string field(const json& obj, const char* key) {
    auto i = obj.find(key);
    return i != obj.end() && i->is_string() ? i->get<std::string>() : std::string{};
}
json checked(const http::HttpResponse& r) {
    if (r.statusCode == 429) throw Status::Limited;
    if (r.statusCode == 403) throw Status::Forbidden;
    if (r.statusCode == 401) throw Status::Expired;
    if (!r.isSuccessStatusCode()) throw Status::Network;
    return json::parse(r.body);
}

struct Api {
    const CT& ct;
    Send send;
    std::string client, refresh, access;
    void token(Form form) {
        form.emplace_back("client_id", client);
        auto r = send({"POST",
                       "https://accounts.spotify.com/api/token",
                       {{"Content-Type", "application/x-www-form-urlencoded"}},
                       http::formEncode(form)},
                      ct);
        if (r.statusCode == 400 || r.statusCode == 401) throw refresh.empty() ? Status::InvalidClient : Status::Expired;
        auto data = checked(r);
        access = field(data, "access_token");
        auto rotated = field(data, "refresh_token");
        if (access.empty() || access.find_first_of("\r\n") != access.npos) throw Status::Network;
        if (rotated.empty() && !refresh.empty()) return;
        if (rotated.empty()) throw Status::Network;
        refresh = rotated;
        auto blob = secret::protect(json{{"client", client}, {"refresh", refresh}}.dump(), L"ShadeTube Spotify OAuth");
        if (!blob || !safefile::write(file(), *blob, {.keepOld = false})) throw Status::Storage;
    }
    void renew() { token({{"grant_type", "refresh_token"}, {"refresh_token", refresh}}); }
    // Build URLs here instead of forwarding Authorization to a server-supplied
    // next URL.
    template <class Row> bool pages(const std::string& path, Row row, bool optional = false) {
        for (int offset = 0; offset < 100000;) {
            if (ct.isCancellationRequested()) throw Status::Cancelled;
            auto get = [&] {
                return send({"GET",
                             "https://api.spotify.com/v1/" + path + "?limit=50&offset=" + std::to_string(offset),
                             {{"Authorization", "Bearer " + access}},
                             {}},
                            ct);
            };
            auto r = get();
            if (r.statusCode == 401) {
                renew();
                r = get();
            }
            if (optional && (r.statusCode == 403 || r.statusCode == 404)) return false;
            auto page = checked(r);
            const auto& items = page.at("items");
            if (!items.is_array()) throw Status::Network;
            for (const auto& item : items)
                row(item);
            if (!page.contains("next") || page["next"].is_null()) return true;
            if (items.empty()) throw Status::Network;
            offset += static_cast<int>(items.size());
        }
        throw Status::Limited;
    }
};

bool song(const json& row, std::vector<svc::Song>& songs) {
    auto it = row.find("item");
    if (it == row.end()) it = row.find("track");
    if (it == row.end() || field(*it, "type") != "track") return false;
    svc::Song s;
    s.title = field(*it, "name");
    s.serviceId = field(*it, "uri");
    if (s.title.empty() || !s.serviceId.starts_with("spotify:track:")) return false;
    if (auto artists = it->find("artists"); artists != it->end())
        for (auto& a : *artists)
            if (auto name = field(a, "name"); !name.empty()) s.artists.push_back(name);
    if (auto album = it->find("album"); album != it->end()) s.album = field(*album, "name");
    if (auto ms = it->find("duration_ms"); ms != it->end() && ms->is_number_integer()) s.durationMs = ms->get<int>();
    songs.push_back(std::move(s));
    return true;
}

Result library(Api& api) {
    Result result;
    api.pages("me/tracks", [&](const json& item) { song(item, result.library.liked); });
    api.pages("me/playlists", [&](const json& item) {
        auto id = field(item, "id");
        spotify_export::Playlist list;
        list.name = field(item, "name");
        list.description = field(item, "description");
        if (id.empty() || id.find_first_not_of(alphabet) != id.npos || list.name.empty() ||
            !api.pages(
                "playlists/" + id + "/items",
                [&](const json& row) {
                    if (!song(row, list.songs)) ++list.skipped;
                },
                true)) {
            ++result.unavailable;
            return;
        }
        result.library.playlists.push_back(std::move(list));
    });
    return result;
}
} // namespace

bool connected() {
    std::error_code ec;
    return std::filesystem::is_regular_file(file(), ec);
}

Result run(Action action, std::string client, const Open& open, const CT& ct, Send send) {
    static std::mutex mutex;
    std::unique_lock lock(mutex, std::try_to_lock);
    if (!lock) return {Status::Busy};
    try {
        if (ct.isCancellationRequested()) return {Status::Cancelled};
        if (action == Action::Logout) {
            for (const char* suffix : {".tmp", ".old", ""}) {
                std::error_code ec;
                std::filesystem::remove(file().concat(suffix), ec);
                if (ec) return {Status::Storage};
            }
            return {};
        }
        if (!send) {
            YoutubeExplode::Http::HttpClientOptions opt;
            opt.followRedirects = false;
            opt.timeout = 20s;
            opt.proxy = "direct";
#ifdef __ANDROID__
            if (auto ca = std::getenv("SSL_CERT_FILE")) opt.caBundlePath = ca;
#endif
            send = [transport = YoutubeExplode::Http::createDefaultHttpClient(opt)](const auto& req, const CT& token) {
                return transport->send(req, token);
            };
        }
        Api api{ct, std::move(send), client, {}, {}};
        if (action == Action::Login) {
            if (client.size() != 32 || client.find_first_not_of("0123456789abcdefABCDEF") != client.npos)
                return {Status::InvalidClient};
            auto verifier = remote::randomToken(64);
            auto code = consent(client, verifier, open, ct);
            if (ct.isCancellationRequested()) return {Status::Cancelled};
            api.token({{"grant_type", "authorization_code"}, {"redirect_uri", redirect}, {"code", code}, {"code_verifier", verifier}});
            return {};
        }
        auto saved = safefile::read(file());
        if (!saved.data) return {Status::Storage};
        auto raw = secret::unprotect(*saved.data);
        if (!raw) return {Status::Storage};
        auto session = json::parse(*raw);
        api.client = field(session, "client");
        api.refresh = field(session, "refresh");
        if (api.client.empty() || api.refresh.empty()) return {Status::Storage};
        api.renew();
        return library(api);
    } catch (Status status) {
        return {status};
    } catch (...) {
        return {ct.isCancellationRequested() ? Status::Cancelled : Status::Network};
    }
}
} // namespace st::app::spotify

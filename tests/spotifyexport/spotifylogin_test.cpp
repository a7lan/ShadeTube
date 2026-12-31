// Exercise the real local redirect listener with a simulated browser and Spotify API.
// Called only after spotifyexport_test has redirected the profile to its temporary directory.
#include "../TestSocket.h"
#include "app/RemoteAuth.h"
#include "app/RemoteHttp.h"
#include "app/SpotifyLogin.h"
#include <cstdio>
#include <thread>

using namespace st::app;
namespace {
bool callback(const std::string& query, int expected) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(43821);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    setRecvTimeout(s, 2000);
    std::string req = "GET /spotify/callback?" + query + " HTTP/1.1\r\nHost: 127.0.0.1:43821\r\n\r\n";
    char buf[1024];
    bool ok = connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0 &&
              send(s, req.data(), static_cast<int>(req.size()), 0) > 0;
    auto n = ok ? recv(s, buf, sizeof buf, 0) : -1;
    closesocket(s);
    return n > 0 && std::string_view(buf, n).starts_with("HTTP/1.1 " + std::to_string(expected));
}
} // namespace

int testSpotifyLogin() {
    using namespace spotify;
    int failures = 0;
    auto check = [&](bool pass, const char* text) {
        std::printf("  [%s] Spotify OAuth %s\n", pass ? " OK " : "FAIL", text);
        if (!pass) ++failures;
    };
    check(remote::sha256Base64Url("dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk") ==
          "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM", "RFC 7636 PKCE vector");
    std::string challenge;
    std::string client(32, 'f');
    using Response = st::http::HttpResponse;
    int refresh = 0;
    Send fake = [&](const st::http::HttpRequest& req, const auto&) -> Response {
        if (req.url == "https://accounts.spotify.com/api/token") {
            if (remote::queryParam(req.body, "grant_type") == "authorization_code") {
                check(remote::queryParam(req.body, "code") == "abc+123" &&
                      remote::queryParam(req.body, "redirect_uri") == redirect &&
                      remote::sha256Base64Url(remote::queryParam(req.body, "code_verifier")) == challenge, "code exchange");
                return {200, {}, R"({"access_token":"fake","refresh_token":"first"})"};
            }
            check(remote::queryParam(req.body, "refresh_token") == (refresh++ ? "second" : "first"), "rotation");
            return {200, {}, R"({"access_token":"new","refresh_token":"second"})"};
        }
        check(req.url.starts_with("https://api.spotify.com/v1/") &&
              req.header("Authorization") == "Bearer new", "API origin and authorization");
        if (req.url.find("/me/tracks?") != std::string::npos) {
            if (req.url.ends_with("offset=0"))
                return {200, {}, R"({"items":[{"track":{"type":"track","name":"A","uri":"spotify:track:a"}}],"next":"https://invalid.example/"})"};
            return {200, {}, R"({"items":[{"track":null}],"next":null})"};
        }
        if (req.url.find("/me/playlists?") != std::string::npos)
            return {200, {}, R"({"items":[{"id":"a","name":"List"},{"id":"b","name":"Hidden"}],"next":null})"};
        if (req.url.find("/playlists/a/items?") != std::string::npos)
            return {200, {}, R"({"items":[{"item":{"type":"track","name":"B","uri":"spotify:track:b","artists":[{"name":"Artist"}]}},{"item":{"type":"episode"}}]})"};
        return {404, {}, "{}"};
    };
    check(run(Action::Login, "bad", {}, {}, fake).status == Status::InvalidClient, "reject malformed ID");
    YoutubeExplode::CancellationTokenSource stopped;
    stopped.cancel();
    check(run(Action::Login, client, {}, stopped.token(), fake).status == Status::Cancelled, "cancel before browser");
    for (bool deny : {true, false}) {
        YoutubeExplode::CancellationTokenSource cancel;
        std::thread browser;
        bool replied = false;
        auto login = run(Action::Login, client, [&](std::string url) {
            auto query = url.substr(url.find('?') + 1);
            challenge = remote::queryParam(query, "code_challenge");
            auto state = remote::queryParam(query, "state");
            check(!state.empty() && remote::queryParam(query,"code_challenge_method") == "S256" &&
                  url.starts_with("https://accounts.spotify.com/authorize?"), "authorization URL");
            browser = std::thread([&, state] {
                replied = callback("state=wrong&code=ignored", 400) &&
                          callback("state=" + state + (deny ? "&error=access_denied" : "&code=abc%2B123"), 200);
                if (!replied) cancel.cancel();
            });
        }, cancel.token(), fake);
        if (browser.joinable()) browser.join();
        check(replied && login.status == (deny ? Status::Denied : Status::Ok) && connected() != deny,
              deny ? "state check and denial" : "sign-in");
    }
    for (int i=0; i<2; ++i) {
        auto r = run(Action::Import, {}, {}, {}, fake);
        check(r.status == Status::Ok && r.library.liked.size()==1 && r.unavailable==1 &&
              r.library.playlists.size()==1 && r.library.playlists.front().songs.size()==1 &&
              r.library.playlists.front().skipped==1, "paginated import with restricted list");
    }
    auto limited = [](const auto&, const auto&) -> Response { return {429, {}, "{}"}; };
    check(run(Action::Import, {}, {}, {}, limited).status == Status::Limited && connected(), "rate limit keeps session");
    check(run(Action::Logout, {}, {}, {}, fake).status == Status::Ok && !connected(), "disconnect");
    return failures;
}

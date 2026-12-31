#pragma once
#include "app/SpotifyExport.h"
#include "core/Http.h"
#include <functional>

namespace st::app::spotify {
inline constexpr char redirect[] = "http://127.0.0.1:43821/spotify/callback";
enum class Action { Login, Import, Logout };
enum class Status { Ok, Busy, InvalidClient, PortBusy, Denied, Timeout, Expired, Storage, Network, Limited, Forbidden, Cancelled };
struct Result {
    Status status = Status::Ok;
    spotify_export::Library library;
    int unavailable = 0;
};
using Open = std::function<void(std::string)>;
using Send = std::function<http::HttpResponse(const http::HttpRequest&, const http::CancellationToken&)>;
bool connected();
// Worker thread. Open posts the consent URL to the UI. Send is injected by
// offline tests.
Result run(Action action, std::string client, const Open& open, const http::CancellationToken& ct, Send send = {});
} // namespace st::app::spotify

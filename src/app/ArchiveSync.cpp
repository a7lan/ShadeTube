#include "app/ArchiveSync.h"

#include "app/AppContext.h"
#include "app/Blacklist.h"
#include "app/GenreLookup.h"
#include "app/PrivateSession.h"
#include "player/Archive.h"
#include "player/AudioCache.h"

#include <algorithm>
#include <chrono>
#include <unordered_set>
#include <utility>

namespace st::app::archivesync {
namespace {
namespace api = player::archive;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
Lifetime::Ref owner;
bool running = false, reachable = false, applying = false;
Clock::time_point nextSync{};
std::function<void()> afterSync;
uint64_t playingTag = 0;
int64_t lastPosition = 0, listened = 0;
bool reported = false;
Clock::time_point lastSample{};

void enforceBlocks() {
    if (auto* cache = ctx().audioCache) {
        std::unordered_set<std::string> ids;
        for (const auto& entry : blacklist::blockedTracks())
            if (!entry.id.empty())
                ids.insert(entry.id);
        cache->setBlocked(std::move(ids));
        if (!blacklist::blockedTracks().empty())
            background(Priority::Low, [cache] { cache->purgeBlocked(); });
    }
    // A listener must not change the queue while the menu or player still holds references to it.
    Dispatcher::post([life = owner] {
        if (life.expired())
            return;
        auto* p = ctx().player;
        const auto* t = p ? p->current() : nullptr;
        if (t && p->status() != player::Status::Idle && blacklist::trackMatches(*t))
            p->next();
    });
}

void sample(Clock::time_point now) {
    auto* p = ctx().player;
    const auto* t = p ? p->current() : nullptr;
    if (!t || !ctx().library.canLike(t->id) || t->id.starts_with("local:"))
        return;
    const auto position = p->positionMs();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastSample).count();
    lastSample = now;
    if (playingTag != p->clockTag()) {
        playingTag = p->clockTag();
        listened = 0;
        reported = false;
        lastPosition = 0;
    }
    const auto delta = position - lastPosition;
    lastPosition = position;
    if (privsession::active()) {
        reported = true;
        return;
    }
    if (reported || p->status() != player::Status::Playing || blacklist::isBlocked(*t))
        return;
    // A seek or a paused player must not count as listening. Never count the preloaded next item.
    if (delta > 0 && delta <= std::min<int64_t>(10000, elapsed * 3 + 1000))
        listened += std::min<int64_t>(elapsed, delta);
    const auto duration = p->durationMs();
    if (listened < (duration > 0 ? std::min<int64_t>(30000, duration / 2) : 30000))
        return;
    const auto match = p->currentMatch();
    if (p->currentStream().source != "archive" && !p->currentFromCache() && (!ctx().audioCache || !ctx().audioCache->limit()))
        return;
    if (!match || (match->videoId.empty() && p->currentStream().source != "archive" && !p->currentFromCache()))
        return;
    const auto genres = genrelookup::ofTrack(*t);
    api::played(*t, match->videoId, genres.empty() ? "" : genres.front());
    reported = true;
    request();
}

void tick() {
    if (!api::connected())
        return;
    const auto now = Clock::now();
    sample(now);
    if (running || privsession::active() || now < nextSync)
        return;
    running = true;
    nextSync = now + 15s;
    async(
        Priority::Low, owner, [cache = ctx().audioCache] { return api::synchronize(cache); },
        [](Result<api::Batch> batch) {
            running = false;
            reachable = batch && batch->ok;
            auto done = std::exchange(afterSync, {});
            if (!batch || !api::connected() || privsession::active()) {
                if (done)
                    done();
                return;
            }
            applying = true;
            for (const auto& update : batch->updates) {
                const auto& t = update.track;
                if (!ctx().library.canLike(t.id) || t.id.starts_with("local:"))
                    continue;
                if (update.changeBlock && !api::pendingPreference(t.id, true))
                    blacklist::setTrackBlocked(t, update.disliked);
                if (update.changeLike && !api::pendingPreference(t.id, false) && !api::pendingPreference(t.id, true))
                    ctx().library.setLiked(t, update.favorite, true);
            }
            applying = false;
            if (batch->ok)
                api::acknowledge(batch->cursor);
            if (batch->more)
                request();
            if (done)
                done();
        });
}
} // namespace

void request(std::function<void()> done) {
    nextSync = {};
    if (done) {
        afterSync = std::move(done);
        tick();
    }
}
bool online() {
    return reachable;
}

void init(Lifetime::Ref life) {
    owner = life;
    api::setPrivate(privsession::active());
    privsession::onChanged([] {
        api::setPrivate(privsession::active());
        if (privsession::active())
            reported = true;
    });
    blacklist::onTrackChange([](const catalog::Track& track, bool blocked) {
        if (applying || track.id.starts_with("local:"))
            return;
        auto copy = track;
        if (auto* p = ctx().player; p && p->current() && p->current()->id == track.id) {
            if (auto match = p->currentMatch(); match && !match->videoId.empty())
                copy.videoId = match->videoId;
        }
        api::preference(copy, true, blocked);
        if (blocked)
            ctx().library.setLiked(copy, false, true);
        request();
    });
    blacklist::onChanged(enforceBlocks);
    enforceBlocks();
    if (ctx().player)
        ctx().player->cacheBlocked = [](const catalog::Track& t) { return blacklist::isBlocked(t); };
    ctx().housekeepingHooks.push_back(tick);
    async(Priority::Low, life, [] { api::load(); }, [](Result<Unit>) { tick(); });
}

void toggleDislike() {
    const auto* current = ctx().player ? ctx().player->current() : nullptr;
    if (!current || !ctx().library.canLike(current->id))
        return;
    const auto track = *current;
    blacklist::setTrackBlocked(track, !blacklist::trackMatches(track));
}
} // namespace st::app::archivesync

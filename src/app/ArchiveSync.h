#pragma once
#include "core/Async.h"
#include <functional>

namespace st::app::archivesync {
// UI thread only. Sync jobs and HTTP are run by the shared pool.
void init(Lifetime::Ref life);
void request(std::function<void()> done = {});
void toggleDislike();
bool online();
} // namespace st::app::archivesync

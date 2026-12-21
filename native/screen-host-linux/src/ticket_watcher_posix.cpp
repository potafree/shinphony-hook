// Not written yet: the watcher does not start.
#include "screen_host/ticket_watcher_posix.h"

namespace shs {

TicketWatcher::TicketWatcher(std::string stateDir, Handler handler)
    : hostDir_(stateDir + "/screen-host"), dir_(hostDir_ + "/tickets"), handler_(std::move(handler)) {}
TicketWatcher::~TicketWatcher() = default;
bool TicketWatcher::Start() { return false; }
void TicketWatcher::Stop() {}
void TicketWatcher::ScanNow() {}

}  // namespace shs

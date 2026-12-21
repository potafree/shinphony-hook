// Not written yet: the server does not listen.
#include "screen_host/server_posix.h"

namespace shs {

class SessionRunner {};

ScreenServer::ScreenServer(Config config, TokenGate* gate, DepsFactory makeDeps, std::function<DesktopState()> desktop,
                           std::function<void(DesktopState)> desktopChanged)
    : config_(config),
      gate_(gate),
      makeDeps_(std::move(makeDeps)),
      desktop_(std::move(desktop)),
      desktopChanged_(std::move(desktopChanged)) {}
ScreenServer::~ScreenServer() = default;
bool ScreenServer::Start() { return false; }
void ScreenServer::Stop() {}
bool ScreenServer::sessionActive() { return false; }

}  // namespace shs

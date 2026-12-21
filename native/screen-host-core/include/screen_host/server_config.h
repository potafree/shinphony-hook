// The loopback listener's settings (no Winsock headers, so the Hook App's
// runner can include the host's public header after <windows.h>).
#pragma once

namespace shs {

struct ServerConfig {
  int firstPort = 47310;
  int lastPort = 47319;
  int helloTimeoutMs = 5000;
  int maxPending = 4;
};

}  // namespace shs

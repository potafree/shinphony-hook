// The token handoff on POSIX (docs/screen-host.md): watches
// <stateDir>/screen-host/tickets (inotify, and a sweep every second). A
// ticket is opened without following links and checked (a regular file
// with one link, owned by this user, no group or other bits, in a 0700
// folder owned by this user), deleted, and only then handed over; the
// handler's answer is written atomically as <nonce>.ack (0600; none = no
// ack). Tickets, acks and temp files older than 60 s are swept.
#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "screen_host/ticket.h"

namespace shs {

class TicketWatcher {
 public:
  using Handler = std::function<std::optional<TicketAck>(const Ticket&)>;
  TicketWatcher(std::string stateDir, Handler handler);
  ~TicketWatcher();
  TicketWatcher(const TicketWatcher&) = delete;
  TicketWatcher& operator=(const TicketWatcher&) = delete;

  // Creates the owner-only folders when missing, handles waiting tickets and
  // starts watching. False when a folder cannot be made or is not private.
  bool Start();
  void Stop();
  // Handles waiting tickets and sweeps old files now.
  void ScanNow();
  const std::string& directory() const { return dir_; }

 private:
  void Run();
  void Scan();
  void Take(int dirFd, const std::string& name, const std::string& nonce);
  void WriteAck(const std::string& nonce, TicketAck ack);

  std::string hostDir_, dir_;
  Handler handler_;
  std::mutex scanMu_;
  int wakeFds_[2] = {-1, -1};
  std::thread thread_;
};

}  // namespace shs

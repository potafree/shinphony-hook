// A model of an app that reads its keyboard input late (Windows 11 Notepad):
// key events wait in its queue until it reads them, and each VK_PACKET it
// reads stands for the newest packet injected so far, not the one the event
// carried. Its key state (GetKeyState(VK_PACKET)) follows the events it read.
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "screen_host/typist.h"

namespace shs_test {

struct LateReader {
  struct Event {
    bool isReturn = false;
    char16_t unit = 0;
    bool down = false;
  };
  std::vector<Event> queue;     // injected, not read yet
  std::vector<Event> injected;  // everything injected, in order
  char16_t newest = 0;
  bool packetDown = false;
  std::u16string typed;

  void Unicode(char16_t unit, bool down) {
    queue.push_back({false, unit, down});
    injected.push_back({false, unit, down});
    newest = unit;
  }
  void Return() {
    queue.push_back({true, 0, true});
    injected.push_back({true, 0, true});
  }
  void Read() {
    for (const Event& e : queue) {
      if (e.isReturn) {
        typed += u'\n';
        continue;
      }
      packetDown = e.down;
      if (e.down) typed += newest;
    }
    queue.clear();
  }

  // Typist ports on this app; probe = false: the typist cannot see its state.
  shs::Typist::Ports Ports(const int64_t* clock, bool probe = true) {
    shs::Typist::Ports p;
    p.unicode = [this](char16_t u, bool down) { Unicode(u, down); };
    p.returnKey = [this] { Return(); };
    if (probe) {
      p.packetDown = [this]() -> std::optional<bool> { return packetDown; };
    } else {
      p.packetDown = []() -> std::optional<bool> { return std::nullopt; };
    }
    p.now = [clock] { return *clock; };
    return p;
  }
};

}  // namespace shs_test

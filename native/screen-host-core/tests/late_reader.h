// Test helpers for typing text: a US keyboard layout (as VkKeyScanExW gives
// it) and a model of an app that reads its keyboard input late (Windows 11
// Notepad). Key events wait in its queue until it reads them. Each VK_PACKET
// it reads stands for the newest packet injected so far, not the one the
// event carried. A real key event types its own key, with Shift as read in
// order before it.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "screen_host/input_map.h"

namespace shs_test {

struct UsKey {
  char ch;
  uint8_t vk;
  uint16_t scan;
  bool shift;
};

inline const std::vector<UsKey>& UsKeys() {
  static const std::vector<UsKey> keys = [] {
    std::vector<UsKey> k;
    const char* letters = "abcdefghijklmnopqrstuvwxyz";
    const uint16_t letterScans[] = {0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
                                    0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C};
    for (int i = 0; i < 26; ++i) {
      k.push_back({letters[i], static_cast<uint8_t>('A' + i), letterScans[i], false});
      k.push_back({static_cast<char>('A' + i), static_cast<uint8_t>('A' + i), letterScans[i], true});
    }
    const char* digits = "1234567890";
    const char* shifted = "!@#$%^&*()";
    for (int i = 0; i < 10; ++i) {
      k.push_back({digits[i], static_cast<uint8_t>(digits[i]), static_cast<uint16_t>(0x02 + i), false});
      k.push_back({shifted[i], static_cast<uint8_t>(digits[i]), static_cast<uint16_t>(0x02 + i), true});
    }
    const struct {
      char plain, shift;
      uint8_t vk;
      uint16_t scan;
    } oem[] = {{'-', '_', 0xBD, 0x0C}, {'=', '+', 0xBB, 0x0D}, {'[', '{', 0xDB, 0x1A}, {']', '}', 0xDD, 0x1B},
               {'\\', '|', 0xDC, 0x2B}, {';', ':', 0xBA, 0x27}, {'\'', '"', 0xDE, 0x28}, {',', '<', 0xBC, 0x33},
               {'.', '>', 0xBE, 0x34}, {'/', '?', 0xBF, 0x35}, {'`', '~', 0xC0, 0x29}};
    for (const auto& o : oem) {
      k.push_back({o.plain, o.vk, o.scan, false});
      k.push_back({o.shift, o.vk, o.scan, true});
    }
    k.push_back({' ', 0x20, 0x39, false});
    return k;
  }();
  return keys;
}

// VkKeyScanExW on a US layout: printable ASCII only.
inline std::optional<shs::LayoutKey> UsLayout(uint32_t cp) {
  for (const UsKey& k : UsKeys()) {
    if (static_cast<uint32_t>(static_cast<unsigned char>(k.ch)) == cp) return shs::LayoutKey{k.vk, k.scan, k.shift};
  }
  return std::nullopt;
}

// A layout that types nothing (everything goes as Unicode).
inline std::optional<shs::LayoutKey> NoLayout(uint32_t) { return std::nullopt; }

struct LateReader {
  std::vector<shs::TypedKey> queue;                  // injected, not read yet
  std::vector<std::vector<shs::TypedKey>> sends;     // every SendInput, in order
  char16_t newest = 0;
  bool leftShift = false, rightShift = false;  // as read
  std::u16string typed;
  bool keepsUp = false;  // reads each SendInput before the next one comes

  void Send(const std::vector<shs::TypedKey>& batch) {
    sends.push_back(batch);
    for (const shs::TypedKey& k : batch) {
      queue.push_back(k);
      if (k.kind == shs::TypedKey::kUnicode) newest = k.code;
    }
    if (keepsUp) Read();
  }
  void Read() {
    for (const shs::TypedKey& k : queue) {
      switch (k.kind) {
        case shs::TypedKey::kUnicode:
          if (k.down) typed += newest;
          break;
        case shs::TypedKey::kScan:
          if (k.code == 0x2A) leftShift = k.down;
          if (k.code == 0x36) rightShift = k.down;
          if (k.code == 0x1C && k.down) typed += u'\n';
          break;
        case shs::TypedKey::kVk:
          if (!k.down) break;
          for (const UsKey& u : UsKeys()) {
            if (u.vk == k.code && u.shift == (leftShift || rightShift)) typed += static_cast<char16_t>(u.ch);
          }
          break;
      }
    }
    queue.clear();
  }
};

}  // namespace shs_test

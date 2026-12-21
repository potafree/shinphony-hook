// Shared checks for the encoders on synthetic pictures.
#pragma once

#include <cstdlib>
#include <vector>

#include "screen_host/encoder.h"
#include "screen_host/frame_source.h"

namespace shs_test {

// Left half red, right half blue (BGRx).
inline std::vector<uint8_t> RedBlue(int w, int h) {
  std::vector<uint8_t> px;
  shs::FillBgrx(&px, w, h, 255, 0, 0);
  for (int y = 0; y < h; ++y) {
    for (int x = w / 2; x < w; ++x) {
      uint8_t* p = &px[(static_cast<size_t>(y) * w + x) * 4];
      p[0] = 255;
      p[1] = 0;
      p[2] = 0;
    }
  }
  return px;
}

inline shs::Picture Memory(const std::vector<uint8_t>& px, int w, int h) {
  shs::Picture p;
  p.width = w;
  p.height = h;
  p.stride = w * 4;
  p.data = px.data();
  return p;
}

inline bool Near(int a, int b, int tol) { return std::abs(a - b) <= tol; }

}  // namespace shs_test

// Size and statistics helpers shared by the host and the bench.
#pragma once

#include <vector>

namespace shs {

struct Size {
  int width = 0;
  int height = 0;
  bool operator==(const Size&) const = default;
};

// The encoded picture size for a display of srcW x srcH: fitted inside the
// client's limit (0 = no limit on that side) and 3840 on either side, never
// upscaled, aspect kept, even dimensions, at least 2x2 (engine C).
Size FitSize(int srcW, int srcH, int maxW, int maxH);

struct Rect {
  int left = 0, top = 0, right = 0, bottom = 0;
  bool operator==(const Rect&) const = default;
};

// The share of the height rows touched by any of the rectangles (0..1).
double ChangedRowShare(const std::vector<Rect>& rects, int height);

// The share of the area's rows touched by the parts of the rectangles inside
// it (0..1): a change beside the area, in its rows, does not count.
double ChangedRowShareIn(const std::vector<Rect>& rects, const Rect& area);

// A zoomed part of the full picture (RegionRequest, docs/screen-protocol.md).
struct RegionPlan {
  // The region in full-picture pixels, as told to the client (Region): inside
  // the picture, at least 2x2, even position and size, covering the request.
  int x = 0, y = 0, width = 0, height = 0;
  // The same part in display pixels: what is cropped from the capture.
  Rect source;
  // The encoded size: the source at the display's native density, fitted in
  // the client's limit (0 = none) and 3840, even (FitSize).
  Size output;
  bool operator==(const RegionPlan&) const = default;
};

// The region for a request of x, y, w x h full-picture pixels, for a full
// picture of fullW x fullH (the Welcome size) taken from a display of
// displayW x displayH (0 = the full picture's size) and a client limit of
// maxW x maxH. The caller handles w == 0 (the whole picture again).
RegionPlan PlanRegion(int x, int y, int w, int h, int fullW, int fullH, int displayW, int displayH, int maxW,
                      int maxH);

// The p-th percentile (0..100, nearest rank) of the values; 0 when empty.
// Sorts the vector in place.
double Percentile(std::vector<double>& values, double p);

}  // namespace shs

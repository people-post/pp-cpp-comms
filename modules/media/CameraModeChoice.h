#pragma once

#include <cstddef>
#include <optional>
#include <vector>

namespace pp::media {

/** One mode a camera offers natively (SDL's supported-format list, without SDL in the header). */
struct CameraMode {
  int width = 0;
  int height = 0;
  /** Whole frames per second; 0 when the camera does not say. */
  int fps = 0;
  /** Motion-JPEG: SDL can neither scale nor convert it, so it only works at the mode's own size. */
  bool compressed = false;
};

/**
 * Whole frames per second from a camera's rate fraction, rounded: NTSC-style rates (30000/1001, 29.97) count as 30,
 * so they reach a wanted 30. 0 when the camera does not say.
 */
inline int CameraFps(int numerator, int denominator) {
  if (numerator <= 0 || denominator <= 0) {
    return 0;
  }
  return static_cast<int>((static_cast<long long>(numerator) + denominator / 2) / denominator);
}

/**
 * The native mode to open for a wanted size and rate, never asking for a size the camera lacks: a webcam whose
 * Motion-JPEG tops out at 1280x720, asked for 1920x1080, handed back an empty frame (SDL cannot stretch a JPEG).
 * Modes that reach the wanted rate first; of those the smallest that still covers the wanted size, else the
 * largest there is. At one size an uncompressed mode wins (no decode), then the faster one. Empty when none usable.
 */
inline std::optional<size_t> ChooseCameraMode(const std::vector<CameraMode>& modes, int want_width, int want_height,
                                              int want_fps) {
  const auto usable = [](const CameraMode& m) { return m.width > 0 && m.height > 0; };
  const auto fast_enough = [want_fps](const CameraMode& m) { return m.fps == 0 || m.fps >= want_fps; };
  bool any_fast = false;
  bool any_covering = false;
  for (const CameraMode& m : modes) {
    if (usable(m) && fast_enough(m)) {
      any_fast = true;
    }
  }
  const auto covers = [&](const CameraMode& m) { return m.width >= want_width && m.height >= want_height; };
  for (const CameraMode& m : modes) {
    if (usable(m) && (!any_fast || fast_enough(m)) && covers(m)) {
      any_covering = true;
    }
  }
  std::optional<size_t> best;
  const auto area = [](const CameraMode& m) { return static_cast<long long>(m.width) * m.height; };
  // True when `a` is the better pick than `b`.
  const auto better = [&](const CameraMode& a, const CameraMode& b) {
    if (area(a) != area(b)) {
      return any_covering ? area(a) < area(b) : area(a) > area(b);
    }
    if (a.compressed != b.compressed) {
      return !a.compressed;
    }
    return a.fps > b.fps;
  };
  for (size_t i = 0; i < modes.size(); ++i) {
    const CameraMode& m = modes[i];
    if (!usable(m) || (any_fast && !fast_enough(m)) || (any_covering && !covers(m))) {
      continue;
    }
    if (!best || better(m, modes[*best])) {
      best = i;
    }
  }
  return best;
}

} // namespace pp::media

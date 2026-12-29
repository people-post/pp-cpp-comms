#pragma once

// What the fuzz targets share (docs/BUILD.md § Fuzz targets): the check that what a decoder reads is written and read
// again as the same value, and a system message made from an input.

#include "delivery/types/SystemMessage.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <optional>
#include <string>
#include <utility>

namespace pp::delivery::testing {

/** The value a decoder found, whatever says so: a result, an optional, or a result that is one; null when none. */
template <typename T>
const T* FoundIn(const std::optional<T>& found) {
  return found ? &*found : nullptr;
}
template <typename T>
const T* FoundIn(const Roe<T>& found) {
  return found ? &*found : nullptr;
}
template <typename T>
const T* FoundIn(const Roe<std::optional<T>>& found) {
  return found ? FoundIn(*found) : nullptr;
}

/**
 * What `read` finds in `input`, `write` says as an input `read` finds the same in (`same`: ==). Ends the process when
 * it does not; `read` finding nothing is fine.
 */
template <typename Input, typename Read, typename Write, typename Same = std::equal_to<>>
void CheckReadsBack(const Input& input, const Read& read, const Write& write, const Same& same = {}) {
  const auto found = read(input);
  const auto* value = FoundIn(found);
  if (!value) {
    return;
  }
  const Roe<Input> written = write(*value);
  if (!written) {
    std::abort();
  }
  const auto found_again = read(*written);
  const auto* again = FoundIn(found_again);
  if (!again || !same(*value, *again)) {
    std::abort();
  }
}

/**
 * The system message an input says: its control type, a line break, its detail (so a seed reads as the message it is).
 * One with no line break is a control type with an empty detail.
 */
inline ThreadMessage SystemMessageOfInput(const uint8_t* data, const size_t size) {
  const std::string input(reinterpret_cast<const char*>(data), size);
  const size_t end = input.find('\n');
  return SystemMessageOf({.control_type = input.substr(0, end),
                          .detail = end == std::string::npos ? std::string() : input.substr(end + 1),
                          .words = "words",
                          .from = "account:from"},
                         {}, "message");
}

} // namespace pp::delivery::testing

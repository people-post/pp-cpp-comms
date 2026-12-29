// A group's picture, an entry of a signed change or statement: group_picture::Decode. One that is read is written as the
// same bytes.

#include "conversation/GroupPicture.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const std::span<const uint8_t> value(data, size);
  const auto picture = pp::conversation::group_picture::Decode(value);
  if (!picture) {
    return 0;
  }
  const auto written = pp::conversation::group_picture::Encode(*picture);
  if (!written || !std::ranges::equal(*written, value)) {
    std::abort();
  }
  return 0;
}

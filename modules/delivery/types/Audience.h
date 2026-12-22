#pragma once

#include <cstdint>

namespace pp::delivery {

/** Who may learn our address, in records' words: everyone, or our contacts only (narrower is the network's own). */
enum class Audience : uint8_t {
  Everyone,
  Contacts,
};

} // namespace pp::delivery

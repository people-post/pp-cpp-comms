#pragma once

#include <cstdint>
#include <string>
#include "calls/types/Names.h"

namespace pp::calls {

/** What the called side does with the offer an invite carries: `charge_decision` on the wire. */
enum class CallCharge : uint8_t {
  Waive = 0,
  TakeAll = 1,
};

inline constexpr const char* CallChargeToWire(const CallCharge charge) {
  return charge == CallCharge::TakeAll ? "take_all" : "waive";
}

/** An unknown word, or none, waives: the free path. */
inline CallCharge CallChargeFromWire(const std::string& value) {
  return value == "take_all" ? CallCharge::TakeAll : CallCharge::Waive;
}

} // namespace pp::calls

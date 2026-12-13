#pragma once

#include <cstdint>
#include "calls/types/Names.h"

namespace pp::calls {

/**
 * MC002 7: what a group call's participant is to this device, by its copy of the group's list (CallMembershipOf). A
 * label only: nobody is dropped from a call on it (MC002 5).
 */
enum class CallMembership : uint8_t {
  /** In the group's list here; or a call with no group; or no list here to check by. */
  Member = 0,
  /** Not in the list here, and their row names who brought them (`brought_by`). */
  Guest = 1,
  /** Not in the list here, and nobody brought them: this device's copy may be behind (until it catches up). */
  Unverified = 2,
};

} // namespace pp::calls

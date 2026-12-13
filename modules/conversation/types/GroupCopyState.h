#pragma once

#include <cstdint>
#include <string>
#include "conversation/types/Names.h"

namespace pp::conversation {

/**
 * What a group copy carries of its sender's roster, inside the ciphertext — the epoch of the owner's statement it holds
 * and the hash of the unfolded changes it holds (group_change::ChangesHash). A receiver that holds something else
 * checks its members.
 */
struct GroupCopyState {
  uint64_t statement_epoch = 0;
  /** Lowercase hex, 64 characters; empty only from a sender that holds no statement yet. */
  std::string changes_hash;

  bool operator==(const GroupCopyState&) const = default;
};

/** How a peer's copy of a group stands against this device's (MC002 3). */
enum class GroupCopyOrder : uint8_t {
  /** This device holds no roster for the group, or the peer sent no copy state. */
  Unknown,
  Same,
  /** The peer's is newer: this device is behind. */
  Behind,
  /** This device's is newer, or holds changes the peer lacks. */
  Ahead,
};

} // namespace pp::conversation

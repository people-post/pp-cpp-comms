#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include "calls/types/Names.h"

namespace pp::calls {

/** What a chat is to a call: with one person, a group's, or one no call starts from. */
enum class CallChatKind : uint8_t { Direct, Group, Other };

/** The chat a call starts from or lands in, as this device holds it. Its id is this device's own, never on the wire. */
struct CallChat {
  std::string id;
  CallChatKind kind = CallChatKind::Direct;
  /** Direct: the other person's account; empty when the chat names none. */
  std::string peer;
  /** Group: the group; none when the chat names none. */
  std::optional<std::string> group_id;
  bool operator==(const CallChat&) const = default;

  /** The group whose call this chat's is; none: a 1:1 call's. */
  const std::string* Group() const { return kind == CallChatKind::Group && group_id ? &*group_id : nullptr; }
};

/**
 * MC002 1: a device's copy of a group, as an invite carries it (`group_copy`): the epoch of the owner's statement it
 * holds, and the hash of the changes it holds on top (hex; empty when it holds no statement yet).
 */
struct CallGroupCopy {
  uint64_t statement_epoch = 0;
  std::string changes_hash;
  bool operator==(const CallGroupCopy&) const = default;
};

/** MC002 3: how a caller's copy of a group stands against this device's. */
enum class CallGroupCopyOrder : uint8_t {
  /** This device holds no roster for the group, or nothing was compared. */
  Unknown,
  Same,
  /** The caller's is newer: this device is behind. */
  Behind,
  /** This device's is newer. */
  Ahead,
};

} // namespace pp::calls

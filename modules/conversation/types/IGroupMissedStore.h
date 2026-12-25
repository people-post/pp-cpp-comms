#pragma once

#include "common/Error.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

/**
 * A message of ours one member of the group did not get, as we had no key of theirs. The message itself is in the chat.
 * Which row it is: the group, the member and the message id. `sent_at` only orders and ends it, and never tells two apart.
 */
struct GroupMissedCopy {
  std::string group_id;
  std::string member_identity;
  std::string message_id;
  /** When the message was sent (its own time, ms). */
  int64_t sent_at = 0;
};

/** At most this many for one member of one group: the newest. */
inline constexpr size_t kMaxMissedCopies = 50;
/** And none older: the retention the contract shows for a mailbox (pp-specs contracts/relay/NODE_RELAY_RECORDS.md). */
inline constexpr int64_t kMissedCopyKeptMs = 7LL * 24 * 60 * 60 * 1000;

/**
 * Where a device keeps which messages of its own a group's members missed, until they have gone to them. Ids alone, no
 * text: plaintext like the roster. The app's storage keeps it (it outlives a restart); tests use an in-memory one.
 */
class IGroupMissedStore {
public:
  virtual ~IGroupMissedStore() = default;

  /**
   * Keeps `copy`; a row kept already (its group, member and message id) stays as it is, whatever `sent_at` says. In the
   * same step, of that group and member, all but the newest kMaxMissedCopies by `sent_at` (then by message id) go.
   */
  virtual Roe<void> Put(const GroupMissedCopy& copy) const = 0;
  /** What `member_identity` missed, in every group, oldest first. Empty for most: asked whenever a card is learnt. */
  virtual Roe<std::vector<GroupMissedCopy>> ListFor(const std::string& member_identity) const = 0;
  /** The members that missed something (a start asks for each whether their card is known now). */
  virtual Roe<std::vector<std::string>> ListMembers() const = 0;
  /** That member has it, or never will: the row of its group, member and message id goes, whatever its `sent_at`. */
  virtual Roe<void> Forget(const GroupMissedCopy& copy) const = 0;
  /** The member is out of the group. An empty identity is an error and nothing goes. */
  virtual Roe<void> ForgetMember(const std::string& group_id, const std::string& member_identity) const = 0;
  /** The group is over, or its chat deleted. An empty id is an error and nothing goes. */
  virtual Roe<void> ForgetGroup(const std::string& group_id) const = 0;
  /** Every one sent before `before_ms`. */
  virtual Roe<void> ForgetBefore(int64_t before_ms) const = 0;
};

} // namespace pp::conversation

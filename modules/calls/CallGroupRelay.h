#pragma once

#include "calls/CallTypes.h"

#include <cstdint>
#include <string>
#include "calls/types/Names.h"

namespace pp::calls {

/**
 * The group's relay as this device knows it (live-sessions LS009, machine 4; change 5): the latest numbered choice of
 * the group's owner (the earliest joined, SelectCallInitiator). The owner's device writes it; the others follow it.
 * Version 0: none announced by number yet (no owner of this call numbers its moves, or none has spoken).
 */
struct CallGroupRelay {
  uint64_t version = 0;
  std::string relay;
  std::string relay_multiaddr;
  /** Who announced `version`. */
  std::string owner;
};

/** What a member does with a `call_group_relay`. */
enum class GroupRelayStep {
  /** Not from the group's owner now, or not newer than what this device follows: nothing changes. */
  Ignore,
  /** From the owner and newer, naming the relay this device is on (or taking) already: it is recorded. */
  Record,
  /** From the owner and newer, naming another relay: it is recorded and this device moves there. */
  Move,
};

/**
 * A member's decision on `notice`, sent by `sender`, while `owner` is the group's owner by the rule and this device is
 * on (or taking) `relay_now` (empty: none). Versions compare between one owner's notices only: a new owner (a
 * hand-over) is followed at whatever number it starts from, and a former owner's late notice is not the owner's.
 */
GroupRelayStep DecideGroupRelayNotice(const CallGroupRelay& known, const CallGroupRelayDetail& notice,
                                      const std::string& sender, const std::string& owner,
                                      const std::string& relay_now);

/**
 * Whether the owner's `call_sfu_attach` naming another relay is a move: only while the owner does not number its
 * moves (a released app, which sends no `call_group_relay`). An owner that numbers them moves the group by number
 * only; its `call_sfu_attach` is its stream.
 */
bool OwnerAttachIsAMove(const CallGroupRelay& known, const std::string& owner);

/** The owner's next announcement: `relay` at one more than the version it knows (whoever announced that). */
CallGroupRelayDetail NextGroupRelay(const CallGroupRelay& known, const std::string& call_id, const std::string& relay,
                                    const std::string& relay_multiaddr, const std::string& owner);

/** The relay as a notice announced it. */
CallGroupRelay GroupRelayOf(const CallGroupRelayDetail& notice);

} // namespace pp::calls

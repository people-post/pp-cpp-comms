#pragma once

#include "calls/CallChat.h"
#include "calls/CallGuests.h"

#include "common/Error.h"

#include <optional>
#include <set>
#include <string>
#include "calls/types/Names.h"

namespace pp::calls {

/** The chats of this device, as calls ask for one: a port of calls' own (`calls_binding` answers it). Any thread. */
class ICallChats {
public:
  virtual ~ICallChats() = default;
  /** The chat `chat_id`; none when this device has none. */
  virtual Roe<std::optional<CallChat>> ChatOf(const std::string& chat_id) const = 0;
};

/**
 * The conversation a call belongs to, as this device holds it: the chat it lands in, and a group's members, standing and
 * copy. A port of calls' own (`calls_binding` answers it); calls never read chats' or groups' records. Any thread.
 */
class ICallConversation {
public:
  virtual ~ICallConversation() = default;
  /**
   * The chat a call lands in here: the group's (`group_id`), none when this device has none, never the pair's; else the
   * pair's with `peer`, made when missing. An error only when the pair's can be neither found nor made.
   */
  virtual Roe<std::optional<std::string>> ChatFor(const std::string& peer,
                                                  const std::optional<std::string>& group_id) = 0;
  /** Who is in `group_id` now: none when this device holds no roster for it; nobody once it ended. */
  virtual std::optional<std::set<std::string>> GroupMembers(const std::string& group_id) const = 0;
  /**
   * V062: where `account` stands in `group_id`'s call: none when this device holds no roster for the group (unknown, not
   * out); a non-member when the roster does not list them.
   */
  virtual std::optional<CallGroupStanding> StandingIn(const std::string& group_id,
                                                      const std::string& account) const = 0;
  /** MC002 1: the copy of `group_id` this device holds; none when it holds no roster for the group. */
  virtual std::optional<CallGroupCopy> CopyOf(const std::string& group_id) const = 0;
  /**
   * MC002 3: `peer`'s copy of `group_id`, from a group call's invite, against this device's. Behind or ahead, the
   * conversation catches up with `peer`.
   */
  virtual CallGroupCopyOrder NoteCopy(const std::string& group_id, const CallGroupCopy& theirs,
                                      const std::string& peer) = 0;
};

} // namespace pp::calls

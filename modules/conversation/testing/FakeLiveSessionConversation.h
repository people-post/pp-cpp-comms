#pragma once

#include "conversation/types/ILiveSessionConversation.h"

#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

/**
 * A live session's conversation for tests, in place of the catalog and the rosters: the pair's thread is "dm:" + the
 * peer; a group's thread, its members and its standings are what the test answers.
 */
class FakeLiveSessionConversation final : public ILiveSessionConversation {
public:
  /** A group's thread here; unset or none: none. */
  std::function<std::optional<std::string>(const std::string& group_id)> group_thread;
  /** Who is in a group now; unset: no roster held. */
  std::function<std::optional<std::set<std::string>>(const std::string& group_id)> group_members;
  /**
   * Where an account stands in a group's session; unset or none: unknown, as on a device that holds no roster for the
   * group (a member's that does not hold it yet, or a guest's).
   */
  std::function<std::optional<SessionGroupStanding>(const std::string& group_id, const std::string& account)> standing;
  /** This device's copy of a group; unset or none: no roster held. */
  std::function<std::optional<GroupCopyState>(const std::string& group_id)> copy_state;
  /** A peer's copy against ours; unset: Unknown. Each call is kept (Noted). */
  std::function<GroupCopyOrder(const std::string& group_id, const GroupCopyState& theirs, const std::string& peer)>
      compare;
  struct NotedCopy {
    std::string group_id;
    GroupCopyState theirs;
    std::string peer;
  };
  /** The copy states noted so far (any thread). */
  std::vector<NotedCopy> Noted() const;

  Roe<std::optional<std::string>> ThreadFor(const std::string& peer,
                                            const std::optional<std::string>& group_id) override;
  std::optional<std::set<std::string>> GroupMembers(const std::string& group_id) const override;
  std::optional<SessionGroupStanding> StandingIn(const std::string& group_id,
                                                 const std::string& account) const override;
  std::optional<GroupCopyState> CopyStateOf(const std::string& group_id) const override;
  GroupCopyOrder NoteCopyState(const std::string& group_id, const GroupCopyState& theirs,
                               const std::string& peer) override;

private:
  mutable std::mutex mutex_;
  std::vector<NotedCopy> noted_;
};

} // namespace pp::conversation

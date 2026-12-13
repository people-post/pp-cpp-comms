#include "conversation/testing/FakeLiveSessionConversation.h"
#include "conversation/types/Names.h"

namespace pp::conversation {

Roe<std::optional<std::string>> FakeLiveSessionConversation::ThreadFor(const std::string& peer,
                                                                       const std::optional<std::string>& group_id) {
  if (group_id && !group_id->empty()) {
    return group_thread ? group_thread(*group_id) : std::nullopt;
  }
  if (peer.empty()) {
    return Error("Peer identity required");
  }
  return std::optional<std::string>("dm:" + peer);
}

std::optional<std::set<std::string>> FakeLiveSessionConversation::GroupMembers(const std::string& group_id) const {
  return group_members ? group_members(group_id) : std::nullopt;
}

std::optional<SessionGroupStanding> FakeLiveSessionConversation::StandingIn(const std::string& group_id,
                                                                            const std::string& account) const {
  return standing ? standing(group_id, account) : std::nullopt;
}

std::optional<GroupCopyState> FakeLiveSessionConversation::CopyStateOf(const std::string& group_id) const {
  return copy_state ? copy_state(group_id) : std::nullopt;
}

GroupCopyOrder FakeLiveSessionConversation::NoteCopyState(const std::string& group_id, const GroupCopyState& theirs,
                                                          const std::string& peer) {
  {
    std::lock_guard lock(mutex_);
    noted_.push_back({group_id, theirs, peer});
  }
  return compare ? compare(group_id, theirs, peer) : GroupCopyOrder::Unknown;
}

std::vector<FakeLiveSessionConversation::NotedCopy> FakeLiveSessionConversation::Noted() const {
  std::lock_guard lock(mutex_);
  return noted_;
}

} // namespace pp::conversation

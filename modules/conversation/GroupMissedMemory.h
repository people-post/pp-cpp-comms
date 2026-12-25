#pragma once

#include "conversation/types/IGroupMissedStore.h"

#include <map>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

/** The missed copies in memory: what a device without a store of them has until it stops, and what tests use. */
class GroupMissedMemory : public IGroupMissedStore {
public:
  Roe<void> Put(const GroupMissedCopy& copy) const override;
  Roe<std::vector<GroupMissedCopy>> ListFor(const std::string& member_identity) const override;
  Roe<std::vector<std::string>> ListMembers() const override;
  Roe<void> Forget(const GroupMissedCopy& copy) const override;
  Roe<void> ForgetMember(const std::string& group_id, const std::string& member_identity) const override;
  Roe<void> ForgetGroup(const std::string& group_id) const override;
  Roe<void> ForgetBefore(int64_t before_ms) const override;

private:
  using Key = std::tuple<std::string, std::string, std::string>; // the member, the group, the message
  static Key KeyOf(const GroupMissedCopy& copy);

  mutable std::mutex mutex_;
  mutable std::map<Key, GroupMissedCopy> rows_;
};

} // namespace pp::conversation

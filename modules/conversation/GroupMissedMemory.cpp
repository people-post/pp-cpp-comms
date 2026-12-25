#include "conversation/GroupMissedMemory.h"

#include <algorithm>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

bool Older(const GroupMissedCopy& a, const GroupMissedCopy& b) {
  return std::tie(a.sent_at, a.message_id) < std::tie(b.sent_at, b.message_id);
}

} // namespace

GroupMissedMemory::Key GroupMissedMemory::KeyOf(const GroupMissedCopy& copy) {
  return {copy.member_identity, copy.group_id, copy.message_id};
}

Roe<void> GroupMissedMemory::Put(const GroupMissedCopy& copy) const {
  if (copy.group_id.empty() || copy.member_identity.empty() || copy.message_id.empty()) {
    return Error("a missed copy names its group, member and message");
  }
  std::lock_guard lock(mutex_);
  rows_.try_emplace(KeyOf(copy), copy);
  std::vector<GroupMissedCopy> kept;
  for (const auto& [key, row] : rows_) {
    if (row.group_id == copy.group_id && row.member_identity == copy.member_identity) {
      kept.push_back(row);
    }
  }
  std::sort(kept.begin(), kept.end(), Older);
  for (size_t n = 0; n + kMaxMissedCopies < kept.size(); ++n) {
    rows_.erase(KeyOf(kept[n]));
  }
  return {};
}

Roe<std::vector<GroupMissedCopy>> GroupMissedMemory::ListFor(const std::string& member_identity) const {
  std::vector<GroupMissedCopy> out;
  std::lock_guard lock(mutex_);
  for (const auto& [key, row] : rows_) {
    if (row.member_identity == member_identity) {
      out.push_back(row);
    }
  }
  std::sort(out.begin(), out.end(), Older);
  return out;
}

Roe<std::vector<std::string>> GroupMissedMemory::ListMembers() const {
  std::vector<std::string> out;
  std::lock_guard lock(mutex_);
  for (const auto& [key, row] : rows_) { // by member first
    if (out.empty() || out.back() != row.member_identity) {
      out.push_back(row.member_identity);
    }
  }
  return out;
}

Roe<void> GroupMissedMemory::Forget(const GroupMissedCopy& copy) const {
  std::lock_guard lock(mutex_);
  rows_.erase(KeyOf(copy));
  return {};
}

Roe<void> GroupMissedMemory::ForgetMember(const std::string& group_id, const std::string& member_identity) const {
  if (group_id.empty() || member_identity.empty()) {
    return Error("no group or member named");
  }
  std::lock_guard lock(mutex_);
  std::erase_if(rows_, [&](const auto& entry) {
    return entry.second.group_id == group_id && entry.second.member_identity == member_identity;
  });
  return {};
}

Roe<void> GroupMissedMemory::ForgetGroup(const std::string& group_id) const {
  if (group_id.empty()) {
    return Error("no group named");
  }
  std::lock_guard lock(mutex_);
  std::erase_if(rows_, [&](const auto& entry) { return entry.second.group_id == group_id; });
  return {};
}

Roe<void> GroupMissedMemory::ForgetBefore(const int64_t before_ms) const {
  std::lock_guard lock(mutex_);
  std::erase_if(rows_, [&](const auto& entry) { return entry.second.sent_at < before_ms; });
  return {};
}

} // namespace pp::conversation

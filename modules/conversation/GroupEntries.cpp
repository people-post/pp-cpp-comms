#include "conversation/GroupEntries.h"

#include "conversation/GroupPicture.h"

#include <optional>
#include <utility>
#include "conversation/types/Names.h"

namespace pp::conversation::group_entries {

namespace {

constexpr size_t kVersionBytes = 8;

/** The version `value` says as an entry of `type`; nullopt when it says nothing. */
std::optional<uint64_t> VersionIn(const uint16_t type, const std::vector<uint8_t>& value) {
  if (type == kPicture) {
    const std::optional<GroupPicture> picture = group_picture::Decode(value);
    return picture ? std::optional<uint64_t>(picture->version) : std::nullopt;
  }
  if (!IsSlot(type) || value.size() < kVersionBytes || value.size() > kMaxSlotBytes) {
    return std::nullopt;
  }
  uint64_t version = 0;
  for (size_t i = 0; i < kVersionBytes; ++i) {
    version = (version << 8) | value[i];
  }
  return version;
}

Said In(const pp::ExtArea& area) {
  Said said;
  for (const pp::ExtArea::Entry& entry : area.entries()) {
    if (const std::optional<uint64_t> version = VersionIn(entry.type, entry.value)) {
      said[entry.type] = {.version = *version, .value = entry.value};
    }
  }
  return said;
}

} // namespace

bool IsSlot(const uint16_t type) {
  return type >= kFirstSlot && type < kFirstSlot + kSlotCount;
}

Said Of(const GroupChange& change) {
  return change.kind == GroupChangeKind::Rename ? In(change.ext) : Said{};
}

Said Of(const GroupRosterStatement& statement) {
  return In(statement.ext);
}

bool Allows(const uint16_t type, const MemberRole role, const GroupPreset preset) {
  if (IsSlot(type) && type >= kFirstAdminSlot) {
    return role == MemberRole::Owner || role == MemberRole::Admin;
  }
  return GroupAllows(GroupAction::Rename, role, preset);
}

Roe<pp::ExtArea> With(const pp::ExtArea& area, const uint16_t type, const std::vector<uint8_t>& value) {
  std::vector<pp::ExtArea::Entry> entries = area.entries();
  std::erase_if(entries, [type](const pp::ExtArea::Entry& entry) { return entry.type == type; });
  entries.push_back({.type = type, .value = value});
  auto with = pp::ExtArea::FromEntries(std::move(entries));
  if (!with) {
    return Error("The entry does not fit beside what the group already says");
  }
  return std::move(with.value());
}

} // namespace pp::conversation::group_entries

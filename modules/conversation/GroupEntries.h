#pragma once

#include "conversation/GroupChange.h"
#include "conversation/GroupPermissions.h"
#include "conversation/GroupRosterStatement.h"

#include "common/Error.h"
#include "common/ExtArea.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

/** One of the group's assets as an entry says it: the picture (G024), or a slot (G025). */
struct GroupEntry {
  /** Which of two counts: the higher one (R7). */
  uint64_t version = 0;
  /** The entry's whole value as it came, the version included. */
  std::vector<uint8_t> value;
  bool operator==(const GroupEntry&) const = default;
};

/**
 * The entries of the extension area that say what the group has beside its roster, in its statement and on a `rename`:
 * the picture's, and the group's twelve slots. Every app judges, keeps and folds them all by R7, a slot it has no use
 * for too: a slot's bytes after its version are its use's, and never decide what counts.
 */
namespace group_entries {

inline constexpr uint16_t kPicture = 0x0008;
/** The slots: kFirstSlot, and the kSlotCount - 1 types after it. */
inline constexpr uint16_t kFirstSlot = 0x0200;
inline constexpr uint16_t kSlotCount = 12;
/** From here on a slot is the owner's and admins' to change, under any preset; below, whoever may rename. */
inline constexpr uint16_t kFirstAdminSlot = 0x0208;
/** A slot's value: a u64 BE version, then at most this many bytes with it. Never raised: a longer one says nothing. */
inline constexpr size_t kMaxSlotBytes = 240;
/** A version further than this above the statement's does not count: no one version can be the last. */
inline constexpr uint64_t kMaxVersionStep = 1'000'000;

bool IsSlot(uint16_t type);

/** What each entry says, by type: only entries that read as the design says (GroupPicture's Decode, a slot's length). */
using Said = std::map<uint16_t, GroupEntry>;
/** What `change` says: only a `rename` says anything. */
Said Of(const GroupChange& change);
Said Of(const GroupRosterStatement& statement);

/** Whether an account with `role` in the statement may change the entry `type` under `preset`. */
bool Allows(uint16_t type, MemberRole role, GroupPreset preset);

/** `area` with `value` as its entry `type`, every other entry as it was. Refused: over the area's cap. */
Roe<pp::ExtArea> With(const pp::ExtArea& area, uint16_t type, const std::vector<uint8_t>& value);

} // namespace group_entries

} // namespace pp::conversation

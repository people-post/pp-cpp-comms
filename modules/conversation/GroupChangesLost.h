#pragma once

#include "conversation/GroupChange.h"
#include "conversation/GroupRosterRules.h"
#include "conversation/GroupRosterStatement.h"

#include <cstdint>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

/** What a statement just taken in settled, and who was in the group by the one it took the place of. */
struct SettledChanges {
  /** The changes held that it settles and the one before it did not. */
  std::vector<GroupChange> changes;
  /** The members the statement before it listed; empty with none. */
  std::vector<GroupRosterStatementMember> members_before;
};

/** The group as a device has it once it took a statement in: what a settled change is judged against. */
struct GroupAsItStands {
  const GroupRosterView& view;
  const std::string& title;
  uint64_t title_version = 0;
};

/**
 * Of the changes a statement settled (Settles), those the group does not show, in the order this device first held them:
 * a statement settles what its owner never had, or could not take in, as it settles what it folds. Judged by what holds
 * now, not by why:
 *
 * | kind          | lost when                                                                                       |
 * |---------------|-------------------------------------------------------------------------------------------------|
 * | `add`         | its member is not in, no leave of theirs is among `settled`, and no removal after it is known    |
 * | `remove`      | its member is in as they were: by the row the statement before had, or by an add it names       |
 * | `rename`      | the title is another, of a lower version; never one that carries an entry (a device keeps those) |
 * | `link_add`    | the link does not work, though it has time left and no revoke of it is among `settled`           |
 * | `link_revoke` | the link works                                                                                   |
 *
 * When two changes were signed is never compared: each time is its signer's own. A row's `joined_at` and `added_by` are
 * read together as the name of one joining.
 *
 * Never a leave, nor a change of someone who is not in the group.
 */
std::vector<GroupChange> ChangesLost(const SettledChanges& settled, const GroupAsItStands& now, int64_t now_ms);

} // namespace pp::conversation

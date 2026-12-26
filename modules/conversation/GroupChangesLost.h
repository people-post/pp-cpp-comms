#pragma once

#include "conversation/GroupChange.h"
#include "conversation/GroupRosterRules.h"

#include <cstdint>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

/** The group as a device has it once it took a statement in: what a settled change is judged against. */
struct GroupAsItStands {
  const GroupRosterView& view;
  const std::string& title;
  uint64_t title_version = 0;
};

/**
 * Of the changes a statement settled (Settles), those the group does not show, oldest first: a statement settles what its
 * owner never had, or could not take in, as it settles what it folds. Judged by what holds now, not by why:
 *
 * | kind          | lost when                                                                                       |
 * |---------------|-------------------------------------------------------------------------------------------------|
 * | `add`         | its member is not in, no leave of theirs is among `settled`, and no removal after it is known    |
 * | `remove`      | its member is in, and came in no later than it                                                  |
 * | `rename`      | the title is another, of a lower version; never one that carries an entry (a device keeps those) |
 * | `link_add`    | the link does not work, though it has time left and no revoke of it is among `settled`           |
 * | `link_revoke` | the link works                                                                                   |
 *
 * Never a leave, nor a change of someone who is not in the group.
 */
std::vector<GroupChange> ChangesLost(const std::vector<GroupChange>& settled, const GroupAsItStands& now,
                                     int64_t now_ms);

} // namespace pp::conversation

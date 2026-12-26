#pragma once

#include "conversation/types/IGroupRosterStore.h"
#include "conversation/GroupRosterRules.h"
#include "conversation/GroupRosterSyncCodec.h"

#include "delivery/types/SystemControl.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

inline constexpr const char* kGroupRosterSyncFamily = "group roster";

/**
 * A group that ended here by way other than the owner's DM — a member's or the owner's answer to our member check, or
 * the owner's other device (`group_dissolved_sibling`): the owner, and what it voided. The caller adds the group's line
 * and notice and closes the invite cards.
 */
struct GroupDissolvedEnd {
  std::string group_id;
  std::string owner_identity;
  std::vector<PendingGroupInvite> voided_invites;
};

/** What a member check reply needs beyond the roster (the changes it carries). */
struct GroupRosterSyncHooks {
  /** The newest card this device holds per account (a reply's changes are checked against them). */
  GroupCardLookup cards;
  /** A reply's changes that count now (each wants its line in the group's chat). */
  std::function<void(std::string group_id, std::vector<GroupChange> applied)> on_applied;
  /** Of those, the one that sets the group's picture (its own line, and the picture to fetch). */
  std::function<void(std::string group_id, GroupChange change)> on_picture;
  /** Changes a reply's statement settled and the group does not show (GroupViewApplied::lost). */
  std::function<void(std::string group_id, std::vector<GroupChange> lost)> on_lost;
  /** A reply carried only part of the changes (`more`): ask `replier` again for those after `after`. */
  std::function<void(std::string group_id, std::string replier, std::string after)> ask_more;
};

/**
 * A restored group's member check as a control-lane family: `group_roster_request` and `group_roster_reply` are
 * bookkeeping between two devices — never stored, applied once while fresh, and an account copy that carries the
 * sender's card (the asker may be a device restored from its recovery phrase, which keeps no cards). A request from a
 * member is handed to `answer` (it signs and sends; the family only decides); a reply is applied to the roster
 * (group_roster_sync::ApplyReply). The owner's other device says a group was dissolved the same way
 * (`group_dissolved_sibling`); `on_dissolved` hears of every group a reply or such a notice ended.
 * `local_account` is our account id.
 */
SystemControlFamily MakeGroupRosterSyncFamily(
    IGroupRosterStore& roster, std::function<std::optional<std::string>()> local_account,
    std::function<void(group_roster_sync_codec::RosterRequest request, std::string asker)> answer,
    std::function<void(GroupDissolvedEnd end)> on_dissolved = {}, GroupRosterSyncHooks hooks = {});

} // namespace pp::conversation

#pragma once

#include "conversation/types/GroupTypes.h"
#include "conversation/types/Names.h"

namespace pp::conversation {

/** What a group member may try to do. */
enum class GroupAction : uint8_t {
  Send,
  Invite,
  MakeInviteLink,
  BringSessionGuest,
  Rename,
  /** Remove someone from the group; who depends on their role (`target`). */
  Remove,
  /** Bring back someone removed (R2). */
  Readmit,
  /** Revoke an invite link someone else made; a link's maker may always revoke its own. */
  RevokeInviteLink,
  /** Leave the group: anyone but the owner, who transfers or dissolves instead. */
  Leave,
  RemoveSessionGuest,
  MentionEveryone,
  SetRole,
  SetPreset,
  Transfer,
  Dissolve,
};

/**
 * Whether `actor` may do `action` in a group under `preset`. `target`: the role of whom `Remove` (or `SetRole`) acts
 * on. The one table every check asks. Until the change log ships, only the owner signs what the wire carries, so the
 * workflow still lets only the owner invite, remove and rename; this states the rule those checks move to; the change
 * rules (GroupRosterRules.h) already ask it.
 */
bool GroupAllows(GroupAction action, MemberRole actor, GroupPreset preset, MemberRole target = MemberRole::Member);

} // namespace pp::conversation

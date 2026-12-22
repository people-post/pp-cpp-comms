#pragma once

#include "conversation/types/ILiveSessionConversation.h"
#include "calls/CallTypes.h"
#include "calls/types/CallMembership.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {

/**
 * V062: where an account stands in a call's group, in the calls' words: what the group's roster and preset let them do
 * in its call. Read from the conversation (`ILiveSessionConversation::StandingIn`, `CallStandingOf`); calls never names
 * roles.
 */
struct CallGroupStanding {
  /** In the group's roster (any role). */
  bool member = false;
  /** May bring a guest into the group's call (Open: any member; Managed: the owner and admins). */
  bool may_bring_guest = false;
  /** May take a guest out of the group's call (the owner and admins). */
  bool may_remove_guest = false;
  /** May invite someone to the group itself ("Add {name} to the group"). */
  bool may_invite_to_group = false;

  bool operator==(const CallGroupStanding&) const = default;
};

/**
 * `account`'s standing in `group_id`; none when this device holds no roster for the group — a guest's device, or a
 * member's that does not hold it yet (just joined; a restored device still checking), which this cannot tell apart. An
 * account the held roster does not list stands as a non-member.
 */
using CallGroupStandingFn =
    std::function<std::optional<CallGroupStanding>(const std::string& group_id, const std::string& account)>;

/** The conversation's standing in a group's live session, in the calls' words (none stays none: no roster here). */
std::optional<CallGroupStanding> CallStandingOf(const std::optional<SessionGroupStanding>& standing);

/**
 * V062 2: this device's account adds people to the call at all. A call with no group: yes. With a roster here: a
 * member does (guests only if the preset lets them, DecideCallAdd), one out of the group does not. With no roster here
 * (`self` none): not when this device came as a guest (`self_labelled_guest`: its own row names who brought it, as
 * the guest invite left it) — guests do not bring guests; else it is a member's device without the roster yet, and an
 * unknown roster never refuses a group's call.
 */
bool AddsPeopleToCall(bool group_call, const std::optional<CallGroupStanding>& self, bool self_labelled_guest);

/** What adding someone to a call from this device is (V062 2). */
enum class CallAddVerdict {
  /** An ordinary invite: no group, or the invitee is one of the group. */
  Plain,
  /** A guest invite (`guest: true`, `brought_by` this account). */
  Guest,
  /**
   * This device may not: the bringer may not bring guests, this device's account is out of the group, or this device
   * came as a guest (guests bring nobody).
   */
  Refused,
};

/**
 * V062 2: adding `invitee` to a call. `group_call`: the call has an `origin_group_id`. `self` / `invitee`: their
 * standing in that group as this device's roster says (none: this device holds no roster). Who adds anyone at all is
 * AddsPeopleToCall's: with no roster here, a guest's device (`self_labelled_guest`) adds nobody, and a member's device
 * without the roster yet, which cannot tell a member from a stranger, adds everyone as an ordinary invite (the
 * devices that hold the roster check the entry, TakesCallRosterEntry). Calls with no group: anyone may add anyone.
 */
CallAddVerdict DecideCallAdd(bool group_call, const std::optional<CallGroupStanding>& self, bool self_labelled_guest,
                             const std::optional<CallGroupStanding>& invitee);

/**
 * V062 2: a roster (or invite roster) entry received for a group's call checks out against this device's copy of the
 * group's list. `entry`: the entry's standing (none: this device holds no roster and cannot check — a guest's device,
 * or a member's without it yet, takes it as given). A member's entry always does; a non-member's only as a guest
 * brought by a member allowed to bring guests (`brought_by`, `bringer`). Not for one's own entry. One that does not is
 * logged and kept, labelled (MC002 5: never a drop on membership).
 */
bool TakesCallRosterEntry(const std::optional<CallGroupStanding>& entry, const std::string& brought_by,
                          const std::optional<CallGroupStanding>& bringer);

/** What a received `call_remove` is taken as (V062 3). */
enum class CallRemoveVerdict {
  /** Someone else is out of the call: taken as their leave (the key rotates without them). */
  Remove,
  /** It names this device's account, a guest here: this device leaves the call. */
  Leave,
  /** Dropped (logged): no group, a member named, a sender who may not remove. */
  Refused,
};

struct CallRemoveCheck {
  /** The call has an `origin_group_id` (calls with no group: nobody removes anyone). */
  bool group_call = false;
  /** It names this device's account. */
  bool names_local = false;
  /** The sender's and the named one's standing as this device's roster says (none: no roster here). */
  std::optional<CallGroupStanding> sender;
  std::optional<CallGroupStanding> target;
  /**
   * The named one's row here is a guest's (it has a `brought_by`); for this device's own account, it came as a guest
   * (the guest invite left its row so).
   */
  bool target_labelled_guest = false;
  /**
   * MC007: a removed set carried with a key, an invite or a roster (any member may carry it), not the remover's own
   * `call_remove` (the owner or an admin).
   */
  bool carried = false;
};

/**
 * V062 3, MC007 6: whether the sender may say the named one is removed (or readmitted): the one sender check for a
 * `call_remove` and a removed set. With the roster here: a `call_remove` from the owner or an admin, a set from any
 * member. With none (a guest's own device, which can be the key's coordinator): only about someone labelled a guest.
 * Who it names (a member is never removed) is DecideCallRemove's and the set's own guest rule.
 */
bool TakesRemovalFrom(const CallRemoveCheck& check);

/**
 * V062 3: a received `call_remove`. Members are never removed from a call (they could tap Join again; removal from the
 * group drops them). A device that holds the roster checks the sender may remove guests. One that holds none cannot
 * check, and follows it only about someone labelled a guest: itself when it came as one (it leaves), another as the
 * members do. A member's device without the roster yet is no guest's: named, it stays.
 */
CallRemoveVerdict DecideCallRemove(const CallRemoveCheck& check);

/** V062 3: this device's account (`self`) may take `target` out of the group's call: owner / admin, a non-member. */
bool MayRemoveFromCall(bool group_call, const std::optional<CallGroupStanding>& self,
                       const std::optional<CallGroupStanding>& target);

/**
 * MC002 7: a participant's label in a group's call. `standing`: theirs by this device's copy of the group's list (none:
 * no list here, nothing to check by). In the list: Member (one who joined the group since is no guest any more). Not
 * in it: Guest when their row names who brought them (`brought_by`, as the caller's list says, even from a bringer
 * the preset does not let: everyone sees who brought them), else Unverified. A call with no group: Member.
 */
CallMembership CallMembershipOf(bool group_call, const std::string& brought_by,
                                const std::optional<CallGroupStanding>& standing);

/** Deprecated: CallMembershipOf(...) == CallMembership::Guest. */
bool ShowsAsGuest(bool group_call, const std::string& brought_by, const std::optional<CallGroupStanding>& standing);

/**
 * V062 4: "Add {name} to the group" on a guest: this device's account may invite to the group, and the guest is not in
 * it yet.
 */
bool OffersGroupInvite(bool group_call, const std::optional<CallGroupStanding>& self,
                       const std::optional<CallGroupStanding>& guest);

} // namespace pp::calls

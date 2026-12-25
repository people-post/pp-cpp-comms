#pragma once

#include "conversation/GroupChange.h"
#include "conversation/GroupEntries.h"
#include "conversation/GroupPicture.h"
#include "conversation/GroupRosterStatement.h"
#include "core/people/AccountCard.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <map>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

/** The newest account card this device holds for an account (R6), if any. */
using GroupCardLookup = std::function<std::optional<AccountCard>(const std::string& account)>;

/** How a change's signature check came out (CheckChanges). */
enum class GroupChangeProof : uint8_t {
  Proved,
  /** Fails CheckShape. */
  Malformed,
  /** No card this device has lists its device: it may verify once the card arrives. */
  NoCard,
  /** A card lists its device and the signature does not verify for it (forged or damaged). */
  BadSignature,
};

/** A change after its signature check (CheckChanges): the rules below run on these, crypto-free. */
struct CheckedGroupChange {
  GroupChange change;
  std::string id;
  GroupChangeProof proof = GroupChangeProof::NoCard;
  /** Its device is on the signer's newest card (R6). */
  bool device_current = false;
};

/**
 * Verify each change (group_change::Verify) against its signer's cards: the one `cards` holds and every
 * `signer_card` the changes carry, each proving itself for the signer. The newest of them (highest `issued_at`;
 * ties to the lower signature) decides R6. Copies sharing an id collapse to one (a verified copy first).
 * Sorted by id.
 */
std::vector<CheckedGroupChange> CheckChanges(const std::vector<GroupChange>& changes, const GroupCardLookup& cards,
                                             int64_t now_ms);

/** What became of one change. */
enum class GroupChangeStatus : uint8_t {
  /** It counts. */
  Applied,
  /** A rename that lost (R4). */
  Superseded,
  /** An add a `leave` or `remove` names (R1). */
  Undone,
  /** It does not count; see the reason. */
  Void,
  /** Not held: another group, already folded, malformed, a forged signature, or a dissolved group. */
  Dropped,
};

enum class GroupChangeReason : uint8_t {
  None,
  // Dropped.
  OtherGroup,
  Folded,
  /** Made against a statement older than the latest's change floor (a change that old is lost). */
  TooOld,
  Dissolved,
  Malformed,
  BadSignature,
  // Void, and it may count once more arrives (the owner does not fold these).
  NoCard,
  /** Its signer is in neither the statement nor any add that stands. */
  SignerNotJoined,
  /** A `link_revoke` of a link nobody holds. */
  NoSuchLink,
  // Void by the rules.
  /** R6: its device is off the signer's newest card, and nothing folded or kept it. */
  DeviceOffCard,
  /** R3: its signer left or was removed, and nothing kept it. */
  SignerOut,
  /** R3: its signer may not make it under the latest statement (role, preset, target). */
  NotAllowed,
  /** R2: a member's add of someone a `remove` took out. */
  RemovedMember,
  /** R2: an add of someone removed that is not an owner's or admin's re-admit naming the removal. */
  NotReadmitted,
  /** R5: past 50 members. */
  GroupFull,
  /** A `link_add` for a link id already in the roster. */
  DuplicateLink,
  /** Its maker has kMaxLiveLinks others that count. */
  TooManyLinks,
  // Undone / superseded.
  NamedByLeave,
  NamedByRemove,
  /** A rename at or below the statement's title version. */
  OlderTitle,
  /** R4: another rename won. */
  LostRename,
  /** R4: a title version too far above the statement's (GroupTitle). It may count under a newer one: the owner, who holds the newest, folds it. */
  TitleTooFar,
};

/** Lower-case names for logs ("applied", "signer_not_joined", ...). */
const char* GroupChangeStatusToString(GroupChangeStatus status);
const char* GroupChangeReasonToString(GroupChangeReason reason);

struct GroupChangeVerdict {
  std::string id;
  GroupChangeKind kind = GroupChangeKind::Add;
  std::string signer;
  /** The change's `base_epoch` (what a fold records, FoldInto). */
  uint64_t base_epoch = 0;
  GroupChangeStatus status = GroupChangeStatus::Void;
  GroupChangeReason reason = GroupChangeReason::None;
};

struct GroupRosterViewMember {
  std::string identity;
  MemberRole role = MemberRole::Member;
  int64_t joined_at = 0;
  std::string added_by;
  /** The add that brought them in; empty when the statement lists them. */
  std::string added_in;
};

/** Why a link the roster knows no longer lets anyone in. */
enum class GroupLinkEnd : uint8_t {
  /** A `link_revoke` by its maker, an admin or the owner counts. */
  Revoked,
  /** Its maker left or was removed: its links die with its membership, whatever their expiry. */
  MakerOut,
  Expired,
  /** Its maker had kMaxLiveLinks others: it never let anyone in here. */
  TooMany,
};

/** A link the statement or a held `link_add` put in the roster that no longer works, and why. */
struct GroupEndedLink {
  GroupInviteLink link;
  GroupLinkEnd end = GroupLinkEnd::Revoked;
};

/**
 * How many statements a change may lag behind (the change floor): folding at epoch e raises the floor to
 * e − kChangeFloorLag. Each statement is one owner act (an add, a removal, a role, a fold), so 32 is weeks of a busy
 * group's life — far longer than a change spends in flight from a device that was offline — while `folded`, which rides
 * every statement, names only the changes of the last 32 statements.
 */
inline constexpr uint64_t kChangeFloorLag = 32;

/**
 * At most this many changes named in a statement's `folded`: about 57 KB, less than half of a message (delivery's
 * kMaxE2ePlaintextBytes). For more, the fold raises the floor further.
 */
inline constexpr size_t kMaxFolded = 512;

/** An entry that counts (R7), and the change that says it (empty: the statement does). */
struct GroupViewEntry {
  GroupEntry entry;
  std::string change;
};

/**
 * The roster: the latest statement plus every unfolded change, by six rules. R1: a `leave` or `remove` that names an
 * add undoes it. R2: a removal wins: a member's add of the removed account is void, and only an owner's or admin's
 * re-admit naming the removal brings them back. R3: a change counts while its signer is in the group (or a `remove`
 * or `leave` of the signer keeps it) and may make it under the latest statement, a kept one too. R4: of renames, the
 * highest title version within reach of the statement's (GroupTitle) wins, then the higher role, then the lower change id. R5: at most 50 members. R6: a change's device is on
 * the signer's newest card (unless folded or kept). R7: for the picture and each slot (GroupEntries), the entry
 * with the highest version counts, then the higher role, then the lower change id, among the statement's and those of
 * the renames R3 lets count whose signer's role may change it, a folded or older-than-the-floor one too; apart from
 * R4, neither reads the other's fields.
 */
struct GroupRosterView {
  std::string group_id;
  uint64_t statement_epoch = 0;
  std::string owner_identity;
  GroupPreset preset = GroupPreset::Open;
  bool dissolved = false;
  /** Sorted by identity. */
  std::vector<GroupRosterViewMember> members;
  /** Sorted by identity: removed and not back. */
  std::vector<GroupRemovedMember> removed;
  /**
   * Live links: in the roster, not revoked, not expired, their maker in the group. Sorted by link id. `uses` counts
   * the statement's and every held add carrying the link's id that took its member in.
   */
  std::vector<GroupInviteLink> links;
  /** The links the roster knows that no longer work (a fold drops them), sorted by link id. */
  std::vector<GroupEndedLink> ended_links;
  std::string title;
  uint64_t title_version = 0;
  /** R7: what counts for each entry the statement or a change says (GroupEntries), by type. */
  std::map<uint16_t, GroupViewEntry> entries;
  /** One per distinct change id given, sorted by id. */
  std::vector<GroupChangeVerdict> verdicts;
  /**
   * The accounts the group knows: the statement lists them, as members or as removed, or an add that counts brought them
   * in (in still, or out again). What anyone else signs does not count, and a device does not hold it.
   */
  std::set<std::string> known;

  bool Lists(const std::string& identity) const;
  const GroupRosterViewMember* Find(const std::string& identity) const;
  const GroupChangeVerdict* Verdict(const std::string& change_id) const;
  /** The live link `link_id`, if it is one. */
  const GroupInviteLink* LiveLink(const std::string& link_id) const;
  /** The ended link `link_id`, if it is one. */
  const GroupEndedLink* EndedLink(const std::string& link_id) const;
  /** The group's picture (one with no blob: it was taken away); none: nothing says anything. */
  std::optional<GroupPicture> Picture() const;
  /** The change that says the entry `type`; empty when the statement does, or nothing. */
  std::string EntryChange(uint16_t type) const;
  /** An entry that counts is this change's: a device keeps it, one the rules drop as folded or too old too. */
  bool KeptForAnEntry(const std::string& change_id) const;
  /** The ids a device keeps holding (all but Dropped): what `changes_hash` covers. */
  std::vector<std::string> HeldIds() const;
};

/**
 * The roster from `latest` (the newest owner statement this device holds, already verified) and `changes`. A function
 * of the set: the same statement and changes give the same view in any order. A dissolved statement gives an empty
 * roster.
 */
GroupRosterView ComputeRoster(const GroupRosterStatement& latest, const std::vector<GroupChange>& changes,
                              const GroupCardLookup& cards, int64_t now_ms);
/** The same on changes already checked (CheckChanges); `now_ms` judges link expiry. */
GroupRosterView ComputeRosterChecked(const GroupRosterStatement& latest, const std::vector<CheckedGroupChange>& changes,
                                     int64_t now_ms);

/**
 * The statement is done with a change made at `base_epoch`: it folded it, or its floor is above it. Such a change is
 * outside the changes hash, and no `leave` or `remove` lists it in its keeps, even while a device keeps it for an
 * entry (R7).
 */
bool Settles(const GroupRosterStatement& statement, const std::string& change_id, uint64_t base_epoch);

/** Whether the owner folds a change with this verdict: all held changes but those that may yet count. */
bool FoldsIn(const GroupChangeVerdict& verdict);

/**
 * The fold's bookkeeping on `next` (its `roster_epoch` already set): `folded` = `current.folded` plus every change of
 * `view` that FoldsIn (its base epoch at most `current`'s epoch: no change is made against a statement not yet
 * signed), the change floor raised to `next.roster_epoch` - kChangeFloorLag (never lowered), and `folded` trimmed to
 * the floor. Were more than kMaxFolded left, the floor rises as far as that takes, up to `current`'s epoch: every change
 * made before `current` is then settled without being named. A device holds no more than kMaxFolded, so those of `view`
 * made against `current` always fit. The extension area is `current`'s, with each entry that counts by a change (R7): the
 * picture first, then the slots by type; one there is no room for stays with its change. `view` is ComputeRoster over
 * `current`.
 *
 * With GroupFoldFloor::AtTheStatement the floor is `next`'s own epoch, so everything made on an earlier statement is
 * settled without a name, one still on its way too: it is too old when it comes, and has to be made again. Named are only the
 * changes of `view` that say a later statement, which no floor settles.
 */
enum class GroupFoldFloor : uint8_t { Lags, AtTheStatement };
void FoldInto(const GroupRosterStatement& current, const GroupRosterView& view, GroupRosterStatement& next,
              GroupFoldFloor floor = GroupFoldFloor::Lags);

/**
 * The owner's next statement (unsigned; sign with group_roster_statement::SignStatement): `view`'s members, roles,
 * added_by, removed, live links and title, at `current`'s epoch + 1, with `current`'s preset and owner chain, and
 * the fold's bookkeeping (FoldInto). `view` is ComputeRoster over `current`.
 */
GroupRosterStatement FoldChanges(const GroupRosterStatement& current, const GroupRosterView& view);

} // namespace pp::conversation

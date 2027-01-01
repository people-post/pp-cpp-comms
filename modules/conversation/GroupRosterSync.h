#pragma once

#include "conversation/types/GroupSendErrors.h"
#include "conversation/GroupChange.h"
#include "conversation/types/GroupCopyState.h"
#include "conversation/GroupMembershipApply.h"
#include "conversation/GroupRosterRules.h"
#include "conversation/GroupRosterStatement.h"
#include "conversation/types/IGroupRosterStore.h"
#include "conversation/GroupRosterSyncCodec.h"
#include "common/Error.h"

#include <array>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

struct SettledChanges;

/**
 * The rules of the owner-signed roster, the changes members and admins sign on top of it, and a group's member check,
 * over the roster store. The workflow sends; these decide.
 */
namespace group_roster_sync {

/** The statement a group holds, if any. */
std::optional<GroupRosterStatement> Held(const GroupMetadata& metadata);

// ---- The changes on top of the statement ----

/** The changes a group holds, parsed (one that no longer parses is skipped; ApplyView drops it). */
std::vector<GroupChange> HeldChanges(IGroupRosterStore& roster, const std::string& group_id);

/** What ApplyView did. */
struct GroupViewApplied {
  /** The roster as it stands now; none when it was left alone (no statement held, or the group ended). */
  std::optional<GroupRosterView> view;
  /** Changes that count now and had no line in the group's chat yet (now marked as having one): write theirs. */
  std::vector<GroupChange> newly_applied;
  /** Members the roster lost and gained. */
  std::vector<std::string> gone;
  std::vector<std::string> joined;
  /** The group's shared title changed (a rename change, or a statement naming a newer title): the chat's follows. */
  std::optional<std::string> new_title;
  /** A change that sets or takes away the picture counts now and had no line yet (now marked as having one). */
  std::optional<GroupChange> picture_change;
  /**
   * Changes this device held that the statement just taken in settles, and that the group does not show (ChangesLost),
   * whoever made them: each once, since only the statement that is the first to settle it brings it here.
   */
  std::vector<GroupChange> lost;
};

/**
 * The one apply path: whenever the statement or the held changes change, the roster becomes the latest statement plus
 * the changes (CheckChanges, ComputeRosterChecked) — members with their roles, added_by and joined_at (the contact ids
 * we had kept), the owner, the epoch, the preset, a newer title. The changes the view drops (folded, too old, another
 * group's, forged) are dropped; a dissolved group keeps none. With no statement held, or one older than the roster's
 * epoch (a roster event applied whose statement was not kept), the roster is left as it is.
 */
Roe<GroupViewApplied> ApplyView(IGroupRosterStore& roster, const std::string& group_id, const GroupCardLookup& cards,
                                int64_t now_ms);

/** How a change was taken (HoldChange). */
enum class ChangeHeld {
  /** It proves itself (against a card we hold or the one it carries): kept. */
  Proved,
  /** No card we have lists its device: kept, to verify once the card arrives (ask for it). */
  NoCard,
  /** Forged, damaged, for a group we do not hold (or one that ended), or the group holds too many: not kept. */
  Refused,
  /** By someone the group does not know (GroupRosterView::known): not kept. It comes again once their add is here. */
  UnknownSigner,
};

/** Whether `account` is a member of the group's statement or on its roster; with no statement held, everyone is. */
bool Lists(IGroupRosterStore& roster, const std::string& group_id, const std::string& account);

/**
 * Whether `change` takes someone out who is in the group now: their own leave, or a removal by someone who may remove
 * them, proved, from a device on its signer's card, that undoes every add held of them (R1, R2), and not settled yet.
 */
bool TakesAMemberOut(IGroupRosterStore& roster, const GroupChange& change, const GroupCardLookup& cards,
                     int64_t now_ms);

/** How changes are held (HoldChanges). */
struct Holding {
  /** Their lines are already written (our own), or are to have none. */
  bool line_shown = false;
  /** They came whole from a member's device, whoever signed them: a reply, a join bundle (GroupChangePlaces). */
  bool handed_on = false;
};

/**
 * Keep those of `changes` that prove themselves, or whose signer's card is not here yet, and that there is a place for
 * (GroupChangePlaces, over all of them at once); how each was taken, by id. A copy already held under its id is
 * replaced only by one that carries the signer's card (it proves more).
 */
Roe<std::map<std::string, ChangeHeld>> HoldChanges(IGroupRosterStore& roster, const std::string& group_id,
                                                   const std::vector<GroupChange>& changes,
                                                   const GroupCardLookup& cards, int64_t now_ms, const Holding& how);
/** One of them. */
Roe<ChangeHeld> HoldChange(IGroupRosterStore& roster, const GroupChange& change, const GroupCardLookup& cards,
                           int64_t now_ms, bool line_shown = false);

/**
 * Changes of one group that ride one message (a member check reply, a join bundle), each signer's card at most once: every change
 * of a signer is held with the card one of them carried, so it still proves itself once that one is folded and
 * dropped (HoldChanges; `line_shown` for all of them).
 */
Roe<void> HoldCarried(IGroupRosterStore& roster, const std::vector<GroupChange>& changes, const GroupCardLookup& cards,
                      int64_t now_ms, bool line_shown = false);

/**
 * The newcomer's check before it keeps anything of a join bundle: `statement` verifies for the owner this device knows
 * for the group, and the roster it gives with the changes carried (and any held) lists `identity`. Nothing is written,
 * so a bundle that does not prove the join leaves the group as accepting left it.
 */
Roe<void> CheckJoin(IGroupRosterStore& roster, const GroupRosterStatement& statement,
                    const std::vector<GroupChange>& changes, const GroupCardLookup& cards, int64_t now_ms,
                    const std::string& identity);

/** A change received: HoldChange, then ApplyView when it was kept, which drops one by someone the group does not know. */
struct ChangeReceived {
  ChangeHeld held = ChangeHeld::Refused;
  GroupViewApplied applied;
};
Roe<ChangeReceived> ReceiveChange(IGroupRosterStore& roster, const GroupChange& change, const GroupCardLookup& cards,
                                  int64_t now_ms);

/**
 * Our `leave`, unsigned: `adds` the held adds that brought us in and the ids our statement folded (a receiver that
 * missed that statement may still hold the add that brought us in), `keeps` our own held changes that count; its base
 * epoch the statement we hold. The owner does not leave.
 */
Roe<GroupChange> DraftLeave(IGroupRosterStore& roster, const std::string& group_id, const std::string& local_identity,
                            const std::string& local_device, const GroupCardLookup& cards, int64_t now_ms);
/**
 * Our `remove` of `member`, unsigned: `adds` the held adds of the member we saw and the ids our statement folded (as
 * DraftLeave's), `keeps` the member's held changes that count on the roster we hold: one not proved yet
 * is not kept. Errors when the roster we hold does not let us (GroupAllows: the
 * owner anyone, an admin members).
 */
Roe<GroupChange> DraftRemove(IGroupRosterStore& roster, const std::string& group_id, const std::string& local_identity,
                             const std::string& local_device, const std::string& member, const GroupCardLookup& cards,
                             int64_t now_ms);

/**
 * Our `add` of `member` for the invite `invite_nonce`, unsigned. Errors unless the roster we hold lets us (GroupAllows
 * Invite under the preset: `kGroupInviteNotAllowedError`), they are not in already (`kGroupAlreadyMemberError`) and,
 * for someone removed (R2), we may re-admit them — the add then names the removal in `readmits`; a member may not
 * (`kGroupInviteRemovedError`).
 */
Roe<GroupChange> DraftAdd(IGroupRosterStore& roster, const std::string& group_id, const std::string& local_identity,
                          const std::string& local_device, const std::string& member, const std::string& invite_nonce,
                          const GroupCardLookup& cards, int64_t now_ms);
/**
 * Our `add` of `member`, who asked to join by our link `link_id`, unsigned — as DraftAdd, but never a re-admit: someone
 * removed is refused (`kGroupInviteRemovedError`; only an owner's or admin's invite brings them back).
 */
Roe<GroupChange> DraftLinkJoin(IGroupRosterStore& roster, const std::string& group_id,
                               const std::string& local_identity, const std::string& local_device,
                               const std::string& member, const std::string& link_id, const GroupCardLookup& cards,
                               int64_t now_ms);
/** The local account's links in a group, as they take places (kMaxLiveLinks). */
struct OwnLinks {
  size_t running = 0;
  /** Expired, and not revoked: each holds its place still. The first to expire first. */
  std::vector<GroupInviteLink> expired;
  /**
   * Revoked by someone else, and named by the owner's statement or not folded yet. A link we make now may reach the owner
   * before that revoke, and be settled as one too many: its place waits for the statement.
   */
  size_t revoked_by_others = 0;
};
OwnLinks OwnLinksIn(IGroupRosterStore& roster, const GroupRosterView& view, const std::string& local_identity);

/**
 * Our `link_add`, unsigned. Errors unless the preset lets our role make links (`kGroupLinkNotAllowedError`), the expiry
 * is still to come and the roster knows no link of that id.
 */
Roe<GroupChange> DraftLinkAdd(IGroupRosterStore& roster, const std::string& group_id, const std::string& local_identity,
                              const std::string& local_device, const std::string& link_id,
                              const std::string& secret_hash, int64_t expires_at, uint64_t max_uses,
                              const GroupCardLookup& cards, int64_t now_ms);
/**
 * Our `link_revoke` of a live link, unsigned: its maker's, or anyone's for the owner and admins (errors
 * `kGroupLinkGoneError` for a link that is not live, `kGroupLinkRevokeNotAllowedError` for someone else's).
 */
Roe<GroupChange> DraftLinkRevoke(IGroupRosterStore& roster, const std::string& group_id,
                                 const std::string& local_identity, const std::string& local_device,
                                 const std::string& link_id, const GroupCardLookup& cards, int64_t now_ms);
/**
 * Our `rename` to `title` (1–256 bytes), unsigned, one past the title version that counts, at most
 * group_title::kMaxVersionStep above the statement's. Errors unless the preset lets our role rename
 * (`kGroupRenameNotAllowedError`); one the rules would not count is refused (`kGroupRenameNotSetError`).
 */
Roe<GroupChange> DraftRename(IGroupRosterStore& roster, const std::string& group_id, const std::string& local_identity,
                             const std::string& local_device, const std::string& title, const GroupCardLookup& cards,
                             int64_t now_ms);
/**
 * Our picture change (G024): `picture` held at `relays`, or none to take the group's picture away. A rename that repeats
 * the statement's title, so the title rule passes over it; in a group never renamed, the title held here at version 1.
 * Its picture version is one above the one that counts, at most kMaxVersionStep above the statement's. Who may rename
 * may set it (`kGroupRenameNotAllowedError`); one the rules would not count is refused (`kGroupPictureNotSetError`).
 */
Roe<GroupChange> DraftPicture(IGroupRosterStore& roster, const std::string& group_id, const std::string& local_identity,
                              const std::string& local_device, const std::optional<content::SealedPicture>& picture,
                              const std::vector<RelayId>& relays, const GroupCardLookup& cards, int64_t now_ms);

/**
 * "Remove everyone {name} added": the members `account` brought in (their added_by) who are still in and whom
 * `local_identity` may remove (GroupAllows: the owner anyone but itself, an admin members), sorted. None for a role
 * that removes no one.
 */
std::vector<std::string> RemovableAddedBy(IGroupRosterStore& roster, const std::string& group_id,
                                          const std::string& local_identity, const std::string& account);
/** "Re-invite everyone {name} removed": the accounts `account` removed who are still out, sorted. */
std::vector<std::string> RemovedBy(IGroupRosterStore& roster, const std::string& group_id, const std::string& account,
                                   const GroupCardLookup& cards, int64_t now_ms);

/**
 * The fields of the receive path's "group change verdict" log line for `change` once `view` (ApplyView's) holds it:
 * kind, group, the verdict's status and reason, the statement epoch, the change's base epoch, how many adds it names,
 * and whether the account it is about (the leaver; the one added or removed) is listed. "view=none" without a view
 * (no statement, or one older than the roster's). No account ids.
 */
std::string VerdictLine(const GroupChange& change, const std::optional<GroupRosterView>& view);

/** The group's title and its version. */
struct GroupTitleHeld {
  std::string title;
  uint64_t version = 0;
};
/**
 * The title that counts here: the newer of the one `metadata` keeps and the roster's (the held statement and changes);
 * the roster's at one version, so that of renames made at the same time every device shows the one R4 picks.
 * A kept one out of the statement's reach (group_title::Counts) gives way to the roster's, whose version may be lower (one that says no title: the default's).
 */
GroupTitleHeld TitleHeld(IGroupRosterStore& roster, const GroupMetadata& metadata, const GroupCardLookup& cards,
                         int64_t now_ms);
/**
 * Whether the owner's rename can go out as its message alone: one past the title that counts is within reach of the
 * held statement's version, and leaves room. Else the owner signs a statement before it, and one that says it.
 */
bool RenameFitsAMessage(IGroupRosterStore& roster, const GroupMetadata& metadata, const GroupCardLookup& cards,
                        int64_t now_ms);

/** The roster as this device holds it now: the held statement plus the held changes; none without a statement. */
std::optional<GroupRosterView> CurrentView(IGroupRosterStore& roster, const std::string& group_id,
                                           const GroupCardLookup& cards, int64_t now_ms);
/**
 * `member`'s entry on the group's removed list, as the roster holds it now (the statement's, else a removal among the
 * held changes that counts) — what a re-admit names. None for someone not removed.
 */
std::optional<GroupRemovedMember> RemovedEntry(IGroupRosterStore& roster, const std::string& group_id,
                                               const std::string& member, const GroupCardLookup& cards, int64_t now_ms);

/**
 * The owner's side: the view a fold starts from — the held statement (or, before the first one, the roster as `rows`
 * and `metadata` state it) plus the held changes.
 */
GroupRosterView FoldBase(IGroupRosterStore& roster, const GroupMetadata& metadata,
                         const std::vector<GroupRosterStatementMember>& rows, const GroupCardLookup& cards,
                         int64_t now_ms, GroupRosterStatement& base);

/** Whether `draft`, once signed, is at most group_roster_sync_codec::kMaxStatementBytes, with `beside` more of them free. */
bool Fits(const GroupRosterStatement& draft, std::size_t beside = 0);

/**
 * What a statement that settles all (GroupFoldFloor::AtTheStatement) keeps free of removed accounts: room to name the changes
 * of members that say a later statement (kPlacesFromLater), and, when there are few, for some twenty removals more, so that
 * the folds after this one name what they fold and do not each settle whatever is still on its way.
 */
inline constexpr std::size_t kFreeForNames = 6 * 1024;
/**
 * Of the accounts removed, a full statement keeps this many before any link gives way: a link can be made again, and it is
 * its row that keeps an account removed out (G027). Those removed since the statement before are the last to go (G026).
 */
inline constexpr std::size_t kRemovedBeforeLinks = 30;
/**
 * A statement carries at most this many hand-overs (group_roster_statement::KeptChain): beside them, a group with every
 * member, a full extension area, kRemovedBeforeLinks accounts removed and kFreeForNames free fits, links apart (G027).
 */
inline constexpr std::size_t kMaxHandOversKept = 6;

/** To whom the owner may hand the group (G027). */
struct GroupHandOver {
  /** Anyone in the group. */
  bool to_anyone = true;
  /** Not to_anyone: this one alone, the past owner whose hand-over is the oldest carried; they may not be in the group. */
  std::string only_to;
  bool operator==(const GroupHandOver&) const = default;
  bool Allows(const std::string& identity) const { return to_anyone || identity == only_to; }
};
/** From the statement held in `metadata`; to anyone without one. */
GroupHandOver HandOverOf(const GroupMetadata& metadata);

/**
 * Whether a statement with `link` too would have room for it beside what gives way before a link (kRemovedBeforeLinks,
 * kFreeForNames). The maker's own look before it makes one: no other device judges a link by it, and the owner's
 * statement leaves out what has no room.
 */
bool HasRoomForALink(const GroupRosterStatement& held, const GroupRosterView& view, const GroupInviteLink& link);

/** What OwnerDraft left out of the view it folds, for the log: counts only. */
struct OwnerDraftLeftOut {
  std::size_t past_bounds = 0;    // members, removed accounts and links that no change can name (GroupChange's bounds)
  std::size_t links_for_room = 0; // live links left out for the statement to fit (MakeRoomInLinks, LeaveLinksOut)
  bool settled_all = false;       // the floor went up to the statement itself, for room
  std::size_t removed_for_room = 0; // removed accounts left out for room (MakeRoomInRemoved)
  std::size_t names_for_room = 0;   // changes it takes in, does not name for room and leaves held: a fold has to follow
};

/**
 * The owner's next statement, unsigned. Its members come from the view it folds (FoldBase: the held statement and the
 * changes held), one source (MC001 5); only the identities in `edited`, the ones the owner's own act changes, are read
 * from `rows` (the roster as the owner's device holds it, that act in): listed as there, or left out when not there.
 * Before the first statement the rows are the base itself. Then the epoch at least `metadata`'s and the held
 * statement's (one past it when what it says changed), `metadata`'s preset, the title that counts (its version started
 * over, group_title::StartOver, when the old one has no room), the owner chain as given, and the fold (FoldInto): the removed the changes leave (not re-added), the live links of makers still in, the changes folded,
 * the change floor raised. `rows_off` gets the other identities whose row disagrees with the view (listed or not, or
 * their role): the view wins, and the caller's ApplyView rebuilds those rows. `left_out` gets how much of the view it leaves out.
 */
GroupRosterStatement OwnerDraft(IGroupRosterStore& roster, const GroupMetadata& metadata,
                                const std::vector<GroupRosterStatementMember>& rows,
                                const std::vector<std::string>& edited, std::vector<GroupOwnerTransfer> chain,
                                const std::string& owner_identity, const std::string& owner_key_b64,
                                const GroupCardLookup& cards, int64_t now_ms,
                                std::vector<std::string>* rows_off = nullptr, OwnerDraftLeftOut* left_out = nullptr);

/** The owner has something to sign: a change it would fold now (FoldsIn), or a title version with no room left. */
bool HoldsFoldable(IGroupRosterStore& roster, const std::string& group_id, const GroupCardLookup& cards,
                   int64_t now_ms);

/** The groups holding a change signed by `signer` (its card just arrived: they are worth a recompute). */
std::vector<std::string> GroupsWithChangesBy(IGroupRosterStore& roster, const std::string& signer);

// ---- Keeping members in step ----

/** What our group copies say of our roster: the statement's epoch, the hash of the changes we hold. */
GroupCopyState CopyState(IGroupRosterStore& roster, const std::string& group_id);

/**
 * A copy's sender holds what we lack: a newer statement, or the same one with other changes. A sender behind us is
 * not a reason to ask (it asks when our copy reaches it).
 */
bool NeedsCatchUp(const GroupCopyState& ours, const GroupCopyState& theirs);

/** MC002: CopyState when this device holds a roster for `group_id`; none when it holds none. */
std::optional<GroupCopyState> HeldCopyState(IGroupRosterStore& roster, const std::string& group_id);

/** How a peer's copy (`theirs`) stands against ours: Behind when we need a catch-up (NeedsCatchUp), Ahead the other way. */
GroupCopyOrder CompareCopies(const GroupCopyState& ours, const GroupCopyState& theirs);

/**
 * MC002 3: a fresh request (no `after`: not a reply's next page) carries its asker's copy state, as a group copy does;
 * an asker that holds what we lack is asked back (a call's invitee ahead of its caller asks for exactly that).
 */
bool AskerHoldsWhatWeLack(const group_roster_sync_codec::RosterRequest& request, const GroupCopyState& ours);

/** What a catch-up is about: the state held here, and the one a peer's copy or request said. */
struct CatchUpReason {
  GroupCopyState ours;
  GroupCopyState theirs;
  bool operator==(const CatchUpReason&) const = default;
};

/**
 * Ask at most once per group per kCatchUpGapMs (on util::MonotonicNowMs), however many copies a burst brings. An ask for
 * a reason asked for before changed nothing here: the peer holds what this device does not (or the reply was lost), and
 * the same reason waits longer each time (kSameReasonGapsMs). Thread-safe.
 */
class CatchUpLimiter {
public:
  static constexpr int64_t kCatchUpGapMs = 30'000;
  static constexpr std::array<int64_t, 3> kSameReasonGapsMs = {kCatchUpGapMs, 5 * 60'000, 60 * 60'000};
  /** Reasons remembered per group; the one asked for longest ago goes first. */
  static constexpr size_t kReasons = 16;
  bool Allow(const std::string& group_id, int64_t now_ms, const std::optional<CatchUpReason>& reason = std::nullopt);
  /** What an ask would bring may count here now (a card came): the reasons asked for start afresh. */
  void Forget(const std::string& group_id);

private:
  struct Asked {
    CatchUpReason reason;
    int64_t at = 0;
    size_t times = 0;
  };
  struct Group {
    std::optional<int64_t> last;
    std::vector<Asked> asked;
  };
  std::mutex mutex_;
  std::map<std::string, Group> groups_;
};

/**
 * A catch-up check: a request carrying our copy state, its id the group's open one, while the group stays active (sends
 * go on). None for a group that is not active (a check of its own runs, or it is over).
 */
Roe<std::optional<group_roster_sync_codec::RosterRequest>> BeginCatchUp(IGroupRosterStore& roster,
                                                                        const std::string& group_id, int64_t now_ms,
                                                                        const std::string& after = {});

/**
 * The changes `request`'s asker lacks, into `reply`: when its changes hash is not ours, the ones we hold after its
 * `after`, in id order, bounded (kMaxReplyChanges, kReplyChangesBudgetBytes, what `reply` leaves of `most` bytes; `more`
 * when cut), each signer's card carried once. At least one when the asker has `reply`'s statement already.
 */
void AddChangesTo(IGroupRosterStore& roster, const group_roster_sync_codec::RosterRequest& request,
                  group_roster_sync_codec::RosterReply& reply, size_t most = group_roster_sync_codec::kMaxDetailBytes);

/**
 * The changes a newcomer's join bundle carries — every change the group holds, `first` (the add that brings them in)
 * leading and the rest in id order, bounded as a member check reply is (kMaxReplyChanges, kReplyChangesBudgetBytes, and
 * `room` bytes; `more` when cut: the newcomer asks the inviter for the rest), each signer's card once.
 */
group_roster_sync_codec::CarriedChanges ChangesForNewcomer(
    IGroupRosterStore& roster, const std::string& group_id, const std::string& first,
    size_t room = group_roster_sync_codec::kReplyChangesBudgetBytes);
/** Of the changes held, the adds of `member`: what proves its join, with the statement. */
group_roster_sync_codec::CarriedChanges AddsOf(IGroupRosterStore& roster, const std::string& group_id,
                                               const std::string& member, size_t room);

/**
 * `statement` verifies for this device (group_roster_statement::Verify): for the owner it knows, and since when the group
 * is theirs. When that is comes from the statement held, never from `metadata`'s epoch, which any event of theirs raises:
 * - the statement held is the owner's: the epoch of the hand-over that ends its chain (none: 0, they began the group);
 *   So too when the roster was not computed over it yet (`metadata`'s epoch is not above it): the owner known is its owner;
 * - it is still an owner's before them (`owner_transferred` came, their own statement not yet): that statement's epoch, the
 *   least it can be;
 * - none is held (a new member, by the invite): 0.
 */
Roe<void> VerifyFor(const GroupMetadata& metadata, const GroupRosterStatement& statement);

/**
 * Keep `statement` as the group's latest when it is valid for the owner we know and wins over the one
 * held (Pick: a former owner cannot outbid its successor, then the highest epoch). True when kept; `settled` gets the
 * changes held that it settles and the one before it did not (a change that comes back later is not among them), and the
 * members that one listed.
 */
Roe<bool> KeepStatement(IGroupRosterStore& roster, const GroupRosterStatement& statement,
                        SettledChanges* settled = nullptr);

/** Of `settled` (KeepStatement's), those lost on the roster as `applied` (ApplyView's, after it) left it: its `lost`. */
void NoteLost(IGroupRosterStore& roster, const std::string& group_id, const SettledChanges& settled, int64_t now_ms,
              GroupViewApplied& applied);

/**
 * A statement from the owner (`group_roster_statement`, or one a roster event carries): kept when it wins, then the
 * roster recomputed over it (ApplyView). True when kept; `applied` gets what the recompute did.
 */
Roe<bool> KeepAndCatchUp(IGroupRosterStore& roster, const GroupRosterStatement& statement, const GroupCardLookup& cards,
                         int64_t now_ms, GroupViewApplied* applied = nullptr);

/** A member check to send: the request, and who to ask (the owner and the members we know, not us). */
struct Check {
  group_roster_sync_codec::RosterRequest request;
  std::vector<std::string> ask;
};

/** Start (or restart) the group's member check: state checking, a new request id, our copy state in the request. */
Roe<Check> BeginCheck(IGroupRosterStore& roster, const std::string& group_id, const std::string& local_identity,
                      int64_t now_ms);

/**
 * A member's answer to `asker`'s check: the statement it holds, the changes the asker lacks (AddChangesTo), and
 * removed when its roster no longer has the asker. Nullopt when we hold nothing to say (not a group we know). A
 * member still checking itself answers with its statement only (its roster may be stale).
 */
Roe<std::optional<group_roster_sync_codec::RosterReply>> Answer(IGroupRosterStore& roster,
                                                                const group_roster_sync_codec::RosterRequest& request,
                                                                const std::string& asker,
                                                                size_t most = group_roster_sync_codec::kMaxDetailBytes);

enum class ReplyOutcome {
  /** Not for our open check, unverifiable, or it tells us nothing yet. */
  Ignored,
  Active,
  Removed,
  /** The answer was the owner's dissolve: the group is over, its chat stays. */
  Dissolved,
};

/**
 * Apply `replier`'s reply to our check or catch-up: only one for our latest request; a statement must verify for the
 * owner we know. The winning statement is kept and the changes the reply carries are held (each proving itself), then
 * the roster recomputed (ApplyView); the check ends active when the roster lists us, removed when not. With no
 * statement, only the owner's `removed` counts. Later replies to the same request still apply (the owner's own reply
 * wins when it arrives). A statement that is the owner's dissolve ends the group (`Dissolved`; what it voided in
 * `dissolved`). A reply with `more` is the caller's to ask again. An ignored reply says why in `ignored_because` (MC001 6).
 */
Roe<ReplyOutcome> ApplyReply(IGroupRosterStore& roster, const group_roster_sync_codec::RosterReply& reply,
                             const std::string& local_identity, const std::string& replier,
                             const GroupCardLookup& cards, int64_t now_ms, GroupDissolvedApplied* dissolved = nullptr,
                             GroupViewApplied* applied = nullptr, const char** ignored_because = nullptr);

/** An unanswered check is asked again when a group message shows a member is online. */
inline constexpr int64_t kCheckRetryMs = 15000;

/** A group may send only while active (not checking its members, not removed, not dissolved). */
bool MaySend(const GroupMetadata& metadata);

/**
 * Check `request_id` is still the one waiting for an answer: the group is checking and no newer check began (that one
 * has its own re-asks). What a timed re-ask asks before it asks again.
 */
bool StillAwaiting(const GroupMetadata& metadata, const std::string& request_id);

} // namespace group_roster_sync

} // namespace pp::conversation

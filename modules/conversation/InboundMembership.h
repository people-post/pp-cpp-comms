#pragma once

// The receive pipeline's membership step: a received group membership control — an invite and its answers, a join
// bundle, a signed change, the owner's statement, a transfer, a removal, a rename, a role or preset, a dissolve —
// applied to the group's roster and lines here, and what it leaves the caller to send; a group copy's roster state, and
// which groups a copy's sender shares with us.

#include "delivery/types/RelayEnvelope.h"
#include "conversation/types/IThreadStore.h"
#include "conversation/types/ThreadTypes.h"
#include "conversation/GroupChange.h"
#include "conversation/types/GroupCopyState.h"
#include "conversation/GroupMembershipCodec.h"
#include "conversation/GroupRosterStatement.h"
#include "conversation/GroupRosterSync.h"
#include "conversation/GroupRosterSyncCodec.h"
#include "conversation/types/IGroupRosterStore.h"
#include "delivery/DeliveryNotice.h"
#include "delivery/InboundSender.h"
#include "delivery/LocalKeys.h"
#include "common/Error.h"
#include "common/Module.h"
#include "common/Utilities.h"
#include "conversation/RecomputeSpacer.h"

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

class GroupInviteGate;

/** What an applied membership control (or a group copy's roster state) leaves the caller to show and to send. */
struct MembershipOutcome {
  /**
   * When true, MeshDelivery must not bump thread preview/unread or fire OS notices
   * (call MediaKey / SFU / mid-call roster, etc.).
   */
  bool suppress_inbox_chrome = false;
  /**
   * An event in a group that is about this account (it was removed; its accept met a full group): the GROUP thread
   * counts it unread and notifies, though the direct message that carried it stays quiet. Other people's joins,
   * leaves and renames are not.
   */
  enum class AboutUs { None, Removed, GroupFull };
  AboutUs about_us = AboutUs::None;
  std::string about_us_group_thread_id;
  /**
   * When set, the local user (owner) should publish owner-signed member_joined after ingest.
   * Filled on successful group_invite_accept apply.
   */
  std::optional<std::string> publish_member_joined_group_id;
  /** An accept came when the group was full — the owner tells the invitee (`group_invite_refused`). */
  std::optional<std::string> refuse_invite_group_id;
  std::string refuse_invite_nonce;
  std::string refuse_invite_member;
  /** Why (`group_full`, or `group_dissolved` for an accept that came after the owner ended the group). */
  std::string refuse_invite_reason;
  std::optional<std::string> publish_member_joined_member_identity;
  uint64_t publish_member_joined_epoch = 0;
  /** The invite the accept answered (the join bundle names it). */
  std::string publish_member_joined_invite_nonce;
  /**
   * An accept of the invite `admit_invite_nonce` we sent as a member or admin — sign the `add` of `admit_member` and
   * send it (GroupMembershipWorkflow::AdmitInvitee).
   */
  std::optional<std::string> admit_group_id;
  std::string admit_invite_nonce;
  std::string admit_member;
  /** A change that sets this group's picture counts now: its bytes may have to come (GroupAssets::Follow). */
  std::optional<std::string> picture_group_id;
  /** We own this group and hold changes on top of its statement — fold them (debounced). */
  std::optional<std::string> fold_group_id;
  /**
   * A group copy's sender holds a newer roster than ours (a newer statement, or other changes) — ask it
   * (`catch_up_ask`) for what we lack (StartCatchUp sends it at most once per group per catch-up gap).
   */
  std::optional<std::string> catch_up_group_id;
  std::string catch_up_ask;
  /** What the copy said its sender holds (StartCatchUp waits longer to ask for the same again). */
  std::optional<GroupCopyState> catch_up_theirs;
  /** We are this group's new owner; sign its roster with the transfer we were handed. */
  std::optional<std::string> took_ownership_group_id;
  std::optional<GroupOwnerTransfer> took_ownership_transfer;
  /**
   * A `group_dissolved` ended a group we are in just now. The group's chat (this thread) gets the one notice — unread
   * count, preview, an OS notice if away — and the DM that carried it none (`suppress_inbox_chrome`).
   */
  std::optional<std::string> dissolved_group_thread_id;
  /** Invites to the dissolved group, now void: (inviter, nonce) — the invite cards in the DMs to close. */
  std::vector<std::pair<std::string, std::string>> voided_invite_cards;
  /** A newer invite from the same inviter to the same group replaced these: (inviter, nonce), their cards to close. */
  std::vector<std::pair<std::string, std::string>> superseded_invite_cards;
  /** A group message arrived while our check went unanswered — ask again (its sender is online). */
  std::optional<std::string> restart_roster_check_group_id;
};

/**
 * The membership step of the receive pipeline: over the thread store (the group's chat and its lines), the group
 * rosters, the sender check's kept cards and card hooks (a change's signer), this device's account and the invite
 * gate. The pipeline owns one; its hook may be set at any time (an unset one is not called).
 */
class InboundMembership : public Module {
public:
  InboundMembership(IThreadStore& store, IGroupRosterStore& group_roster, const InboundSender& sender,
                    const LocalKeys& local_keys, GroupInviteGate* invite_gate = nullptr,
                    std::function<int64_t()> monotonic_ms = util::MonotonicNowMs);

  /**
   * Another member as the group owner's roster (member_joined) gives them: their card — keep it if it
   * proves itself.
   */
  void SetOnRosterMember(std::function<void(const GroupMembershipCodec::MemberJoinedEntry&)> callback) {
    on_roster_member_ = std::move(callback);
  }

  /** A group membership control: it applies out of order — even when the 1:1 seq stream is SoftCompromised. */
  static bool Applies(const ThreadMessage& message);
  /** An invite refused for want of a contact is told to the user apart from other membership failures. */
  static ReceiveFailure FailureOf(const Error& error);

  /**
   * A membership control from `actor_identity` (its verified sender), applied: the roster, the group's lines, what
   * the caller is left to do (`outcome`, may be null). Events for groups we have left are ignored. A message that is
   * no membership control changes nothing. The message may change: what is stored keeps no cards, an invite gets
   * its actions.
   */
  Roe<void> Apply(ThreadMessage& message, const std::string& actor_identity, MembershipOutcome* outcome) const;
  /**
   * Called when the changes of a group start to queue in a burst (RecomputeSpacer): TakeInQueued has to be called that
   * much later. Unset, no change ever waits. On the thread the change came on. Set before use.
   */
  using Later = std::function<void(const std::string& group_id, int64_t delay_ms)>;
  void SetTakeInLater(Later later) { later_ = std::move(later); }
  /** The group's changes that queued, taken in as those that come. True when it wrote something the user sees. */
  Roe<bool> TakeInQueued(const std::string& group_id, MembershipOutcome* outcome) const;
  /** A copy whose sender holds a newer roster than ours asks for a catch-up. */
  void NoteCopyState(const std::string& group_id, const GroupCopyState& theirs, const std::string& sender,
                     MembershipOutcome& outcome);

  /** The groups `sender` and we are both on this device's roster of (a group copy names its group only inside). */
  std::vector<std::string> GroupsSharedWith(const std::string& sender, const std::string& local_account) const;
  /**
   * Which of `candidates` a group record's stream id is the pair's stream of — a hint only (the stream id is not
   * signed): which chat to tell of a copy we could not read, which group a missing copy was for.
   */
  static std::optional<std::string> GroupOfStream(const RelayEnvelope& envelope,
                                                  const std::vector<std::string>& candidates,
                                                  const std::string& local_account);

private:
  /** Invitee side: the owner refused our accept (the group was full) — drop the group we made on accept. */
  Roe<void> ApplyInviteRefused(const ThreadMessage& message, const std::string& actor_identity,
                               const std::string& local_account, MembershipOutcome* outcome) const;
  /**
   * Keep the owner-signed roster a roster event carries, when it verifies and is newer, and recompute the roster over
   * it (group_roster_sync::ApplyView).
   */
  void KeepCarriedStatement(const ThreadMessage& message, const std::string& local_account,
                            MembershipOutcome* outcome) const;
  /**
   * After a recompute: the lines for the changes that count now; when a change took us out, the group goes read-only
   * here (removed); when we own the group and hold changes, the owner folds them.
   */
  void FinishView(const std::string& group_id, group_roster_sync::GroupViewApplied& applied,
                  const std::string& local_account, MembershipOutcome* outcome) const;
  /**
   * MC001 2: a change signed over a newer statement than the one held (`base_epoch`) asks its sender for a catch-up,
   * as a newer copy state does (same request, same limiter).
   */
  void NoteChangeBase(const GroupChange& change, const std::string& sender, MembershipOutcome* outcome) const;
  /** MC001 6: every refusal of a membership event (a change, a statement, a setting) has a line with its reason. */
  void LogRefused(const char* what, const char* why, const std::string& group_id, const std::string& from) const;
  /** Ask `sender` for what this device lacks of `group_id` (the outcome's catch-up, with a line). */
  void CatchUpFrom(const std::string& group_id, const std::string& sender, const char* what, uint64_t their_epoch,
                   uint64_t our_epoch, MembershipOutcome& outcome) const;
  /** We were removed from the group — read-only here, no send target. */
  void MarkRemovedHere(const std::string& group_id) const;
  /**
   * A member's or admin's signed change (`group_change`), from a member: kept when it proves itself (or no card lists
   * its device yet: kept, and the card asked for), the roster recomputed, its line written (TakeIn). In a burst it
   * queues, and is taken in with the others that came.
   */
  Roe<void> ApplyGroupChange(ThreadMessage& message, const std::string& actor_identity,
                             const std::string& local_account, MembershipOutcome* outcome) const;
  /** A change as it came: what it brought with it, who sent it, and how it was held. */
  struct Came {
    GroupChange change;
    std::optional<group_roster_sync_codec::ChangeNewcomer> newcomer;
    std::string from;
    /** The statement or the roster lists its signer (it was queued). */
    bool listed = false;
    group_roster_sync::ChangeHeld held = group_roster_sync::ChangeHeld::Refused;
  };
  struct Taken {
    /** Ids of the changes not held. */
    std::set<std::string> refused;
    bool wrote = false;
  };
  /** Changes of the group queue, or its timer is on its way. */
  bool Queues(const std::string& group_id) const;
  /**
   * What queues is in memory until the timer takes it in: were the app to end first, the next group copy of a member who
   * holds it shows another state, and the catch-up brings it. Someone who is out sends no copy, so what takes a member
   * out never queues (TakesAMemberOut).
   */
  Roe<void> Queue(Came came, int64_t wait_ms) const;
  std::vector<Came> TakeQueued(const std::string& group_id) const;
  /**
   * The one way a change comes in, alone or with those of a burst, from whatever path: all held, one recompute, what
   * follows from it (FinishView), then what each change brought (FinishChange).
   */
  Roe<Taken> TakeIn(const std::string& group_id, std::vector<Came> all, const std::string& local_account,
                    MembershipOutcome* outcome) const;
  /** Its signer's card kept or asked for, its newcomer's card kept; nothing for one that was not held. */
  void FinishChange(const Came& came, const std::optional<GroupRosterView>& view, const std::string& local_account,
                    int64_t now_ms) const;
  /** The newcomer `message` brings with `change`; the message keeps the change alone. */
  static std::optional<group_roster_sync_codec::ChangeNewcomer> TakeNewcomer(ThreadMessage& message,
                                                                             const GroupChange& change);
  /**
   * The newcomer's side: the join bundle (`member_joined` naming us) from the inviter of an invite we accepted — the
   * owner's statement (verified for the owner the invite named), the changes it carries (each proving itself), the
   * roster computed from them, which must have us; then the members' cards and routes for those it lists. Nothing in it
   * is taken on the inviter's word.
   */
  Roe<void> ApplyJoinBundle(ThreadMessage& message, const GroupMembershipCodec::MemberJoinedPayload& joined,
                            const std::string& actor_identity, const std::string& local_account,
                            MembershipOutcome* outcome) const;
  /**
   * A member_joined's cards and routes, kept for the members `listed` says the roster has (never on the sender's word
   * alone); the stored copy keeps none.
   */
  void KeepBundleCards(ThreadMessage& message, const GroupMembershipCodec::MemberJoinedPayload& joined,
                       const std::string& local_account, const std::function<bool(const std::string&)>& listed) const;
  /** The accept of an invite this device sent (owner, member or admin). */
  Roe<void> ApplyInviteAccepted(const GroupMembershipCodec::InviteResponsePayload& response,
                                const std::string& actor_identity, const std::string& local_account,
                                MembershipOutcome* outcome) const;
  /**
   * The owner made a member admin (or member again), or set the preset. The owner-signed roster it carries is what
   * applies (KeepAndCatchUp); the event, refused unless it agrees with that roster, is the group chat's line. A roster
   * that no longer lists us removes us as a removal does (`outcome`'s about_us).
   */
  Roe<void> ApplyGroupSettingChanged(const ThreadMessage& message, GroupMembershipControlType kind,
                                     const std::string& actor_identity, const std::string& local_account,
                                     MembershipOutcome* outcome) const;
  /**
   * A group_roster_statement from the owner. (The member check's request and reply ride the control lane:
   * MakeGroupRosterSyncFamily.)
   */
  Roe<void> ApplyRosterStatement(const ThreadMessage& message, const std::string& actor_identity,
                                 const std::string& local_account, MembershipOutcome* outcome) const;
  /** The owner ended a group we are in — empty its roster, mark it dissolved, keep its chat with one line. */
  Roe<void> ApplyGroupDissolved(const ThreadMessage& message, const std::string& actor_identity,
                                const std::string& local_account, MembershipOutcome* outcome) const;

  IThreadStore& store_;
  IGroupRosterStore& group_roster_;
  /** The pipeline's sender check: the kept cards a change's signer is checked with, and its card hooks. */
  const InboundSender& sender_;
  const LocalKeys& local_keys_;
  GroupInviteGate* invite_gate_ = nullptr;
  mutable RecomputeSpacer spacer_;
  Later later_;
  /** The changes of a burst, by group, in memory: what the store holds has always been through a recompute. */
  mutable std::mutex queue_mutex_;
  struct Waiting {
    std::vector<Came> came;
    /** When their timer is due (the spacer's clock). */
    int64_t due = 0;
  };
  mutable std::map<std::string, Waiting> queued_;
  std::function<void(const GroupMembershipCodec::MemberJoinedEntry&)> on_roster_member_;
};

} // namespace pp::conversation

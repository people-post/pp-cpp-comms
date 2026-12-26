#pragma once

#include "conversation/GroupMembershipCodec.h"
#include "conversation/types/IGroupRosterStore.h"
#include "conversation/GroupRosterSync.h"
#include "conversation/GroupRosterSyncFamily.h"
#include "core/people/AccountStateCodec.h"
#include "conversation/types/IThreadStore.h"
#include "core/people/ContactsStore.h"
#include "core/people/IdentityStore.h"
#include "conversation/GroupInviteGate.h"
#include "conversation/hub/IGroupMembershipMessaging.h"
#include "core/net/AccountKeyResolver.h"

#include "common/Module.h"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

/**
 * A group's membership as this device keeps it (the conversation's): making a group, invites and their answers, joins,
 * removals and leaves, the owner's statement and the signed changes on it, roles and the preset, dissolving, the member
 * check, the account locker's groups. What it sends, and the inbox's notice, go to messaging through
 * IGroupMembershipMessaging, which the conversations hub fills.
 */
class GroupMembershipWorkflow : public Module {
public:
  ~GroupMembershipWorkflow();

  GroupMembershipWorkflow(IThreadStore& store, ContactsStore& contacts, IdentityStore& identity,
                          IGroupRosterStore& roster, GroupInviteGate& invite_gate, IGroupMembershipMessaging& messaging,
                          AccountKeyResolver& account_keys);

  void SetInboundPolicy(GroupInvitePolicy policy);

  Roe<Thread> CreateGroup(const std::string& title, const std::vector<std::string>& member_contact_ids);
  /**
   * A group made during the live session `session_id` (a call), we its owner. It starts with us alone and one line
   * ("Group made during a call"); each of `member_identities` (accounts: people met in the session need not be
   * contacts) gets the ordinary invite with `context: call` and the session's id (`call_id` on the wire). An invite
   * that cannot be sent does not stop the others.
   */
  Roe<Thread> CreateGroupFromSession(const std::string& title, const std::string& session_id,
                                     const std::vector<std::string>& member_identities);
  Roe<void> InviteMember(const std::string& group_id, const std::string& invitee_contact_id);
  /**
   * The ordinary invite to `invitee_identity` (an account: someone met in a live session need not be a contact), made
   * during the live session `session_id` (the live-session context, so their device takes it from someone it is in that
   * session with). A guest's "Add {name} to the group" in the group's call (calls V062 4).
   */
  Roe<void> InviteFromSession(const std::string& group_id, const std::string& invitee_identity,
                              const std::string& session_id);
  /** The ordinary invite to an account (its contact used when there is one), per the preset. */
  Roe<void> InviteByIdentity(const std::string& group_id, const std::string& invitee_identity);
  Roe<Thread> AcceptInvite(const std::string& invite_nonce);
  /**
   * Join the group a link's preview names (`answerer` the link's maker, who sent it): as AcceptInvite — the group's
   * chat, its owner `owner_identity` (the join bundle's statement must verify for it) — with the join's own record (an
   * accepted invite from `answerer`, nonce `request_id`) so the bundle is taken from them for it alone. The caller
   * sends the confirm. Already in: the chat as it is.
   */
  Roe<Thread> JoinByLink(const std::string& request_id, const std::string& group_id, const std::string& title,
                         const std::string& owner_identity, const std::string& answerer);
  Roe<void> DeclineInvite(const std::string& invite_nonce);
  /** Local leave used by session close — stops inbound group recreate without peer notify. */
  Roe<void> DismissLocalGroup(const std::string& group_id);
  /** Update the DM invite card after accept/decline/block. */
  Roe<void> ResolveInviteCard(const std::string& inviter_identity, const std::string& invite_nonce, InviteStatus status,
                              const std::string& status_text);
  Roe<void> RemoveMember(const std::string& group_id, const std::string& member_contact_id);
  /**
   * Remove by account (unreachable members may lack a contact row): the owner anyone, an admin members. Signed as a
   * `remove` change by this device; the owner folds it into its statement at once.
   */
  Roe<void> RemoveMemberByIdentity(const std::string& group_id, const std::string& member_identity);
  /**
   * Non-owner leave: a `leave` change signed by this device, fanned out to the members, then our membership cleared.
   * The owner transfers or dissolves instead.
   */
  Roe<void> LeaveGroup(const std::string& group_id);
  /**
   * Owner leave with successor: fan-out owner_transferred (leave_previous) then clear local. Refused before anything is
   * written when HandOverOf does not allow them (kGroupHandOverAtMostError).
   */
  Roe<void> LeaveAsOwner(const std::string& group_id, const std::string& new_owner_identity);
  /** To whom this device's owner may hand the group: anyone, or one past owner alone. */
  Roe<group_roster_sync::GroupHandOver> HandOverOf(const std::string& group_id) const;
  /**
   * The owner ends the group for everyone. Signs the dissolve, ends the group here (roster emptied, chat kept read-only
   * with one line), then sends `group_dissolved` to each member — best-effort through the outbox, so a member we cannot
   * reach does not hold the dissolve back. A solo owner has nothing to send. Idempotent.
   */
  Roe<void> DissolveGroup(const std::string& group_id);
  /** The owner ended this group (its chat stays, read-only). */
  bool IsDissolved(const std::string& group_id) const;
  /**
   * Send what a dissolve still has to send — each member's `group_dissolved`, each invitee's refusal — through the
   * outbox, forgetting a row once its copy is there; a row that fails is tried again later (30 s, 2 min, 10 min) and at
   * every start. Called when messaging comes up.
   */
  void ResumePendingGroupSends(size_t attempt = 0);
  /**
   * A group ended here without the owner's DM (an answer to our member check, or our own other device): its chat gets
   * the line and the one notice, and invite cards for it are closed.
   */
  void OnGroupDissolvedElsewhere(const GroupDissolvedEnd& end);
  /** The account locker says another device of ours saw this group dissolved — end it here too, if we are in it. */
  void EndDissolvedFromLocker(const AccountStateGroup& group);
  Roe<Thread> ForkGroup(const std::string& group_id, const std::string& new_title,
                        const std::vector<std::string>& member_contact_ids);
  /**
   * Rename for everyone; leaves local_title alone. The owner: metadata.title and group_renamed DMs. Anyone else the
   * preset lets rename (Open, any member; Managed, admins): a signed `rename` change to the members.
   */
  Roe<void> RenameGroupShared(const std::string& group_id, const std::string& title);
  /** Whether we may set the group's picture now, and the change would count (group_roster_sync::DraftPicture). */
  Roe<void> MaySetPicture(const std::string& group_id);
  /**
   * Our signed change that says this picture, held at `relays` (none: taken away), to the members (G024). The owner's
   * goes the same way, and is folded soon.
   */
  Roe<void> SignPicture(const std::string& group_id, const std::optional<content::SealedPicture>& picture,
                        const std::vector<RelayId>& relays);
  /** What the roster held here says of the group's picture. */
  struct PictureNow {
    /** We are in the group (not left, removed or dissolved). */
    bool in_group = false;
    /** The roster can be read; when not, nothing below is known yet. */
    bool known = false;
    std::optional<GroupPicture> picture;
  };
  PictureNow PictureOf(const std::string& group_id);
  /** Told when the group's picture may be another one (any thread; GroupAssets follows it). */
  void SetOnPicture(std::function<void(const std::string& group_id)> on_picture);
  void NotePicture(const std::string& group_id);
  /** A change that sets the picture counts now, from a member check's reply: its line, and NotePicture. */
  void OnPictureApplied(const std::string& group_id, const GroupChange& change);
  /**
   * Owner-only: make `member_identity` an admin or a member again (never the owner: that is a transfer).
   * Re-signs the roster and fans out `member_role_changed` with it; a role it already has changes nothing.
   */
  Roe<void> SetMemberRole(const std::string& group_id, const std::string& member_identity, MemberRole role);
  /** Owner-only: set the group Open or Managed; re-signs the roster and fans out `group_preset_changed`. */
  Roe<void> SetGroupPreset(const std::string& group_id, GroupPreset preset);
  /** The group's preset as this device holds it. */
  Roe<GroupPreset> GroupPresetOf(const std::string& group_id) const;
  /** Apply an inbound group_renamed control (from peer DM). */
  Roe<void> ApplyInboundGroupRenamed(const GroupMembershipCodec::GroupRenamedPayload& payload,
                                     const std::string& actor_identity);

  Roe<std::vector<GroupRosterMember>> ListRoster(const std::string& group_id) const;
  /** True when our account is the group metadata owner (authoritative for leave UI). */
  Roe<bool> IsLocalOwner(const std::string& group_id) const;
  /** Metadata owner identity for the group. */
  Roe<std::string> OwnerIdentity(const std::string& group_id) const;
  /**
   * After a validated invite accept on the owner device: append local system line and fan out
   * owner-signed member_joined DMs (peer-facing membership commit).
   */
  /** An accept came when the group was full — tell the invitee (`group_invite_refused`, reason group_full). */
  Roe<void> RefuseInvite(const std::string& group_id, const std::string& invite_nonce,
                         const std::string& invitee_identity, const std::string& reason = kInviteRefusedGroupFull);
  Roe<void> PublishMemberJoined(const std::string& group_id, const std::string& member_identity, uint64_t roster_epoch,
                                const std::string& invite_nonce = {});
  /**
   * The accept of an invite we sent as a member or admin. Our device signs the `add` (`readmits` when it brings back
   * someone removed, which only the owner or an admin may), holds it, sends it as `group_change` to the members with
   * the newcomer's card, and sends the newcomer the join bundle (member_joined with the owner's statement, the changes
   * and the members' cards). An add that does not count here (R5: the group filled meanwhile) goes nowhere: the invitee
   * gets `group_invite_refused`. Someone already in gets the bundle again.
   */
  Roe<void> AdmitInvitee(const std::string& group_id, const std::string& invite_nonce,
                         const std::string& member_identity);
  /**
   * `member_identity` confirmed a join by our link `link_id` (the caller checked the link): our device signs the `add`
   * with the link's id (never a re-admit), and it goes as AdmitInvitee's does — the members, then the join bundle to
   * the newcomer under `request_id` (the joiner's record of the join). Errors `kGroupFullError` when the add does not
   * count here (R5); someone already in gets the bundle again.
   */
  Roe<void> AdmitByLink(const std::string& group_id, const std::string& link_id, const std::string& member_identity,
                        const std::string& request_id);
  /**
   * A change of ours (`draft` unsigned, from a group_roster_sync::Draft*): signed with our card, held, the roster
   * recomputed, fanned out to the members, its line, a newer title followed, and — as the owner — folded soon. The
   * signed change.
   */
  Roe<GroupChange> CommitOwnChange(GroupChange draft);
  /**
   * Remove everyone `account` added who is still in and ours to remove (the owner anyone, an admin members), one
   * removal each. How many went out.
   */
  Roe<size_t> RemoveEveryoneAddedBy(const std::string& group_id, const std::string& account);
  /** The owner: an ordinary invite to each account `account` removed who is still out. How many went out. */
  Roe<size_t> ReinviteEveryoneRemovedBy(const std::string& group_id, const std::string& account);
  /** The members `account` brought in (their `added_by`), as the roster holds it now. */
  std::vector<std::string> MembersAddedBy(const std::string& group_id, const std::string& account) const;
  /** The accounts `account` removed who are still out (the statement's removed list and held removals). */
  std::vector<std::string> AccountsRemovedBy(const std::string& group_id, const std::string& account);
  /** Our role in the group (Owner by its recorded owner); none when we are not in it. */
  std::optional<MemberRole> LocalRole(const std::string& group_id) const;

  void MarkMemberUnreachable(const std::string& group_id, const std::string& member_identity);
  void ClearMemberUnreachable(const std::string& group_id, const std::string& member_identity);
  bool IsMemberUnreachable(const std::string& group_id, const std::string& member_identity) const;
  std::vector<std::string> ListUnreachable(const std::string& group_id) const;
  bool IsOwnerUnreachable(const std::string& group_id) const;
  /** Invites this device sent for the group that are still waiting (not expired), latest per invitee. */
  std::vector<PendingGroupInvite> ListInvitedWaiting(const std::string& group_id) const;

  /** Insert at most one unresolved owner-unreachable advisory on the group thread. */
  Roe<void> EnsureOwnerUnreachableAdvisory(const std::string& group_id);
  Roe<void> ResolveOwnerUnreachableAdvisory(const std::string& group_id);
  Roe<Thread> OpenOwnerDirectMessage(const std::string& owner_identity);

  /**
   * Sign the group's roster as its owner and hold it — with `handed`, the transfer that made us owner, added to the
   * owner chain. Its members are the view's (MC001 5) but for `edited`, the identities this act changed in the rows
   * (a transfer's two owners are edited too). Errors when we do not own the group.
   */
  Roe<GroupRosterStatement> SignRoster(const std::string& group_id, const std::vector<std::string>& edited = {},
                                       const std::optional<GroupOwnerTransfer>& handed = std::nullopt);
  /** Sign the roster and send it to the members (after a member left, or once we took the group over). */
  Roe<void> SignAndSendRoster(const std::string& group_id,
                              const std::optional<GroupOwnerTransfer>& handed = std::nullopt);
  /**
   * As the group's owner, fold the changes it holds into a new statement and send it to the members — a few seconds
   * after the last one arrived (kFoldDelayMs), so a burst folds once.
   */
  void ScheduleFold(const std::string& group_id);
  static constexpr int64_t kFoldDelayMs = 3'000;
  /** Runs a scheduled fold, or a join bundle sent again, that many ms later, on a worker (unset: the app's runtime does). Set before use. */
  using Later = std::function<void(int64_t delay_ms, std::function<void()> job)>;
  void SetFoldLater(Later later) { later_ = std::move(later); }
  /** Fold now when we own the group and hold a change to fold; true when a statement went out. */
  Roe<bool> FoldNow(const std::string& group_id);
  /** Every group we own that holds changes folds them (when messaging comes up). */
  void FoldHeldChanges();
  /**
   * A member's copy says its roster is newer than ours: ask it (the control lane, the member check's request) for the
   * statement and the changes we lack, from `after` on when a reply had more. A fresh ask (no `after`) goes at most
   * once per group per CatchUpLimiter::kCatchUpGapMs, whatever started it; with `theirs`, the state the member said it
   * holds, one that would ask for the same again waits longer (CatchUpLimiter).
   */
  Roe<void> StartCatchUp(const std::string& group_id, const std::string& ask, const std::string& after = {},
                         const std::optional<GroupCopyState>& theirs = std::nullopt);
  /** The changes that count now (a member check reply's, a card that arrived): their lines in the group's chat. */
  void OnChangesApplied(const std::string& group_id, const std::vector<GroupChange>& changes);
  /** Changes a statement settled and the group does not show: this device's own line about those it made. */
  void OnChangesLost(const std::string& group_id, const std::vector<GroupChange>& lost);
  /** `account`'s card arrived: a change of theirs held without it may count now. */
  void RecheckChangesBy(const std::string& account);
  /** The cards a change is checked against (ours and the ones kept). */
  GroupCardLookup ChangeCards();
  /** Answer a member's roster check; as the owner, with a statement signed now. */
  Roe<void> AnswerRosterRequest(const group_roster_sync_codec::RosterRequest& request, const std::string& asker);
  /**
   * Check the group's members — ask the owner and every member we know; no sends until answered. A check still
   * unanswered is asked again after each of kRosterReaskDelaysMs (an answer can be lost: sealed for a device the member
   * did not know yet, on a lane that does not resend).
   */
  Roe<void> StartRosterCheck(const std::string& group_id);
  static constexpr int64_t kRosterReaskDelaysMs[] = {15'000, 60'000, 300'000};
  /** Groups as the account locker keeps them. */
  Roe<std::vector<AccountStateGroup>> StateGroups() const;
  /**
   * A group from the account locker: metadata, roster, the statement held and its chat (no messages), checking its
   * members. The caller then starts the check once messaging is up.
   */
  Roe<void> RestoreGroup(const AccountStateGroup& group);

private:
  /**
   * The roster after an act of ours, and what follows from it beside the act: it may have made another change give way, so
   * that a third one counts now (its line, the title, the picture).
   */
  Roe<group_roster_sync::GroupViewApplied> Recompute(const std::string& group_id);
  /** Who an add brings in and why: an invite of ours (`invite_nonce`) or a join by our link (`link_id`). */
  struct Admission {
    std::string group_id;
    std::string member;
    std::string invite_nonce;
    std::string link_id;
    /** The nonce the join bundle names (the invite's, or the joiner's request id). */
    std::string bundle_nonce;
  };
  /**
   * Sign, hold and send the add `admission` makes (`update` held: released before the sends). An error with `update`
   * still held: no add went out.
   */
  Roe<void> AdmitNewcomer(std::unique_lock<std::recursive_mutex>& update, const Admission& admission);
  /**
   * An accepted invite's group here (AcceptInvite, JoinByLink): its metadata with the invite's owner, its chat, the
   * roster until the join bundle comes, the first line ("You joined", `by_link`: by the inviter's link).
   */
  Roe<Thread> EnterAcceptedGroup(const PendingGroupInvite& pending, const std::string& local, bool by_link = false);
  Roe<void> StartRosterCheckAttempt(const std::string& group_id, size_t attempt);
  /** Ask again after kRosterReaskDelaysMs[attempt] unless answered, or a newer check (with its own timer) began. */
  void ScheduleRosterReask(const std::string& group_id, const std::string& request_id, size_t attempt);
  Roe<std::string> ResolveRelayIdentity(const std::string& contact_id) const;
  Roe<std::string> LocalAccountIdentity() const;
  Roe<GroupMetadata> LoadMetadataOrError(const std::string& group_id) const;
  Roe<void> AppendMembershipSystemEvent(const std::string& thread_id, GroupMembershipControlType type,
                                        const std::string& text, const std::string& detail_json,
                                        const std::string& sender_identity);
  /**
   * A new group with us as owner and its first line (`first_line_context`: `call` for a group made during a call).
   * `participants`: the thread's contact ids; `invitee_count`: how many will be invited (the size limit).
   */
  Roe<Thread> StartGroup(const std::string& title, const std::vector<std::string>& participants, size_t invitee_count,
                         const std::string& first_line_context);
  /** One invite to `invitee_identity` (its contact, if known); `session_id`: made during that live session. */
  Roe<void> InviteIdentity(const std::string& group_id, const std::string& invitee_identity,
                           const std::string& invitee_contact_id, const std::string& session_id);
  /** The invite DM: to the contact `invitee_contact_id`, else to the invitee's account. */
  Roe<void> SendInviteDirectMessage(const GroupInvitePayload& invite, const std::string& invitee_contact_id);
  Roe<void> SendInviteResponseDirectMessage(const std::string& inviter_identity, const std::string& invite_nonce,
                                            const std::string& group_id, GroupMembershipControlType response_type);
  /** `stored_detail_json`: what our copy of the DM keeps, when it should not hold all of `detail_json`. */
  Roe<void> SendMembershipDirectMessage(const std::string& peer_identity, GroupMembershipControlType control_type,
                                        const std::string& detail_json, const std::string& display,
                                        const std::optional<std::string>& stored_detail_json = std::nullopt);
  /** A roster request / reply, on the control lane. */
  Roe<void> SendRosterControl(const std::string& peer_identity, GroupMembershipControlType control_type,
                              const std::string& detail_json, const std::string& display,
                              const std::string& local_identity);
  Roe<void> SendRenameDirectMessage(const std::string& member_identity, const std::string& group_id,
                                    const std::string& title, uint64_t roster_epoch, uint64_t title_version);
  Roe<void> RemoveMemberInternal(const std::string& group_id, const std::string& member_identity);
  /** The owner's removal: its `remove` folded at once into the statement `member_removed` carries. */
  Roe<void> RemoveAsOwner(const std::string& group_id, const std::string& member_identity,
                          const std::optional<GroupChange>& removal);
  /** An admin's removal: the signed `remove` to the remaining members first, then to the one removed. */
  Roe<void> RemoveAsAdmin(const std::string& group_id, const GroupChange& removal);
  /** `draft` as this device's change: our card carried, signed by the device key. */
  Roe<GroupChange> SignOwnChange(GroupChange draft);
  /** This device's PeerId (the signer_device of our changes). */
  Roe<std::string> OwnDevice();
  /**
   * `group_change` to every member but us and `removed`, then (when set) to `removed`. Best-effort. With `newcomer` (an
   * add): their card and route ride along, and they get the join bundle instead.
   */
  void FanOutChange(const std::string& group_id, const GroupChange& change, const std::string& removed = {},
                    const std::optional<group_roster_sync_codec::ChangeNewcomer>& newcomer = std::nullopt);
  /** `account`'s card as we keep it, carried (CarriedCardJson); none when we keep none. */
  std::optional<Object> KeptCard(const std::string& account_id);
  /**
   * The join bundle, as messages (each `member_joined`'s detail). The first: `statement`, then the held changes (`first`
   * leading), then the cards of the members there is still room for. Those after it: `statement`, the add that brings the
   * newcomer in, and the cards that are left, with only the members they are of. Cards go the owner's first, the others' in
   * the order of their account ids, one that finds no room in the next message. Who is listed never depends on a card. An
   * error when not even the add has room beside the statement.
   */
  Roe<std::vector<std::string>> JoinBundles(GroupMembershipCodec::MemberJoinedPayload joined,
                                            const GroupRosterStatement& statement, const std::string& first);
  /**
   * Sends them to the newcomer `joined` names. When there is none to send or one cannot be queued: the newcomer counts as
   * not reached (IsMemberUnreachable) and all go again after a while, a few times while the app runs; a device may take one
   * twice.
   */
  Roe<void> SendBundles(const GroupMembershipCodec::MemberJoinedPayload& joined, const GroupRosterStatement& statement,
                        const std::string& first, size_t attempt);
  /** The newcomer gets the join bundle from us (as a member: the statement we hold, the changes we hold). */
  Roe<void> SendJoinBundle(const std::string& group_id, const std::string& newcomer, const std::string& invite_nonce,
                           const std::string& added_by, const std::string& first, size_t attempt = 0);
  /** A member's or admin's rename: our signed `rename`, held, applied, fanned out, its line. */
  Roe<void> RenameAsMember(const std::string& group_id, const std::string& title);
  /** The invite the add for `member_identity` answers was refused here: void it, tell them. */
  void RefuseAdmit(const std::string& group_id, const std::string& invite_nonce, const std::string& member_identity,
                   const std::string& reason);
  /**
   * The owner's change to the group's settings (a role, the preset): bump the roster epoch, append `display` to the
   * group's chat and fan the event out with the newly signed roster. `apply` makes the change in the store, under the
   * roster lock, and returns false when there is nothing to change; `edited` names the members whose row it changes.
   */
  Roe<void> ChangeGroupSetting(const std::string& group_id, GroupMembershipControlType type, const std::string& display,
                               const std::function<Roe<bool>(GroupMetadata& metadata)>& apply,
                               const std::function<Roe<std::string>(uint64_t roster_epoch)>& detail,
                               const std::vector<std::string>& edited = {});
  struct RosterParts {
    std::vector<GroupRosterStatementMember> rows;
    std::vector<GroupOwnerTransfer> chain;
  };
  /** The members as statement rows and the owner chain (the held one, plus the transfer that made us owner). */
  RosterParts RosterPartsOf(const GroupMetadata& metadata, const std::vector<GroupRosterMember>& members,
                            const std::optional<GroupOwnerTransfer>& handed = std::nullopt) const;
  /** Our account signing key (base64), or why there is none. */
  Roe<std::string> SigningKey() const;
  /** The dissolve statement, signed by us as owner at `epoch`, over `members` as stated. */
  Roe<GroupRosterStatement> SignDissolved(const GroupMetadata& metadata, const std::vector<GroupRosterMember>& members,
                                          uint64_t epoch);
  /** The group's chat gets its one "dissolved" line, and the thread list its preview. */
  void AppendDissolvedLine(const std::string& group_id, const std::string& owner_identity,
                           const std::string& sender_identity);
  /**
   * `detail_json` with the roster we now sign as owner added (`edited` as SignRoster's); unchanged if it cannot be
   * signed.
   */
  std::string WithSignedRoster(const std::string& group_id, const std::string& detail_json,
                               const std::vector<std::string>& edited = {});
  Roe<void> FanOutMembershipEvent(const std::string& group_id, GroupMembershipControlType control_type,
                                  const std::string& detail_json, const std::string& display,
                                  const std::string& skip_identity,
                                  const std::optional<std::string>& also_notify_identity = std::nullopt);

  IThreadStore& store_;
  ContactsStore& contacts_;
  IdentityStore& identity_;
  IGroupRosterStore& roster_;
  std::mutex on_picture_mutex_;
  std::function<void(const std::string&)> on_picture_;
  GroupInviteGate& invite_gate_;
  IGroupMembershipMessaging& messaging_;
  AccountKeyResolver& account_keys_;

  mutable std::mutex unreachable_mutex_;
  std::set<std::pair<std::string, std::string>> unreachable_;
  /** Newcomers whose join bundle could not be queued (SendBundles): not reached either, until it is or a message is. */
  std::set<std::pair<std::string, std::string>> not_brought_in_;

  group_roster_sync::CatchUpLimiter catch_up_limiter_;
  std::mutex fold_mutex_;
  Later later_;
  void RunLater(int64_t delay_ms, std::function<void()> job);
  /** The most a detail of ours may have, beside our own card as it is now. */
  size_t MaxDetailBytes();
  /** Groups with a fold scheduled (ScheduleFold). */
  std::set<std::string> folds_pending_;

  /** False once destroyed: the retry one-shots of ResumePendingGroupSends check it before touching `this`. */
  std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
};

} // namespace pp::conversation

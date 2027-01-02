#pragma once

// The receive pipeline's thread steps: a chat copy, direct or a group's, taken into its thread — the thread found (a
// public chat opened for it), the sender admitted and its signature checked, the copy read under the pair's session,
// its place in the thread's numbering (the timeline step), the membership step and a bound family's apply, and the row
// stored with the app's steps around it (IInboundRowSteps). Messaging's receive pipeline routes copies to it and keeps
// the control lane, sibling copies and a newer app's envelopes.

#include "delivery/types/RelayEnvelope.h"
#include "delivery/types/SystemControl.h"
#include "conversation/types/IInboundRowSteps.h"
#include "conversation/types/IThreadStore.h"
#include "conversation/types/ThreadTypes.h"
#include "conversation/E2eIngestClassifier.h"
#include "conversation/IGroupCopyReader.h"
#include "conversation/types/IGroupRosterStore.h"
#include "conversation/InboundMembership.h"
#include "conversation/PublicPskLockCoordinator.h"
#include "conversation/ThreadTimelineIngest.h"
#include "delivery/DeliveryNotice.h"
#include "delivery/types/IPeerSessionStore.h"
#include "delivery/InboundSender.h"
#include "delivery/LocalKeys.h"
#include "common/Error.h"
#include "common/Module.h"

#include <optional>
#include <string>
#include "conversation/types/Names.h"

namespace pp::core {
class IContactTrustAccess;
} // namespace pp::core

namespace pp::conversation {

class GroupInviteGate;

/**
 * How a chat copy went: the membership step's part (MembershipOutcome: what it leaves to show and to send), then the
 * thread steps' own. Messaging's RelayReceiveOutcome extends it with the routing's.
 */
struct ThreadReceiveOutcome : public MembershipOutcome {
  bool persisted = false;
  bool thread_changed = false;
  /** The sender's signature verified (only then may its signed claims be acted on: its card, its grants). */
  bool sender_verified = false;
  IngestDecision decision = IngestDecision::HardReject;
  /** In a private chat: messages before or after this one are missing that were not before it, taken or refused. */
  bool opened_gap = false;
  /** Set when `persisted` is true. */
  std::string thread_id;
  /** The stored (decrypted) message when `persisted` — previews and attachment downloads read this. */
  std::optional<ThreadMessage> persisted_message;
  /**
   * The message was filed in its number's place, before rows held already (IThreadTranscript::InsertMessageBefore): it
   * is unread as any, but the chat's preview and place in the list are not its, and the later rows' order moved.
   */
  bool in_place = false;
  /**
   * A message already stored here (a duplicate by its id, as through a second relay): its row, where the relay that
   * carried it this time is noted (ThreadMessage::relays). Empty otherwise.
   */
  std::string stored_thread_id;
  std::string stored_message_id;
  /**
   * When an envelope from a known peer could not be read / applied: why (the GUI words it), with an
   * optional thread to attach a local system line. `receive_failure_detail` is for logs.
   */
  std::optional<ReceiveFailure> receive_failure;
  /** ApplyFailed: the system-control family whose update failed. */
  std::string receive_failure_family;
  /**
   * A "delete for everyone" from the sender: either the retract itself, or a message that arrived after its
   * retract and was stored as a tombstone. No preview / unread bump, no attachment download.
   */
  bool deleted_by_sender = false;
  std::optional<std::string> receive_failure_thread_id;
  std::optional<std::string> receive_failure_sender;
  std::string receive_failure_detail;
};

namespace thread_receive {

/** Why a copy from `sender` could not be read or applied (the detail defaults to the reason's wire word). */
void MarkReceiveFailure(ThreadReceiveOutcome& outcome, const std::string& sender, ReceiveFailure reason,
                        const std::string& detail, const std::optional<std::string>& thread_id = std::nullopt,
                        const std::string& family = {});
/**
 * A newer app's message, read as Unsupported (or stood in for): "update needed" for its sender. No failure line in the
 * chat: the stored "update to view" row is the line.
 */
void MarkNeedsUpdate(ThreadReceiveOutcome& outcome, const std::string& sender, const std::string& detail);
/** What an Unsupported message is, for the log: its payload's facts without the kept bytes. */
std::string UnreadableDetail(const ThreadMessage& message);
/**
 * The row for a newer app's message nothing readable was kept of (a newer blob or group copy: NewerFormat after a good
 * verify): "update to view", stored so its seq is consumed.
 */
ThreadMessage UnreadablePlaceholder(const Error& error);
/** The envelope's sender is the direct thread's peer. */
bool IsEnvelopeFromPeer(const Thread& thread, const RelayEnvelope& envelope);
/** What the row steps noted (IInboundRowSteps::Pass), into the outcome. */
void TakeRowNotes(const IInboundRowSteps::Pass& pass, ThreadReceiveOutcome& outcome);

} // namespace thread_receive

/**
 * How far past ours an epoch may be for a private chat to follow the other side there. It bounds one step, not the walk:
 * the other side can still take its own chat with us on to the last epoch, step by step.
 */
inline constexpr uint32_t kMostEpochsFollowed = 1000;

/**
 * The thread steps of the receive pipeline, over the thread store, the pairwise sessions, the group rosters, the
 * sender check (its kept cards and card hooks), this device's keys, and the app's row steps and group copy reader —
 * none owned; all outlive it. It owns the membership step, the timeline step (a chat copy takes its turn there, from
 * its sync state to its commit or refusal) and the public chat's device lock. Messaging's receive pipeline owns one.
 * Its setters may be called at any time; a null family registry or contact trust is none (nothing applied, nobody
 * blocked).
 */
class ThreadReceivePipeline : public Module {
public:
  ThreadReceivePipeline(IThreadStore& store, const InboundSender& sender, IPeerSessionStore& psk_store,
                        const LocalKeys& local_keys, IGroupRosterStore& group_roster, IInboundRowSteps& row_steps,
                        const IGroupCopyReader& group_copies, GroupInviteGate* invite_gate = nullptr);

  /** The system-control families features bind. Not owned; null: none. */
  void SetSystemControls(const SystemControlRegistry* controls) { controls_ = controls; }
  const SystemControlRegistry* SystemControls() const { return controls_; }
  /** A Blocked sender's direct and group copies are dropped. Not owned; null: no blocking. */
  void SetContactTrust(IContactTrustAccess* trust) { contact_trust_ = trust; }
  bool SenderBlocked(const std::string& sender) const;

  /** The membership step (its hook, the groups a sender shares with us). */
  InboundMembership& Membership() { return membership_; }
  const InboundMembership& Membership() const { return membership_; }
  /** The timeline step: a newer app's seq is closed there too, in its own turn. */
  ThreadTimelineIngest& Timeline() { return timeline_; }

  /**
   * A direct copy (this device's, or the account copy), from a peer: verified, read, placed in its thread's numbering
   * and stored, or applied out of order, or refused. `outcome` starts as default.
   */
  void ProcessDirect(const RelayEnvelope& envelope, const std::string& local_account_id, bool authorized_older_backfill,
                     MessageTransport transport, ThreadReceiveOutcome& outcome);
  /** A group copy from a member we share a group with: as a direct copy, in the group's thread. */
  void ProcessGroup(const RelayEnvelope& envelope, const std::string& local_account_id, bool authorized_older_backfill,
                    MessageTransport transport, ThreadReceiveOutcome& outcome);

  /** A bound family's side effects for `message` (none when no family owns it). */
  Roe<void> ApplyInboundControl(ThreadMessage& message, const RelayEnvelope& envelope,
                                ThreadReceiveOutcome* outcome_on_failure = nullptr,
                                const std::string& thread_id = {}) const;

private:
  /** Membership updates apply out of order: they run even when the ordered stream drops the message
   *  (authenticated, not in order). */
  bool AppliesOutOfOrder(const ThreadMessage& message) const;
  /** Apply what applies out of order; failures are logged, the message is not stored. */
  void ApplyOutOfOrderControls(ThreadMessage& message, const RelayEnvelope& envelope, IngestDecision decision,
                               ThreadReceiveOutcome& outcome) const;
  /**
   * MK009: `message` is of a kind this app does not know and carries no fallback text — dropped unseen, its seq closed
   * as empty (`outcome` a SilentDiscard). False, and nothing done, for any other message.
   */
  bool DropUnknownKind(const ThreadMessage& message, const TimelineCopy& copy, const IngestClassifierResult& classified,
                       ThreadReceiveOutcome& outcome);
  /** A quiet control message bumps no unread count, preview or notice. */
  void MaybeSuppressInboxChrome(ThreadReceiveOutcome& outcome, const ThreadMessage& message) const;
  /**
   * The key to try on a private chat's envelope of an epoch past ours (`ours`), for which none may be held: the chat's
   * current one, as the other side starts a chat over with the same key by moving its epoch alone (E019). None when this
   * side's chat is marked or paused — its own person picks what comes next — or the epoch is more than
   * kMostEpochsFollowed past ours.
   */
  std::optional<ByteVector> KeyOfLaterEpoch(const RelayEnvelope& envelope, const PeerSessionKey& key,
                                            const std::string& thread_id, std::optional<uint32_t> ours) const;
  Roe<void> ValidateInboundPskRotate(const RelayEnvelope& envelope, const ThreadMessage& message) const;
  Roe<void> ApplyInboundPskRotate(const std::string& thread_id, const RelayEnvelope& envelope,
                                  const ThreadMessage& message);

  IThreadStore& store_;
  /** The sender check (its kept cards and card hooks), shared with the control lane. */
  const InboundSender& sender_;
  IPeerSessionStore& psk_store_;
  const LocalKeys& local_keys_;
  IGroupRosterStore& group_roster_;
  /** What the app does to a row around its append, inside the copy's turn. */
  IInboundRowSteps& row_steps_;
  const IGroupCopyReader& group_copies_;
  const SystemControlRegistry* controls_ = nullptr;
  IContactTrustAccess* contact_trust_ = nullptr;
  PublicPskLockCoordinator public_lock_;
  /** The membership step (its own logger): over the stores, the sender check and the local keys above. */
  InboundMembership membership_;
  /**
   * The timeline step (its own logger): the replay windows, the sync state and the rows a chat copy commits. A chat
   * copy takes its turn in it (ThreadTimelineIngest::Turn) from its sync state to its commit, whichever worker runs it.
   */
  ThreadTimelineIngest timeline_;
};

} // namespace pp::conversation

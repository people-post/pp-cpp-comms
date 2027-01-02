#include "conversation/ThreadReceivePipeline.h"

#include "conversation/GroupMembershipCodec.h"
#include "conversation/GroupRosterSync.h"
#include "conversation/types/E2eIntegrityUtil.h"

#include "delivery/AutoKeyEstablishment.h"
#include "delivery/ChatPayloadValidator.h"
#include "delivery/E2ePublicSessionLogic.h"
#include "delivery/E2eRelayPayloadCodec.h"
#include "delivery/InboundCopy.h"
#include "delivery/PeerSessions.h"
#include "delivery/PskRotateCodec.h"
#include "delivery/RelayWirePayload.h"
#include "core/crypto/CryptoUtil.h"
#include "core/error/AppError.h"
#include "delivery/types/MessagingJson.h"
#include "delivery/types/MessagingLimits.h"
#include "core/directory/DirectoryCodecs.h"
#include "core/people/types/IContactTrustAccess.h"
#include "core/people/types/ShortPersonId.h"

#include "common/Logger.h"
#include "common/Utilities.h"
#include "common/ValueJson.h"
#include "common/LogText.h"
#include "conversation/types/Names.h"

#include <algorithm>
#include <utility>
#include <vector>

namespace pp::conversation {

namespace thread_receive {

void MarkReceiveFailure(ThreadReceiveOutcome& outcome, const std::string& sender, const ReceiveFailure reason,
                        const std::string& detail, const std::optional<std::string>& thread_id,
                        const std::string& family) {
  outcome.receive_failure = reason;
  outcome.receive_failure_family = family;
  outcome.receive_failure_detail = detail.empty() ? std::string(ReceiveFailureWire(reason)) : detail;
  if (!sender.empty()) {
    outcome.receive_failure_sender = sender;
  }
  if (thread_id && !thread_id->empty()) {
    outcome.receive_failure_thread_id = *thread_id;
  }
}

void MarkNeedsUpdate(ThreadReceiveOutcome& outcome, const std::string& sender, const std::string& detail) {
  MarkReceiveFailure(outcome, sender, ReceiveFailure::NeedsUpdate, detail);
}

std::string UnreadableDetail(const ThreadMessage& message) {
  auto facts = TryParseObject(message.payload_json);
  if (!facts) {
    return "unsupported content";
  }
  facts->erase("raw_b64");
  return "unsupported content " + DumpJson(*facts);
}

ThreadMessage UnreadablePlaceholder(const Error& error) {
  ThreadMessage message;
  message.content_type = ChatContentType::Unsupported;
  Object facts;
  facts.set("needs_update", error.message);
  message.payload_json = DumpJson(facts);
  return message;
}

bool IsEnvelopeFromPeer(const Thread& thread, const RelayEnvelope& envelope) {
  if (!thread.peer_identity_value.empty()) {
    return envelope.sender_contact_id == thread.peer_identity_value;
  }
  return false;
}

void TakeRowNotes(const IInboundRowSteps::Pass& pass, ThreadReceiveOutcome& outcome) {
  if (pass.quiet) {
    outcome.suppress_inbox_chrome = true;
  }
  if (pass.deleted_by_sender) {
    outcome.deleted_by_sender = true;
  }
}

} // namespace thread_receive

namespace {

using thread_receive::IsEnvelopeFromPeer;
using thread_receive::MarkNeedsUpdate;
using thread_receive::MarkReceiveFailure;
using thread_receive::TakeRowNotes;
using thread_receive::UnreadableDetail;
using thread_receive::UnreadablePlaceholder;

} // namespace

ThreadReceivePipeline::ThreadReceivePipeline(IThreadStore& store, const InboundSender& sender,
                                             IPeerSessionStore& psk_store, const LocalKeys& local_keys,
                                             IGroupRosterStore& group_roster, IInboundRowSteps& row_steps,
                                             const IGroupCopyReader& group_copies, GroupInviteGate* invite_gate)
    : store_(store),
      sender_(sender),
      psk_store_(psk_store),
      local_keys_(local_keys),
      group_roster_(group_roster),
      row_steps_(row_steps),
      group_copies_(group_copies),
      public_lock_(store, psk_store),
      membership_(store, group_roster, sender, local_keys, invite_gate),
      timeline_(store) {
  redirectLogger("ThreadReceivePipeline");
}

Roe<void> ThreadReceivePipeline::ApplyInboundControl(ThreadMessage& message, const RelayEnvelope& envelope,
                                                     ThreadReceiveOutcome* outcome_on_failure,
                                                     const std::string& thread_id) const {
  if (!controls_) {
    return {};
  }
  const auto family = controls_->Find(message);
  if (!family || !family->apply) {
    return {};
  }
  SystemControlContext context{envelope.sender_contact_id, envelope.relay_created_at_ms, envelope.relay_server_time_ms,
                               envelope.sender_device};
  // Its kind's sender rule first (MessageKinds): refused quietly, as a message from someone it is not theirs to send.
  if (auto admitted = controls_->Admit(*family, message, context); !admitted) {
    log().info << "refused " << family->name << " message_id=" << envelope.message_id << ": "
               << admitted.error().message;
    return admitted;
  }
  auto applied = family->apply(message, context);
  if (!applied && outcome_on_failure) {
    MarkReceiveFailure(*outcome_on_failure, envelope.sender_contact_id, ReceiveFailure::ApplyFailed,
                       applied.error().message, thread_id, family->name);
  }
  return applied;
}

bool ThreadReceivePipeline::AppliesOutOfOrder(const ThreadMessage& message) const {
  return InboundMembership::Applies(message);
}

void ThreadReceivePipeline::ApplyOutOfOrderControls(ThreadMessage& message, const RelayEnvelope& envelope,
                                                    const IngestDecision decision,
                                                    ThreadReceiveOutcome& outcome) const {
  if (InboundMembership::Applies(message)) {
    log().info << "Apply membership out of order (" << static_cast<int>(decision)
               << ") message_id=" << envelope.message_id;
    (void)membership_.Apply(message, envelope.sender_contact_id, &outcome);
  }
}

bool ThreadReceivePipeline::DropUnknownKind(const ThreadMessage& message, const TimelineCopy& copy,
                                            const IngestClassifierResult& classified, ThreadReceiveOutcome& outcome) {
  if (!UnknownKindWithoutFallback(message)) {
    return false;
  }
  // MK009: a kind this app does not know, with no fallback text, is no line. Nothing of it is kept but its seq, closed
  // as empty as a refused message's is: sync does not wait on it, and a resend is a late fill, dropped again.
  log().info << "drop message_id=" << copy.message_id << ": unknown kind "
             << pp::logging::LogOutsideText(ControlTypeOf(message), 64) << " without a fallback";
  timeline_.ConsumeRefusedSeq(copy, classified);
  outcome.decision = IngestDecision::SilentDiscard;
  return true;
}

void ThreadReceivePipeline::MaybeSuppressInboxChrome(ThreadReceiveOutcome& outcome,
                                                     const ThreadMessage& message) const {
  if (controls_ && controls_->Quiet(message)) {
    outcome.suppress_inbox_chrome = true;
  }
  // A Fact with no line in the direct chat it travels in (a group's event: the group thread has its own line): no
  // unread count, preview or notice for it there (InTimeline). Only the invitation is news in that chat.
  if (HiddenInDirectThread(message)) {
    outcome.suppress_inbox_chrome = true;
  }
}

std::optional<ByteVector> ThreadReceivePipeline::KeyOfLaterEpoch(const RelayEnvelope& envelope,
                                                                 const PeerSessionKey& key,
                                                                 const std::string& thread_id,
                                                                 const std::optional<uint32_t> ours) const {
  if (envelope.route.channel != ThreadChannel::E2e || !ours || envelope.session_epoch <= *ours ||
      envelope.session_epoch - *ours > kMostEpochsFollowed || IsE2eThreadCompromised(store_, thread_id)) {
    return std::nullopt;
  }
  const auto current = ResolveMasterPskForEpoch(psk_store_, key, *ours);
  if (!current || !*current) {
    return std::nullopt;
  }
  auto master_psk = Base64Decode(**current);
  return master_psk ? std::optional<ByteVector>(std::move(*master_psk)) : std::nullopt;
}

Roe<void> ThreadReceivePipeline::ValidateInboundPskRotate(const RelayEnvelope& envelope,
                                                          const ThreadMessage& message) const {
  if (!PskRotateCodec::IsPskRotateMessage(message)) {
    return {};
  }
  auto detail = PskRotateCodec::Decode(message);
  if (!detail) {
    return detail.error();
  }
  if (!envelope.body.e2e.key_init_b64 || envelope.body.e2e.key_init_b64->empty()) {
    return Error("psk_rotate missing key_init_b64");
  }
  auto hash = AutoKeyEstablishment::HashKeyInitB64(*envelope.body.e2e.key_init_b64);
  if (!hash) {
    return hash.error();
  }
  if (*hash != detail->key_init_hash) {
    return Error("psk_rotate key_init_hash mismatch");
  }
  return {};
}

Roe<void> ThreadReceivePipeline::ApplyInboundPskRotate(const std::string& thread_id, const RelayEnvelope& envelope,
                                                       const ThreadMessage& message) {
  if (!PskRotateCodec::IsPskRotateMessage(message)) {
    return {};
  }
  auto kem = local_keys_.kem_private_key();
  if (!kem) {
    return kem.error();
  }
  auto account = local_keys_.account_id();
  if (!account) {
    return account.error();
  }
  auto applied = public_lock_.ApplyInbound(thread_id, envelope, message, *kem, *account, util::NowUnixMs());
  if (!applied) {
    return applied.error();
  }
  return {};
}

bool ThreadReceivePipeline::SenderBlocked(const std::string& sender) const {
  if (!contact_trust_ || sender.empty()) {
    return false;
  }
  const auto blocked = contact_trust_->IsAccountBlocked(sender);
  return blocked && *blocked;
}

void ThreadReceivePipeline::ProcessDirect(const RelayEnvelope& envelope, const std::string& local_account_id,
                                          const bool authorized_older_backfill, const MessageTransport transport,
                                          ThreadReceiveOutcome& outcome) {
  const std::string serialized = DumpJson(RelayEnvelopeToJson(envelope));
  if (serialized.size() > kMaxRelayEnvelopeBytes) {
    outcome.decision = IngestDecision::HardReject;
    return;
  }

  if (envelope.envelope_version != kRelayEnvelopeVersion) {
    outcome.decision = IngestDecision::HardReject;
    return;
  }

  if (envelope.route.kind != "direct" || !ThreadChannelIsE2e(envelope.route.channel)) {
    outcome.decision = IngestDecision::HardReject;
    return;
  }
  // Early, on the claimed sender: a spoofed Blocked id only drops the spoofer's own message.
  if (SenderBlocked(envelope.sender_contact_id)) {
    sender_.NoteProof(envelope);
    log().info << "drop direct envelope from a Blocked sender message_id=" << envelope.message_id;
    outcome.decision = IngestDecision::SilentDiscard;
    return;
  }
  // The shared mailbox holds every device's copies: another device's is not ours to read; our own account's siblings do
  // not write to us yet.
  if (WhoseCopy(envelope, local_keys_) == CopyTo::Sibling || envelope.sender_contact_id == local_account_id) {
    outcome.decision = IngestDecision::SilentDiscard;
    return;
  }
  const std::string numbering = CopyNumbering(envelope);

  const DirectChatTarget inbound_target = InboundTargetFromEnvelope(envelope);
  auto thread = store_.FindDirectThread(inbound_target);
  if (!thread) {
    outcome.decision = IngestDecision::HardReject;
    MarkReceiveFailure(outcome, envelope.sender_contact_id, ReceiveFailure::ThreadLookupFailed, thread.error().message);
    return;
  }

  const bool auto_create = !*thread && envelope.route.channel == ThreadChannel::E2ePublic;
  if (!*thread && !auto_create) {
    // Private e2e with no local thread — expected for unknown/stale peers; silent.
    outcome.decision = IngestDecision::HardReject;
    return;
  }

  if (!auto_create && !IsEnvelopeFromPeer(**thread, envelope)) {
    outcome.decision = IngestDecision::HardReject;
    MarkReceiveFailure(outcome, envelope.sender_contact_id, ReceiveFailure::SenderMismatch,
                       "Envelope sender is not the thread peer", (*thread)->id);
    return;
  }

  std::string resolved_thread_id;
  if (!auto_create) {
    resolved_thread_id = (*thread)->id;
    auto has_message_id = store_.HasMessageId(resolved_thread_id, envelope.message_id);
    if (!has_message_id) {
      outcome.decision = IngestDecision::HardReject;
      MarkReceiveFailure(outcome, envelope.sender_contact_id, ReceiveFailure::StoreError,
                         has_message_id.error().message, resolved_thread_id);
      return;
    }
    if (*has_message_id) {
      outcome.decision = IngestDecision::BenignDuplicate;
      outcome.stored_thread_id = resolved_thread_id;
      outcome.stored_message_id = envelope.message_id;
      // The message body may never have been applied (history sync / prior drop). Decrypt it and apply
      // its idempotent out-of-order side effects before returning.
      auto verified_dup = sender_.Verify(envelope, inbound_target);
      outcome.sender_verified = verified_dup && *verified_dup;
      if (verified_dup && *verified_dup && E2eRelayPayloadCodec::RequiresEncryption(envelope.route.channel)) {
        const PeerSessionKey target_key =
            CopyTargetKey(envelope, inbound_target, E2eRelayPayloadCodec::ChannelFromThread(envelope.route.channel));
        std::optional<ByteVector> local_kem_private_key;
        if (envelope.route.channel == ThreadChannel::E2ePublic) {
          if (auto kem_private = CopyKemPrivateKey(envelope, local_keys_)) {
            local_kem_private_key = std::move(*kem_private);
          }
        }
        if (auto decrypted = E2eRelayPayloadCodec::DecryptEnvelope(envelope, local_account_id, target_key, psk_store_,
                                                                   local_kem_private_key)) {
          if (AppliesOutOfOrder(*decrypted)) {
            ThreadMessage side = std::move(*decrypted);
            side.id = envelope.message_id;
            side.thread_id = resolved_thread_id;
            side.sender_contact_id = envelope.sender_contact_id;
            side.timestamp = envelope.timestamp;
            side.received_at = envelope.received_at_ms.value_or(0);
            side.delivery = MessageDelivery::Relayed;
            side.relay_visible = true;
            side.transport = transport;
            side.sender_seq = envelope.sender_seq;
            side.session_epoch = envelope.session_epoch;
            side.sender_device = RowDevice(numbering);
            ApplyOutOfOrderControls(side, envelope, IngestDecision::BenignDuplicate, outcome);
          }
        }
      }
      return;
    }
  }

  auto verified = sender_.Verify(envelope, inbound_target);
  if (!verified) {
    outcome.decision = IngestDecision::HardReject;
    MarkReceiveFailure(outcome, envelope.sender_contact_id, ReceiveFailure::SignatureCheckFailed,
                       verified.error().message,
                       resolved_thread_id.empty() ? std::nullopt : std::optional(resolved_thread_id));
    return;
  }
  if (!*verified) {
    outcome.decision = IngestDecision::HardReject;
    MarkReceiveFailure(outcome, envelope.sender_contact_id, ReceiveFailure::BadSignature,
                       "Envelope signature did not verify",
                       resolved_thread_id.empty() ? std::nullopt : std::optional(resolved_thread_id));
    return;
  }
  outcome.sender_verified = true;

  // The pair's epoch as it stood before this envelope: reading it may move the session to a later epoch
  // the peer restarted at (ReconcileE2ePublicSession), and that is still an advance to classify.
  const bool device_copy = !envelope.recipient_device.empty();
  const PeerSessionKey copy_key =
      CopyTargetKey(envelope, inbound_target, E2eRelayPayloadCodec::ChannelFromThread(envelope.route.channel));
  std::optional<uint32_t> epoch_before;
  if (device_copy) {
    // A device pair's epoch is its session's, not the thread's.
    if (auto loaded = psk_store_.Load(copy_key); loaded && loaded->has_value()) {
      epoch_before = (*loaded)->session_epoch;
    }
  } else if (!auto_create) {
    if (auto loaded = store_.GetChatTargetSessionEpoch(resolved_thread_id); loaded) {
      epoch_before = *loaded;
    }
  }

  ThreadMessage message;
  std::optional<ByteVector> later_epoch_key;
  if (E2eRelayPayloadCodec::RequiresEncryption(envelope.route.channel)) {
    if (local_account_id.empty()) {
      outcome.decision = IngestDecision::HardReject;
      MarkReceiveFailure(outcome, envelope.sender_contact_id, ReceiveFailure::MissingLocalIdentity,
                         "Local account identity unavailable for decrypt",
                         resolved_thread_id.empty() ? std::nullopt : std::optional(resolved_thread_id));
      return;
    }
    const std::string& local_aad_id = local_account_id;

    const PeerSessionKey& target_key = copy_key;

    std::optional<ByteVector> local_kem_private_key;
    if (envelope.route.channel == ThreadChannel::E2ePublic) {
      auto kem_private = CopyKemPrivateKey(envelope, local_keys_);
      if (!kem_private) {
        outcome.decision = IngestDecision::HardReject;
        MarkReceiveFailure(outcome, envelope.sender_contact_id, ReceiveFailure::MissingKey, kem_private.error().message,
                           resolved_thread_id.empty() ? std::nullopt : std::optional(resolved_thread_id));
        return;
      }
      local_kem_private_key = std::move(*kem_private);
    }

    later_epoch_key = KeyOfLaterEpoch(envelope, target_key, resolved_thread_id, epoch_before);
    AutoKeyRead read;
    auto decrypted = E2eRelayPayloadCodec::DecryptEnvelope(envelope, local_aad_id, target_key, psk_store_,
                                                           local_kem_private_key, &read, later_epoch_key);
    if (!decrypted && !AppError::IsNewerFormat(decrypted.error())) {
      outcome.decision = IngestDecision::HardReject;
      MarkReceiveFailure(outcome, envelope.sender_contact_id, ReceiveFailure::DecryptFailed, decrypted.error().message,
                         resolved_thread_id.empty() ? std::nullopt : std::optional(resolved_thread_id));
      return;
    }
    // A newer blob byte, after a good verify: stood in for by "update to view", its seq consumed.
    message = decrypted ? std::move(*decrypted) : UnreadablePlaceholder(decrypted.error());

    if (decrypted && envelope.route.channel == ThreadChannel::E2ePublic && local_kem_private_key.has_value() &&
        !PskRotateCodec::IsPskRotateMessage(message)) {
      // Signed by the peer (checked above) and read: keep what that proves about the pair's session.
      if (auto kept = ReconcileE2ePublicSession(psk_store_, target_key, envelope.session_epoch, read,
                                                envelope.body.e2e.key_init_b64, envelope.timestamp, util::NowUnixMs());
          !kept) {
        log().warning << "e2e_public session not updated: " << kept.error().message;
      }
    }
  } else {
    auto decoded = RelayWirePayload::DecodeInboundPayload(envelope.body.e2e.payload_b64);
    if (!decoded) {
      outcome.decision = IngestDecision::HardReject;
      MarkReceiveFailure(outcome, envelope.sender_contact_id, ReceiveFailure::DecodeFailed, decoded.error().message,
                         resolved_thread_id.empty() ? std::nullopt : std::optional(resolved_thread_id));
      return;
    }
    if (decoded->content_type != ChatContentType::Text && decoded->content_type != ChatContentType::System &&
        decoded->content_type != ChatContentType::Annotation && decoded->content_type != ChatContentType::ContactCard &&
        decoded->content_type != ChatContentType::CryptoTx && decoded->content_type != ChatContentType::Attachment &&
        decoded->content_type != ChatContentType::Unsupported) {
      outcome.decision = IngestDecision::HardReject;
      MarkReceiveFailure(outcome, envelope.sender_contact_id, ReceiveFailure::Unsupported,
                         "Inbound payload content type not supported",
                         resolved_thread_id.empty() ? std::nullopt : std::optional(resolved_thread_id));
      return;
    }
    ChatPayloadValidator::SanitizeInboundFields(*decoded);
    message = std::move(*decoded);
  }

  if (message.content_type != ChatContentType::Text && message.content_type != ChatContentType::System &&
      message.content_type != ChatContentType::Annotation && message.content_type != ChatContentType::ContactCard &&
      message.content_type != ChatContentType::CryptoTx && message.content_type != ChatContentType::Attachment &&
      message.content_type != ChatContentType::Unsupported) {
    outcome.decision = IngestDecision::HardReject;
    MarkReceiveFailure(outcome, envelope.sender_contact_id, ReceiveFailure::Unsupported,
                       "Decoded message content type not supported",
                       resolved_thread_id.empty() ? std::nullopt : std::optional(resolved_thread_id));
    return;
  }

  if (controls_ && controls_->OnLane(message)) {
    // Lane-only signaling has no place in the chat stream: never applied, never stored here.
    log().info << "drop control-lane message sent in the chat stream message_id=" << envelope.message_id;
    outcome.decision = IngestDecision::SilentDiscard;
    return;
  }
  if (message.content_type == ChatContentType::Unsupported) {
    // A newer app's message: stored as "update to view" below, its seq consumed like any other.
    MarkNeedsUpdate(outcome, envelope.sender_contact_id, UnreadableDetail(message));
  }

  if (auto_create) {
    const std::string fallback_title = ShortPersonId(envelope.sender_contact_id);
    auto created = store_.FindOrCreateDirectThread(
        inbound_target, "", fallback_title.empty() ? envelope.sender_contact_id : fallback_title);
    if (!created) {
      outcome.decision = IngestDecision::HardReject;
      MarkReceiveFailure(outcome, envelope.sender_contact_id, ReceiveFailure::OpenChatFailed, created.error().message);
      return;
    }
    resolved_thread_id = created->id;
    outcome.thread_changed = true;
  }

  const std::string seq_owner = [&]() -> std::string {
    if (auto_create) {
      return envelope.sender_contact_id;
    }
    if (!(*thread)->participant_contact_ids.empty()) {
      const std::string& participant = (*thread)->participant_contact_ids.front();
      if (!participant.empty()) {
        return participant;
      }
    }
    return envelope.sender_contact_id;
  }();

  // Refused only once the seq is classified, so a refused rotate consumes its seq.
  const Roe<void> rotate_checked = ValidateInboundPskRotate(envelope, message);

  // From here to its commit or refusal, the copy's turn in its timeline (one copy at a time, whichever worker).
  const std::unique_lock<std::mutex> turn = timeline_.Turn();
  const TimelineCopy copy{.thread_id = resolved_thread_id,
                          .session_epoch = envelope.session_epoch,
                          .sender_seq = envelope.sender_seq,
                          .message_id = envelope.message_id,
                          .sender = envelope.sender_contact_id,
                          .seq_owner = seq_owner,
                          .numbering = numbering,
                          .private_chat = envelope.route.channel == ThreadChannel::E2e};
  if (later_epoch_key && IsE2eThreadCompromised(store_, resolved_thread_id)) {
    // Marked or paused since the key was picked: a marked chat follows nobody.
    outcome.decision = IngestDecision::HardReject;
    return;
  }
  const std::optional<ThreadTimelineIngest::DirectStart> start =
      timeline_.DirectSyncState(copy, auto_create, device_copy, epoch_before);
  if (!start) {
    outcome.decision = IngestDecision::HardReject;
    return;
  }
  const uint32_t chat_target_epoch = start->chat_target_epoch;
  const IngestClassifierResult classified =
      timeline_.Classify(copy, start->sync_state, chat_target_epoch, authorized_older_backfill);
  outcome.decision = classified.decision;
  outcome.opened_gap = classified.opens_gap;

  auto apply_out_of_order = [&](IngestDecision decision_label) {
    if (!AppliesOutOfOrder(message)) {
      return;
    }
    ThreadMessage side = message;
    side.id = envelope.message_id;
    side.thread_id = resolved_thread_id;
    side.sender_contact_id = seq_owner;
    side.timestamp = envelope.timestamp;
    side.received_at = envelope.received_at_ms.value_or(0);
    side.delivery = MessageDelivery::Relayed;
    side.relay_visible = true;
    side.transport = transport;
    side.sender_seq = envelope.sender_seq;
    side.session_epoch = envelope.session_epoch;
    side.sender_device = RowDevice(numbering);
    ApplyOutOfOrderControls(side, envelope, decision_label, outcome);
  };

  if (classified.decision == IngestDecision::SilentDiscard || classified.decision == IngestDecision::BenignDuplicate) {
    if (classified.decision == IngestDecision::SilentDiscard) {
      log().info << "drop message_id=" << envelope.message_id
                 << " sender=" << pp::logging::LogId(envelope.sender_contact_id) << " epoch=" << envelope.session_epoch
                 << " seq=" << envelope.sender_seq << ": " << classified.reason;
    }
    // Out-of-order controls (a live session's keys and answers, membership) are idempotent — do not skip when
    // the classifier drops a resent seq/id.
    apply_out_of_order(classified.decision);
    return;
  }
  const bool strict_channel = envelope.route.channel == ThreadChannel::E2e;
  if (classified.decision == IngestDecision::SoftCompromised || classified.decision == IngestDecision::HardReject) {
    log().info << "refuse message_id=" << envelope.message_id
               << " sender=" << pp::logging::LogId(envelope.sender_contact_id) << " epoch=" << envelope.session_epoch
               << " seq=" << envelope.sender_seq << ": " << classified.reason;
    if (classified.decision == IngestDecision::SoftCompromised && strict_channel) {
      // Private e2e latches compromised until rotate/pause.
      timeline_.LatchCompromised(copy, classified);
      // Defense-in-depth: membership DMs still apply on a frozen private stream.
      if (AppliesOutOfOrder(message)) {
        ThreadMessage persisted = message;
        persisted.id = envelope.message_id;
        persisted.thread_id = resolved_thread_id;
        persisted.sender_contact_id = seq_owner;
        persisted.timestamp = envelope.timestamp;
        persisted.received_at = envelope.received_at_ms.value_or(0);
        persisted.delivery = MessageDelivery::Relayed;
        persisted.relay_visible = true;
        persisted.transport = transport;
        persisted.sender_seq = envelope.sender_seq;
        persisted.session_epoch = envelope.session_epoch;
        persisted.sender_device = RowDevice(numbering);
        if (auto membership = membership_.Apply(persisted, envelope.sender_contact_id, &outcome); !membership) {
          MarkReceiveFailure(outcome, envelope.sender_contact_id, InboundMembership::FailureOf(membership.error()),
                             membership.error().message, resolved_thread_id);
          return;
        }
        if (auto control = ApplyInboundControl(persisted, envelope, &outcome, resolved_thread_id); !control) {
          return;
        }
        MaybeSuppressInboxChrome(outcome, persisted);
        auto has_id = store_.HasMessageId(resolved_thread_id, envelope.message_id);
        if (has_id && !*has_id && store_.AppendMessage(persisted)) {
          outcome.persisted = true;
          outcome.persisted_message = persisted;
          outcome.thread_changed = true;
          outcome.thread_id = resolved_thread_id;
        } else if (has_id && *has_id) {
          outcome.thread_changed = true;
          outcome.thread_id = resolved_thread_id;
        }
      }
      outcome.decision = IngestDecision::SoftCompromised;
      return;
    }
    // e2e_public SoftCompromised: membership still applies out of order.
    if (classified.decision == IngestDecision::SoftCompromised) {
      apply_out_of_order(classified.decision);
    }
    return;
  }
  if (!classified.persist_message) {
    return;
  }
  if (!rotate_checked) {
    outcome.decision = IngestDecision::HardReject;
    MarkReceiveFailure(
        outcome, envelope.sender_contact_id,
        AppError::IsNewerFormat(rotate_checked.error()) ? ReceiveFailure::NeedsUpdate : ReceiveFailure::KeyUpdateFailed,
        rotate_checked.error().message, resolved_thread_id);
    timeline_.ConsumeRefusedSeq(copy, classified);
    return;
  }
  if (DropUnknownKind(message, copy, classified, outcome)) {
    return;
  }

  ThreadMessage persisted = message;
  persisted.id = envelope.message_id;
  persisted.thread_id = resolved_thread_id;
  persisted.sender_contact_id = seq_owner;
  persisted.timestamp = envelope.timestamp;
  persisted.received_at = envelope.received_at_ms.value_or(0);
  persisted.delivery = MessageDelivery::Relayed;
  persisted.relay_visible = true;
  persisted.transport = transport;
  persisted.sender_seq = envelope.sender_seq;
  persisted.session_epoch = envelope.session_epoch;
  persisted.sender_device = RowDevice(numbering);

  if (auto membership = membership_.Apply(persisted, envelope.sender_contact_id, &outcome); !membership) {
    outcome.decision = IngestDecision::HardReject;
    MarkReceiveFailure(outcome, envelope.sender_contact_id, InboundMembership::FailureOf(membership.error()),
                       membership.error().message, resolved_thread_id);
    timeline_.ConsumeRefusedSeq(copy, classified);
    return;
  }
  if (auto control = ApplyInboundControl(persisted, envelope, &outcome, resolved_thread_id); !control) {
    outcome.decision = IngestDecision::HardReject;
    timeline_.ConsumeRefusedSeq(copy, classified);
    return;
  }
  MaybeSuppressInboxChrome(outcome, persisted);

  IInboundRowSteps::Pass row_pass;
  const Roe<void> row_ready = row_steps_.BeforeAppend(persisted, row_pass);
  TakeRowNotes(row_pass, outcome);
  if (!row_ready) {
    outcome.decision = IngestDecision::HardReject;
    MarkReceiveFailure(outcome, envelope.sender_contact_id, ReceiveFailure::ReactionRejected, row_ready.error().message,
                       resolved_thread_id);
    timeline_.ConsumeRefusedSeq(copy, classified);
    return;
  }

  if (classified.decision == IngestDecision::AcceptEpochAdvance && !device_copy) {
    // The account-level pair moved on: the thread's epoch follows (a device pair's epoch is its session's,
    // moved by ReconcileE2ePublicSession).
    if (!timeline_.CommitEpochAdopt(copy, persisted, chat_target_epoch, classified)) {
      outcome.decision = IngestDecision::HardReject;
      return;
    }
    outcome.persisted = true;
    outcome.persisted_message = persisted;
    outcome.thread_changed = true;
    outcome.thread_id = resolved_thread_id;
    row_steps_.AfterAppend(persisted, row_pass);
    TakeRowNotes(row_pass, outcome);
    if (auto rotate = ApplyInboundPskRotate(resolved_thread_id, envelope, persisted); !rotate) {
      log().warning << "psk_rotate apply failed after persist: " << rotate.error().message;
    }
    return;
  }

  const Filed filed = timeline_.Commit(copy, persisted, classified, chat_target_epoch);
  if (filed == Filed::No) {
    outcome.decision = IngestDecision::HardReject;
    return;
  }
  outcome.persisted = true;
  outcome.in_place = filed == Filed::InPlace;
  outcome.persisted_message = persisted;
  outcome.thread_changed = true;
  outcome.thread_id = resolved_thread_id;
  row_steps_.AfterAppend(persisted, row_pass);
  TakeRowNotes(row_pass, outcome);
  if (auto rotate = ApplyInboundPskRotate(resolved_thread_id, envelope, persisted); !rotate) {
    log().warning << "psk_rotate apply failed after persist: " << rotate.error().message;
  }
}

void ThreadReceivePipeline::ProcessGroup(const RelayEnvelope& envelope, const std::string& local_account_id,
                                         const bool authorized_older_backfill, const MessageTransport transport,
                                         ThreadReceiveOutcome& outcome) {
  if (local_account_id.empty()) {
    outcome.decision = IngestDecision::HardReject;
    return;
  }
  // The same envelope bounds as the direct path: known version, bounded size.
  // MC001 6: each refusal below says why (those with a receive failure are logged where it is surfaced).
  const auto refuse = [&](const std::string_view why) {
    log().info << "group copy refused (" << why << ") from=" << pp::logging::LogId(envelope.sender_contact_id)
               << " message_id=" << envelope.message_id;
    outcome.decision = IngestDecision::HardReject;
  };
  if (envelope.envelope_version != kRelayEnvelopeVersion ||
      DumpJson(RelayEnvelopeToJson(envelope)).size() > kMaxRelayEnvelopeBytes) {
    refuse("unknown envelope version, or too large");
    return;
  }
  // The copy names its group only inside its ciphertext. Unread, it is refused from a blocked sender, or one in no
  // group with us; once read, the group it names must be one of those (below).
  if (SenderBlocked(envelope.sender_contact_id)) {
    sender_.NoteProof(envelope);
    refuse("sender blocked");
    return;
  }
  const std::vector<std::string> shared = membership_.GroupsSharedWith(envelope.sender_contact_id, local_account_id);
  if (shared.empty()) {
    refuse("sender in no group with us");
    return;
  }
  // Another device's copy in the shared mailbox; our own account's siblings do not write yet.
  if (WhoseCopy(envelope, local_keys_) == CopyTo::Sibling || envelope.sender_contact_id == local_account_id) {
    outcome.decision = IngestDecision::SilentDiscard;
    return;
  }
  const std::string numbering = CopyNumbering(envelope);

  DirectChatTarget inbound_target;
  inbound_target.peer_identity_kind = ContactIdKindToString(core::ContactIdKind::Account);
  inbound_target.peer_identity_value = envelope.sender_contact_id;
  inbound_target.channel = ThreadChannel::E2ePublic;

  auto verified = sender_.Verify(envelope, inbound_target);
  if (!verified) {
    outcome.decision = IngestDecision::HardReject;
    MarkReceiveFailure(outcome, envelope.sender_contact_id, ReceiveFailure::SignatureCheckFailed,
                       verified.error().message);
    return;
  }
  if (!*verified) {
    outcome.decision = IngestDecision::HardReject;
    MarkReceiveFailure(outcome, envelope.sender_contact_id, ReceiveFailure::BadSignature,
                       "Group envelope signature did not verify");
    return;
  }
  outcome.sender_verified = true;

  auto kem_private = CopyKemPrivateKey(envelope, local_keys_);
  if (!kem_private) {
    outcome.decision = IngestDecision::HardReject;
    MarkReceiveFailure(outcome, envelope.sender_contact_id, ReceiveFailure::MissingKey, kem_private.error().message);
    return;
  }

  const PeerSessionKey pair_key = CopyTargetKey(envelope, inbound_target, CryptoChannel::E2ePublic);
  AutoKeyRead read;
  auto decrypted = group_copies_.Read(envelope, local_account_id, pair_key, psk_store_, *kem_private, &read);
  // A newer copy or blob version, after a good verify: the group the stream id shows (a hint, unsigned, but only a
  // group both share) gets the "update to view" row, so the member's seq there is consumed.
  const std::optional<std::string> newer_in_group =
      !decrypted && AppError::IsNewerFormat(decrypted.error())
          ? InboundMembership::GroupOfStream(envelope, shared, local_account_id)
          : std::nullopt;
  if (!decrypted && !newer_in_group) {
    outcome.decision = IngestDecision::HardReject;
    std::optional<std::string> tid; // the chat to tell, when the stream id shows which group (a hint, unsigned)
    if (auto group_id = InboundMembership::GroupOfStream(envelope, shared, local_account_id)) {
      if (auto existing = store_.FindGroupThread(*group_id); existing && *existing) {
        tid = (**existing).id;
      }
    }
    MarkReceiveFailure(
        outcome, envelope.sender_contact_id,
        AppError::IsNewerFormat(decrypted.error()) ? ReceiveFailure::NeedsUpdate : ReceiveFailure::DecryptFailed,
        decrypted.error().message, tid);
    return;
  }
  const std::string group_id = decrypted ? std::move(decrypted->group_id) : *newer_in_group;
  // Right after reading it: both ends must be on this device's roster for the group it names — us (after leave /
  // dismiss / removal peers may still fan out), and the sender (a member, not blocked: checked above).
  if (std::find(shared.begin(), shared.end(), group_id) == shared.end()) {
    refuse("the group it names is not one we share, group_id=" + group_id);
    return;
  }
  ThreadMessage message;
  if (decrypted) {
    membership_.NoteCopyState(group_id, decrypted->state, envelope.sender_contact_id, outcome);
    // While our check of a restored group goes unanswered, a member's message shows it is online.
    if (auto metadata = group_roster_.LoadMetadata(group_id);
        metadata && *metadata && (*metadata)->sync_state == GroupSyncState::Checking &&
        util::NowUnixMs() - (*metadata)->sync_requested_at >= group_roster_sync::kCheckRetryMs) {
      outcome.restart_roster_check_group_id = group_id;
    }
    message = std::move(decrypted->message);
    // Signed by the member (checked above) and read: what that proves about the pair's session is kept, at the pair's
    // epoch, as for a 1:1 message — so the next copy, without the key_init, is read too.
    if (auto kept = ReconcileE2ePublicSession(psk_store_, pair_key, envelope.session_epoch, read,
                                              envelope.body.e2e.key_init_b64, envelope.timestamp, util::NowUnixMs());
        !kept) {
      log().warning << "group: pair session not updated: " << kept.error().message;
    }
  } else {
    message = UnreadablePlaceholder(decrypted.error());
  }
  if (message.content_type == ChatContentType::Unsupported) {
    MarkNeedsUpdate(outcome, envelope.sender_contact_id, UnreadableDetail(message));
  }
  if (controls_ && controls_->OnLane(message)) {
    log().info << "drop control-lane message sent in a group stream message_id=" << envelope.message_id;
    outcome.decision = IngestDecision::SilentDiscard;
    return;
  }

  auto thread = store_.FindGroupThread(group_id);
  if (!thread) {
    outcome.decision = IngestDecision::HardReject;
    MarkReceiveFailure(outcome, envelope.sender_contact_id, ReceiveFailure::ThreadLookupFailed, thread.error().message);
    return;
  }
  if (!*thread) {
    // Expected: dismissed/deleted locally while older group envelopes remain on relay/peers.
    refuse("no chat for its group here (dismissed or deleted), group_id=" + group_id);
    return;
  }
  const std::string resolved_thread_id = (**thread).id;

  auto has_message_id = store_.HasMessageId(resolved_thread_id, envelope.message_id);
  if (!has_message_id) {
    outcome.decision = IngestDecision::HardReject;
    MarkReceiveFailure(outcome, envelope.sender_contact_id, ReceiveFailure::StoreError, has_message_id.error().message,
                       resolved_thread_id);
    return;
  }
  if (*has_message_id) {
    outcome.decision = IngestDecision::BenignDuplicate;
    outcome.stored_thread_id = resolved_thread_id;
    outcome.stored_message_id = envelope.message_id;
    return;
  }

  const std::unique_lock<std::mutex> turn = timeline_.Turn(); // to its commit or refusal, as on the direct path
  const TimelineCopy copy{.thread_id = resolved_thread_id,
                          .session_epoch = envelope.session_epoch,
                          .sender_seq = envelope.sender_seq,
                          .message_id = envelope.message_id,
                          .sender = envelope.sender_contact_id,
                          .seq_owner = envelope.sender_contact_id,
                          .numbering = numbering};
  const IngestClassifierResult classified =
      timeline_.Classify(copy, timeline_.GroupSyncState(copy), envelope.session_epoch, authorized_older_backfill);
  outcome.decision = classified.decision;
  if (classified.decision == IngestDecision::SilentDiscard || classified.decision == IngestDecision::BenignDuplicate) {
    return;
  }
  if (classified.decision == IngestDecision::SoftCompromised || classified.decision == IngestDecision::HardReject) {
    // Compromised/reject from seq checks — silent here (banner / gap UX elsewhere).
    return;
  }
  if (!classified.persist_message) {
    return;
  }
  if (DropUnknownKind(message, copy, classified, outcome)) {
    return;
  }

  ThreadMessage persisted = message;
  persisted.id = envelope.message_id;
  persisted.thread_id = resolved_thread_id;
  persisted.sender_contact_id = envelope.sender_contact_id;
  persisted.timestamp = envelope.timestamp;
  persisted.received_at = envelope.received_at_ms.value_or(0);
  persisted.delivery = MessageDelivery::Relayed;
  persisted.relay_visible = true;
  persisted.transport = transport;
  persisted.sender_seq = envelope.sender_seq;
  persisted.session_epoch = envelope.session_epoch;
  persisted.sender_device = RowDevice(numbering);

  if (auto membership = membership_.Apply(persisted, envelope.sender_contact_id, &outcome); !membership) {
    outcome.decision = IngestDecision::HardReject;
    MarkReceiveFailure(outcome, envelope.sender_contact_id, InboundMembership::FailureOf(membership.error()),
                       membership.error().message, resolved_thread_id);
    timeline_.ConsumeRefusedSeq(copy, classified);
    return;
  }

  MaybeSuppressInboxChrome(outcome, persisted); // a family's quiet line (a live session's summary)
  IInboundRowSteps::Pass row_pass;
  const Roe<void> row_ready = row_steps_.BeforeAppend(persisted, row_pass);
  TakeRowNotes(row_pass, outcome);
  if (!row_ready) {
    outcome.decision = IngestDecision::HardReject;
    MarkReceiveFailure(outcome, envelope.sender_contact_id, ReceiveFailure::ReactionRejected, row_ready.error().message,
                       resolved_thread_id);
    timeline_.ConsumeRefusedSeq(copy, classified);
    return;
  }

  const Filed filed = timeline_.Commit(copy, persisted, classified, std::nullopt);
  if (filed == Filed::No) {
    outcome.decision = IngestDecision::HardReject;
    return;
  }
  outcome.persisted = true;
  outcome.in_place = filed == Filed::InPlace;
  outcome.persisted_message = persisted;
  outcome.thread_changed = true;
  outcome.thread_id = resolved_thread_id;
  row_steps_.AfterAppend(persisted, row_pass);
  TakeRowNotes(row_pass, outcome);
}

} // namespace pp::conversation

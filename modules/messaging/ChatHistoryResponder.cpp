#include "messaging/ChatHistoryResponder.h"
#include "delivery/PeerSessions.h"

#include "conversation/PeerDirectRequestChat.h"
#include "delivery/PeerRequestAuth.h"

#include "delivery/ChatPayloadCodec.h"
#include "delivery/types/ReactionTypes.h"

#include "core/crypto/CryptoUtil.h"
#include "delivery/E2eRelayPayloadCodec.h"
#include "delivery/EnvelopeSigner.h"
#include "delivery/types/MessagingJson.h"
#include "delivery/types/MessagingLimits.h"
#include "delivery/types/RelayStreamKey.h"
#include "delivery/RelayWirePayload.h"

#include <algorithm>
#include <limits>
#include <optional>
#include "messaging/types/Names.h"

namespace pp::messaging {

namespace {

Roe<RelayEnvelope> OutboundMessageToEnvelope(const ThreadMessage& message, const Thread& thread,
                                             const std::string& peer_account_id, const std::string& local_account_id,
                                             const std::string& local_device, IPeerSessionStore& psk_store,
                                             const ChatHistoryResponder::SignBytesFn& sign_bytes,
                                             const int64_t own_card_at) {
  if (!message.sender_seq || !message.session_epoch) {
    return Error("History row missing seq fields");
  }

  const std::string& sender_contact_id = local_account_id;
  const std::string peer_communicating_id =
      !thread.peer_identity_value.empty() ? thread.peer_identity_value : peer_account_id;

  std::optional<std::string> payload_b64;
  if (E2eRelayPayloadCodec::RequiresEncryption(thread.channel)) {
    const PeerSessionKey target_key = E2eRelayPayloadCodec::ChatTargetFromThread(DirectChatTargetOf(thread));
    auto master_psk_b64 = ResolveMasterPskForEpoch(psk_store, target_key, *message.session_epoch);
    if (!master_psk_b64 || !master_psk_b64->has_value()) {
      return Error("PSK not configured for history export");
    }
    auto master_psk = Base64Decode(**master_psk_b64);
    if (!master_psk) {
      return master_psk.error();
    }
    E2eEncryptParams params;
    params.text = message.text;
    params.channel = E2eRelayPayloadCodec::ChannelFromThread(thread.channel);
    params.peer_contact_id = peer_communicating_id;
    params.sender_contact_id = sender_contact_id;
    params.message_id = message.id;
    params.sender_seq = *message.sender_seq;
    params.session_epoch = *message.session_epoch;
    params.timestamp = message.timestamp;
    // Annotations (reactions, retracts) go out as what they are, so a missed "delete for everyone" can
    // still be repaired; other rows keep the text encoding.
    Roe<std::string> encrypted = Error("not encrypted");
    if (message.content_type == ChatContentType::Annotation) {
      auto row = ChatPayloadCodec::EncodeToRow(message);
      if (!row) {
        return row.error();
      }
      encrypted = E2eRelayPayloadCodec::EncryptChatPayloadBytes(params, *row, *master_psk);
    } else {
      encrypted = E2eRelayPayloadCodec::EncryptText(params, *master_psk);
    }
    if (!encrypted) {
      return encrypted.error();
    }
    payload_b64 = std::move(*encrypted);
  } else {
    if (message.content_type == ChatContentType::Annotation) {
      return Error("Annotation history is end-to-end only");
    }
    auto plaintext = RelayWirePayload::EncodePlaintextText(message.text);
    if (!plaintext) {
      return plaintext.error();
    }
    payload_b64 = std::move(*plaintext);
  }

  RelayEnvelope envelope;
  envelope.envelope_version = kRelayEnvelopeVersion;
  envelope.message_id = message.id;
  envelope.sender_contact_id = sender_contact_id;
  envelope.sender_device = local_device;
  envelope.route.kind = "direct";
  envelope.route.channel = thread.channel;
  RelayCopy copy; // served as the account copy it was numbered as (the thread's numbering)
  copy.session_epoch = *message.session_epoch;
  copy.sender_seq = *message.sender_seq;
  copy.payload_b64 = *payload_b64;
  envelope = WithSingleRelayCopy(std::move(envelope), std::move(copy));
  envelope.order_key = envelope.sender_seq;
  envelope.stream_key =
      BuildCanonicalRelayStreamKey(local_account_id, peer_account_id, thread.channel, *message.session_epoch);
  envelope.recipient_account_id = peer_account_id;
  envelope.timestamp = message.timestamp;
  if (own_card_at > 0) {
    envelope.body.e2e.sender_card_at = own_card_at;
  }

  if (!sign_bytes) {
    return Error("History responder missing sign callback");
  }
  if (auto signed_envelope = EnvelopeSigner::Sign(envelope, sign_bytes); !signed_envelope) {
    return signed_envelope.error();
  }
  return envelope;
}

/** The rows `query` asks for, as many, without the messages that did not go out: failed, or still waiting to. */
Roe<std::vector<ThreadMessage>> SentRows(const IThreadStore& store, const std::string& thread_id, SeqRangeQuery query) {
  const size_t wanted = query.limit;
  std::vector<ThreadMessage> sent;
  while (true) {
    auto rows = store.GetMessagesBySeqRange(thread_id, query);
    if (!rows) {
      return rows.error();
    }
    for (ThreadMessage& row : *rows) {
      if (row.delivery != MessageDelivery::Failed && row.delivery != MessageDelivery::Pending && sent.size() < wanted) {
        sent.push_back(std::move(row));
      }
    }
    if (rows->size() < query.limit || sent.size() >= wanted) {
      return sent;
    }
    const uint64_t last = rows->back().sender_seq.value_or(0);
    if (query.ascending) {
      query.min_sender_seq = last + 1;
    } else if (last > 1) {
      query.max_sender_seq = last - 1;
    } else {
      return sent;
    }
  }
}

} // namespace

Roe<ChatHistoryResponse> ChatHistoryResponder::Serve(IThreadStore& store, IPeerSessionStore& psk_store,
                                                     const ChatHistoryRequest& request,
                                                     const std::string& local_account_id,
                                                     const std::string& local_device, const SignBytesFn& sign_bytes,
                                                     const int64_t own_card_at, const std::string& remote_peer_id,
                                                     IPeerSigningKeyResolver& signing_keys, const int64_t now_ms,
                                                     const size_t max_page_bytes) {
  if (local_account_id.empty()) {
    return Error("Local account identity missing");
  }
  if (request.peer_identity_value != local_account_id) {
    return Error("History request targets a different peer stream");
  }
  if (request.requester_identity_value.empty()) {
    return Error("History request missing requester identity");
  }
  // The requester is who signed the request, on the link it signed for — not who the body names.
  if (auto authorized = PeerRequestAuth::Verify(request, remote_peer_id, now_ms, signing_keys); !authorized) {
    return authorized.error();
  }

  // The signer's chat with us, as the conversation finds it.
  auto thread = PeerDirectRequestChat::RequesterDirectThread(store, request.requester_account_id, request.channel);
  if (!thread) {
    return thread.error();
  }

  size_t limit = request.limit == 0 ? kDefaultTailSyncLimit : request.limit;
  limit = std::min(limit, kMaxPollBatchMessages);

  SeqRangeQuery query;
  query.session_epoch = request.session_epoch;
  query.seq_owner_contact_id = kLocalSelfContactId;
  query.min_sender_seq = request.min_sender_seq;
  query.max_sender_seq = request.max_sender_seq;
  query.limit = limit + 1;
  // In a private chat what follows a number goes out from that number on, whatever order is asked: its requester takes
  // numbers in turn. Else the order asked.
  const bool follows_a_number =
      request.channel == ThreadChannel::E2e && request.min_sender_seq && !request.max_sender_seq;
  query.ascending = request.order != "desc" || follows_a_number;

  auto rows = request.channel == ThreadChannel::E2e ? SentRows(store, thread->id, query)
                                                    : store.GetMessagesBySeqRange(thread->id, query);
  if (!rows) {
    return rows.error();
  }

  ChatHistoryResponse response;
  response.peer_identity_kind = request.peer_identity_kind;
  response.peer_identity_value = request.peer_identity_value;
  response.channel = request.channel;
  response.session_epoch = request.session_epoch;

  if (rows->size() > limit) {
    response.has_more = true;
    rows->resize(limit);
  }

  // What the page has as it is sent: its own fields, the cursor's numbers at their longest, then each message.
  constexpr size_t kCursorBytes = 2 * std::numeric_limits<uint64_t>::digits10 + 2;
  size_t page_bytes = DumpJson(ChatHistoryResponseToJson(response)).size() + kCursorBytes;
  for (const ThreadMessage& message : *rows) {
    // A message deleted here is never served again. Its seq is still filled, with a retract aimed at
    // itself: the requester's gap closes (an empty answer would not, with later seqs stored) and it shows
    // "This message was deleted" there.
    ThreadMessage served = message;
    if (message.content_type == ChatContentType::Deleted) {
      served.content_type = ChatContentType::Annotation;
      served.text.clear();
      served.target_message_id = message.id;
      served.payload_json = BuildReactionPayloadJson(kAnnotationTypeRetract, message.id, "");
    }
    // Addressed to the signer (verified above), never to the body's requester_identity_value, which nothing binds.
    auto envelope = OutboundMessageToEnvelope(served, *thread, request.requester_account_id, local_account_id,
                                              local_device, psk_store, sign_bytes, own_card_at);
    if (!envelope) {
      if (served.content_type == ChatContentType::Annotation) {
        continue; // not servable on this channel: the requester closes the seq as empty
      }
      return envelope.error();
    }
    const size_t message_bytes = DumpJson(RelayEnvelopeToJson(*envelope)).size() + 1; // the comma before it
    if (!response.messages.empty() && page_bytes + message_bytes > max_page_bytes) {
      response.has_more = true;
      break;
    }
    page_bytes += message_bytes;
    response.messages.push_back(std::move(*envelope));
  }

  if (!response.messages.empty()) {
    if (query.ascending) {
      response.cursor.next_min_sender_seq = response.messages.back().sender_seq + 1;
    } else {
      if (response.messages.back().sender_seq > 0) {
        response.cursor.next_max_sender_seq = response.messages.back().sender_seq - 1;
      }
    }
  }
  if (!query.ascending && !request.max_sender_seq) {
    std::ranges::reverse(response.messages); // the newest page: its rows oldest first, so that the first starts a run
  }

  return response;
}

} // namespace pp::messaging

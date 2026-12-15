#pragma once

#include "delivery/types/ChatActionTypes.h"
#include "delivery/types/ChatPayloadTypes.h"
#include "delivery/types/ThreadChannel.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include "delivery/types/Names.h"

// The records delivery carries: a message row, keyed by its thread's local id, which delivery numbers, seals, sends and
// marks; its delivery state and transport; and a direct chat's target, the peer and the channel its session is under.
// The thread itself is the conversation's (common/thread/ThreadRecordTypes.h).

namespace pp::delivery {

inline constexpr const char* kLocalSelfContactId = "local:self";

enum class MessageDelivery { Local, Pending, Relayed, Failed };

/** How a message reached this device. */
enum class MessageTransport { Local, Relay, Direct };

struct DirectChatTarget {
  std::string peer_identity_kind;
  std::string peer_identity_value;
  ThreadChannel channel = ThreadChannel::E2e;

  bool operator==(const DirectChatTarget& other) const {
    return peer_identity_kind == other.peer_identity_kind && peer_identity_value == other.peer_identity_value &&
           channel == other.channel;
  }
};

struct ThreadMessage {
  std::string id;
  std::string thread_id;
  std::string sender_contact_id;
  int64_t display_order = 0;
  ChatContentType content_type = ChatContentType::Text;
  std::string text;
  /** Denormalized JSON tail for rich payload types (post-v4). */
  std::string payload_json;
  std::optional<std::string> target_message_id;
  std::optional<std::string> generation;
  std::optional<std::string> seq_owner_contact_id;
  /**
   * The sending device's PeerId, for a message a peer's device numbered in its device pair with us:
   * the numbering (seq, epoch) is that device's, apart from its siblings'.
   */
  std::optional<std::string> sender_device;
  std::optional<std::string> ai_invoke_mode;
  std::optional<std::string> content_rml;
  std::vector<TranscriptChatAction> chat_actions;
  /**
   * JSON snapshot of working-set panel candidates for this assistant reply
   * (`WorkingSetCandidatesToJson`). Empty when the reply has no panel artifact.
   */
  std::optional<std::string> working_set_json;
  /**
   * The image sent with this AI question, as JSON `{content_hash (hex), mime, width, height}`
   * (`AiImageRef` in lib/messaging/AiImageRef.h). The bytes live in the private CAS like a chat attachment;
   * the thread text keeps only the "[Image] " marker. Local AI threads only, never on the wire.
   */
  std::optional<std::string> ai_image_json;
  int64_t timestamp = 0;
  MessageDelivery delivery = MessageDelivery::Local;
  bool relay_visible = true;
  std::optional<MessageTransport> transport;
  /**
   * The relays that carried the message, each once (IMessageRows::AddMessageRelay): for a message of ours, every relay
   * that accepted a copy of it, a node relay's background copy included once it is accepted; for one we received, every
   * relay inbox it was read from. Keys as the relay stores keep them: an https relay's RelayOriginKey, a relay reached
   * over Amp (ours or another account's) its NodeRelayKey (`node-relay:<hex>`). Empty: none known (sent or received
   * directly, a local row, a row older than the field). The product says what a key is to the person (their own node,
   * a contact's).
   */
  std::vector<std::string> relays;
  std::optional<uint64_t> sender_seq;
  std::optional<uint32_t> session_epoch;
};

} // namespace pp::delivery

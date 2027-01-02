#pragma once

#include "common/ExtArea.h"
#include "delivery/types/RelayEnvelope.h"
#include "delivery/types/ThreadChannel.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

struct ChatHistoryCursor {
  std::optional<uint64_t> next_min_sender_seq;
  std::optional<uint64_t> next_max_sender_seq;
};

struct ChatHistoryRequest {
  std::string requester_identity_kind;
  std::string requester_identity_value;
  std::string peer_identity_kind;
  std::string peer_identity_value;
  ThreadChannel channel = ThreadChannel::E2e;
  uint32_t session_epoch = 1;
  std::optional<uint64_t> min_sender_seq;
  std::optional<uint64_t> max_sender_seq;
  size_t limit = 50;
  std::string order = "asc";
  /**
   * Peer-direct (Amp) requests only: who asks, from which device link, when — signed with the requester's account key
   * (PeerRequestAuth v2). The responder serves the account's thread only when the signature verifies and
   * requester_peer_id is the authenticated link's peer.
   */
  std::string requester_account_id;
  std::string requester_peer_id;
  int64_t timestamp_ms = 0;
  /** The typed signature, base64. */
  std::string signature;
  /** `auth_version`, read before anything else (missing: none sent); PeerRequestAuth::Sign sets it. */
  std::optional<int64_t> auth_version;
  /** The signed extension area (`ext_b64`): empty at release 1, kept as received. */
  pp::ExtArea ext;
  /** Set when `ext_b64` did not read (why): refused as malformed, after the version (PeerRequestAuth::Verify). */
  std::string ext_error;

  bool operator==(const ChatHistoryRequest&) const = default;
};

struct ChatHistoryResponse {
  std::string peer_identity_kind;
  std::string peer_identity_value;
  ThreadChannel channel = ThreadChannel::E2e;
  uint32_t session_epoch = 1;
  std::vector<RelayEnvelope> messages;
  bool has_more = false;
  ChatHistoryCursor cursor;
  /**
   * Said by who carried the answer here, never by the answer (not on the wire): the PeerId of the device at the other
   * end of the link it came over. Empty: a relay's answer, or a carrier that does not say.
   */
  std::string answered_by;
  /** Said by who read the answer (not on the wire): it had messages that did not read, which `messages` leaves out. */
  bool left_out = false;
};

} // namespace pp::delivery

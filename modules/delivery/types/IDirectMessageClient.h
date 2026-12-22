#pragma once

#include "delivery/types/RelayEnvelope.h"
#include "common/CodedFailure.h"
#include "common/Error.h"
#include "delivery/types/Lane.h"
#include "delivery/types/Names.h"

#include "core/types/ProtocolIds.h"

#include <cstdint>
#include <functional>
#include <string>

namespace pp::delivery {

// The wire ids (kRpcChatProtocolId, kRpcHistoryProtocolId, …) are common/ProtocolIds.h's.
inline constexpr const char* kDirectChatProtocolId = kRpcChatProtocolId;
/** Peer-direct history — `/pp/rpc/history/1.0.0` (rpc kind; own OPEN). */
inline constexpr const char* kChatHistoryProtocolId = kRpcHistoryProtocolId;

/** Why a direct send did not go through. */
enum class DirectSendErr : int32_t {
  Ok = 0,
  /** Direct messaging (the mesh) is not running. */
  NotStarted,
  /** No usable address for the peer. */
  NoAddress,
  /** The last dial to the peer failed recently. */
  DialInBackoff,
  /** Too many dials or links. */
  DialBusy,
  /** The peer did not answer a dial. */
  NoAnswer,
  /** The handshake failed. */
  Refused,
  /** The OS could not send. */
  TransportFailed,
  /** Reached the peer, but the chat channel did not open. */
  ChannelFailed,
  /** Sent, but the peer did not acknowledge it in time. */
  NotConfirmed,
  /** The peer answered in another wire version (the link's VersionMismatch): its app or this one needs an update. */
  VersionMismatch,
  Generic,
};
using DirectSendFailure = CodedFailure<DirectSendErr>;
using DirectSendRoe = CodedRoe<void, DirectSendErr>;

/** Direct push of RelayEnvelope over the peer mesh (Amp ChannelSession). */
class IDirectMessageClient {
public:
  /** A chat's envelopes and receipts take the messages lane. */
  static constexpr Lane kLane = Lane::Messages;

  using InboundHandler = std::function<void(RelayEnvelope envelope)>;

  virtual ~IDirectMessageClient() = default;
  virtual bool IsPeerReachable(const std::string& peer_identity_value) const = 0;
  /**
   * A link to `peer_key` is up now (that device gets its copy over it, the others share the relay); an account: to any
   * of its devices.
   */
  virtual bool IsPeerConnected(const std::string& peer_key) const { return false; }
  /** Send `envelope`; `on_done` runs once, with the peer's ack or why the send failed. */
  virtual void SendEnvelopeAsync(const std::string& peer_account_id, const RelayEnvelope& envelope,
                                 std::function<void(DirectSendRoe)> on_done) = 0;
};

} // namespace pp::delivery

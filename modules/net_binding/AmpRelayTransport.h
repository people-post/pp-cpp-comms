#pragma once

#include "core/net/RelayLink.h"
#include "core/net/RelayTransport.h"
#include "core/types/ProtocolIds.h"
#include "delivery/IRelayLinks.h"
#include "peer_rpc/PeerPort.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <mutex>
#include <string>
#include <vector>
#include "net_binding/types/Names.h"

namespace pp::net_binding {

/** One relay message at most (AMP.md § Limits: Amp's control-class channel limit). */
inline constexpr size_t kMaxRelayAmpMessageBytes = 256 * 1024;

/** A relay call's channel: one request, its answer awaited 8 s (AMP.md § Limits), then closed. */
pp::amp::ChannelPolicy RelayCallPolicy();

/**
 * A relay's answer frame (`{status, code?, body}`, AMP.md § Frames) as the transport hands it up: its status, and its
 * body with the refusal's `code` in it, as over HTTPS. Not a frame of that shape (a `{op}` frame, no status): refused.
 */
Roe<RelayAnswer> ReadRelayAmpAnswer(const std::string& frame);

/**
 * Relay calls over Amp: each call one channel to the relay's PeerId on `/pp/rpc/relay/1.0.0`, `{op, body}` out, and
 * the first frame back its answer (ReadRelayAmpAnswer); then the channel closes. The answer is awaited 8 s (AMP.md
 * § Limits); a request over 256 KiB is refused before it goes (final, as an HTTP 4xx).
 *
 * The relay is opened at its PeerId as a service (PeerReach::Service: dial, punch, relay circuit, no disclosure gate
 * — a relay's operator sees addresses), at its address hints, registered on the first call: multiaddrs, each ending in
 * `/p2p/<the relay's PeerId>` (one without it gets it; one naming another PeerId is dropped). Amp authenticates the
 * PeerId it dials; the relay's certificate must certify it (AmpRelayIdentity) before calls are signed for it.
 *
 * Call blocks until the answer: a worker thread, never the io lane. Errors: no answer is Err::Network Unreachable (no
 * link, no channel) or Timeout.
 */
class AmpRelayTransport : public IRelayLink {
public:
  /** The relay protocol's port (RelayCallPolicy; several transports may share one). */
  AmpRelayTransport(std::shared_ptr<PeerPort> port, std::string relay_peer_id, std::vector<std::string> hints);
  Roe<RelayAnswer> Call(std::string_view op, const Object& body) override;

  /** The relay's PeerId: the link key, and the audience its certificate must certify. */
  const std::string& RelayPeerId() const { return relay_peer_id_; }
  /** The hints as dialled: each ending in the relay's `/p2p/` PeerId; others dropped. */
  const std::vector<std::string>& Hints() const { return hints_; }
  /**
   * The mesh is going (its port with it): every call from now on is refused (Unreachable) without touching the port.
   * A call already under way ends on its own deadline. Any thread.
   */
  void Detach() override { detached_.store(true, std::memory_order_release); }
  /** How long a call waits for its answer (8 s; tests shorten it). */
  void SetAnswerTimeoutForTest(std::chrono::milliseconds timeout) { answer_timeout_ = timeout; }

private:
  /** Registers the hints with the node once (none: what the node knows of the PeerId already). */
  void RegisterHintsOnce();

  std::shared_ptr<PeerPort> port_;
  std::string relay_peer_id_;
  std::vector<std::string> hints_;
  std::chrono::milliseconds answer_timeout_{8000};
  std::atomic<bool> detached_{false};
  std::once_flag hints_registered_;
};

} // namespace pp::net_binding

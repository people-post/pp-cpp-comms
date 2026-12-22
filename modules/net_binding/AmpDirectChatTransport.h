#pragma once

#include "peer_rpc/PeerPort.h"
#include "delivery/types/MessageRecordTypes.h"
#include "core/net/OrgBackendClients.h"
#include "delivery/types/IDirectMessageClient.h"

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include "net_binding/types/Names.h"

namespace pp::net_binding {

/**
 * `/pp/rpc/chat/1.0.0` over a port of the mesh (PeerPort: MeshPort in an app): one envelope out and an ack back per
 * channel. The single entry when MeshHost Amp is attached. Sends are asynchronous (SendEnvelopeAsync).
 *
 * A send to a key — an Account ID, or a device's PeerId — opens to one PeerId it names (PeerTargets: a device with a
 * link up first, else one this node may dial), reached as the targets say: the mesh's full reach (dial, punch, relay
 * circuit), or only a link already up for a peer outside the address-disclosure audience.
 *
 * Held like the other transports on a node (PeerTransports' rules): a call holds it shared to its end, a long-lived
 * holder keeps it weakly. Stop makes it an empty shell: it lets go of its port and targets, serves nothing, and every
 * call answers at once on the caller's thread ("detached"), so one held across a detach is safe on any thread.
 */
class AmpDirectChatTransport : public IDirectMessageClient {
public:
  /** A peer's envelope, with the PeerId of the link it came over (authenticated by the link). */
  using InboundHandler = std::function<void(RelayEnvelope envelope, std::string from_peer_id)>;
  using WorkerPost = std::function<void(std::function<void()>)>;

  /** On `port` (the chat protocol's; the transport holds it until Stop). Null: every send is NotStarted. */
  explicit AmpDirectChatTransport(std::shared_ptr<PeerPort> port, WorkerPost post_worker = {});
  ~AmpDirectChatTransport() override;

  AmpDirectChatTransport(const AmpDirectChatTransport&) = delete;
  AmpDirectChatTransport& operator=(const AmpDirectChatTransport&) = delete;

  void Start();
  /** Serving stops and the port and targets go: an empty shell from here on (idempotent; any thread). */
  void Stop();

  void SetInboundHandler(InboundHandler handler);
  /** Who a key names and how each may be reached (set before Start; none: the key is the PeerId, reached fully). */
  void SetTargets(PeerTargets targets);
  /** The PeerId a send to `key` opens to now (PeerTargets::Pick); "" when none. */
  std::string ReachableKey(const std::string& key) const;

  bool IsPeerReachable(const std::string& peer_identity_value) const override;
  bool IsPeerConnected(const std::string& peer_key) const override;
  void SendEnvelopeAsync(const std::string& peer_account_id, const RelayEnvelope& envelope,
                         std::function<void(DirectSendRoe)> on_done) override;

  /** The wire (kept as released peers see it): what the port opens with, and what a peer's channel is bound with. */
  static pp::amp::ChannelPolicy OpenPolicy();
  static pp::amp::ChannelPolicy InboundPolicy();
  /** Opening the chat channel failed: our code, the open's chain in `message`. */
  static DirectSendFailure WrapOpenFailure(const pp::amp::PortOpenFailure& open);

private:
  enum class Phase { Built, Started, Stopped };
  /** What a call reads: copied under wire_mutex_ when it begins, so a Stop meanwhile cannot pull it away. */
  struct Wire {
    Phase phase = Phase::Built;
    std::shared_ptr<PeerPort> port;
    PeerTargets targets;
  };
  Wire CopyWire() const;

  struct Impl;
  std::shared_ptr<Impl> impl_;
  WorkerPost post_worker_;
  mutable std::mutex wire_mutex_;
  Phase phase_ = Phase::Built;     // wire_mutex_
  std::shared_ptr<PeerPort> port_; // wire_mutex_
  PeerTargets targets_;            // wire_mutex_
};

} // namespace pp::net_binding

#include "net_binding/deprecated/AmpDirectChatTransport.h" // the old names, one release

#pragma once

#include "core/people/AccountCardRequest.h"
#include "delivery/IAccountCardExchange.h"
#include "peer_rpc/PeerPort.h"

#include "common/Error.h"

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include "net_binding/types/Names.h"

namespace pp::net_binding {

/**
 * `/pp/account-card/1.0.0`: one get_card request, one reply, per channel, on a port of the mesh (PeerPort). Serves this
 * account's card through `Answer` (the policy is the caller's: who may have it), and asks another device for its
 * account's card — reached as the targets say (the disclosure gate: a device outside the audience only over a link
 * already up). Codecs and checks stay Amp-free.
 *
 * Held like the other transports on a node (PeerTransports' rules): a call holds it shared to its end, a long-lived
 * holder keeps it weakly. Stop makes it an empty shell: it lets go of its port and targets, serves nothing, and every
 * fetch answers at once ("detached"), so one held across a detach is safe on any thread.
 */
class AmpAccountCardTransport : public IAccountCardExchange {
public:
  using WorkerPost = std::function<void(std::function<void()>)>;

  /** On `port` (the card protocol's). Null: every fetch fails. */
  AmpAccountCardTransport(std::shared_ptr<PeerPort> port, WorkerPost post_worker);
  ~AmpAccountCardTransport() override;

  AmpAccountCardTransport(const AmpAccountCardTransport&) = delete;
  AmpAccountCardTransport& operator=(const AmpAccountCardTransport&) = delete;

  void Start();
  /** Serving stops and the port and targets go: an empty shell from here on (idempotent; any thread). */
  void Stop();
  void SetAnswer(Answer answer) override;
  /** How a device is reached (set before Start; none: only over a link that is up). */
  void SetTargets(PeerTargets targets);

  /** The wire (kept as released peers see it): what the port opens with, and what a peer's channel is bound with. */
  static pp::amp::ChannelPolicy OpenPolicy();
  static pp::amp::ChannelPolicy InboundPolicy();
  /**
   * Ask device `peer_id` for a card; `on_done` once, on a worker thread (none given: the io lane, or whoever stops the
   * node), and with a failure when the node stops under it. It opens over a link that is up, or to an address of the
   * device's own (PeerTargets::HasWay); with neither it fails and dials nothing: the caller reaches the device first
   * (AccountCardService).
   */
  void FetchAsync(const std::string& peer_id, const AccountCardRequest& request,
                  std::function<void(Roe<AccountCardReply>)> on_done) override;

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
  mutable std::mutex wire_mutex_;
  Phase phase_ = Phase::Built;     // wire_mutex_
  std::shared_ptr<PeerPort> port_; // wire_mutex_
  PeerTargets targets_;            // wire_mutex_
};

} // namespace pp::net_binding

#pragma once

#include "core/people/AccountCardRequest.h"
#include "delivery/PeerPort.h"

#include "common/Error.h"

#include <functional>
#include <memory>
#include <string>
#include "delivery/types/Names.h"

namespace pp::delivery {

/**
 * `/pp/account-card/1.0.0` (docs/contracts/ACCOUNT_CARD.md#card-exchange-over-amp): one get_card request,
 * one reply, per channel, on a port of the mesh (PeerPort). Serves this account's card through `Answer` (the policy is
 * the caller's: who may have it), and asks another device for its account's card — reached as the targets say (the
 * disclosure gate: a device outside the audience only over a link already up). Codecs and checks stay Amp-free.
 */
class AmpAccountCardTransport {
public:
  using WorkerPost = std::function<void(std::function<void()>)>;
  /** What to answer `request` from the device `remote_peer_id` (the link's authenticated PeerId). Worker thread. */
  using Answer = std::function<AccountCardReply(const AccountCardRequest& request, const std::string& remote_peer_id)>;

  /** On `port` (the card protocol's). Null: every fetch fails. */
  AmpAccountCardTransport(std::shared_ptr<PeerPort> port, WorkerPost post_worker);
  ~AmpAccountCardTransport();

  AmpAccountCardTransport(const AmpAccountCardTransport&) = delete;
  AmpAccountCardTransport& operator=(const AmpAccountCardTransport&) = delete;

  void Start();
  void Stop();
  void SetAnswer(Answer answer);
  /** How a device is reached (set before Start; none: fully). */
  void SetTargets(PeerTargets targets);

  /** The wire (kept as released peers see it): what the port opens with, and what a peer's channel is bound with. */
  static pp::amp::ChannelPolicy OpenPolicy();
  static pp::amp::ChannelPolicy InboundPolicy();
  /** Ask device `peer_id` for a card; `on_done` once, on a worker thread (none given: the io lane). */
  void FetchAsync(const std::string& peer_id, const AccountCardRequest& request,
                  std::function<void(Roe<AccountCardReply>)> on_done);

private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
  std::shared_ptr<PeerPort> port_;
  PeerTargets targets_;
  bool started_ = false;
};

} // namespace pp::delivery

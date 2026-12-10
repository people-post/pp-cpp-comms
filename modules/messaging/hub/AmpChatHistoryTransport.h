#pragma once

#include "delivery/RelayClients.h"
#include "core/people/PeerSigningKeyStore.h"
#include "delivery/types/IPeerSessionStore.h"
#include "conversation/types/IThreadStore.h"
#include "conversation/types/ThreadTypes.h"
#include "delivery/PeerPort.h"
#include "core/net/OrgBackendClients.h"
#include "core/people/IdentityStore.h"

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include "messaging/types/Names.h"

namespace pp::messaging {

/**
 * D060 peer-direct history on `/pp/rpc/history/1.0.0` — product path when Amp is attached ([A020]): one request and
 * its page per channel, on a port of the mesh (delivery::PeerPort), opened to the PeerId the request's peer names
 * (PeerTargets) and reached as they say.
 */
class AmpChatHistoryTransport : public IChatHistoryPeerClient {
public:
  using WorkerPost = std::function<void(std::function<void()>)>;

  /** On `port` (the history protocol's, ControlJsonChannelPolicy). Null: every fetch fails. */
  AmpChatHistoryTransport(std::shared_ptr<delivery::PeerPort> port, IThreadStore& store, IdentityStore& identity,
                          IPeerSessionStore& psk_store, IPeerSigningKeyResolver& signing_keys,
                          WorkerPost post_worker = {});
  /** Tests whose mesh does not run on the identity's device key: the PeerId requests are signed for. */
  void SetLocalPeerIdForTest(std::string peer_id) { local_peer_id_override_ = std::move(peer_id); }
  ~AmpChatHistoryTransport() override;

  AmpChatHistoryTransport(const AmpChatHistoryTransport&) = delete;
  AmpChatHistoryTransport& operator=(const AmpChatHistoryTransport&) = delete;

  /** Who a request's peer names and how each may be reached (set before Start; none: the key is the PeerId). */
  void SetTargets(delivery::PeerTargets targets);
  void Start();
  void Stop();

  /** The wire (kept as released peers see it): what the port opens with, and what a peer's channel is bound with. */
  static pp::amp::ChannelPolicy OpenPolicy();
  static pp::amp::ChannelPolicy InboundPolicy();

  bool IsPeerReachable(const std::string& peer_identity_value) const override;
  Roe<ChatHistoryResponse> FetchChatHistory(const ChatHistoryRequest& request) override;
  void FetchChatHistoryAsync(const ChatHistoryRequest& request,
                             std::function<void(Roe<ChatHistoryResponse>)> on_done) override;

private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
  std::shared_ptr<delivery::PeerPort> port_;
  WorkerPost post_worker_;
  delivery::PeerTargets targets_;
  bool started_ = false;
  std::string local_peer_id_override_;
};

} // namespace pp::messaging

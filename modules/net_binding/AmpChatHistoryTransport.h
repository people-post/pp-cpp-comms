#pragma once

#include "delivery/RelayClients.h"
#include "core/people/PeerSigningKeyStore.h"
#include "delivery/types/IPeerSessionStore.h"
#include "conversation/types/IThreadStore.h"
#include "conversation/types/ThreadTypes.h"
#include "peer_rpc/PeerPort.h"
#include "core/net/OrgBackendClients.h"
#include "core/people/IdentityStore.h"

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include "net_binding/types/Names.h"

namespace pp::net_binding {

/**
 * Peer-direct history on `/pp/rpc/history/1.0.0` — the path when Amp is attached: one request and its page per
 * channel, on a port of the mesh (peer_rpc::PeerPort), opened to the PeerId the request's peer names (PeerTargets) and
 * reached as they say.
 *
 * Shared (PeerTransports hands it out as a std::shared_ptr; a sync that started with it may hold it past a detach).
 * Stop makes it an empty shell for good: it lets go of its port and targets, and every call after it answers at once
 * that the transport is detached, touching nothing. Its destructor runs on whichever thread lets go of it last: after
 * Stop it needs neither the node nor the owner's thread. Start, Stop and SetTargets on the owner's thread; the calls
 * from any thread.
 */
class AmpChatHistoryTransport : public IChatHistoryPeerClient {
public:
  using WorkerPost = std::function<void(std::function<void()>)>;

  /** On `port` (the history protocol's, ControlJsonChannelPolicy). Null: every fetch fails. */
  AmpChatHistoryTransport(std::shared_ptr<peer_rpc::PeerPort> port, IThreadStore& store, IdentityStore& identity,
                          IPeerSessionStore& psk_store, IPeerSigningKeyResolver& signing_keys,
                          WorkerPost post_worker = {});
  /** Tests whose mesh does not run on the identity's device key: the PeerId requests are signed for. */
  void SetLocalPeerIdForTest(std::string peer_id) { local_peer_id_override_ = std::move(peer_id); }
  ~AmpChatHistoryTransport() override;

  AmpChatHistoryTransport(const AmpChatHistoryTransport&) = delete;
  AmpChatHistoryTransport& operator=(const AmpChatHistoryTransport&) = delete;

  /** Who a request's peer names and how each may be reached (set before Start; none: the key is the PeerId). */
  void SetTargets(peer_rpc::PeerTargets targets);
  /**
   * The `issued_at` of our newest account card, which the envelopes we serve name (asked on the worker that serves; set before
   * Start; none: they name none).
   */
  void SetOwnCardAt(std::function<int64_t()> own_card_at);
  void Start();
  /** The empty shell (above): serving stops, the port and the targets go. Final (a later Start does nothing). */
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
  enum class Phase { Built, Started, Stopped };
  /** What a call opens with: copied under wire_mutex_ when it begins, so a Stop meanwhile cannot pull it away. */
  struct Wire {
    Phase phase = Phase::Built;
    std::shared_ptr<peer_rpc::PeerPort> port; // none once stopped
    peer_rpc::PeerTargets targets;
  };
  Wire CopyWire() const;

  std::shared_ptr<Impl> impl_;
  WorkerPost post_worker_;
  std::string local_peer_id_override_;
  mutable std::mutex wire_mutex_;
  Phase phase_ = Phase::Built;               // wire_mutex_
  std::shared_ptr<peer_rpc::PeerPort> port_; // wire_mutex_
  peer_rpc::PeerTargets targets_;            // wire_mutex_
};

} // namespace pp::net_binding

#pragma once

#include "content/CasStore.h"
#include "delivery/RelayClients.h"
#include "core/crypto/CryptoTypes.h"
#include "conversation/types/IThreadStore.h"
#include "conversation/types/ThreadTypes.h"
#include "delivery/PeerPort.h"
#include "core/net/OrgBackendClients.h"
#include "core/people/PeerSigningKeyStore.h"
#include "core/people/IdentityStore.h"

#include "common/Error.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <chrono>
#include "messaging/types/Names.h"

namespace pp::messaging {

/**
 * `/pp/blob/1.0.0` over a port of the mesh (delivery::PeerPort; [A020] single entry when Amp is attached): a fetch or
 * a push per channel, opened to the PeerId the request's peer names (PeerTargets) and reached as they say — the
 * mesh's full reach, or a link already up for a peer outside the address-disclosure audience.
 */
class AmpChatBlobTransport : public IChatBlobPeerService {
public:
  using WorkerPost = std::function<void(std::function<void()>)>;

  /** On `port` (the blob protocol's, OpenPolicy). Null: every fetch and push fails. */
  AmpChatBlobTransport(std::shared_ptr<delivery::PeerPort> port, IThreadStore& store, IdentityStore& identity,
                       IPeerSigningKeyResolver& signing_keys, WorkerPost post_worker = {});
  ~AmpChatBlobTransport() override;

  AmpChatBlobTransport(const AmpChatBlobTransport&) = delete;
  AmpChatBlobTransport& operator=(const AmpChatBlobTransport&) = delete;

  /** The wire (kept as released peers see it): what the port opens with, and what a peer's channel is bound with. */
  static pp::amp::ChannelPolicy OpenPolicy();
  static pp::amp::ChannelPolicy InboundPolicy();
  /** Tests whose mesh does not run on the identity's device key: the PeerId requests are signed for. */
  void SetLocalPeerIdForTest(std::string peer_id) { local_peer_id_override_ = std::move(peer_id); }
  void SetProfileDataDir(std::string profile_data_dir) override;
  /** The profile's content store, what fetches are served from; none: private and public fetches refused. */
  void SetContent(std::shared_ptr<CasStore> content);
  void SetPushGate(std::function<bool(const std::string& sender, uint64_t ciphertext_bytes)> gate) override;
  /** Who a request's peer names and how each may be reached (set before Start; none: the key is the PeerId). */
  void SetTargets(delivery::PeerTargets targets);
  void Start();
  void Stop();

  Roe<void> SetDek(ByteVector dek) override;
  void ClearDek() override;

  bool IsPeerReachable(const std::string& peer_identity_value) const override;
  Roe<std::vector<uint8_t>> FetchChatBlob(const ChatBlobRequest& request) override;
  Roe<void> PushChatBlob(const ChatBlobRequest& request, const std::vector<uint8_t>& ciphertext) override;

  void FetchChatBlobAsync(const ChatBlobRequest& request,
                          std::function<void(Roe<std::vector<uint8_t>>)> on_done) override;
  void PushChatBlobAsync(const ChatBlobRequest& request, const std::vector<uint8_t>& ciphertext,
                         std::function<void(Roe<void>)> on_done) override;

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

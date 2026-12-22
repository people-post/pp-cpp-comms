#pragma once

#include "content/CasStore.h"
#include "delivery/RelayClients.h"
#include "core/crypto/CryptoTypes.h"
#include "conversation/types/IThreadStore.h"
#include "conversation/types/ThreadTypes.h"
#include "peer_rpc/PeerPort.h"
#include "core/net/OrgBackendClients.h"
#include "core/people/PeerSigningKeyStore.h"
#include "core/people/IdentityStore.h"

#include "common/Error.h"

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <chrono>
#include "net_binding/types/Names.h"

namespace pp::net_binding {

/**
 * `/pp/blob/1.0.0` over a port of the mesh (peer_rpc::PeerPort; single entry when Amp is attached): a fetch or a push
 * per channel, opened to the PeerId the request's peer names (PeerTargets) and reached as they say — the mesh's full
 * reach, or a link already up for a peer outside the address-disclosure audience.
 *
 * Shared (PeerTransports hands it out as a std::shared_ptr; a job that started with it may hold it past a detach).
 * Stop makes it an empty shell for good: it lets go of its port and targets, the push gate, the content store and the
 * profile key, and every call after it answers at once that the transport is detached, touching nothing. Its
 * destructor runs on whichever thread lets go of it last: after Stop it needs neither the node nor the owner's thread.
 * Start, Stop and the setters on the owner's thread; the calls from any thread.
 */
class AmpChatBlobTransport : public IChatBlobPeerService {
public:
  using WorkerPost = std::function<void(std::function<void()>)>;

  /** On `port` (the blob protocol's, OpenPolicy). Null: every fetch and push fails. */
  AmpChatBlobTransport(std::shared_ptr<peer_rpc::PeerPort> port, IThreadStore& store, IdentityStore& identity,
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
  void SetTargets(peer_rpc::PeerTargets targets);
  void Start();
  /**
   * The empty shell (above): serving stops, and the port, the targets, the push gate, the content store and the key go.
   * Final (a later Start does nothing) and idempotent. Its owner unregisters it from the profile key's consumers first.
   */
  void Stop();

  /** Once stopped it keeps no key: one handed to it is wiped and reported (an error log line), and it answers success. */
  Roe<void> SetDek(ByteVector dek) override;
  void ClearDek() override;
  /** Tests: a profile key is held now. */
  bool HoldsDekForTest() const;

  bool IsPeerReachable(const std::string& peer_identity_value) const override;
  Roe<std::vector<uint8_t>> FetchChatBlob(const ChatBlobRequest& request) override;
  Roe<void> PushChatBlob(const ChatBlobRequest& request, const std::vector<uint8_t>& ciphertext) override;

  void FetchChatBlobAsync(const ChatBlobRequest& request,
                          std::function<void(Roe<std::vector<uint8_t>>)> on_done) override;
  void PushChatBlobAsync(const ChatBlobRequest& request, const std::vector<uint8_t>& ciphertext,
                         std::function<void(Roe<void>)> on_done) override;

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

#pragma once

#include "messaging/attachments/AmpChatBlobTransport.h"
#include "content/CasStore.h"
#include "common/Module.h"
#include "conversation/types/IThreadStore.h"
#include "delivery/types/IPeerSessionStore.h"
#include "core/people/PeerSigningKeyStore.h"
#include "core/people/IdentityStore.h"
#include "delivery/PeerPort.h"

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::delivery {
class IChatBlobPeerClient;
class IChatBlobPeerService;
class IChatHistoryPeerClient;
} // namespace pp::delivery

namespace pp::messaging {

/**
 * Messaging's mesh transports on one node's ports ([A020] single entry): chat history and chat blobs (thread-scoped;
 * the blobs move later with the conversation layer). They open on the node delivery's PeerAccess attached to, by its
 * targets (an account's devices, the address-disclosure gate), as direct chat and the account-card exchange do.
 * Attach after PeerAccess attaches, detach before it detaches (the transports stop serving their ports).
 *
 * Attach / Detach / the setters on the stack's thread; the transports themselves are safe to use from any thread while
 * attached.
 */
class PeerTransports : public Module {
public:
  using WorkerPost = std::function<void(std::function<void()>)>;

  PeerTransports(IThreadStore& store, IdentityStore& identity, IPeerSigningKeyResolver& signing_key_resolver,
                 IPeerSessionStore& psk_store);
  ~PeerTransports() override;
  PeerTransports(const PeerTransports&) = delete;
  PeerTransports& operator=(const PeerTransports&) = delete;

  void SetProfileDataDir(std::string profile_data_dir);
  /** What the blob transport serves from (kept across a re-Attach). */
  void SetContent(std::shared_ptr<CasStore> content);

  /**
   * Build the transports on ports of `node` (PeerAccess::Node), opening by `targets` (PeerAccess::Targets; idempotent
   * while attached to the same node). Detach before the node goes. Setup thread: the ports are made here.
   */
  void Attach(delivery::PeerPorts& node, delivery::PeerTargets targets, WorkerPost worker_post = {});
  void Detach();
  bool Attached() const { return node_ != nullptr; }

  IChatHistoryPeerClient* History() const { return history_.get(); }
  IChatBlobPeerClient* BlobClient() const;
  IChatBlobPeerService* BlobService() const;

private:
  IThreadStore& store_;
  IdentityStore& identity_;
  IPeerSigningKeyResolver& signing_key_resolver_;
  IPeerSessionStore& psk_store_;
  std::string profile_data_dir_;
  std::shared_ptr<CasStore> content_;
  /** The node the transports' ports are on (PeerAccess's; it outlives them). */
  delivery::PeerPorts* node_ = nullptr;
  std::unique_ptr<IChatHistoryPeerClient> history_;
  std::unique_ptr<AmpChatBlobTransport> blob_;
};

} // namespace pp::messaging

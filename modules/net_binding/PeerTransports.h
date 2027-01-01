#pragma once

#include "net_binding/AmpChatBlobTransport.h"
#include "content/CasStore.h"
#include "common/Module.h"
#include "conversation/types/IThreadStore.h"
#include "delivery/types/IPeerSessionStore.h"
#include "core/people/PeerSigningKeyStore.h"
#include "core/people/IdentityStore.h"
#include "peer_rpc/PeerPort.h"
#include "delivery/RelayClients.h"

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "net_binding/types/Names.h"

namespace pp::net_binding {

class AmpChatHistoryTransport;

/**
 * Messaging's mesh transports on one node's ports (a single entry): chat history and chat blobs (thread-scoped;
 * the blobs move later with the conversation layer). They open on the node delivery's PeerAccess attached to, by its
 * targets (an account's devices, the address-disclosure gate), as direct chat and the account-card exchange do.
 * Attach after PeerAccess attaches, detach before it detaches (the transports stop serving their ports).
 *
 * Attach / Detach / the setters on the stack's thread; the accessors and the transports themselves from any thread.
 *
 * The transports' lifetime, the rules every holder keeps:
 * 1. They are handed out shared. A holder that keeps one past a call (the downloads, chat sync, an upload's options)
 *    keeps a std::weak_ptr; a std::shared_ptr lives only inside a call or a job that started with it (locked when the
 *    call or the job begins, held to its end). A holder that forgets to let go cannot keep a transport alive.
 * 2. Detach stops them (AmpChatHistoryTransport::Stop, AmpChatBlobTransport::Stop) before letting go: a stopped
 *    transport is an empty shell. It has dropped its port and the node's references, its callbacks into the owner's
 *    side and its copy of the profile key; every later call answers at once that it is detached, touching nothing. A
 *    job that still holds one gets that answer and goes on without it; the shell is not registered for the profile
 *    key (its owner unregisters the blob service before the detach); it keeps no key: one handed to it is wiped and
 *    reported. A call that copied its port
 *    before the stop may still open on it after, and hold it past the node's ports and the mesh's stop: what makes that
 *    safe is pp-cpp-mesh's MeshPort (a rewire or a stop detaches it: every open answers LinkGone, Guest is none, Warm
 *    does nothing, and it touches nothing of the mesh, so it may outlive it; amp_direct_chat_mesh_pump_test). A guest
 *    view (Guest's AmpGuest) read before the stop is the node's, and is good only while the node lives.
 * 3. The last holder frees it, on whatever thread: a stopped transport's destructor needs neither the node nor this
 *    thread.
 * Detach waits for no one.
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

  /** What the history transport names as our newest account card (AmpChatHistoryTransport::SetOwnCardAt). Before Attach. */
  void SetOwnCardAt(std::function<int64_t()> own_card_at);

  /**
   * Build the transports on ports of `node` (PeerAccess::Node), opening by `targets` (PeerAccess::Targets; idempotent
   * while attached to the same node). Detach before the node goes. Setup thread: the ports are made here.
   */
  void Attach(peer_rpc::PeerPorts& node, peer_rpc::PeerTargets targets, WorkerPost worker_post = {});
  /** Stop the transports (rule 2) and let go of them; whoever still holds one frees it (rule 3). */
  void Detach();
  bool Attached() const { return node_ != nullptr; }

  /** The attached transports (none while detached), for a call or a job to hold, or a holder to keep weakly (rule 1). */
  std::shared_ptr<IChatHistoryPeerClient> History() const;
  std::shared_ptr<IChatBlobPeerClient> BlobClient() const;
  std::shared_ptr<IChatBlobPeerService> BlobService() const;

private:
  std::shared_ptr<AmpChatBlobTransport> Blob() const;

  IThreadStore& store_;
  IdentityStore& identity_;
  IPeerSigningKeyResolver& signing_key_resolver_;
  IPeerSessionStore& psk_store_;
  std::string profile_data_dir_;
  std::shared_ptr<CasStore> content_;
  std::function<int64_t()> own_card_at_;
  /** The node the transports' ports are on (PeerAccess's; it outlives them). */
  peer_rpc::PeerPorts* node_ = nullptr;
  mutable std::mutex mutex_;
  std::shared_ptr<AmpChatHistoryTransport> history_; // mutex_
  std::shared_ptr<AmpChatBlobTransport> blob_;       // mutex_
};

} // namespace pp::net_binding

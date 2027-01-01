#pragma once

#include "content/CasStore.h"
#include "conversation/types/IThreadStore.h"
#include "core/people/IdentityStore.h"
#include "core/people/PeerSigningKeyStore.h"
#include "delivery/IAccountCardExchange.h"
#include "delivery/IPeerReach.h"
#include "delivery/IRelayLinks.h"
#include "delivery/RelayClients.h"
#include "delivery/types/Audience.h"
#include "delivery/types/IDirectMessageClient.h"
#include "delivery/types/IPeerSessionStore.h"
#include "delivery/types/RelayEnvelope.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {

/**
 * The network the records reach peers over, as one bundle: reaching peers directly (IPeerReach, with the dial book
 * and the warm marks), the transports on the running network — direct chat and the account cards (delivery's), chat
 * history and chat blobs (messaging's) — and our node relays' links. Built by the network's owner (the app's mesh
 * owner, HubNetworkOwner::BuildRecordsNetwork) and owned by the orchestrator from its construction to its end. Attach
 * puts the transports on the running network, Detach takes them off before it goes; what it learned of peers (the
 * dial book's aliases) stays across attaches.
 *
 * Threads: Attach / Detach and the setters on the owner's thread (the hub's); the transports are safe to use from any
 * thread while attached; the reads and the dial book from any thread.
 */
class RecordsNetwork {
public:
  using WorkerPost = std::function<void(std::function<void()>)>;

  /** The stores the transports read (a peer's history and blobs answered from ours). They outlive the bundle. */
  struct Stores {
    IThreadStore& threads;
    IdentityStore& identity;
    IPeerSigningKeyResolver& signing_keys;
    IPeerSessionStore& sessions;
  };

  /** What records answer for it. Set once (SetPorts), before Attach; a port not set answers nothing. */
  struct Ports {
    /** A direct-chat envelope from a peer, with the PeerId of the link it came over (a worker thread). */
    std::function<void(RelayEnvelope envelope, std::string from_peer_id)> inbound;
    /** An account's known devices (its kept card), so chat reaches an account over a live link to one of them. */
    std::function<std::vector<std::string>(const std::string& account)> devices_of;
    /** Its devices that proved themselves its own: the ones its contact's addresses are booked for. */
    std::function<std::vector<std::string>(const std::string& account)> proven_devices_of;
    /**
     * The `issued_at` of the newest account card of ours kept here: what a history answer's envelopes name (0: none).
     * Only reads, and from any thread: asked on the worker that serves.
     */
    std::function<int64_t()> own_card_at;
  };

  virtual ~RecordsNetwork() = default;

  virtual void SetPorts(Ports ports) = 0;
  /** Where the blob transport keeps its partial files. */
  virtual void SetProfileDataDir(std::string profile_data_dir) = 0;
  /** What the blob transport serves from (kept across a re-Attach). */
  virtual void SetContent(std::shared_ptr<CasStore> content) = 0;

  // --- The transports on the running network ---------------------------------------------------
  /**
   * The transports on the running network as it is now (a new attach moves them onto it). False: no network to attach
   * to, or it serves no ports (not wired). `worker_post` runs their work off the network's lane (none: the app's
   * workers). Setup thread: the ports are made here.
   */
  virtual bool Attach(WorkerPost worker_post) = 0;
  /** The transports stop serving and go, then the warm marks. Before the network goes. */
  virtual void Detach() = 0;
  virtual bool Attached() const = 0;
  /**
   * `/pp/chat/…` (null while detached). Every transport here is for a call or a started job to hold, or a holder to
   * keep weakly: a detach stops it, and one still held is an empty shell that answers "detached". Any thread.
   */
  virtual std::shared_ptr<IDirectMessageClient> DirectChat() const = 0;
  /** The account-card exchange (null while detached). */
  virtual std::shared_ptr<IAccountCardExchange> AccountCards() const = 0;
  /** Chat history asked of a peer (null while detached). */
  virtual std::shared_ptr<IChatHistoryPeerClient> History() const = 0;
  /** Chat blobs pushed to and pulled from a peer (null while detached). */
  virtual std::shared_ptr<IChatBlobPeerClient> BlobClient() const = 0;
  virtual std::shared_ptr<IChatBlobPeerService> BlobService() const = 0;
  /** Our node relays' links on the attached network, made now (none while detached). Setup thread. */
  virtual std::shared_ptr<delivery::IRelayLinks> RelayLinks() = 0;

  // --- Reaching peers --------------------------------------------------------------------------
  virtual IPeerReach& Reach() = 0;
  virtual const IPeerReach& Reach() const = 0;
  /** Who may have our account card unasked: everyone, or our contacts only (read anew at each ask). */
  virtual delivery::Audience CardAudience() const = 0;
  /** One address for `peer_key` (RegisterEndpoints). */
  virtual void RegisterEndpoint(const std::string& peer_key, const std::string& multiaddr) = 0;
  /** A best-first candidate list for `peer_key`. */
  virtual void RegisterEndpoints(const std::string& peer_key, const std::vector<std::string>& multiaddrs) = 0;
  /** A second passed (the hub's 1 s tick): what the network keeps by time moves on. Records' thread. */
  virtual void SecondPassed() = 0;
  /**
   * Reach the device `peer_id` with no link up, through the node it is parked on: `done(true)` once it can be opened. A
   * device that may not learn our address is reached through the node only.
   * Any thread; `done` runs on a worker (the attach's `worker_post`, else the app's workers), never on the network's
   * lane, so it may do slow work and call the bundle.
   */
  virtual void ReachDevice(const std::string& peer_id, std::function<void(bool reached)> done) = 0;
};

/**
 * No network (no owner, or one that builds none): never attaches, reaches nobody, and our card goes to contacts only.
 * What a hub without a mesh runs on.
 */
std::unique_ptr<RecordsNetwork> NoRecordsNetwork();

} // namespace pp::messaging

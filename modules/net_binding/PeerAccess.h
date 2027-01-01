#pragma once

#include "net_binding/AmpAccountCardTransport.h"
#include "net_binding/AmpDirectChatTransport.h"
#include "delivery/IPeerReach.h"
#include "peer_rpc/PeerPort.h"
#include "net_binding/KeptAddresses.h"
#include "net_binding/PeerWarmMarks.h"
#include "common/Lifetime.h"
#include "common/Module.h"
#include "delivery/types/IDirectMessageClient.h"
#include "delivery/types/RelayEnvelope.h"
#include "mesh/host/MeshPorts.h"
#include "mesh/types/AddressDisclosure.h"
#include "mesh/types/MeshConfigTypes.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "net_binding/types/Names.h"

namespace pp::core {
struct Contact;
} // namespace pp::core

namespace pp::net_binding {

/**
 * Each of the directory's nodes with a PeerId and addresses, its addresses ranked for this device (best first), handed to
 * `book`; a node with neither is skipped. The dial ranking stays the binding's (PeerAccess, RegisterDirectoryNodes).
 */
void ForEachRankedNode(
    const std::vector<mesh::MeshDirectoryNode>& nodes,
    const std::function<void(const std::string& peer_id, const std::vector<std::string>& ranked)>& book);

/**
 * Reaching peers directly, on the records plane below the products (its third cut out of messaging's
 * MeshDeliveryOrchestrator): the node's protocol ports (the single entry; PeerPorts — the mesh's MeshPort in an app),
 * the direct-chat transport and the account-card exchange on them; who a key names (an account's devices — the ones
 * its kept card lists, or with no card the PeerIds its contact names — since a port opens by PeerId only) and how each may be reached
 * (the address-disclosure gate for people-facing traffic: a peer outside the audience only over a link already up,
 * everyone else with the mesh's full reach); where peers listen (the dial book: the directory's nodes, the bootstrap
 * seeds, a DHT answer, and a contact's addresses for the devices that proved themselves its account's — once one has
 * written to us —, each ranked for this device and booked under the PeerId it names; a contact's are kept beside it,
 * KeptAddresses, and booked again before a dial when the bounded book has let them go); and the
 * warm mark on a peer's link while a call or a chat with it is recent (PeerWarmMarks).
 *
 * Which peers' endpoints go to it is the owner's decision, split with the mesh's owner: the hub chooses (its contacts,
 * the mesh owner's directory nodes and seeds, LAN finds); messaging says what happened in a direct chat (IPeerReach:
 * opened, or a message exchanged; a thread resolved to its peer key, since a thread is not delivery's) and this decides
 * what it means for the links. Chat history and chat blobs are messaging's
 * (thread-scoped): they open on the same node's ports with the same targets (Node, Targets), attached after it and
 * detached before it.
 *
 * What is not delivery's reaches it through Ports its owner sets (the orchestrator, which owns one and delegates to
 * it): where an inbound direct-chat envelope goes (the receive pipeline) and an account's devices from its kept card.
 *
 * Threads: Attach / Detach and the setters on the owner's thread (the hub's, UI); the transports are safe to use from
 * any thread, also held across a Detach (an empty shell then); the warm marks and the accounts' PeerIds hold their own locks.
 * What an attach hands out that calls back into this (the targets' hooks, the inbound handler) is bound to that attach:
 * Detach makes it a no-op and waits for a call of it in progress on another thread, so once Detach returns nothing of
 * the attach reaches this or its Ports, and the owner may let both go (the destructor detaches). Ports must not wait for
 * the thread that detaches. The registrations and the reads go
 * to the node's guest (its reads are what the io lane published while the host publishes link state); warming a link
 * never waits for the lane.
 */
class PeerAccess : public Module, public IPeerReach {
public:
  using WorkerPost = std::function<void(std::function<void()>)>;

  /** What the owner answers for it. Set once (SetPorts), before Attach; a port not set answers nothing. */
  struct Ports {
    /** A direct-chat envelope from a peer, with the PeerId of the link it came over (a worker thread). */
    std::function<void(RelayEnvelope envelope, std::string from_peer_id)> inbound;
    /** An account's known devices (its kept card), so chat reaches an account over a live link to one of them. */
    std::function<std::vector<std::string>(const std::string& account)> devices_of;
    /** The devices of an account that proved themselves its own: the ones its contact's addresses are booked for. */
    std::function<std::vector<std::string>(const std::string& account)> proven_devices_of;
  };

  PeerAccess();
  ~PeerAccess() override;
  PeerAccess(const PeerAccess&) = delete;
  PeerAccess& operator=(const PeerAccess&) = delete;

  void SetPorts(Ports ports) { ports_ = std::move(ports); }
  /** People-facing traffic is reached as this gate says (set before Attach; not owned, outlives this). */
  void SetAddressDisclosure(const mesh::AddressDisclosureGate* gate) { address_disclosure_ = gate; }

  // --- The node and the transports on it -----------------------------------------------------
  /**
   * The direct-chat and account-card transports on ports of `node` (idempotent while attached to the same node). False:
   * no node, or no ports on it (the mesh not wired). `worker_post` runs the transports' work off the io lane (none: the
   * app's workers). Setup thread: the ports are made here.
   */
  bool Attach(PeerPorts* node, WorkerPost worker_post = {});
  /**
   * The transports go (they stop serving), then the warm marks; the hooks handed out since Attach go quiet, and a call
   * of one in progress is waited for. What rides the node is detached first.
   */
  void Detach();
  bool Attached() const { return node_ != nullptr; }

  /** The node the transports' ports are on (null while detached): messaging's history and blobs open there too. */
  PeerPorts* Node() const { return node_; }
  /**
   * Who a key names and how each may be reached (PeerIdsOf, ReachOf): what people-facing transports open by. Until the
   * next Detach; after it, no PeerIds (and ExistingLinkOnly).
   */
  PeerTargets Targets();
  /**
   * `/pp/chat/…` (null while detached). Any thread. Held like messaging's transports (PeerTransports' rules): a call
   * holds it shared to its end, a long-lived holder keeps it weakly; Detach stops it, and one still held is an empty
   * shell that answers "detached".
   */
  std::shared_ptr<IDirectMessageClient> DirectChat() const;
  /** `/pp/account-card/1.0.0` (null while detached), held the same way. Any thread. */
  std::shared_ptr<IAccountCardExchange> AccountCards() const;
  /** The direct-chat transport is attached and reaches `peer_key` now. */
  bool Reaches(const std::string& peer_key) const override;
  /** A link to `peer_id` is up (a device's copy goes over it). */
  bool Linked(const std::string& peer_id) const override;
  /** LinkSnapshot's device and its phase in records' words: Dialing and Handshaking reach, a Backoff waits, Idle stays
   *  Idle; a link up through another node is carried. */
  PeerLink LinkOf(const std::string& key) const override;
  /**
   * `key`'s link as a UI shows it: the PeerId it names with a link up, else one with an address of its own (in the dial
   * book, or kept), else its first; an address it may not dial (outside the audience, no link up) reads as none, and so
   * does one booked on another peer's word alone. `has_endpoint` says so, and `has_own_endpoint` with no link up says
   * the same. Unavailable while detached.
   */
  mesh::MeshPeerLinkSnapshot LinkSnapshot(const std::string& key) const;

  // --- Who a key names --------------------------------------------------------------------------
  /**
   * The PeerIds `key` names, best first. A PeerId: itself alone. An Account ID: its kept card's devices, and no other;
   * while no card of it is kept, the PeerIds its contact and the addresses registered under it named. An account card
   * always lists a device (VerifyAccountCard); an account of which only the keys are kept, or whose kept row cannot be
   * read, is one with no card here. A device its account added is named once the card that lists it is kept: the one a
   * message of that device carries, the one asked of it when a message comes over its link
   * (AccountCardService::NoteDevice), or a contact refresh's.
   */
  std::vector<std::string> PeerIdsOf(const std::string& key) const;
  /** How `peer_id` (one of `key`'s) may be reached: Full when the gate allows either, else ExistingLinkOnly. */
  PeerReach ReachOf(const std::string& key, const std::string& peer_id) const;

  // --- Where peers listen (the dial book) ------------------------------------------------------
  /** One address for `peer_key` (RegisterEndpoints). */
  void RegisterEndpoint(const std::string& peer_key, const std::string& multiaddr);
  /**
   * A best-first candidate list (RankAmpDialMultiaddrs order); undialable ADP hosts are dropped. Each address is booked
   * under the PeerId it names (`/p2p/…`), when `peer_key` stands for that PeerId: a PeerId for itself, an Account ID for
   * the devices its kept card lists. While no card of an account is kept, the account stands for each PeerId its
   * addresses name (PeerIdsOf): the caller vouches for them. One naming no PeerId, or another, is dropped. What a
   * contact says of itself goes through NoteContact.
   */
  void RegisterEndpoints(const std::string& peer_key, const std::vector<std::string>& multiaddrs);
  /** `multiaddrs` in any order, ranked for this device first (a DHT answer). */
  void RegisterRankedEndpoints(const std::string& peer_key, const std::vector<std::string>& multiaddrs);
  /**
   * The PeerIds a contact's account names, and where the contact says its devices listen, ranked for this device: booked
   * for the devices that proved themselves its account's (Ports::proven_devices_of), and for no other PeerId. What is
   * booked is kept too: an open or a warm to a device the dial book has no address of its own for now books it again
   * first. Note the contact again once a device of it is proven.
   */
  void NoteContact(const Contact& contact) override;
  /** The directory's nodes, each by its PeerId with its addresses ranked for this device; one with neither is skipped. */
  void RegisterNodeEndpoints(const std::vector<mesh::MeshDirectoryNode>& nodes);

  // --- Warm links ----------------------------------------------------------------------------
  /**
   * What a direct chat's event means for the links to the PeerIds `peer_key` names. Opened: each this node may dial, or
   * has a link with, is warm-marked (the warm cadence for kRecentPeerWarmMs after the last call or message with it,
   * PeerWarmMarks), and one it may dial is dialed now (PeerPorts::Prefetch). RetryAsked: the same, past a failed
   * dial's wait (PeerPorts::TryNow). Exchanged: a warm mark lasts longer; nothing new is warmed. Never waits for the io
   * lane.
   */
  void NoteDirectChat(const std::string& peer_key, DirectChatEvent event) override;
  /** Clear the warm marks whose spell ran out (the hub's 1 s tick). */
  void TickWarmth();

private:
  void WarmByKey(const std::string& peer_key, bool try_now = false);
  void NotePeerActivity(const std::string& peer_key);
  /** The PeerId `key`'s link is shown by (LinkSnapshot), and its snapshot; none while detached. */
  std::pair<std::string, mesh::MeshPeerLinkSnapshot> ShownLink(const std::string& key) const;
  /** `peer_key`, an Account ID, names `peer_id` while no card of it is kept (PeerIdsOf); a PeerId names no other. */
  void NoteAlias(const std::string& peer_key, const std::string& peer_id);
  /** Book `multiaddrs` (best first) under `peer_id` with the node. */
  void Book(const std::string& peer_id, const std::vector<std::string>& multiaddrs);
  /** Before a dial: book what is kept for `peer_id` when the dial book has no address of its own for it. */
  void BookAgain(const std::string& peer_id);

  Ports ports_;
  const mesh::AddressDisclosureGate* address_disclosure_ = nullptr;
  PeerPorts* node_ = nullptr;
  /** The transports, read from any thread (a send's getter) while Attach / Detach run on the setup thread. */
  mutable std::mutex transports_mu_;
  std::shared_ptr<AmpAccountCardTransport> account_card_; // transports_mu_
  std::shared_ptr<AmpDirectChatTransport> direct_chat_;   // transports_mu_
  /** The chat port: what the warm marks mark and clear on (Amp's warm mark is the link's, whichever port sets it). */
  std::shared_ptr<PeerPort> warm_port_;
  PeerWarmMarks warm_marks_;
  /** Account ID → the PeerIds named for it, in the order learned: read while no card of it is kept (PeerIdsOf). */
  mutable std::mutex aliases_mu_;
  std::unordered_map<std::string, std::vector<std::string>> aliases_; // guarded by aliases_mu_
  /** The contacts' addresses, whatever the dial book still holds. */
  KeptAddresses kept_;
  /** What calls back into this from other threads (the targets' hooks, the inbound handler), until the next Detach. */
  pp::Lifetime hooks_;
};

} // namespace pp::net_binding

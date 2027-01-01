#pragma once

#include "amp/L3/ChannelPolicy.h"
#include "amp/link/AmpGuest.h"
#include "amp/link/ProtocolPort.h"
#include "mesh/connectivity/MeshPort.h"

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "peer_rpc/types/Names.h"

namespace pp::amp {
class AmpRuntime;
} // namespace pp::amp

namespace pp::mesh {
class MeshConnectivity;
} // namespace pp::mesh

namespace pp::peer_rpc {

/**
 * How an open may reach its peer: the mesh's full reach to a person's device or to a service, or only a link that is
 * up now — a peer outside the address-disclosure audience is never actively reached, so it never learns our address
 * from us.
 */
enum class PeerReach {
  /** A person's device: dial, then punch, then a relay circuit (MeshPort's open). */
  Full,
  /**
   * A service this account uses: a relay it is registered on, one a claim code or an invite names, or the relay an
   * account's card names for its mail. Reached as Full reaches, whoever the audience holds: its operator sees our
   * address. That the peer is a relay is the word of whoever named it. A person's device, reached as one, is never
   * this: PeerTargets says how.
   */
  Service,
  /** A link that is up now, else NoAddress at once (mesh::PeerReachMode::ExistingLinkOnly). */
  ExistingLinkOnly,
};

/**
 * A protocol to a peer, as comms' transports use it: serve it, open it to a peer by PeerId, warm a peer, and the
 * node's guest view (link-state reads, dial registration, the io lane and its timers). `MeshPort` is that port in a
 * product (MeshPeerPorts); a host with no mesh — the in-memory harnesses, a tool — uses Amp's port (AmpPeerPorts), as
 * live's paths do (live::LivePathPort). Opens go by PeerId only: an account or other alias is resolved first
 * (PeerTargets).
 *
 * At the node's stop, or when its wiring is replaced, the mesh's ports answer an open under way with a failure, once.
 * Amp's own ports do not promise that for an open still waiting for its channel: a host that stops a node under its
 * callers and waits for each answer uses the mesh's. A channel already open tells its own end on either.
 *
 * Threading: Open, Warm, ClearWarm and Guest from any thread; callbacks (an open's answer, inbound channels, the
 * handlers) on the io lane; Serve and StopServing are setup and teardown.
 */
class PeerPort {
public:
  virtual ~PeerPort() = default;

  virtual const std::string& ProtocolId() const = 0;
  /** Each channel a peer opens arrives bound with the port's policy: set its handlers (or SetPolicy) before returning. */
  virtual bool Serve(pp::amp::ProtocolPort::Inbound on_inbound) = 0;
  virtual void StopServing() = 0;
  /**
   * Open the protocol to `peer_id`, reaching it as `reach` says; the session is bound with `handlers` at once; `done`
   * once, on the io lane, within `within`: the channel and its link's kind, or one PortOpenErr.
   */
  virtual void Open(const std::string& peer_id, PeerReach reach, std::chrono::milliseconds within,
                    pp::amp::PortHandlers handlers, mesh::MeshPortOpenCb done) = 0;
  /** Keep the peer's link up while idle (Amp's warm mark), and stop. */
  virtual void Warm(const std::string& peer_id) = 0;
  virtual void ClearWarm(const std::string& peer_id) = 0;
  /** The node this port opens on (none once the mesh is down or the port detached). */
  virtual std::optional<pp::amp::AmpGuest> Guest() const = 0;
  /**
   * The relays `peer_id` names (a node's link or claim code: PeerIds of the nodes holding its reservations, best
   * first): an open to the peer tries them, as a circuit by its PeerId, after its addresses and before a DHT lookup
   * (pp-cpp-mesh's MeshConnectivity::RegisterPeerRelays, which keeps them as mesh-types' NamedRelays does). Empty
   * forgets them. Ports with no mesh have no relays to try: nothing. Any thread.
   */
  virtual void NameRelays(const std::string& peer_id, const std::vector<std::string>& relays) {
    (void)peer_id;
    (void)relays;
  }
};

/** Where a node's ports come from, and what a caller does on the node without a protocol. */
class PeerPorts {
public:
  virtual ~PeerPorts() = default;

  /** A port of `protocol_id` (null while there is none: the mesh not wired). Setup: an app thread, never the lane. */
  virtual std::shared_ptr<PeerPort> Port(const std::string& protocol_id, pp::amp::ChannelPolicy policy) = 0;
  /** The node's guest view (none while it is down). Any thread. */
  virtual std::optional<pp::amp::AmpGuest> Guest() const = 0;
  /**
   * Dial `peer_id` now, opening nothing (a chat opened, a call's prefetch): only a peer with an address of its own
   * (registered; not one booked on another peer's word alone), the warm prefetch a send's full reach then finds up. Any
   * thread: on the io lane, never waiting for its turn.
   */
  virtual void Prefetch(const std::string& peer_id) = 0;
  /**
   * Prefetch past the wait a failed dial left (the person asked to try now): the dial's backoff is cleared first.
   * Any thread, as Prefetch. A port with no backoff of its own prefetches.
   */
  virtual void TryNow(const std::string& peer_id) { Prefetch(peer_id); }
};

/** The product's: ports of `connectivity`'s wired mesh (MeshConnectivity::Port). It outlives the result. */
std::unique_ptr<PeerPorts> MeshPeerPorts(mesh::MeshConnectivity& connectivity);
/**
 * Amp's ports on `runtime`, with no reach: an open by PeerId takes the peer's Connected link or dials the addresses the
 * dial book has for it, one booked on another peer's word too (ExistingLinkOnly: a link up now, else NoAddress): who
 * opens asks PeerTargets first. For hosts with no mesh (the in-memory harnesses, tools). `runtime` outlives the result
 * and every port it makes.
 */
std::unique_ptr<PeerPorts> AmpPeerPorts(pp::amp::AmpRuntime& runtime);

/**
 * Who a key names on the mesh, and how each may be reached: an account's devices (its kept card, the addresses its
 * contact listed), the disclosure gate (PeerAccess's). A transport opens by PeerId only. Empty functions: the key is
 * the PeerId, reached over a link that is up and no other way (whoever may dial says so: `Itself`).
 */
struct PeerTargets {
  /** Every key is its own PeerId, reached as `reach`: for a caller that has judged who its peers are. */
  static PeerTargets Itself(PeerReach reach);

  /** The PeerIds `key` names, best first (an account's devices; a PeerId itself). */
  std::function<std::vector<std::string>(const std::string& key)> peer_ids_of;
  /** How `peer_id` (one of `key`'s) may be reached. */
  std::function<PeerReach(const std::string& key, const std::string& peer_id)> reach_of;
  /** Whether addresses are kept for `peer_id` beside the node's bounded dial book (empty: none are). */
  std::function<bool(const std::string& peer_id)> keeps_addresses;
  /** Give the dial book the addresses kept for `peer_id`, if it has none of the peer's own (empty: none are kept). */
  std::function<void(const std::string& peer_id)> book_again;

  std::vector<std::string> PeerIdsOf(const std::string& key) const;
  PeerReach ReachOf(const std::string& key, const std::string& peer_id) const;
  /**
   * The PeerId an open for `key` would use now: one with a link up first, else the first with a way (HasWay); "" when
   * none. Reads `guest` as its io lane last published, and changes nothing: an open asks PickToOpen.
   */
  std::string Pick(const std::optional<pp::amp::AmpGuest>& guest, const std::string& key) const;
  /**
   * Whether an open to `peer_id` (one of `key`'s) has a way now: a link up, else an address of the peer's own this node
   * may dial (registered or kept, and the reach is not ExistingLinkOnly). An address booked on another peer's word
   * alone (mesh::IDialRegistry::BookBehind) is none. Reads as Pick does.
   */
  bool HasWay(const std::optional<pp::amp::AmpGuest>& guest, const std::string& key, const std::string& peer_id) const;
  /** Pick, for an open that follows: the dial book has the picked PeerId's addresses when this returns. */
  std::string PickToOpen(const std::optional<pp::amp::AmpGuest>& guest, const std::string& key) const;
  /** Before an open by PeerId: the dial book has the addresses kept for it (book_again). */
  void BookAgain(const std::string& peer_id) const;
  /** `peer_id` has a link up (direct or relayed). */
  static bool Linked(const pp::amp::AmpGuest& guest, const std::string& peer_id);
};

/** The lane's timer, for a deadline after an open (none: no guest — nothing fires). */
std::function<void(std::chrono::milliseconds, std::function<void()>)> PostAfterOf(std::optional<pp::amp::AmpGuest> g);
/** The lane's post, for an InboundReply (none: no guest — runs on the caller). */
std::function<void(std::function<void()>)> PostToIoOf(std::optional<pp::amp::AmpGuest> guest);

} // namespace pp::peer_rpc

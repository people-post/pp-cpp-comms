#pragma once

#include "delivery/AmpRelayTransport.h"
#include "delivery/AmpStoreChannel.h"
#include "core/net/NodeClaimCode.h"
#include "delivery/IRelayWatch.h"
#include "delivery/NodeRelayMembers.h"
#include "delivery/RelayInboxCoordinator.h"
#include "delivery/hub/NodeRelayPayments.h"
#include "delivery/hub/NodeRelaysWorkflow.h"
#include "delivery/hub/RelayInvites.h"
#include "delivery/OurNodeRelays.h"
#include "delivery/RelayMailboxClient.h"

#include "core/net/internal/RelayRegistrationClient.h"
#include "core/net/ProviderReceipts.h"
#include "core/net/RelayRegistrationsWorkflow.h"
#include "delivery/PeerPort.h"

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

/**
 * Our node relays at work: the list (OurNodeRelaysStore) and its workflow, and for each relay, while the mesh is
 * attached, its clients over Amp — one AmpRelayTransport (the mesh's full reach, no disclosure gate: a relay's operator
 * sees addresses) carrying the mailbox (RelayMailboxClient), our registration (RelayRegistrationClient) and a held
 * watch (AmpRelayWatch).
 *
 * What it hands on: the inboxes messaging polls (after the https relays': never the preferred one), the relays our
 * registrations follow (keyed by NodeRelayKey; no push binding), and the card's `amp_relays` / `owned_relays`. A
 * watch's `mail` asks for a poll (SetOnMail).
 *
 * Threads: Open / Attach / Detach / Rebuild / Close on the owner's (the hub's); Inboxes, Registrations and the card's
 * entries read the clients under a lock; the workflow's calls run on a worker.
 */
class NodeRelayAccess {
public:
  struct Ports {
    /** This device is the account's main device. */
    std::function<bool()> main_device;
    /** Our Account ID ("": none yet). */
    std::function<std::string()> account_id;
    /** The services follow the list (the owner rebuilds the clients, inboxes, registrations and card); a worker. */
    std::function<Roe<void>()> apply;
    /** The card changed: re-issued and announced. */
    std::function<void()> announce;
    /** The page reads the list again. */
    std::function<void()> changed;
  };

  NodeRelayAccess() = default;
  ~NodeRelayAccess();
  NodeRelayAccess(const NodeRelayAccess&) = delete;
  NodeRelayAccess& operator=(const NodeRelayAccess&) = delete;

  /** The profile's list (`<data_dir>/our_node_relays.json`) and its workflow. */
  void Open(const std::string& data_dir, Ports ports);
  /** Signs the mailbox calls and the watch (the profile's identity). */
  void SetSigner(RelayAuthSigner signer);
  /** A watch said mail is waiting (any thread): poll now. */
  void SetOnMail(std::function<void()> on_mail);
  /**
   * The mesh is up: the relay protocol's ports are made on `ports` (a call's and a watch's; no disclosure gate: a
   * relay's operator sees addresses), the watches' callbacks go to `post_worker`. The clients are built for the list
   * now (Rebuild). Setup thread (the ports are made here).
   */
  void AttachMesh(PeerPorts& ports, std::function<void(std::function<void()>)> post_worker);
  /** The mesh goes: every watch stops and every client goes (before the mesh does). */
  void DetachMesh();
  /** The clients follow the list (an Add, a Remove, a start). Watches start for the relays we hold a registration at. */
  void Rebuild();
  /** Every watch stops, the workflow closes; the profile closes. */
  void Close();

  /**
   * What invites and payments need of the account (RelayInvites::Ports, NodeRelayPayments::Ports): our account key's
   * signature and its public key, an account's key, the 1:1 chat, who may be invited, and our registration on a relay
   * made due. Set once messaging is up (the hub); none: no invite is given or taken, nothing
   * is paid.
   */
  struct AccountPorts {
    ProviderBytesSigner sign;
    /** Our account's signing key, typed standard base64. */
    std::function<Roe<std::string>()> own_key;
    std::function<std::optional<std::string>(const std::string& account)> account_key;
    /** An invite's opening into the 1:1 chat with `account` (RelayInvites::Ports::open). */
    std::function<Roe<void>(const std::string& account, const ThreadMessage& message)> open;
    /** An opening's line in the 1:1 chat with `account` (RelayInvites::Ports::mark). */
    std::function<void(const std::string& account, const RelayId& relay_id, const std::string& invitee,
                       relay_invite::LineState state)>
        mark;
    std::function<bool(const std::string& account)> invitable;
    /** Our registration on the relay of `key` (NodeRelayKey) is due now: it was paid for. */
    std::function<void(const std::string& key)> register_now;
  };
  void SetAccountPorts(AccountPorts ports);

  NodeRelaysWorkflow* Workflow() { return workflow_.get(); }
  RelayInvites* Invites() { return invites_.get(); }
  /** Paying a node relay: its offers, our offer on ours, a quote and its status. */
  NodeRelayPayments* Payments() { return payments_.get(); }
  OurNodeRelaysStore* Store() { return store_.get(); }
  /** The inboxes to poll, keyed by NodeRelayKey; none while the mesh is detached. */
  std::vector<RelayInbox> Inboxes() const;
  /** The relays our registrations follow, each with what it answered last. */
  std::vector<RelayRegistrationsWorkflow::Relay> Registrations() const;
  /** Our relay `key` (NodeRelayKey) as a provider's registrar: its transport over Amp, signed for its PeerId. */
  std::optional<ProviderRegistrar> Registrar(const std::string& key) const;
  /** Keeps what the relay of `key` answered our registration with; a registration held starts its watch. */
  void Record(const std::string& key, const RelayRegistrationRecord& record);
  /** The card's node-relay entries (amp_relays; owned_relays: those naming `account_id` as owner). */
  std::vector<AmpRelay> CardEntries() const;
  std::vector<RelayId> OwnedBy(const std::string& account_id) const;
  /** How contacts deliver to us (our card's `delivery`). */
  DeliveryMode Delivery() const;
  /**
   * A client for sending into `relay` over Amp: ours, its mailbox client; another's, made on the relay port for the
   * PeerId its hints end in, once its certificate proved it over Amp (FetchAmpRelayIdentity; checked again after
   * kAmpProvenForMs), signed by us with `hooks` (its grant, our key when asked). None: no mesh, no PeerId in its hints,
   * or it does not prove itself now. Blocks (Amp): the background the Amp copies run on.
   */
  std::shared_ptr<IRelayClient> AmpClient(const AmpRelay& relay, const RelaySendHooks& hooks);
  /**
   * A transport to the new node a claim code names (pp-specs contracts/relay/CLAIM.md; for core's NodeClaimClient): Amp at its PeerId
   * on the relay protocol's call port, at its address hints (RelayDialHints), with the mesh's full reach. Not proven:
   * the node has no certificate yet; Amp proves the PeerId it dials. It goes with the mesh (DetachMesh: calls from then
   * on are refused). None: the mesh is not up, or the code names no PeerId. Any thread.
   */
  std::shared_ptr<IRelayTransport> ClaimTransport(const NodeClaimCode& code);

  /**
   * What a node relay's store needs to act for our account (pp-specs contracts/relay/STORE.md; content's
   * NodeRelayStore is built from it): the relay's call transport and audience, an opener of its bytes channels, our
   * Account ID and signer.
   */
  struct StoreReach {
    RelayId relay_id;
    std::shared_ptr<IRelayTransport> transport;
    std::shared_ptr<IRelayAudience> audience;
    std::shared_ptr<IStoreChannelOpener> opener;
    std::string account_id;
    RelayAuthSigner sign;
  };
  /**
   * The store of our listed relay `relay_id`, where we hold a registration. None: the mesh is detached, the relay is
   * not listed, or our registration there does not stand. Any thread.
   */
  std::optional<StoreReach> StoreReachOf(const RelayId& relay_id) const;
  /** The listed relays whose store we can reach now (StoreReachOf has one), in the list's order. Any thread. */
  std::vector<RelayId> StoreRelays() const;
  /**
   * Our relay `relay_id` as its owner reads it (pp-specs contracts/relay/OWNER_STATUS.md), data only: `owner-status`, a
   * snapshot of the node; `owner-members`, every registration it holds, which our invites there then follow
   * (RelayInvites::Apply). Errors: NodeRelaysWorkflow::kNotListed (not on our list), kNotOurs (listed, another
   * account's); Unreachable while the mesh is down; the relay's `owner_only`, typed (IsOwnerOnly: its certificate names
   * another owner now); `relay_upgrade_required` (a relay from before the calls). Blocking (Amp): a worker.
   */
  Roe<RelayOwnerStatus> OwnerStatus(const RelayId& relay_id);
  Roe<NodeRelayMembers> OwnerMembers(const RelayId& relay_id);
  /** `owner-members` is read to at most this many pages (each up to kRelayOwnerMembersPageMax rows). */
  static constexpr size_t kMaxMemberPages = 100;
  static constexpr int64_t kAmpProvenForMs = 60 * 60 * 1000;
  static constexpr size_t kMaxOtherAmpClients = 16;

private:
  struct Clients {
    std::string key;
    std::shared_ptr<AmpRelayTransport> transport;
    std::shared_ptr<RelayMailboxClient> mailbox;
    std::shared_ptr<RelayRegistrationClient> registration;
    std::shared_ptr<IRelayWatch> watch;
    RelayId relay_id;
    std::shared_ptr<IRelayAudience> audience;
    /** The store's bytes channels (StoreReachOf). */
    std::shared_ptr<AmpStoreChannelOpener> store_opener;
  };
  /** Our relay `relay_id`: its clients' transport when listed here, else one to `link` (none: no mesh). */
  std::shared_ptr<AmpRelayTransport> OwnRelayTransport(const RelayId& relay_id, const NodeRelayLink& link);
  /** Our listed relay `relay_id`'s link; kNotListed, or kNotOurs for another account's. */
  Roe<NodeRelayLink> OwnedLink(const RelayId& relay_id) const;
  /** The owner's calls to our relay `relay_id`, reached as OwnRelayTransport reaches it (none: no mesh, no account). */
  std::optional<RelayOwnerClient> OwnerClient(const RelayId& relay_id, const NodeRelayLink& link);
  /** Every `owner-members` page of our relay `relay_id`, reached as OwnerClient reaches it. */
  Roe<NodeRelayMembers> ReadMembers(const RelayId& relay_id, const NodeRelayLink& link);
  /** Our relay is told the invite `issued` ended: its signed `invite-revoke`, over Amp. */
  Roe<void> RevokeAtRelay(const IssuedInvite& issued, bool delete_mail);
  /**
   * Another account's relay `relay_id` says its owner revoked us (a poll's or a quote's `"membership": "revoked"`): it
   * goes at once (RelayInvites::Revoked), on a worker, off the caller's thread (the poll's, a quote's).
   */
  void MembershipRevoked(const RelayId& relay_id);
  /**
   * Where a payment call to `relay_id` goes: our listed relay's transport, or for a relay we are invited to and have not
   * added, one to the PeerId its link names (detached with the mesh, as a claim's). None while the mesh is down.
   */
  std::optional<NodeRelayReach> PaymentReach(const RelayId& relay_id);
  /** The identity check an Add runs: over Amp, on the port attached now. */
  Roe<RelayCertificate> CheckIdentity(const NodeRelayLink& link) const;
  void StartWatchLocked(Clients& clients);

  Ports ports_;
  std::unique_ptr<OurNodeRelaysStore> store_;
  std::unique_ptr<NodeRelaysWorkflow> workflow_;
  std::unique_ptr<RelayInvites> invites_;
  std::unique_ptr<NodeRelayPayments> payments_;
  AccountPorts account_ports_; // guarded by mu_
  mutable std::mutex mu_;
  std::shared_ptr<PeerPort> call_port_; // guarded by mu_: the relay protocol, RelayCallPolicy
  /** Makes a relay watch (null while detached): on the relay protocol's port with RelayWatchPolicy. Under mu_. */
  std::function<std::shared_ptr<IRelayWatch>(RelayWatchOptions)> make_watch_;
  std::shared_ptr<PeerPort> store_port_;                   // guarded by mu_: the store's bytes, RelayStoreChannelPolicy
  std::function<void(std::function<void()>)> post_worker_; // guarded by mu_
  RelayAuthSigner signer_;                                 // guarded by mu_
  std::function<void()> on_mail_;                          // guarded by mu_
  std::vector<Clients> clients_;                           // guarded by mu_
  /** Another account's Amp relay: proven at `proven_ms` (monotonic) for `peer_id`. */
  struct Other {
    RelayId relay_id;
    std::string peer_id;
    std::shared_ptr<AmpRelayTransport> transport;
    std::shared_ptr<RelayMailboxClient> client;
    int64_t proven_ms = 0;
  };
  std::vector<Other> others_; // guarded by mu_: the newest proven last
  /** Transports handed out (ClaimTransport, a pending invite's PaymentReach), detached with the mesh. */
  std::vector<std::weak_ptr<AmpRelayTransport>> claims_; // guarded by mu_
};

} // namespace pp::delivery

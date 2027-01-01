#include "net_binding/PeerAccess.h"

#include "net_binding/AmpDirectChatTransport.h"
#include "delivery/DirectChatTargetFromContact.h"
#include "amp/L3/ChannelPolicy.h"
#include "core/people/ContactIdentity.h"
#include "core/people/ContactTypes.h"
#include "core/types/MultiaddrPeerId.h"
#include "common/runtime/AppRuntime.h"
#include "mesh/reachability/AmpObservedAddrs.h"
#include "mesh/reachability/Reachability.h"

#include <algorithm>
#include <utility>
#include "net_binding/types/Names.h"

namespace pp::net_binding {

namespace {

int64_t SteadyNowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void AppendOnce(std::vector<std::string>& into, const std::string& value) {
  if (!value.empty() && std::find(into.begin(), into.end(), value) == into.end()) {
    into.push_back(value);
  }
}

/** The addresses that name a PeerId and a host one can dial, grouped by that PeerId; the order stays, best first. */
std::vector<std::pair<std::string, std::vector<std::string>>> ByPeerIdNamed(
    const std::vector<std::string>& multiaddrs) {
  std::vector<std::pair<std::string, std::vector<std::string>>> named;
  for (const std::string& ma : multiaddrs) {
    const std::optional<std::string> peer_id = mesh::PeerIdFromAdpMultiaddr(ma);
    if (!peer_id || !mesh::IsUsableAdpListen(ma)) {
      continue; // names none, or a host nobody can dial (0.0.0.0 / :: / link-local)
    }
    auto group = std::find_if(named.begin(), named.end(), [&](const auto& g) { return g.first == *peer_id; });
    if (group == named.end()) {
      named.emplace_back(*peer_id, std::vector<std::string>{ma});
    } else {
      group->second.push_back(ma);
    }
  }
  return named;
}

} // namespace

PeerAccess::PeerAccess() {
  redirectLogger("PeerAccess");
}

PeerAccess::~PeerAccess() {
  Detach();
}

bool PeerAccess::Attach(PeerPorts* node, WorkerPost worker_post) {
  if (!node) {
    log().warning << "Attach: no node";
    return false;
  }
  if (node_ == node && DirectChat() && AccountCards()) {
    return true; // already attached to this node
  }
  Detach();
  std::shared_ptr<PeerPort> chat_port = node->Port(kDirectChatProtocolId, AmpDirectChatTransport::OpenPolicy());
  std::shared_ptr<PeerPort> card_port = node->Port(kAccountCardProtocolId, AmpAccountCardTransport::OpenPolicy());
  if (!chat_port || !card_port) {
    log().warning << "Attach: no ports on the node (the mesh is not wired)";
    return false;
  }
  node_ = node;
  if (!worker_post) {
    worker_post = [](std::function<void()> task) { AppRuntime::PostWorkerNormal(std::move(task)); };
  }
  warm_port_ = chat_port;
  warm_marks_.Bind([port = warm_port_](const std::string& peer_id) { port->Warm(peer_id); },
                   [port = warm_port_](const std::string& peer_id) { port->ClearWarm(peer_id); });

  auto cards = std::make_shared<AmpAccountCardTransport>(std::move(card_port), worker_post);
  cards->SetTargets(Targets());
  cards->Start();

  auto chat = std::make_shared<AmpDirectChatTransport>(std::move(chat_port), worker_post);
  chat->SetInboundHandler(hooks_.Bind([this](RelayEnvelope envelope, std::string from_peer_id) {
    if (ports_.inbound) {
      ports_.inbound(std::move(envelope), std::move(from_peer_id));
    }
  }));
  chat->SetTargets(Targets());
  chat->Start();
  {
    std::lock_guard lock(transports_mu_);
    account_card_ = std::move(cards);
    direct_chat_ = std::move(chat);
  }
  return true;
}

std::shared_ptr<IDirectMessageClient> PeerAccess::DirectChat() const {
  std::lock_guard lock(transports_mu_);
  return direct_chat_;
}

std::shared_ptr<IAccountCardExchange> PeerAccess::AccountCards() const {
  std::lock_guard lock(transports_mu_);
  return account_card_;
}

void PeerAccess::Detach() {
  // The transports stop serving their ports and let go of them (a port the mesh detached already touches nothing): a
  // call or a holder that still has one keeps an empty shell. Stopped outside the lock.
  std::shared_ptr<AmpDirectChatTransport> chat;
  std::shared_ptr<AmpAccountCardTransport> cards;
  {
    std::lock_guard lock(transports_mu_);
    chat = std::move(direct_chat_);
    cards = std::move(account_card_);
  }
  if (chat) {
    chat->Stop();
  }
  if (cards) {
    cards->Stop();
  }
  hooks_.InvalidateAndWait(); // a send or a Serve that copied a hook before the stop
  chat.reset();
  cards.reset();
  warm_marks_.Reset();
  warm_port_ = nullptr;
  node_ = nullptr;
}

PeerTargets PeerAccess::Targets() {
  PeerTargets targets;
  // Bound to this attach (hooks_): a bound call returns nothing, so the answer comes back through `out`.
  targets.peer_ids_of = [ids = hooks_.Bind([this](const std::string& key, std::vector<std::string>* out) {
    *out = PeerIdsOf(key);
  })](const std::string& key) {
    std::vector<std::string> out;
    ids(key, &out);
    return out;
  };
  targets.reach_of = [reach = hooks_.Bind([this](const std::string& key, const std::string& peer_id, PeerReach* out) {
    *out = ReachOf(key, peer_id);
  })](const std::string& key, const std::string& peer_id) {
    PeerReach out = PeerReach::ExistingLinkOnly;
    reach(key, peer_id, &out);
    return out;
  };
  targets.keeps_addresses = [keeps = hooks_.Bind([this](const std::string& peer_id, bool* out) {
    *out = kept_.Has(peer_id);
  })](const std::string& peer_id) {
    bool out = false;
    keeps(peer_id, &out);
    return out;
  };
  targets.book_again = hooks_.Bind([this](const std::string& peer_id) { BookAgain(peer_id); });
  return targets;
}

std::vector<std::string> PeerAccess::PeerIdsOf(const std::string& key) const {
  if (key.empty()) {
    return {};
  }
  if (!IsAccountIdentityValue(key)) {
    return {key}; // a PeerId: the port opens by it
  }
  std::vector<std::string> peer_ids;
  if (ports_.devices_of) {
    for (const std::string& device : ports_.devices_of(key)) {
      AppendOnce(peer_ids, device);
    }
  }
  if (!peer_ids.empty()) {
    return peer_ids; // its kept card says which devices are the account's
  }
  std::lock_guard lock(aliases_mu_);
  const auto it = aliases_.find(key);
  return it != aliases_.end() ? it->second : peer_ids;
}

PeerReach PeerAccess::ReachOf(const std::string& key, const std::string& peer_id) const {
  if (!address_disclosure_ || address_disclosure_->AllowsDirect(key) || address_disclosure_->AllowsDirect(peer_id)) {
    return PeerReach::Full;
  }
  return PeerReach::ExistingLinkOnly; // outside the audience: never reached actively
}

bool PeerAccess::Reaches(const std::string& peer_key) const {
  const std::shared_ptr<IDirectMessageClient> chat = DirectChat();
  return chat && chat->IsPeerReachable(peer_key);
}

bool PeerAccess::Linked(const std::string& peer_id) const {
  const std::shared_ptr<IDirectMessageClient> chat = DirectChat();
  return chat && chat->IsPeerConnected(peer_id);
}

mesh::MeshPeerLinkSnapshot PeerAccess::LinkSnapshot(const std::string& key) const {
  return ShownLink(key).second;
}

PeerLink PeerAccess::LinkOf(const std::string& key) const {
  auto [device, snap] = ShownLink(key);
  PeerLink link{.device = std::move(device)};
  switch (snap.phase) {
    case mesh::MeshPeerLinkPhase::Connected:
      link.phase = PeerLinkPhase::Linked;
      link.carried = snap.carrier_backed;
      break;
    case mesh::MeshPeerLinkPhase::Dialing:
    case mesh::MeshPeerLinkPhase::Handshaking:
      link.phase = PeerLinkPhase::Reaching; // a punch burst too
      break;
    case mesh::MeshPeerLinkPhase::Idle:
      link.phase = PeerLinkPhase::Idle;
      break;
    case mesh::MeshPeerLinkPhase::Backoff:
      link.phase = PeerLinkPhase::Waiting; // the backoff's time stays here
      break;
    case mesh::MeshPeerLinkPhase::Unavailable:
    default:
      link.phase = PeerLinkPhase::Unavailable;
      break;
  }
  return link;
}

std::pair<std::string, mesh::MeshPeerLinkSnapshot> PeerAccess::ShownLink(const std::string& key) const {
  const std::optional<pp::amp::AmpGuest> guest = node_ ? node_->Guest() : std::nullopt;
  const std::vector<std::string> peer_ids = PeerIdsOf(key);
  if (!guest || peer_ids.empty()) {
    return {};
  }
  std::string shown;
  for (const std::string& peer_id : peer_ids) {
    if (PeerTargets::Linked(*guest, peer_id)) {
      shown = peer_id;
      break;
    }
  }
  if (shown.empty()) {
    for (const std::string& peer_id : peer_ids) {
      if (guest->GetLinkSnapshot(peer_id).has_own_endpoint || kept_.Has(peer_id)) {
        shown = peer_id;
        break;
      }
    }
  }
  if (shown.empty()) {
    shown = peer_ids.front();
  }
  mesh::MeshPeerLinkSnapshot snap = mesh::ToMeshPeerLinkSnapshot(guest->GetLinkSnapshot(shown));
  if (snap.phase != mesh::MeshPeerLinkPhase::Connected && !snap.has_own_endpoint) {
    // An address booked on another peer's word is no way of the chat's: as if it were not there. A dial of it shows.
    snap.has_endpoint = false;
    if (snap.phase == mesh::MeshPeerLinkPhase::Idle || snap.phase == mesh::MeshPeerLinkPhase::Backoff) {
      snap.phase = mesh::MeshPeerLinkPhase::Unavailable;
      snap.backoff_remaining = {};
    }
  }
  if (!snap.has_own_endpoint && snap.phase == mesh::MeshPeerLinkPhase::Unavailable && kept_.Has(shown)) {
    snap.has_endpoint = true; // the dial book is given them again at the next dial (BookAgain)
    snap.phase = mesh::MeshPeerLinkPhase::Idle;
  }
  if (snap.phase != mesh::MeshPeerLinkPhase::Connected && ReachOf(key, shown) != PeerReach::Full) {
    snap.has_endpoint = false; // there is an address, but not one we may dial
  }
  if (snap.phase != mesh::MeshPeerLinkPhase::Connected) {
    snap.has_own_endpoint = snap.has_endpoint; // only an address of its own is shown
  }
  return {std::move(shown), std::move(snap)};
}

void PeerAccess::NoteAlias(const std::string& peer_key, const std::string& peer_id) {
  if (peer_id.empty() || !IsAccountIdentityValue(peer_key)) {
    return; // a PeerId names itself alone
  }
  std::lock_guard lock(aliases_mu_);
  AppendOnce(aliases_[peer_key], peer_id);
}

void PeerAccess::Book(const std::string& peer_id, const std::vector<std::string>& multiaddrs) {
  const std::optional<pp::amp::AmpGuest> guest = node_ ? node_->Guest() : std::nullopt;
  if (!guest || peer_id.empty() || multiaddrs.empty()) {
    return;
  }
  (void)guest->RegisterEndpoints(peer_id, multiaddrs); // B28: atomic best-first candidate list
}

void PeerAccess::BookAgain(const std::string& peer_id) {
  const std::optional<pp::amp::AmpGuest> guest = node_ ? node_->Guest() : std::nullopt;
  if (!guest || guest->GetLinkSnapshot(peer_id).has_own_endpoint) {
    return; // what the book has as its own may be newer than what is kept (as the lane last published it)
  }
  Book(peer_id, kept_.ForDial(peer_id));
}

void PeerAccess::RegisterEndpoint(const std::string& peer_key, const std::string& multiaddr) {
  RegisterEndpoints(peer_key, {multiaddr});
}

void PeerAccess::RegisterEndpoints(const std::string& peer_key, const std::vector<std::string>& multiaddrs) {
  if (peer_key.empty() || multiaddrs.empty()) {
    return;
  }
  // A port opens by PeerId, and the dial book takes no address without one.
  // The PeerIds the key stands for: itself, or the devices of the account's kept card; none kept: whatever is named.
  std::vector<std::string> own{peer_key};
  if (IsAccountIdentityValue(peer_key)) {
    own = ports_.devices_of ? ports_.devices_of(peer_key) : std::vector<std::string>{};
  }
  for (const auto& [peer_id, addrs] : ByPeerIdNamed(multiaddrs)) {
    if (!own.empty() && std::find(own.begin(), own.end(), peer_id) == own.end()) {
      continue;
    }
    NoteAlias(peer_key, peer_id);
    Book(peer_id, addrs);
  }
}

void PeerAccess::RegisterRankedEndpoints(const std::string& peer_key, const std::vector<std::string>& multiaddrs) {
  RegisterEndpoints(peer_key, mesh::RankAmpDialMultiaddrs(multiaddrs, mesh::CollectAmpDialLocalContext()));
}

void PeerAccess::NoteContact(const Contact& contact) {
  const DirectChatTarget target = DirectChatTargetFromContact(contact, ThreadChannel::E2ePublic);
  if (target.peer_identity_value.empty()) {
    return;
  }
  for (const std::string& peer_id : PeerIdsFromContact(contact)) {
    NoteAlias(target.peer_identity_value, peer_id);
  }
  // What a contact says of a PeerId is its own word: its addresses are for the devices proven its account's alone.
  const std::vector<std::string> proven =
      ports_.proven_devices_of ? ports_.proven_devices_of(target.peer_identity_value) : std::vector<std::string>{};
  if (proven.empty()) {
    return;
  }
  const mesh::AmpDialLocalContext local_ctx = mesh::CollectAmpDialLocalContext();
  const auto book = [&](const std::string& stated, const std::vector<std::string>& multiaddrs) {
    for (const auto& [peer_id, addrs] : ByPeerIdNamed(mesh::RankAmpDialMultiaddrs(multiaddrs, local_ctx))) {
      const bool its_own = std::find(proven.begin(), proven.end(), peer_id) != proven.end();
      if (its_own && (stated.empty() || stated == peer_id)) {
        kept_.Keep(peer_id, addrs);
        Book(peer_id, addrs);
      }
    }
  };
  for (const core::DirectoryDevice& endpoint : contact.remote.endpoints) {
    book(endpoint.peer_id, endpoint.multiaddrs);
  }
  if (contact.remote.endpoints.empty()) {
    book({}, contact.multiaddrs);
  }
}

void ForEachRankedNode(
    const std::vector<mesh::MeshDirectoryNode>& nodes,
    const std::function<void(const std::string& peer_id, const std::vector<std::string>& ranked)>& book) {
  const mesh::AmpDialLocalContext local_ctx = mesh::CollectAmpDialLocalContext();
  for (const mesh::MeshDirectoryNode& node : nodes) {
    if (node.peer_id.empty() || node.multiaddrs.empty()) {
      continue;
    }
    book(node.peer_id, mesh::RankAmpDialMultiaddrs(node.multiaddrs, local_ctx));
  }
}

void PeerAccess::RegisterNodeEndpoints(const std::vector<mesh::MeshDirectoryNode>& nodes) {
  ForEachRankedNode(nodes, [this](const std::string& peer_id, const std::vector<std::string>& ranked) {
    RegisterEndpoints(peer_id, ranked);
  });
}

void PeerAccess::NoteDirectChat(const std::string& peer_key, DirectChatEvent event) {
  switch (event) {
    case DirectChatEvent::Opened:
      WarmByKey(peer_key);
      return;
    case DirectChatEvent::Exchanged:
      NotePeerActivity(peer_key);
      return;
    case DirectChatEvent::RetryAsked:
      WarmByKey(peer_key, true);
      return;
  }
}

void PeerAccess::WarmByKey(const std::string& peer_key, bool try_now) {
  if (!node_ || peer_key.empty()) {
    return;
  }
  const int64_t now_ms = SteadyNowMs();
  for (const std::string& peer_id : PeerIdsOf(peer_key)) {
    // Asked before the mark: a device that may not learn our address is only kept warm on a link it has.
    const bool may_reach = ReachOf(peer_key, peer_id) == PeerReach::Full;
    if (may_reach || Linked(peer_id)) {
      warm_marks_.Warm(peer_id, now_ms);
    }
    if (!may_reach) {
      continue;
    }
    BookAgain(peer_id);
    // On the lane: opening a chat (or its retry) runs on the UI thread, which must not wait for it.
    if (try_now) {
      node_->TryNow(peer_id);
    } else {
      node_->Prefetch(peer_id);
    }
  }
}

void PeerAccess::NotePeerActivity(const std::string& peer_key) {
  const int64_t now_ms = SteadyNowMs();
  for (const std::string& peer_id : PeerIdsOf(peer_key)) {
    warm_marks_.Touch(peer_id, now_ms);
  }
}

void PeerAccess::TickWarmth() {
  warm_marks_.Tick(SteadyNowMs());
}

} // namespace pp::net_binding

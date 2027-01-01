#include "delivery/hub/NodeRelayAccess.h"

#include "delivery/hub/OwnerKey.h"
#include "delivery/AmpRelayIdentity.h"

#include "common/runtime/AppRuntime.h"
#include "core/error/AppError.h"
#include "core/net/RelayAudience.h"
#include "core/net/RegistrationSignPayload.h"
#include "core/net/certificate/RelayOwnership.h"
#include "core/people/OwnedRelays.h"

#include "common/Logger.h"
#include "common/Utilities.h"
#include "common/LogText.h"

#include <iterator>
#include <utility>
#include "delivery/types/Names.h"
#include "delivery/OurNodeRelays.h"

namespace pp::delivery {

namespace {

/**
 * A node relay's audience: the PeerId it was added at. Amp authenticates the PeerId it dials, and the relay's
 * certificate certified that PeerId when it was added (NodeRelaysWorkflow); a refusal is logged.
 */
class NodeRelayAudience : public IRelayAudience {
public:
  explicit NodeRelayAudience(std::string peer_id) : peer_id_(std::move(peer_id)) {}
  Roe<std::string> PeerId() override { return peer_id_; }
  void Refused(const std::string& code) override {
    logging::getLogger("NodeRelays").warning << "node relay " << pp::logging::LogId(peer_id_) << " refused: " << code;
  }

private:
  std::string peer_id_;
};

/**
 * A relay of another account's that admits us by its owner's invite: our registration (`register`) carries the invite
 * we hold to it now (the newest), every other call goes as it is.
 */
class InviteCarryingTransport : public IRelayTransport {
public:
  /** `taken`: the relay took a registration that went with the invite issued at that time. */
  InviteCarryingTransport(std::shared_ptr<IRelayTransport> inner, std::function<std::optional<RelayInvite>()> invite,
                          std::function<void(int64_t issued_at)> taken)
      : inner_(std::move(inner)), invite_(std::move(invite)), taken_(std::move(taken)) {}
  Roe<RelayAnswer> Call(const std::string_view op, const Object& body) override {
    if (op == relay_op::kRegister) {
      if (auto invite = invite_ ? invite_() : std::nullopt) {
        Object with = body;
        with.set("invite", RelayInviteToJson(*invite));
        auto answer = inner_->Call(op, with);
        if (answer && answer->status >= 200 && answer->status < 300) {
          taken_(invite->issued_at);
        }
        return answer;
      }
    }
    return inner_->Call(op, body);
  }

private:
  std::shared_ptr<IRelayTransport> inner_;
  std::function<std::optional<RelayInvite>()> invite_;
  std::function<void(int64_t issued_at)> taken_;
};

} // namespace

NodeRelayAccess::~NodeRelayAccess() {
  Close(kOwner);
}

void NodeRelayAccess::Open(const OwnerKey&, const std::string& data_dir, Ports ports) {
  Close(kOwner); // a profile reset
  ports_ = std::move(ports);
  store_ = std::make_unique<OurNodeRelaysStore>(data_dir);
  store_->Load();
  offer_marks_ = std::make_unique<RelayOfferMarks>(data_dir);
  offer_marks_->Load();
  NodeRelaysWorkflow::Ports workflow;
  workflow.main_device = ports_.main_device;
  workflow.account_id = ports_.account_id;
  workflow.identity = [this](const NodeRelayLink& link) { return CheckIdentity(link); };
  workflow.apply = [this]() -> Roe<void> {
    if (ports_.apply) {
      if (auto applied = ports_.apply(); !applied) {
        return applied;
      }
    }
    if (ports_.announce) {
      ports_.announce(); // the card's amp_relays changed
    }
    return {};
  };
  workflow.changed = ports_.changed;
  workflow_ = std::make_unique<NodeRelaysWorkflow>(*store_, std::move(workflow));
  RelayInvites::Ports invites;
  invites.account_id = ports_.account_id;
  const ProviderBytesSigner sign = [this](const ByteVector& bytes) -> Roe<std::string> {
    ProviderBytesSigner held;
    {
      std::lock_guard lock(mu_);
      held = account_ports_.sign;
    }
    return held ? held(bytes) : Roe<std::string>(Error("messaging is not up: nothing signs for the account"));
  };
  const auto account_key = [this](const std::string& account) -> std::optional<std::string> {
    std::lock_guard lock(mu_);
    return account_ports_.account_key ? account_ports_.account_key(account) : std::nullopt;
  };
  invites.sign = sign;
  invites.account_key = account_key;
  invites.open = [this](const std::string& account, const ThreadMessage& message) -> Roe<void> {
    std::function<Roe<void>(const std::string&, const ThreadMessage&)> open;
    {
      std::lock_guard lock(mu_);
      open = account_ports_.open;
    }
    return open ? open(account, message) : Roe<void>(Error("relay invite: messaging is not up"));
  };
  invites.mark = [this](const std::string& account, const RelayId& relay_id, const std::string& invitee,
                        const relay_invite::IssuedSpan& issued, const relay_invite::LineState state) {
    decltype(account_ports_.mark) mark;
    {
      std::lock_guard lock(mu_);
      mark = account_ports_.mark;
    }
    if (mark) {
      mark(account, relay_id, invitee, issued, state);
    }
  };
  invites.members = [this](const RelayId& relay_id, const NodeRelayLink& link) { return ReadMembers(relay_id, link); };
  invites.still_admitted = [this](const RelayId& relay_id) -> Roe<bool> {
    if (!payments_) {
      return Error("node relay: closed");
    }
    const auto through = store_->List().RevokedThrough(relay_id); // as the relay is asked
    auto status = payments_->Status(relay_id); // the invite goes with it: the relay says whether it still takes it
    if (!status) {
      return status.error();
    }
    if (status->revoked && invites_) {
      // The first word that we were removed: the relay goes here, before the Join adds it again. A newer invite is left.
      invites_->Revoked(relay_id, through);
      return store_->List().InviteTo(relay_id) != nullptr;
    }
    return status->outcome != RelayPayQuoteOutcome::kInviteRequired;
  };
  invites.join = [this](const RelayId& relay_id) -> Roe<void> {
    return workflow_ ? workflow_->AcceptInvite(relay_id) : Roe<void>(Error(NodeRelaysWorkflow::kClosed));
  };
  invites.invitable = [this](const std::string& account) {
    std::lock_guard lock(mu_);
    return account_ports_.invitable && account_ports_.invitable(account);
  };
  invites.revoke_at_relay = [this](const IssuedInvite& issued, const bool delete_mail) {
    return RevokeAtRelay(issued, delete_mail);
  };
  invites.drop_relay = [this](const RelayId& relay_id) {
    if (workflow_) {
      (void)workflow_->Remove(relay_id); // our membership ended: the relay goes, the card follows
    }
  };
  invites.changed = ports_.changed;
  invites_ = std::make_unique<RelayInvites>(*store_, std::move(invites));
  NodeRelayPayments::Ports payments;
  payments.account_id = ports_.account_id;
  payments.account_key = [this]() -> Roe<std::string> {
    std::function<Roe<std::string>()> own_key;
    {
      std::lock_guard lock(mu_);
      own_key = account_ports_.own_key;
    }
    return own_key ? own_key() : Roe<std::string>(Error("node relay: messaging is not up"));
  };
  payments.owner_key = account_key;
  payments.sign = sign;
  payments.reach = [this](const RelayId& relay_id) { return PaymentReach(relay_id); };
  payments.paid = [this](const RelayId& relay_id) {
    std::function<void(const std::string&)> register_now;
    {
      std::lock_guard lock(mu_);
      register_now = account_ports_.register_now;
    }
    if (register_now) {
      register_now(NodeRelayKey(relay_id));
    }
  };
  payments.revoked = [this](const RelayId& relay_id, const int64_t through) { MembershipRevoked(relay_id, through); };
  payments_ = std::make_unique<NodeRelayPayments>(*store_, *offer_marks_, std::move(payments));
}

std::vector<NodeRelayStatus> NodeRelayAccess::Status() const {
  return workflow_ ? workflow_->Status() : std::vector<NodeRelayStatus>{};
}

Roe<void> NodeRelayAccess::Add(const std::string& link_text, const OwnerWord word) {
  return workflow_ ? workflow_->Add(link_text, word) : Roe<void>(Error(NodeRelaysWorkflow::kClosed));
}

Roe<void> NodeRelayAccess::ConfirmOwner(const RelayId& relay_id) {
  return workflow_ ? workflow_->ConfirmOwner(relay_id) : Roe<void>(Error(NodeRelaysWorkflow::kClosed));
}

Roe<void> NodeRelayAccess::Remove(const RelayId& relay_id) {
  return workflow_ ? workflow_->Remove(relay_id) : Roe<void>(Error(NodeRelaysWorkflow::kClosed));
}

Roe<std::string> NodeRelayAccess::LinkText(const RelayId& relay_id) const {
  return workflow_ ? workflow_->LinkText(relay_id) : Roe<std::string>(Error(NodeRelaysWorkflow::kClosed));
}

Roe<void> NodeRelayAccess::SetDelivery(const DeliveryMode mode) {
  return workflow_ ? workflow_->SetDelivery(mode) : Roe<void>(Error(NodeRelaysWorkflow::kClosed));
}

Roe<void> NodeRelayAccess::Invite(const std::string& account_id, const RelayId& relay_id) {
  return invites_ ? invites_->Invite(account_id, relay_id) : Roe<void>(Error(NodeRelaysWorkflow::kClosed));
}

Roe<void> NodeRelayAccess::RevokeInvites(const std::string& account_id, const bool delete_mail) {
  return invites_ ? invites_->Revoke(account_id, delete_mail) : Roe<void>(Error(NodeRelaysWorkflow::kClosed));
}

std::vector<IssuedInvite> NodeRelayAccess::IssuedInvites(const RelayId& relay_id) {
  if (!invites_) {
    return {};
  }
  ReadInvitesSoon(relay_id, std::nullopt); // the person looks: who joined since, read at the relay
  return invites_->IssuedTo(relay_id);
}

void NodeRelayAccess::ReadInvitesSoon(const std::optional<RelayId>& relay_id,
                                      const std::optional<std::string>& invitee) {
  // Its own copy of the question: the next profile's opening replaces the ports, and a read may still be queued then.
  AppRuntime::PostWorkerNormal([this, ready = ports_.ready, relay_id, invitee]() {
    if (!ready || !ready()) {
      return; // the owner stops, or messaging is not up: the invites are not touched
    }
    if (invites_) {
      invites_->Read(relay_id, invitee); // each relay at most once per RelayInvites::kReadAgainMs
    }
  });
}

std::vector<ReceivedInvite> NodeRelayAccess::PendingInvites() const {
  return invites_ ? invites_->Pending() : std::vector<ReceivedInvite>{};
}

Roe<void> NodeRelayAccess::AcceptInvite(const RelayId& relay_id) {
  return invites_ ? invites_->Join(relay_id) : Roe<void>(Error(NodeRelaysWorkflow::kClosed));
}

Roe<void> NodeRelayAccess::DeclineInvite(const RelayId& relay_id) {
  return invites_ ? invites_->NotNow(relay_id) : Roe<void>(Error(NodeRelaysWorkflow::kClosed));
}

Roe<RelayEndSetOutcome> NodeRelayAccess::SetEnd(const RelayId& relay_id, const int64_t ends_at_ms) {
  return payments_ ? payments_->SetEnd(relay_id, ends_at_ms)
                   : Roe<RelayEndSetOutcome>(Error(NodeRelaysWorkflow::kClosed));
}

Roe<RelayOfferSetResult> NodeRelayAccess::SetOffer(const RelayId& relay_id, const RelayOffer& terms,
                                                   const std::optional<RelayPayTo>& pay_to) {
  return payments_ ? payments_->SetOfferResult(relay_id, terms, pay_to)
                   : Roe<RelayOfferSetResult>(Error(NodeRelaysWorkflow::kClosed));
}

void NodeRelayAccess::SetAccountPorts(const OwnerKey&, AccountPorts ports) {
  std::lock_guard lock(mu_);
  account_ports_ = std::move(ports);
}

std::shared_ptr<IRelayLink> NodeRelayAccess::OwnRelayTransport(const RelayId& relay_id, const NodeRelayLink& link) {
  const std::string key = NodeRelayKey(relay_id);
  std::lock_guard lock(mu_);
  for (const Clients& clients : clients_) {
    if (clients.key == key && clients.transport) {
      return clients.transport; // listed here
    }
  }
  if (links_ == nullptr || link.peer_id.empty()) {
    return nullptr;
  }
  // Not listed on this device (another device of ours invited): reached at the opening's link.
  if (!link.relays.empty()) {
    links_->NameRelays(link.peer_id, link.relays);
  }
  auto transport = links_->Link(link.peer_id, RelayDialHints(link.peer_id, link.addrs));
  std::erase_if(claims_, [](const std::weak_ptr<IRelayLink>& held) { return held.expired(); });
  claims_.push_back(transport);
  return transport;
}

Roe<void> NodeRelayAccess::RevokeAtRelay(const IssuedInvite& issued, const bool delete_mail) {
  const std::shared_ptr<IRelayLink> transport = OwnRelayTransport(issued.relay_id, issued.link);
  RelayAuthSigner signer;
  {
    std::lock_guard lock(mu_);
    signer = signer_;
  }
  const std::string account = ports_.account_id ? ports_.account_id() : std::string();
  const std::string& invitee = issued.invitee_account_id;
  if (!transport || account.empty()) {
    return AppError::Network(Err::Network::Unreachable, "our relay is not reached now");
  }
  NodeRelayAudience audience(issued.link.peer_id);
  const int64_t timestamp = util::NowUnixMs();
  auto signed_call =
      SignRelayCommand(&audience, signer, timestamp, [&](const std::string& peer, const pp::ExtArea& ext) {
        return BuildRelayInviteRevokeSignBytes(peer, account, invitee, delete_mail, timestamp, ext);
      });
  if (!signed_call) {
    return signed_call.error();
  }
  Object body;
  body.set("account_id", account);
  body.set("invitee_account_id", invitee);
  body.set("delete_mail", static_cast<int64_t>(delete_mail ? 1 : 0));
  PutSignedRelayCommand(body, *signed_call);
  auto answer = transport->Call("invite-revoke", body);
  if (!answer) {
    return answer.error();
  }
  if (answer->status < 200 || answer->status >= 300) {
    return Error("invite-revoke refused: " + std::to_string(answer->status) + " " + RelayRefusalCode(answer->body));
  }
  return {};
}

void NodeRelayAccess::MembershipRevoked(const RelayId& relay_id, const std::optional<int64_t> through) {
  std::function<void(std::function<void()>)> post;
  {
    std::lock_guard lock(mu_);
    post = post_worker_;
  }
  auto revoked = [this, relay_id, through]() {
    if (invites_) {
      invites_->Revoked(relay_id, through);
    }
  };
  post ? post(revoked) : revoked();
}

Roe<NodeRelayLink> NodeRelayAccess::OwnedLink(const RelayId& relay_id) const {
  const OurNodeRelaysList list = store_ ? store_->List() : OurNodeRelaysList{};
  const OurNodeRelay* relay = list.Find(relay_id);
  if (relay == nullptr) {
    return Error(NodeRelaysWorkflow::kNotListed);
  }
  const std::string ours = ports_.account_id ? ports_.account_id() : std::string();
  if (ours.empty() || relay->owner != ours) {
    return Error(NodeRelaysWorkflow::kNotOurs);
  }
  return NodeRelayLink{.peer_id = relay->peer_id, .relay_id = relay_id, .addrs = relay->addrs, .relays = relay->relays};
}

std::optional<RelayOwnerClient> NodeRelayAccess::OwnerClient(const RelayId& relay_id, const NodeRelayLink& link) {
  std::shared_ptr<IRelayLink> transport = OwnRelayTransport(relay_id, link);
  RelayAuthSigner signer;
  {
    std::lock_guard lock(mu_);
    signer = signer_;
  }
  std::string account = ports_.account_id ? ports_.account_id() : std::string();
  if (!transport || account.empty()) {
    return std::nullopt;
  }
  return RelayOwnerClient(std::move(transport), std::make_shared<NodeRelayAudience>(link.peer_id), std::move(account),
                          std::move(signer));
}

Roe<RelayOwnerStatus> NodeRelayAccess::OwnerStatus(const RelayId& relay_id) {
  auto link = OwnedLink(relay_id);
  if (!link) {
    return link.error();
  }
  std::optional<RelayOwnerClient> client = OwnerClient(relay_id, *link);
  if (!client) {
    return AppError::Network(Err::Network::Unreachable, "our relay is not reached now");
  }
  return client->Status(util::NowUnixMs());
}

Roe<NodeRelayMembers> NodeRelayAccess::OwnerMembers(const RelayId& relay_id) {
  auto link = OwnedLink(relay_id);
  if (!link) {
    return link.error();
  }
  auto members = ReadMembers(relay_id, *link);
  if (members && invites_) {
    invites_->Apply(relay_id, *members); // who joined, and who was revoked, on our lines too
  }
  return members;
}

Roe<NodeRelayMembers> NodeRelayAccess::ReadMembers(const RelayId& relay_id, const NodeRelayLink& link) {
  std::optional<RelayOwnerClient> client = OwnerClient(relay_id, link);
  if (!client) {
    return AppError::Network(Err::Network::Unreachable, "our relay is not reached now");
  }
  NodeRelayMembers all;
  std::string after;
  for (size_t page = 0; page < kMaxMemberPages; ++page) {
    auto read = client->Members(after, util::NowUnixMs());
    if (!read) {
      return read.error();
    }
    if (page == 0) {
      all.checked_at = read->checked_at;
    }
    std::move(read->members.begin(), read->members.end(), std::back_inserter(all.members));
    if (read->next_after.empty()) {
      return all;
    }
    if (read->next_after <= after) {
      return Error("owner-members: a page that does not move on");
    }
    after = std::move(read->next_after);
  }
  return Error("owner-members: more pages than are read");
}

void NodeRelayAccess::SetSigner(const OwnerKey&, RelayAuthSigner signer) {
  std::lock_guard lock(mu_);
  signer_ = std::move(signer);
  for (Clients& clients : clients_) {
    clients.mailbox->SetAuthSigner(signer_);
  }
}

void NodeRelayAccess::SetOnMail(const OwnerKey&, std::function<void()> on_mail) {
  std::lock_guard lock(mu_);
  on_mail_ = std::move(on_mail);
}

void NodeRelayAccess::AttachMesh(const OwnerKey&, std::shared_ptr<IRelayLinks> links,
                                 std::function<void(std::function<void()>)> post_worker) {
  {
    std::lock_guard lock(mu_);
    links_ = std::move(links);
    post_worker_ = std::move(post_worker);
  }
  Rebuild(kOwner);
}

void NodeRelayAccess::DetachMesh(const OwnerKey&) {
  std::vector<Clients> going;
  {
    std::lock_guard lock(mu_);
    links_ = nullptr;
    post_worker_ = nullptr;
    going = std::move(clients_);
    clients_.clear();
  }
  for (Clients& clients : going) {
    if (clients.watch) {
      clients.watch->Stop();
    }
    clients.transport->Detach(); // a poll or registration still holding the clients reaches no port
  }
  std::vector<Other> others;
  {
    std::lock_guard lock(mu_);
    others = std::move(others_);
    others_.clear();
  }
  for (Other& other : others) {
    other.transport->Detach(); // a copy still holding it reaches no port either
  }
  std::vector<std::weak_ptr<IRelayLink>> claims;
  {
    std::lock_guard lock(mu_);
    claims = std::move(claims_);
    claims_.clear();
  }
  for (const std::weak_ptr<IRelayLink>& held : claims) {
    if (const auto transport = held.lock()) {
      transport->Detach(); // a claim still under way reaches no port
    }
  }
}

void NodeRelayAccess::Rebuild(const OwnerKey&) {
  const OurNodeRelaysList list = store_ ? store_->List() : OurNodeRelaysList{};
  std::vector<Clients> going;
  {
    std::lock_guard lock(mu_);
    std::vector<Clients> next;
    for (const OurNodeRelay& relay : list.relays) {
      const std::string key = NodeRelayKey(relay.relay_id);
      if (links_ != nullptr && !relay.relays.empty()) {
        // The relays its link names, tried by the mesh when its addresses do not answer. Again at each attach: a
        // mesh started anew knows none.
        links_->NameRelays(relay.peer_id, relay.relays);
      }
      // A relay listed before keeps its clients (and its watch): a poll or a registration in flight holds them.
      auto kept = std::find_if(clients_.begin(), clients_.end(), [&key](const Clients& c) { return c.key == key; });
      if (kept != clients_.end()) {
        next.push_back(std::move(*kept));
        clients_.erase(kept);
        continue;
      }
      if (links_ == nullptr) {
        continue; // no mesh: no client
      }
      Clients clients{.key = key};
      clients.transport = links_->Link(relay.peer_id, relay.addrs);
      const auto audience = std::make_shared<NodeRelayAudience>(relay.peer_id);
      clients.relay_id = relay.relay_id;
      clients.audience = audience;
      clients.store_opener = links_->StoreOpener(relay.peer_id, relay.addrs);
      const std::string ours = ports_.account_id ? ports_.account_id() : std::string();
      clients.mailbox = std::make_shared<RelayMailboxClient>(clients.transport);
      clients.mailbox->SetAuthSigner(signer_);
      clients.mailbox->SetAudience(audience);
      if (relay.owner != ours) {
        // Another account's relay says its owner revoked us: it goes at once, off the poll's thread.
        clients.mailbox->SetOnMembershipRevoked([this, relay_id = relay.relay_id]() -> std::function<void()> {
          return [this, relay_id, through = store_->List().RevokedThrough(relay_id)]() {
            if (through) {
              MembershipRevoked(relay_id, through);
            }
          };
        });
      }
      std::shared_ptr<IRelayTransport> registering = clients.transport;
      if (relay.owner != ours) {
        // Another account's relay: we are admitted by its owner's invite, the newest we hold.
        registering = std::make_shared<InviteCarryingTransport>(
            clients.transport,
            [store = store_.get(), relay_id = relay.relay_id]() -> std::optional<RelayInvite> {
              const OurNodeRelaysList now = store->List();
              const ReceivedInvite* invite = now.InviteTo(relay_id);
              return invite ? std::optional<RelayInvite>(invite->invite) : std::nullopt;
            },
            [store = store_.get(), relay_id = relay.relay_id](const int64_t issued_at) {
              store->NoteJoinedBy(relay_id, issued_at);
            });
      }
      clients.registration = std::make_shared<RelayRegistrationClient>(registering);
      clients.registration->SetAudience(audience);
      clients.registration->SetTakesBackendLlmKey(false); // the AI service token is the org relay's
      if (relay.registration.state == RelayRegistrationRecord::State::Registered) {
        StartWatchLocked(clients);
      }
      next.push_back(std::move(clients));
    }
    going = std::move(clients_); // the relays no longer listed
    clients_ = std::move(next);
  }
  for (Clients& clients : going) {
    if (clients.watch) {
      clients.watch->Stop();
    }
  }
}

void NodeRelayAccess::StartWatchLocked(Clients& clients) {
  if (clients.watch || links_ == nullptr) {
    return;
  }
  RelayWatchOptions options;
  const OurNodeRelaysList list = store_->List();
  const OurNodeRelay* relay = list.FindKey(clients.key);
  if (relay == nullptr) {
    return;
  }
  options.relay_peer_id = relay->peer_id;
  options.hints = relay->addrs;
  options.signed_body = [mailbox = clients.mailbox, account = ports_.account_id]() -> Roe<Object> {
    const std::string account_id = account ? account() : std::string();
    if (account_id.empty()) {
      return Error("no account to watch for");
    }
    return mailbox->SignedPollInboxBody(account_id, "");
  };
  options.on_mail = [this]() {
    std::function<void()> on_mail;
    {
      std::lock_guard lock(mu_);
      on_mail = on_mail_;
    }
    if (on_mail) {
      on_mail();
    }
  };
  options.on_refused = [key = clients.key](const RelayAnswer& answer) {
    logging::getLogger("NodeRelays").warning << "watch on " << pp::delivery::RelayKeyForLog(key)
                                             << " refused: " << answer.status;
  };
  options.post_worker = post_worker_;
  options.now_ms = [] { return util::MonotonicNowMs(); };
  clients.watch = links_->Watch(std::move(options));
  clients.watch->Start();
}

void NodeRelayAccess::Close(const OwnerKey&) {
  DetachMesh(kOwner);
  if (workflow_) {
    workflow_->Close();
  }
}

std::shared_ptr<IRelayTransport> NodeRelayAccess::ClaimTransport(const NodeClaimCode& code) {
  std::lock_guard lock(mu_);
  if (links_ == nullptr || code.peer_id.empty()) {
    return nullptr;
  }
  if (!code.relays.empty()) {
    links_->NameRelays(code.peer_id, code.relays); // a node at home, reached through the relays it names
  }
  auto transport = links_->Link(code.peer_id, RelayDialHints(code.peer_id, code.addrs));
  std::erase_if(claims_, [](const std::weak_ptr<IRelayLink>& held) { return held.expired(); });
  claims_.push_back(transport);
  return transport;
}

std::optional<NodeRelayReach> NodeRelayAccess::PaymentReach(const RelayId& relay_id) {
  const OurNodeRelaysList list = store_ ? store_->List() : OurNodeRelaysList{};
  std::lock_guard lock(mu_);
  if (links_ == nullptr) {
    return std::nullopt;
  }
  if (const OurNodeRelay* listed = list.Find(relay_id)) {
    const std::string key = NodeRelayKey(relay_id);
    for (const Clients& clients : clients_) {
      if (clients.key == key && clients.transport) {
        return NodeRelayReach{.transport = clients.transport,
                              .audience = std::make_shared<NodeRelayAudience>(listed->peer_id)};
      }
    }
    return std::nullopt; // not built yet
  }
  const ReceivedInvite* invite = list.InviteTo(relay_id);
  if (invite == nullptr || invite->link.peer_id.empty()) {
    return std::nullopt;
  }
  // Invited, not added: its price may be read and a quote asked for before the person accepts.
  const NodeRelayLink& link = invite->link;
  if (!link.relays.empty()) {
    links_->NameRelays(link.peer_id, link.relays);
  }
  auto transport = links_->Link(link.peer_id, RelayDialHints(link.peer_id, link.addrs));
  std::erase_if(claims_, [](const std::weak_ptr<IRelayLink>& held) { return held.expired(); });
  claims_.push_back(transport);
  return NodeRelayReach{.transport = transport, .audience = std::make_shared<NodeRelayAudience>(link.peer_id)};
}

Roe<RelayCertificate> NodeRelayAccess::CheckIdentity(const NodeRelayLink& link) const {
  std::shared_ptr<IRelayLink> transport;
  {
    std::lock_guard lock(mu_);
    if (links_ == nullptr) {
      return AppError::Network(Err::Network::Unreachable, "the mesh is not up: no relay can be reached over Amp");
    }
    if (!link.relays.empty()) {
      links_->NameRelays(link.peer_id, link.relays);
    }
    transport = links_->Link(link.peer_id, link.addrs);
  }
  return FetchAmpRelayIdentity(*transport, link.peer_id, link.relay_id, util::NowUnixMs());
}

std::shared_ptr<IRelayClient> NodeRelayAccess::AmpClient(const OwnerKey&, const AmpRelay& relay,
                                                         const RelaySendHooks& hooks) {
  const std::string key = NodeRelayKey(relay.relay_id);
  std::shared_ptr<IRelayLink> transport;
  std::string peer_id;
  RelayAuthSigner signer;
  {
    std::lock_guard lock(mu_);
    for (const Clients& ours : clients_) {
      if (ours.key == key) {
        return ours.mailbox; // ours: registered there already
      }
    }
    const int64_t now = util::MonotonicNowMs();
    for (const Other& other : others_) {
      if (other.relay_id == relay.relay_id && now - other.proven_ms < kAmpProvenForMs) {
        other.client->SetSendHooks(hooks);
        return other.client;
      }
    }
    if (links_ == nullptr) {
      return nullptr;
    }
    // Its PeerId: what its first hint names after /p2p/ (the card's hints always end so: RelayDialHints).
    for (const std::string& hint : relay.hints) {
      if (const size_t at = hint.rfind("/p2p/"); at != std::string::npos && at + 5 < hint.size()) {
        peer_id = hint.substr(at + 5);
        break;
      }
    }
    if (peer_id.empty()) {
      return nullptr;
    }
    transport = links_->Link(peer_id, relay.hints);
    signer = signer_;
  }
  auto proven = FetchAmpRelayIdentity(*transport, peer_id, relay.relay_id, util::NowUnixMs());
  if (!proven) {
    logging::getLogger("NodeRelays").info << "Amp relay " << pp::logging::LogId(relay.relay_id.ToString())
                                          << " not proven: " << proven.error().message;
    return nullptr;
  }
  auto client = std::make_shared<RelayMailboxClient>(transport);
  client->SetAuthSigner(signer);
  client->SetAudience(std::make_shared<NodeRelayAudience>(peer_id));
  client->SetSendHooks(hooks);
  std::lock_guard lock(mu_);
  std::erase_if(others_, [&relay](const Other& other) { return other.relay_id == relay.relay_id; });
  if (others_.size() >= kMaxOtherAmpClients) {
    others_.erase(others_.begin()); // the longest proven goes
  }
  others_.push_back(Other{.relay_id = relay.relay_id,
                          .peer_id = peer_id,
                          .transport = transport,
                          .client = client,
                          .proven_ms = util::MonotonicNowMs()});
  return client;
}

std::vector<RelayInbox> NodeRelayAccess::Inboxes(const OwnerKey&) const {
  std::lock_guard lock(mu_);
  std::vector<RelayInbox> inboxes;
  for (const Clients& clients : clients_) {
    inboxes.push_back(RelayInbox{.origin = clients.key, .client = clients.mailbox});
  }
  return inboxes;
}

std::vector<RelayRegistrationsWorkflow::Relay> NodeRelayAccess::Registrations(const OwnerKey&) const {
  const OurNodeRelaysList list = store_ ? store_->List() : OurNodeRelaysList{};
  std::lock_guard lock(mu_);
  std::vector<RelayRegistrationsWorkflow::Relay> relays;
  for (const Clients& clients : clients_) {
    const OurNodeRelay* relay = list.FindKey(clients.key);
    relays.push_back({.origin = clients.key,
                      .client = clients.registration,
                      .last = relay ? relay->registration : RelayRegistrationRecord{}});
  }
  return relays;
}

std::optional<ProviderRegistrar> NodeRelayAccess::Registrar(const OwnerKey&, const std::string& key) const {
  const OurNodeRelaysList list = store_ ? store_->List() : OurNodeRelaysList{};
  const OurNodeRelay* relay = list.FindKey(key);
  if (relay == nullptr) {
    return std::nullopt;
  }
  std::lock_guard lock(mu_);
  for (const Clients& clients : clients_) {
    if (clients.key == key && clients.transport) {
      return ProviderRegistrar{.transport = clients.transport,
                               .audience = std::make_shared<NodeRelayAudience>(relay->peer_id)};
    }
  }
  return std::nullopt; // no mesh, or not built yet
}

void NodeRelayAccess::Record(const OwnerKey&, const std::string& key, const RelayRegistrationRecord& record) {
  if (!store_) {
    return;
  }
  store_->Record(key, record);
  if (record.state == RelayRegistrationRecord::State::Registered) {
    std::lock_guard lock(mu_);
    for (Clients& clients : clients_) {
      if (clients.key == key) {
        StartWatchLocked(clients); // registered now: mail can be waited for
      }
    }
  }
}

std::vector<AmpRelay> NodeRelayAccess::CardEntries() const {
  return store_ ? store_->List().CardEntries() : std::vector<AmpRelay>{};
}

DeliveryMode NodeRelayAccess::Delivery() const {
  return store_ ? store_->List().delivery : DeliveryMode::First;
}

std::string NodeRelayAccess::OwnerAt(const std::string& key) const {
  const OurNodeRelaysList list = store_ ? store_->List() : OurNodeRelaysList{};
  const OurNodeRelay* relay = list.FindKey(key);
  return relay ? relay->owner : std::string();
}

bool NodeRelayAccess::OwnedBothWays(const RelayId& relay_id, const AccountCard& card) const {
  const OurNodeRelaysList list = store_ ? store_->List() : OurNodeRelaysList{};
  const OurNodeRelay* relay = list.Find(relay_id);
  if (relay == nullptr) {
    return false;
  }
  const RelayCertificateCheck kept =
      ReceiveRelayCertificateB64(relay->certificate_b64, relay_id, util::NowUnixMs(), kRelayCertificateVersion2);
  const auto owned = ReadOwnedRelays(card.ext);
  return kept.accepted() && owned && OwnsRelayBothWays(card.keys.account_id, *owned, *kept.certificate);
}

std::vector<RelayId> NodeRelayAccess::OwnedBy(const std::string& account_id) const {
  return store_ ? store_->List().OwnedBy(account_id) : std::vector<RelayId>{};
}

std::optional<NodeRelayAccess::StoreReach> NodeRelayAccess::StoreReachOf(const OwnerKey&,
                                                                         const RelayId& relay_id) const {
  const OurNodeRelaysList list = store_ ? store_->List() : OurNodeRelaysList{};
  const auto listed = std::find_if(list.relays.begin(), list.relays.end(),
                                   [&relay_id](const OurNodeRelay& relay) { return relay.relay_id == relay_id; });
  if (listed == list.relays.end() || listed->registration.state != RelayRegistrationRecord::State::Registered) {
    return std::nullopt;
  }
  const std::string account_id = ports_.account_id ? ports_.account_id() : std::string();
  std::lock_guard lock(mu_);
  const std::string key = NodeRelayKey(relay_id);
  const auto clients =
      std::find_if(clients_.begin(), clients_.end(), [&key](const Clients& c) { return c.key == key; });
  if (clients == clients_.end() || !clients->store_opener || account_id.empty() || !signer_) {
    return std::nullopt;
  }
  return StoreReach{.relay_id = relay_id,
                    .transport = clients->transport,
                    .audience = clients->audience,
                    .opener = clients->store_opener,
                    .account_id = account_id,
                    .sign = signer_};
}

std::vector<RelayId> NodeRelayAccess::StoreRelays() const {
  std::vector<RelayId> out;
  const OurNodeRelaysList list = store_ ? store_->List() : OurNodeRelaysList{};
  for (const OurNodeRelay& relay : list.relays) {
    if (StoreReachOf(kOwner, relay.relay_id)) {
      out.push_back(relay.relay_id);
    }
  }
  return out;
}

} // namespace pp::delivery

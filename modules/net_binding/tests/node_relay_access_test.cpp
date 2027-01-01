// Our node relays at work: while the mesh is attached each relay of the list has its clients over Amp — an inbox to
// poll and a registration to keep, keyed by NodeRelayKey, never the preferred relay's — and they go with the mesh.

#include "delivery/hub/NodeRelayAccess.h"

#include "delivery/hub/OwnerKey.h"
#include "core/error/AppError.h"
#include "amp/link/InboundReply.h"
#include "mesh/testing/mesh_test_harness.h"
#include "net_binding/AmpRelayLinks.h"
#include "net_binding/AmpRelayTransport.h"
#include "peer_rpc/PeerPort.h"
#include "delivery/testing/PumpInBackground.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"
#include "core/net/testing/FakeRelaySigner.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <atomic>
#include <filesystem>
#include <functional>
#include <mutex>
#include <vector>
#include <random>
#include <string>
#include <utility>

#include "net_binding/types/Names.h"

namespace pp::net_binding {
namespace {

namespace fs = std::filesystem;

RelayId IdOf(const uint8_t fill) {
  return RelayId::FromRaw(ByteVector(kRelayIdBytes, fill)).value();
}

class NodeRelayAccessTest : public ::testing::Test {
protected:
  void SetUp() override {
    ASSERT_GE(sodium_init(), 0);
    auto created = mesh::test::AmpMeshHarness::Create();
    ASSERT_TRUE(static_cast<bool>(created));
    mesh_ = std::move(*created);
    fs::remove_all(dir_);
    {
      OurNodeRelaysStore seed(dir_.string());
      seed.Load();
      OurNodeRelaysList list;
      list.relays.push_back(OurNodeRelay{.relay_id = IdOf(0x21),
                                         .peer_id = mesh_->peer_id_b,
                                         .addrs = {mesh_->ma_b},
                                         .owner = "account:me",
                                         .certificate_b64 = "Y2VydA=="});
      ASSERT_TRUE(seed.Replace(list));
    }
    NodeRelayAccess::Ports ports;
    ports.account_id = [] { return std::string("account:me"); };
    access_.Open(kOwner, dir_.string(), std::move(ports));
  }
  void TearDown() override {
    pump_.reset();
    access_.Close(kOwner);
    if (server_) {
      server_->StopServing();
      server_.reset();
    }
    ports_a_.reset();
    ports_b_.reset();
    mesh_.reset();
    fs::remove_all(dir_);
  }

  /** The mesh is up: A's ports (its relay calls and watches) on the harness's runtime. */
  void Attach() {
    ports_a_ = AmpPeerPorts(*mesh_->runtime_a);
    access_.AttachMesh(kOwner, AmpRelayLinks(*ports_a_), {});
  }
  /** The calls block, as on a worker: the harness is driven meanwhile, as a product's driver thread does. */
  void PumpInBackground() {
    pump_ = std::make_unique<test::PumpInBackground>([this] { mesh_->PumpBoth(); });
  }
  /** B answers each relay call 200 and records it: what a call carried to the relay. */
  void ServeRelay(std::mutex& mu, std::vector<Object>& calls,
                  std::string answer = R"({"status":200,"body":{"challenge":"c1"}})");
  /** B answers each relay call as `answer` says for it, and records it. */
  void ServeRelay(std::mutex& mu, std::vector<Object>& calls, std::function<std::string(const Object& call)> answer);

  std::unique_ptr<mesh::test::AmpMeshHarness> mesh_;
  std::unique_ptr<PeerPorts> ports_a_;
  std::unique_ptr<PeerPorts> ports_b_;
  std::shared_ptr<PeerPort> server_;
  std::unique_ptr<test::PumpInBackground> pump_;
  fs::path dir_ = fs::temp_directory_path() / ("node_relay_access_" + std::to_string(std::random_device{}()));
  NodeRelayAccess access_;
};

TEST_F(NodeRelayAccessTest, WhileTheMeshIsAttachedEachRelayHasAnInboxAndARegistration) {
  EXPECT_TRUE(access_.Inboxes(kOwner).empty()) << "no mesh: no client";
  Attach();
  const std::string key = NodeRelayKey(IdOf(0x21));
  const auto inboxes = access_.Inboxes(kOwner);
  ASSERT_EQ(inboxes.size(), 1u);
  EXPECT_EQ(inboxes[0].origin, key);
  ASSERT_NE(inboxes[0].client, nullptr);
  const auto registrations = access_.Registrations(kOwner);
  ASSERT_EQ(registrations.size(), 1u);
  EXPECT_EQ(registrations[0].origin, key);
  ASSERT_NE(registrations[0].client, nullptr);
  EXPECT_FALSE(registrations[0].client->TakesBackendLlmKey()) << "the LLM token is the org relay's";
  EXPECT_EQ(access_.CardEntries().size(), 1u);
  EXPECT_EQ(access_.OwnedBy("account:me"), std::vector<RelayId>{IdOf(0x21)});

  access_.Rebuild(kOwner);
  EXPECT_EQ(access_.Inboxes(kOwner)[0].client, inboxes[0].client) << "a relay still listed keeps its clients";
}

TEST_F(NodeRelayAccessTest, TheClientsGoWithTheMeshAndOneStillHeldReachesNoPort) {
  Attach();
  // Held past the detach, as a registration in flight would hold it (register_start: unsigned, straight to the relay).
  const std::shared_ptr<IRegistrationClient> held = access_.Registrations(kOwner).at(0).client;
  access_.DetachMesh(kOwner);
  EXPECT_TRUE(access_.Inboxes(kOwner).empty());
  EXPECT_TRUE(access_.Registrations(kOwner).empty());
  const auto started = held->StartRegistration("pk", "Ann", "kem");
  ASSERT_FALSE(started);
  EXPECT_EQ(AppError::CategoryOf(started.error()), ErrorCategory::Network);
  EXPECT_EQ(static_cast<Err::Network>(started.error().code), Err::Network::Unreachable) << started.error().message;
}

TEST_F(NodeRelayAccessTest, AnAmpClientIsOursOrOneThatCanBeProven) {
  const AmpRelay ours{.relay_id = IdOf(0x21)};
  const AmpRelay theirs{.relay_id = IdOf(0x31), .hints = {"/ip4/10.0.0.9/udp/443/adp/2/p2p/QmTheirs"}};
  EXPECT_EQ(access_.AmpClient(kOwner, theirs, {}), nullptr) << "no mesh: nothing reached";
  Attach();
  EXPECT_EQ(access_.AmpClient(kOwner, ours, {}), access_.Inboxes(kOwner).at(0).client)
      << "ours: its own mailbox client";
  EXPECT_EQ(access_.AmpClient(kOwner, AmpRelay{.relay_id = IdOf(0x32), .hints = {"/ip4/10.0.0.9/udp/443/adp/2"}}, {}),
            nullptr)
      << "no PeerId in its hints: nothing to dial";
}

void NodeRelayAccessTest::ServeRelay(std::mutex& mu, std::vector<Object>& calls, std::string answer) {
  ServeRelay(mu, calls, [answer = std::move(answer)](const Object&) { return answer; });
}

void NodeRelayAccessTest::ServeRelay(std::mutex& mu, std::vector<Object>& calls,
                                     std::function<std::string(const Object& call)> answer) {
  ports_b_ = AmpPeerPorts(*mesh_->runtime_b);
  server_ = ports_b_->Port(kRpcRelayProtocolId, RelayCallPolicy());
  ASSERT_TRUE(server_->Serve([this, &mu, &calls, answer](pp::amp::PortChannel channel) {
    (void)channel.session->SetPolicy(amp::InboundReplyPolicy(pp::amp::ControlJsonChannelPolicy()));
    std::shared_ptr<pp::amp::ChannelSession> own = channel.session; // the handler holds it until it closes
    channel.session->SetFrameHandler([this, &mu, &calls, own, answer](Roe<std::vector<uint8_t>> frame) {
      const std::shared_ptr<pp::amp::ChannelSession>& session = own;
      if (!frame || !session) {
        return false;
      }
      Object call = TryParseObject(std::string(frame->begin(), frame->end())).value_or(Object{});
      {
        std::lock_guard lock(mu);
        calls.push_back(call);
      }
      const std::string reply = answer(call);
      amp::MakeInboundReply(session, mesh_->MakePostIoB())->Send(std::vector<uint8_t>(reply.begin(), reply.end()));
      return true;
    });
  }));
}

TEST_F(NodeRelayAccessTest, AFriendsRelayIsRegisteredOnWithItsOwnersInvite) {
  std::mutex mu;
  std::vector<Object> calls;
  ServeRelay(mu, calls);
  OurNodeRelaysList list = access_.Store(kOwner)->List();
  list.relays[0].owner = "account:friend";
  list.received.push_back(ReceivedInvite{.invite = RelayInvite{.relay_id = IdOf(0x21),
                                                               .provider = "account:friend",
                                                               .invitee_account_id = "account:me",
                                                               .issued_at = 1,
                                                               .expires_at = 2,
                                                               .signature = "c2ln"},
                                         .link = NodeRelayLink{.peer_id = mesh_->peer_id_b, .relay_id = IdOf(0x21)}});
  ASSERT_TRUE(access_.Store(kOwner)->Replace(list));
  Attach();
  PumpInBackground();
  const auto client = access_.Registrations(kOwner).at(0).client;
  (void)client->FinishRegistration(
      "c1", "pk", "Me", SignedRelayCommand{.sign_version = 4, .audience = mesh_->peer_id_b, .signature = "s"}, "kem");
  std::lock_guard lock(mu);
  ASSERT_EQ(calls.size(), 1u);
  EXPECT_EQ(calls[0].getString("op").value_or(""), "register");
  const Object* invite = calls[0].getObject("body") ? calls[0].getObject("body")->getObject("invite") : nullptr;
  ASSERT_NE(invite, nullptr) << "the owner's invite admits us";
  EXPECT_EQ(invite->getString("provider").value_or(""), "account:friend");
}

// A relay we are invited to and have not added: its price is read over Amp at the PeerId its link names, before the
// person accepts; that transport goes with the mesh too.
TEST_F(NodeRelayAccessTest, AnInvitedRelaysOffersAreAskedForOverAmpUntilTheMeshGoes) {
  std::mutex mu;
  std::vector<Object> calls;
  ServeRelay(mu, calls);
  OurNodeRelaysList list = access_.Store(kOwner)->List();
  list.received.push_back(ReceivedInvite{
      .invite = RelayInvite{.relay_id = IdOf(0x22),
                            .provider = "account:friend",
                            .invitee_account_id = "account:me",
                            .issued_at = 1,
                            .expires_at = 2,
                            .signature = "c2ln"},
      .link = NodeRelayLink{.peer_id = mesh_->peer_id_b, .relay_id = IdOf(0x22), .addrs = {mesh_->ma_b}}});
  ASSERT_TRUE(access_.Store(kOwner)->Replace(list));
  access_.SetAccountPorts(kOwner, {.account_key = [](const std::string& account) -> std::optional<std::string> {
                            return account == "account:friend" ? std::optional<std::string>("a2V5") : std::nullopt;
                          }});
  NodeRelayPayments* payments = access_.Payments(kOwner);
  ASSERT_NE(payments, nullptr);
  const auto down = payments->OffersAnswer(IdOf(0x22));
  ASSERT_FALSE(down);
  EXPECT_EQ(static_cast<Err::Network>(down.error().code), Err::Network::Unreachable) << "no mesh";
  Attach();
  PumpInBackground();
  const auto read = payments->OffersAnswer(IdOf(0x22));
  EXPECT_FALSE(read) << "B answers no offers list: what matters is where the call went";
  {
    std::lock_guard lock(mu);
    ASSERT_EQ(calls.size(), 1u);
    EXPECT_EQ(calls[0].getString("op").value_or(""), "offers");
  }
  access_.DetachMesh(kOwner);
  const auto after = payments->OffersAnswer(IdOf(0x22));
  ASSERT_FALSE(after);
  EXPECT_EQ(static_cast<Err::Network>(after.error().code), Err::Network::Unreachable) << after.error().message;
}

// A claim code's node (pp-specs contracts/relay/CLAIM.md): not on our list, no certificate yet; the transport dials its PeerId at its hints
// on the relay protocol, and goes with the mesh.
TEST_F(NodeRelayAccessTest, AClaimCodesNodeIsCalledOverAmpUntilTheMeshGoes) {
  const NodeClaimCode code{.peer_id = mesh_->peer_id_b, .secret = "s3cret", .addrs = {mesh_->ma_b}};
  EXPECT_EQ(access_.ClaimTransport(code), nullptr) << "no mesh: nothing reached";
  std::mutex mu;
  std::vector<Object> calls;
  ServeRelay(mu, calls);
  Attach();
  EXPECT_EQ(access_.ClaimTransport(NodeClaimCode{.secret = "s3cret"}), nullptr) << "no PeerId: nothing to dial";
  const std::shared_ptr<IRelayTransport> transport = access_.ClaimTransport(code);
  ASSERT_NE(transport, nullptr);
  const auto amp = std::dynamic_pointer_cast<AmpRelayTransport>(transport);
  ASSERT_NE(amp, nullptr);
  EXPECT_EQ(amp->RelayPeerId(), mesh_->peer_id_b);
  ASSERT_FALSE(amp->Hints().empty());
  EXPECT_TRUE(amp->Hints()[0].ends_with("/p2p/" + mesh_->peer_id_b)) << amp->Hints()[0];
  PumpInBackground();
  Object body;
  body.set("secret", std::string("s3cret"));
  ASSERT_TRUE(transport->Call("claim", body));
  {
    std::lock_guard lock(mu);
    ASSERT_EQ(calls.size(), 1u);
    EXPECT_EQ(calls[0].getString("op").value_or(""), "claim");
  }
  access_.DetachMesh(kOwner);
  const auto after = transport->Call("claim", body);
  ASSERT_FALSE(after) << "held past the detach, it reaches no port";
  EXPECT_EQ(static_cast<Err::Network>(after.error().code), Err::Network::Unreachable) << after.error().message;
  EXPECT_EQ(access_.ClaimTransport(code), nullptr);
}

TEST_F(NodeRelayAccessTest, ARevokeIsTheOwnersSignedCallToItsRelay) {
  std::mutex mu;
  std::vector<Object> calls;
  ServeRelay(mu, calls);
  access_.SetSigner(kOwner, test::FakeRelaySigner());
  Attach();
  PumpInBackground();
  OurNodeRelaysList list = access_.Store(kOwner)->List();
  list.relays[0].peer_id = mesh_->peer_id_b;
  list.issued.push_back(
      IssuedInvite{.relay_id = list.relays[0].relay_id,
                   .invitee_account_id = "account:bob",
                   .issued_at = 1,
                   .expires_at = 2,
                   .link = NodeRelayLink{.peer_id = mesh_->peer_id_b, .relay_id = list.relays[0].relay_id}});
  ASSERT_TRUE(access_.Store(kOwner)->Replace(list));
  std::vector<std::pair<std::string, relay_invite::LineState>> marked;
  access_.SetAccountPorts(
      kOwner, {.mark = [&marked](const std::string& account, const RelayId&, const std::string&,
                                 const relay_invite::IssuedSpan&,
                                 const relay_invite::LineState state) { marked.emplace_back(account, state); },
               .invitable = [](const std::string&) { return true; }});
  ASSERT_TRUE(access_.Invites(kOwner)->Revoke("account:bob", true));
  {
    std::lock_guard lock(mu);
    ASSERT_EQ(calls.size(), 1u);
    EXPECT_EQ(calls[0].getString("op").value_or(""), "invite-revoke");
    const Object* body = calls[0].getObject("body");
    ASSERT_NE(body, nullptr);
    EXPECT_EQ(body->getString("account_id").value_or(""), "account:me");
    EXPECT_EQ(body->getString("invitee_account_id").value_or(""), "account:bob");
    EXPECT_EQ(body->getIf<int64_t>("delete_mail").value_or(0), 1);
    EXPECT_FALSE(body->getString("signature").value_or("").empty()) << "signed by us";
  }
  EXPECT_TRUE(access_.Store(kOwner)->List().issued.empty()) << "nothing is sent: the relay tells the invitee";
  ASSERT_EQ(marked.size(), 1u);
  EXPECT_EQ(marked[0],
            (std::pair<std::string, relay_invite::LineState>{"account:bob", relay_invite::LineState::Ended}));
}

constexpr char kBobMember[] = R"({"status":200,"body":{"schema_version":1,"checked_at":5,"members":[)"
                              R"({"account_id":"account:bob","standing":"member","registered_at":2},)"
                              R"({"account_id":"account:me","standing":"owner","registered_at":1}]}})";

// Who joined, the owner's app reads from its relay: `owner-members` (pp-specs OWNER_STATUS.md), one signed call for
// the relay; a member there is a registration, and our line says joined.
TEST_F(NodeRelayAccessTest, AnInviteeOurRelayListsHasJoined) {
  std::mutex mu;
  std::vector<Object> calls;
  ServeRelay(mu, calls, kBobMember);
  access_.SetSigner(kOwner, test::FakeRelaySigner());
  Attach();
  PumpInBackground();
  OurNodeRelaysList list = access_.Store(kOwner)->List();
  list.issued.push_back(
      IssuedInvite{.relay_id = list.relays[0].relay_id,
                   .invitee_account_id = "account:bob",
                   .issued_at = 1,
                   .expires_at = 4102444800000,
                   .link = NodeRelayLink{.peer_id = mesh_->peer_id_b, .relay_id = list.relays[0].relay_id}});
  ASSERT_TRUE(access_.Store(kOwner)->Replace(list));
  std::vector<relay_invite::LineState> marked;
  access_.SetAccountPorts(kOwner, {.mark = [&marked](const std::string&, const RelayId&, const std::string&,
                                                     const relay_invite::IssuedSpan&,
                                                     const relay_invite::LineState state) { marked.push_back(state); },
                                   .invitable = [](const std::string&) { return true; }});
  access_.Invites(kOwner)->Check();
  {
    std::lock_guard lock(mu);
    ASSERT_EQ(calls.size(), 1u);
    EXPECT_EQ(calls[0].getString("op").value_or(""), "owner-members");
    const Object* body = calls[0].getObject("body");
    ASSERT_NE(body, nullptr);
    EXPECT_EQ(body->getString("account_id").value_or(""), "account:me") << "the owner asks";
    EXPECT_EQ(body->getString("after").value_or("?"), "");
    EXPECT_FALSE(body->getString("signature").value_or("").empty()) << "signed by us";
  }
  ASSERT_EQ(access_.Store(kOwner)->List().issued.size(), 1u);
  EXPECT_TRUE(access_.Store(kOwner)->List().issued[0].joined);
  EXPECT_EQ(marked, std::vector<relay_invite::LineState>{relay_invite::LineState::Joined});
}

// Another device of ours sent the invite: this one does not list the relay, and reads it at the opening's link.
TEST_F(NodeRelayAccessTest, AnInviteAnotherDeviceOfOursSentIsReadAtItsLink) {
  std::mutex mu;
  std::vector<Object> calls;
  ServeRelay(mu, calls, kBobMember);
  access_.SetSigner(kOwner, test::FakeRelaySigner());
  OurNodeRelaysList list = access_.Store(kOwner)->List();
  list.issued.push_back(
      IssuedInvite{.relay_id = IdOf(0x22),
                   .invitee_account_id = "account:bob",
                   .issued_at = 1,
                   .expires_at = 4102444800000,
                   .link = NodeRelayLink{.peer_id = mesh_->peer_id_b, .relay_id = IdOf(0x22), .addrs = {mesh_->ma_b}}});
  ASSERT_TRUE(access_.Store(kOwner)->Replace(list));
  ASSERT_EQ(access_.Store(kOwner)->List().Find(IdOf(0x22)), nullptr) << "not listed here";
  std::vector<relay_invite::LineState> marked;
  access_.SetAccountPorts(kOwner, {.mark = [&marked](const std::string&, const RelayId&, const std::string&,
                                                     const relay_invite::IssuedSpan&,
                                                     const relay_invite::LineState state) { marked.push_back(state); },
                                   .invitable = [](const std::string&) { return true; }});
  Attach();
  PumpInBackground();
  access_.Invites(kOwner)->Read(IdOf(0x22), std::nullopt);
  {
    std::lock_guard lock(mu);
    ASSERT_EQ(calls.size(), 1u);
    EXPECT_EQ(calls[0].getString("op").value_or(""), "owner-members");
  }
  EXPECT_TRUE(access_.Store(kOwner)->List().issued[0].joined);
  EXPECT_EQ(marked, std::vector<relay_invite::LineState>{relay_invite::LineState::Joined});
}

// The owner reads its relay (pp-specs OWNER_STATUS.md): the node's snapshot, and every member page by page, as data.
// The member list is applied to our invites there: a member joined, a revoked one ended.
TEST_F(NodeRelayAccessTest, TheOwnerReadsItsRelaysStatusAndEveryMember) {
  std::mutex mu;
  std::vector<Object> calls;
  ServeRelay(mu, calls, [](const Object& call) -> std::string {
    const std::string op = call.getString("op").value_or("");
    const Object* body = call.getObject("body");
    const std::string after = body != nullptr ? body->getString("after").value_or("") : "";
    if (op == "owner-status") {
      return R"({"status":200,"body":{"schema_version":1,"checked_at":7,"version":"11.4.0","started_at":3,)"
             R"("reach":{"answer":"direct","path":"mapped","basis":"probed"},"in_use":{"accounts":3}}})";
    }
    if (op == "owner-members" && after.empty()) {
      return R"({"status":200,"body":{"schema_version":1,"checked_at":5,"members":[)"
             R"({"account_id":"account:bob","standing":"member","registered_at":2}],"next_after":"account:bob"}})";
    }
    if (op == "owner-members" && after == "account:bob") {
      return R"({"status":200,"body":{"schema_version":1,"checked_at":6,"members":[)"
             R"({"account_id":"account:carol","standing":"revoked","revoked_why":"removed","registered_at":2},)"
             R"({"account_id":"account:me","standing":"owner","registered_at":1}]}})";
    }
    return R"({"status":400,"body":{"error":"x","code":"invalid_request"}})";
  });
  access_.SetSigner(kOwner, test::FakeRelaySigner());
  OurNodeRelaysList list = access_.Store(kOwner)->List();
  const NodeRelayLink link{.peer_id = mesh_->peer_id_b, .relay_id = IdOf(0x21)};
  list.issued.push_back(IssuedInvite{
      .relay_id = IdOf(0x21), .invitee_account_id = "account:bob", .issued_at = 1, .expires_at = 9, .link = link});
  list.issued.push_back(IssuedInvite{.relay_id = IdOf(0x21),
                                     .invitee_account_id = "account:carol",
                                     .issued_at = 1,
                                     .expires_at = 9,
                                     .link = link,
                                     .joined = true});
  ASSERT_TRUE(access_.Store(kOwner)->Replace(list));
  std::vector<std::pair<std::string, relay_invite::LineState>> marked;
  access_.SetAccountPorts(
      kOwner, {.mark = [&marked](const std::string& account, const RelayId&, const std::string&,
                                 const relay_invite::IssuedSpan&,
                                 const relay_invite::LineState state) { marked.emplace_back(account, state); },
               .invitable = [](const std::string&) { return true; }});
  Attach();
  PumpInBackground();

  auto status = access_.OwnerStatus(IdOf(0x21));
  ASSERT_TRUE(status) << status.error().message;
  EXPECT_EQ(status->checked_at, 7);
  EXPECT_EQ(status->version, "11.4.0");
  EXPECT_EQ(status->started_at, 3);
  ASSERT_TRUE(status->reach);
  EXPECT_EQ(status->reach->path, RelayReachPath::kMapped);
  EXPECT_EQ(status->in_use->accounts, 3u);
  EXPECT_FALSE(status->store) << "absent: left out";

  auto members = access_.OwnerMembers(IdOf(0x21));
  ASSERT_TRUE(members) << members.error().message;
  EXPECT_EQ(members->checked_at, 5) << "the first page's";
  ASSERT_EQ(members->members.size(), 3u) << "every page";
  ASSERT_NE(members->Find("account:carol"), nullptr);
  EXPECT_EQ(members->Find("account:carol")->standing, RelayMemberStanding::kRevoked);
  EXPECT_EQ(members->Find("account:carol")->revoked_why, RelayRevokedWhy::kRemoved);
  {
    std::lock_guard lock(mu);
    ASSERT_EQ(calls.size(), 3u);
    EXPECT_EQ(calls[0].getString("op").value_or(""), "owner-status");
    EXPECT_EQ(calls[2].getObject("body")->getString("after").value_or(""), "account:bob") << "the next page";
  }
  ASSERT_EQ(access_.Store(kOwner)->List().issued.size(), 1u) << "the revoked member's invite ended";
  EXPECT_TRUE(access_.Store(kOwner)->List().issued[0].joined) << "Bob joined";
  using Line = std::pair<std::string, relay_invite::LineState>;
  EXPECT_EQ(marked, (std::vector<Line>{{"account:bob", relay_invite::LineState::Joined},
                                       {"account:carol", relay_invite::LineState::Ended}}));
}

// Only a relay of ours on our list is read; one whose certificate names another owner refuses us (`owner_only`, typed).
TEST_F(NodeRelayAccessTest, OnlyOurListedRelayIsReadAndItsOwnerOnlyRefusalIsTyped) {
  std::mutex mu;
  std::vector<Object> calls;
  ServeRelay(mu, calls, R"({"status":403,"body":{"error":"x","code":"owner_only"}})");
  access_.SetSigner(kOwner, test::FakeRelaySigner());
  OurNodeRelaysList list = access_.Store(kOwner)->List();
  list.relays.push_back(OurNodeRelay{.relay_id = IdOf(0x23), .peer_id = mesh_->peer_id_b, .owner = "account:friend"});
  ASSERT_TRUE(access_.Store(kOwner)->Replace(list));

  EXPECT_EQ(access_.OwnerStatus(IdOf(0x22)).error().message, NodeRelaysWorkflow::kNotListed);
  EXPECT_EQ(access_.OwnerMembers(IdOf(0x23)).error().message, NodeRelaysWorkflow::kNotOurs) << "a friend's";
  EXPECT_EQ(static_cast<Err::Network>(access_.OwnerMembers(IdOf(0x21)).error().code), Err::Network::Unreachable)
      << "no mesh";

  Attach();
  PumpInBackground();
  auto status = access_.OwnerStatus(IdOf(0x21));
  ASSERT_FALSE(status);
  EXPECT_TRUE(IsOwnerOnly(status.error())) << status.error().message;
  auto members = access_.OwnerMembers(IdOf(0x21));
  ASSERT_FALSE(members);
  EXPECT_TRUE(IsOwnerOnly(members.error()));
  std::lock_guard lock(mu);
  EXPECT_EQ(calls.size(), 2u);
}

// A friend's relay whose owner revoked us says so on each poll's answer: the relay goes at once, as for a provider's
// `receipt_revoked`, and the invite's line says ended. The mail still waiting is served with it.
TEST_F(NodeRelayAccessTest, AFriendsRelayThatSaysWeWereRevokedGoesAtOnce) {
  std::mutex mu;
  std::vector<Object> calls;
  ServeRelay(mu, calls, R"({"status":200,"body":{"messages":[],"next_cursor":"c9","membership":"revoked"}})");
  OurNodeRelaysList list = access_.Store(kOwner)->List();
  list.relays[0].owner = "account:friend";
  list.received.push_back(ReceivedInvite{.invite = RelayInvite{.relay_id = IdOf(0x21),
                                                               .provider = "account:friend",
                                                               .invitee_account_id = "account:me",
                                                               .issued_at = 1,
                                                               .expires_at = 2,
                                                               .signature = "c2ln"},
                                         .link = NodeRelayLink{.peer_id = mesh_->peer_id_b, .relay_id = IdOf(0x21)}});
  ASSERT_TRUE(access_.Store(kOwner)->Replace(list));
  std::vector<std::pair<std::string, relay_invite::LineState>> marked;
  access_.SetAccountPorts(
      kOwner, {.mark = [&marked](const std::string& account, const RelayId&, const std::string&,
                                 const relay_invite::IssuedSpan&,
                                 const relay_invite::LineState state) { marked.emplace_back(account, state); }});
  access_.SetSigner(kOwner, test::FakeRelaySigner());
  Attach();
  PumpInBackground();
  const auto polled = access_.Inboxes(kOwner).at(0).client->PollInbox("account:me", "");
  ASSERT_TRUE(polled) << polled.error().message;
  EXPECT_EQ(polled->next_cursor, "c9") << "its answer is read as ever";
  EXPECT_TRUE(access_.Store(kOwner)->List().relays.empty()) << "the relay is no longer used";
  EXPECT_TRUE(access_.Store(kOwner)->List().received.empty());
  ASSERT_EQ(marked.size(), 1u);
  EXPECT_EQ(marked[0],
            (std::pair<std::string, relay_invite::LineState>{"account:friend", relay_invite::LineState::Ended}));
}

// A poll's answer speaks of when it was asked: a registration the relay took meanwhile is not what it says was revoked.
TEST_F(NodeRelayAccessTest, ARegistrationTakenWhileAPollIsAskedIsNotWhatItSaysWasRevoked) {
  std::mutex mu;
  std::vector<Object> calls;
  std::atomic<bool> registers{true};
  ServeRelay(mu, calls, [&](const Object&) -> std::string {
    if (registers.exchange(false)) {
      access_.Store(kOwner)->NoteJoinedBy(IdOf(0x21), 1);
    }
    return R"({"status":200,"body":{"messages":[],"next_cursor":"c9","membership":"revoked"}})";
  });
  OurNodeRelaysList list = access_.Store(kOwner)->List();
  list.relays[0].owner = "account:friend";
  list.relays[0].joined_by = 0;
  list.received.push_back(ReceivedInvite{.invite = RelayInvite{.relay_id = IdOf(0x21),
                                                               .provider = "account:friend",
                                                               .invitee_account_id = "account:me",
                                                               .issued_at = 1,
                                                               .expires_at = 2,
                                                               .signature = "c2ln"},
                                         .link = NodeRelayLink{.peer_id = mesh_->peer_id_b, .relay_id = IdOf(0x21)}});
  ASSERT_TRUE(access_.Store(kOwner)->Replace(list));
  access_.SetSigner(kOwner, test::FakeRelaySigner());
  Attach();
  PumpInBackground();
  const std::shared_ptr<IRelayClient> inbox = access_.Inboxes(kOwner).at(0).client;
  ASSERT_TRUE(inbox->PollInbox("account:me", ""));
  ASSERT_EQ(access_.Store(kOwner)->List().relays.size(), 1u) << "just joined: it stays";
  EXPECT_EQ(access_.Store(kOwner)->List().relays[0].joined_by, 1);
  EXPECT_EQ(access_.Store(kOwner)->List().received.size(), 1u);

  ASSERT_TRUE(inbox->PollInbox("account:me", ""));
  EXPECT_TRUE(access_.Store(kOwner)->List().relays.empty()) << "said of this registration now: it goes";
}

/** The relays named on a node's ports, each with its peer, in order. */
struct NamedLog {
  std::mutex mu;
  std::vector<std::pair<std::string, std::vector<std::string>>> named;

  std::vector<std::pair<std::string, std::vector<std::string>>> Taken() {
    std::lock_guard lock(mu);
    return std::exchange(named, {});
  }
};

/** A port recording the relays named on it (Amp's underneath, which has none to try). */
class NamingPort final : public PeerPort {
public:
  NamingPort(std::shared_ptr<PeerPort> inner, std::shared_ptr<NamedLog> log)
      : inner_(std::move(inner)), log_(std::move(log)) {}
  const std::string& ProtocolId() const override { return inner_->ProtocolId(); }
  bool Serve(pp::amp::ProtocolPort::Inbound on_inbound) override { return inner_->Serve(std::move(on_inbound)); }
  void StopServing() override { inner_->StopServing(); }
  void Open(const std::string& peer_id, PeerReach reach, std::chrono::milliseconds within,
            pp::amp::PortHandlers handlers, mesh::MeshPortOpenCb done) override {
    inner_->Open(peer_id, reach, within, std::move(handlers), std::move(done));
  }
  void Warm(const std::string& peer_id) override { inner_->Warm(peer_id); }
  void ClearWarm(const std::string& peer_id) override { inner_->ClearWarm(peer_id); }
  std::optional<pp::amp::AmpGuest> Guest() const override { return inner_->Guest(); }
  void NameRelays(const std::string& peer_id, const std::vector<std::string>& relays) override {
    std::lock_guard lock(log_->mu);
    log_->named.emplace_back(peer_id, relays);
  }

private:
  std::shared_ptr<PeerPort> inner_;
  std::shared_ptr<NamedLog> log_;
};

/** The node's ports, recording what each was made with and the relays named on them (Amp's underneath). */
class RecordingPorts final : public PeerPorts {
public:
  explicit RecordingPorts(pp::amp::AmpRuntime& runtime) : inner_(AmpPeerPorts(runtime)) {}
  std::shared_ptr<PeerPort> Port(const std::string& protocol_id, pp::amp::ChannelPolicy policy) override {
    made.emplace_back(protocol_id, policy);
    return std::make_shared<NamingPort>(inner_->Port(protocol_id, std::move(policy)), log);
  }
  std::optional<pp::amp::AmpGuest> Guest() const override { return inner_->Guest(); }
  void Prefetch(const std::string& peer_id) override { inner_->Prefetch(peer_id); }

  std::vector<std::pair<std::string, pp::amp::ChannelPolicy>> made;
  std::shared_ptr<NamedLog> log = std::make_shared<NamedLog>();

private:
  std::unique_ptr<PeerPorts> inner_;
};

// A node at home that nothing outside can dial is reached through the relays its link or claim code names: they are
// named to the mesh before it is dialled, for a listed node again at each attach (a mesh started anew knows none).
// None named: nothing is said, so relays the mesh learnt for the peer elsewhere are kept.
TEST_F(NodeRelayAccessTest, TheRelaysANodeNamesAreNamedToTheMeshBeforeItIsDialled) {
  const std::string relay_a = "Qm" + std::string(44, 'a');
  const std::string relay_b = "Qm" + std::string(44, 'b');
  using Named = std::vector<std::pair<std::string, std::vector<std::string>>>;
  RecordingPorts ports(*mesh_->runtime_a);
  access_.AttachMesh(kOwner, AmpRelayLinks(ports), {});
  EXPECT_TRUE(ports.log->Taken().empty()) << "the listed node names none";

  NodeClaimCode code{.peer_id = mesh_->peer_id_b, .secret = "s3cret", .addrs = {mesh_->ma_b}};
  ASSERT_NE(access_.ClaimTransport(code), nullptr);
  EXPECT_TRUE(ports.log->Taken().empty()) << "a code naming none";
  code.relays = {relay_a};
  ASSERT_NE(access_.ClaimTransport(code), nullptr);
  EXPECT_EQ(ports.log->Taken(), (Named{{mesh_->peer_id_b, {relay_a}}}));

  OurNodeRelaysList list = access_.Store(kOwner)->List();
  list.relays[0].relays = {relay_a, relay_b};
  ASSERT_TRUE(access_.Store(kOwner)->Replace(list));
  access_.DetachMesh(kOwner);
  access_.AttachMesh(kOwner, AmpRelayLinks(ports), {});
  EXPECT_EQ(ports.log->Taken(), (Named{{mesh_->peer_id_b, {relay_a, relay_b}}})) << "named again at the attach";
  access_.DetachMesh(kOwner);
  EXPECT_EQ(access_.ClaimTransport(code), nullptr) << "no mesh: nothing named, nothing dialled";
  EXPECT_TRUE(ports.log->Taken().empty());
}

// The wire as released relays see it: the relay protocol, a call's channel (one answer, 8 s) and a watch's (held, no
// read timeout, its link kept warm).
TEST_F(NodeRelayAccessTest, ItOpensTheRelayProtocolWithTheReleasedPolicies) {
  RecordingPorts ports(*mesh_->runtime_a);
  access_.AttachMesh(kOwner, AmpRelayLinks(ports), {});
  ASSERT_EQ(ports.made.size(), 3u);
  EXPECT_EQ(ports.made[0].first, "/pp/rpc/relay/1.0.0");
  EXPECT_EQ(ports.made[1].first, "/pp/rpc/relay/1.0.0");
  EXPECT_EQ(ports.made[2].first, "/pp/relay-store/1.0.0");
  const pp::amp::ChannelPolicy& call = ports.made[0].second;
  EXPECT_EQ(call.cls, pp::amp::ChannelClass::Control);
  EXPECT_TRUE(call.read_once);
  EXPECT_EQ(call.max_message_bytes, pp::amp::AmpChannelLimits::kMaxChatStreamJsonBytes);
  EXPECT_EQ(call.read_timeout, std::chrono::milliseconds(8000));
  EXPECT_EQ(call.keepalive, pp::amp::KeepaliveTier::None);
  const pp::amp::ChannelPolicy& watch = ports.made[1].second;
  EXPECT_EQ(watch.cls, pp::amp::ChannelClass::Control);
  EXPECT_FALSE(watch.read_once);
  EXPECT_EQ(watch.max_message_bytes, pp::amp::AmpChannelLimits::kMaxChatStreamJsonBytes);
  EXPECT_EQ(watch.read_timeout, std::chrono::milliseconds(0));
  EXPECT_EQ(watch.keepalive, pp::amp::KeepaliveTier::Warm);
  const pp::amp::ChannelPolicy& store = ports.made[2].second;
  EXPECT_EQ(store.cls, pp::amp::ChannelClass::Bulk);
  EXPECT_EQ(store.read_timeout, std::chrono::milliseconds(0));
  access_.DetachMesh(kOwner);
}

TEST_F(NodeRelayAccessTest, ARelaysStoreIsReachedOnlyWhereOurRegistrationStands) {
  access_.SetSigner(kOwner, test::FakeRelaySigner());
  EXPECT_FALSE(access_.StoreReachOf(kOwner, IdOf(0x21))) << "no mesh";
  Attach();
  EXPECT_FALSE(access_.StoreReachOf(kOwner, IdOf(0x21))) << "not registered there yet";
  EXPECT_TRUE(access_.StoreRelays().empty());

  access_.Record(kOwner, NodeRelayKey(IdOf(0x21)),
                 RelayRegistrationRecord{.state = RelayRegistrationRecord::State::Registered, .at_ms = 5});
  const auto reach = access_.StoreReachOf(kOwner, IdOf(0x21));
  ASSERT_TRUE(reach.has_value());
  EXPECT_EQ(reach->relay_id, IdOf(0x21));
  EXPECT_EQ(reach->account_id, "account:me");
  ASSERT_NE(reach->audience, nullptr);
  EXPECT_EQ(reach->audience->PeerId().value(), mesh_->peer_id_b);
  EXPECT_NE(reach->opener, nullptr);
  EXPECT_NE(reach->transport, nullptr);
  EXPECT_EQ(access_.StoreRelays(), std::vector<RelayId>{IdOf(0x21)});
  EXPECT_FALSE(access_.StoreReachOf(kOwner, IdOf(0x22))) << "not listed";

  access_.DetachMesh(kOwner);
  EXPECT_FALSE(access_.StoreReachOf(kOwner, IdOf(0x21))) << "the mesh went";
}

TEST_F(NodeRelayAccessTest, ARegistrationIsKeptForItsRelayOnly) {
  Attach();
  const std::string key = NodeRelayKey(IdOf(0x21));
  access_.Record(kOwner, key,
                 RelayRegistrationRecord{
                     .state = RelayRegistrationRecord::State::Registered, .registration_id = "r1", .at_ms = 5});
  access_.Record(kOwner, "https://relay.example.org/api/relay", RelayRegistrationRecord{.at_ms = 6});
  EXPECT_EQ(access_.Store(kOwner)->List().relays[0].registration.registration_id, "r1");
  EXPECT_EQ(access_.Registrations(kOwner)[0].last.registration_id, "r1") << "what it answered rides the next SetRelays";
}

} // namespace
} // namespace pp::net_binding

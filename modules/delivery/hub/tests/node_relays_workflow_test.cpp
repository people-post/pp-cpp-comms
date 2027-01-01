// Adding and removing our node relays: by the relay's link, checked over Amp first, our own relays only for now, and
// the services follow the list or the change is undone.

#include "delivery/hub/NodeRelaysWorkflow.h"

#include "core/crypto/CryptoUtil.h"
#include "core/crypto/MlDsa.h"
#include "core/error/AppError.h"
#include "core/net/certificate/RelayOwnership.h"
#include "core/crypto/TypedBlob.h"
#include "crypto/PeerId.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <vector>

#include "delivery/types/Names.h"

namespace pp::delivery {
namespace {

namespace fs = std::filesystem;

constexpr int64_t kNow = 1'800'000'000'000;
constexpr const char kMe[] = "account:me";

MlDsaKeyPair KeysOf(const uint8_t seed) {
  return MlDsa::GenerateKeyPairFromSeed(ByteVector(pp::crypto::kMlDsa65SeedBytes, seed)).value();
}

/** A relay at home: a 1-of-1 operator set, version 2 with the Amp binding only, `owner` its owner (or none). */
struct HomeRelay {
  uint8_t seed = 0x31;
  std::string owner = kMe;
  std::vector<std::string> relays; // the relays its link names

  OperatorSet Set() const {
    return MakeOperatorSet(1, {TypedSigningPublicKey(KeysOf(seed).public_key).value()}).value();
  }
  std::string PeerId() const {
    return pp::crypto::PeerIdFromMlDsaPublicKey(KeysOf(static_cast<uint8_t>(seed + 1)).public_key).value();
  }
  RelayCertificate Certificate() const {
    RelayCertificateBody body{
        .founding = Set(),
        .changes = {},
        .sequence = 1,
        .issued_at = kNow - 1000,
        .expires_at = 0,
        .origins = {},
        .transport_key = TypedSigningPublicKey(KeysOf(static_cast<uint8_t>(seed + 1)).public_key).value(),
        .signing_key = TypedSigningPublicKey(KeysOf(0x7E).public_key).value(),
        .ext = {}};
    body.version = kRelayCertificateVersion2;
    body.bindings = kRelayBindingAmp;
    if (!owner.empty()) {
      body.ext = WithRelayOwner({}, owner).value();
    }
    const ByteVector blob =
        SignRelayCertificate(body, {{.signer_index = 0, .secret_key = KeysOf(seed).secret_key}}).value();
    return *ReceiveRelayCertificate(blob, RelayId{}, kNow, kRelayCertificateVersion2).certificate;
  }
  std::string Link() const {
    return EncodeRelayLink(NodeRelayLink{.peer_id = PeerId(),
                                         .relay_id = Set().Id(),
                                         .addrs = {"/ip4/10.0.0.2/udp/443/adp/2"},
                                         .relays = relays})
        .value();
  }
};

class NodeRelaysWorkflowTest : public ::testing::Test {
protected:
  void SetUp() override {
    ASSERT_GE(sodium_init(), 0);
    fs::remove_all(dir_);
    store_.Load();
  }
  void TearDown() override { fs::remove_all(dir_); }

  NodeRelaysWorkflow::Ports Ports() {
    NodeRelaysWorkflow::Ports ports;
    ports.main_device = [this] { return main_; };
    ports.account_id = [] { return std::string(kMe); };
    ports.identity = [this](const NodeRelayLink& link) -> Roe<RelayCertificate> {
      asked_.push_back(link);
      if (!identity_error_.message.empty()) {
        return identity_error_;
      }
      return relay_.Certificate();
    };
    ports.apply = [this]() -> Roe<void> {
      ++applied_;
      return apply_ok_ ? Roe<void>() : Roe<void>(Error("the services did not follow"));
    };
    ports.leave = [this](const OurNodeRelay& relay) { left_.push_back(relay.relay_id); };
    ports.changed = [this] { ++changed_; };
    return ports;
  }

  /** `relay_` as a row of the list, `owner` its owner; nothing said of it by the person. */
  OurNodeRelay Kept(const std::string& owner) const {
    return OurNodeRelay{.relay_id = relay_.Set().Id(),
                        .peer_id = relay_.PeerId(),
                        .owner = owner,
                        .certificate_b64 = relay_.Certificate().ToBase64()};
  }
  /** An invite of `provider` to `relay_`, held. */
  void HoldInvite(const std::string& provider) {
    OurNodeRelaysList list = store_.List();
    list.received = {ReceivedInvite{
        .invite = RelayInvite{.relay_id = relay_.Set().Id(), .provider = provider, .invitee_account_id = kMe},
        .link = FindRelayLink(relay_.Link()).value()}};
    ASSERT_TRUE(store_.Replace(list));
  }
  /** The list's file, byte for byte; "" when there is none. */
  std::string File() const {
    std::ifstream in(dir_ / "our_node_relays.json", std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  }
  /** `store_` and its file are as before: no row, nothing for the card, no service told, no page either. */
  void ExpectNothingWritten(const std::string& file_before) {
    EXPECT_EQ(File(), file_before);
    EXPECT_TRUE(store_.List().relays.empty());
    EXPECT_TRUE(store_.List().CardEntries().empty());
    EXPECT_TRUE(store_.List().OwnedBy(kMe).empty());
    EXPECT_EQ(applied_, 0) << "the registrations and the card follow this alone";
    EXPECT_EQ(changed_, 0);
    EXPECT_TRUE(left_.empty());
  }

  fs::path dir_ = fs::temp_directory_path() / ("node_relays_wf_" + std::to_string(std::random_device{}()));
  OurNodeRelaysStore store_{dir_.string()};
  HomeRelay relay_;
  bool main_ = true;
  bool apply_ok_ = true;
  Error identity_error_{""};
  std::vector<NodeRelayLink> asked_;
  std::vector<RelayId> left_;
  int applied_ = 0;
  int changed_ = 0;
};

// A node at home that nothing outside can dial names the relays holding its reservations: they are kept with it, as
// the mesh keeps them, for each dial after.
TEST_F(NodeRelaysWorkflowTest, TheRelaysItsLinkNamesAreKeptWithIt) {
  const std::string relay_a = "Qm" + std::string(44, 'a');
  const std::string relay_b = "Qm" + std::string(44, 'b');
  relay_.relays = {relay_a, relay_.PeerId(), relay_a, relay_b};
  NodeRelaysWorkflow workflow(store_, Ports());
  ASSERT_TRUE(workflow.Add(relay_.Link(), OwnerWord::Mine));
  ASSERT_EQ(asked_.size(), 1u);
  EXPECT_FALSE(asked_[0].relays.empty()) << "the identity check dials through them too";
  const OurNodeRelaysList list = store_.List();
  ASSERT_EQ(list.relays.size(), 1u);
  EXPECT_EQ(list.relays[0].relays, (std::vector<std::string>{relay_a, relay_b})) << "not itself, not twice";
}

// The link of our relay, to share: made from the relay as kept, read back by the decoder as the same relay; a relay
// not listed, or another account's, has none.
TEST_F(NodeRelaysWorkflowTest, OurRelaysLinkTextRoundTripsThroughTheDecoder) {
  const std::string relay_a = "Qm" + std::string(44, 'a');
  relay_.relays = {relay_a};
  NodeRelaysWorkflow workflow(store_, Ports());
  ASSERT_TRUE(workflow.Add(relay_.Link(), OwnerWord::Mine));
  const RelayId relay_id = relay_.Set().Id();
  auto text = workflow.LinkText(relay_id);
  ASSERT_TRUE(text) << text.error().message;
  auto link = FindRelayLink(*text);
  ASSERT_TRUE(link) << *text;
  const OurNodeRelaysList listed = store_.List();
  ASSERT_EQ(listed.relays.size(), 1u);
  const OurNodeRelay& kept = listed.relays[0];
  EXPECT_EQ(link->relay_id, relay_id);
  EXPECT_EQ(link->peer_id, kept.peer_id);
  EXPECT_EQ(link->addrs, kept.addrs);
  EXPECT_EQ(link->relays, kept.relays);
  EXPECT_EQ(EncodeRelayLink(*link).value(), *text) << "the same text again";

  EXPECT_EQ(workflow.LinkText(RelayId::FromRaw(ByteVector(kRelayIdBytes, 0x77)).value()).error().message,
            NodeRelaysWorkflow::kNotListed)
      << "unknown";
  OurNodeRelaysList list = store_.List();
  list.relays[0].owner = "account:someone-else";
  ASSERT_TRUE(store_.Replace(list));
  EXPECT_EQ(workflow.LinkText(relay_id).error().message, NodeRelaysWorkflow::kNotListed) << "not ours";
}

TEST_F(NodeRelaysWorkflowTest, OurRelaysLinkAddsItCheckedAndTheServicesFollow) {
  NodeRelaysWorkflow workflow(store_, Ports());
  ASSERT_TRUE(workflow.Add("My relay at home: " + relay_.Link(), OwnerWord::Mine)) << "found inside a line";
  ASSERT_EQ(asked_.size(), 1u);
  EXPECT_EQ(asked_[0].peer_id, relay_.PeerId());
  const OurNodeRelaysList list = store_.List();
  ASSERT_EQ(list.relays.size(), 1u);
  EXPECT_EQ(list.relays[0].relay_id, relay_.Set().Id());
  EXPECT_EQ(list.relays[0].owner, kMe);
  EXPECT_EQ(list.relays[0].addrs, std::vector<std::string>{"/ip4/10.0.0.2/udp/443/adp/2/p2p/" + relay_.PeerId()});
  EXPECT_FALSE(list.relays[0].certificate_b64.empty());
  EXPECT_FALSE(list.relays[0].joined_by) << "ours: no invite";
  EXPECT_EQ(applied_, 1);
  EXPECT_EQ(changed_, 1);

  const auto status = workflow.Status();
  ASSERT_EQ(status.size(), 1u);
  EXPECT_TRUE(status[0].ours);
  EXPECT_TRUE(status[0].owner_confirmed);
  EXPECT_EQ(status[0].owner, kMe);
  EXPECT_FALSE(status[0].polled);
  EXPECT_FALSE(status[0].reachable) << "not polled yet";
  workflow.NotePolled(status[0].key, false);
  EXPECT_TRUE(workflow.Status()[0].polled);
  EXPECT_FALSE(workflow.Status()[0].reachable) << "its poll failed";
  workflow.NotePolled(status[0].key, true);
  EXPECT_TRUE(workflow.Status()[0].reachable);

  EXPECT_EQ(workflow.Add(relay_.Link(), OwnerWord::NotGiven).error().message,
            RelayListProblemCode(RelayListProblem::AlreadyListed))
      << "listed: nothing is asked of the person";
  EXPECT_TRUE(list.relays[0].relays.empty()) << "its link names no relays";
  EXPECT_EQ(asked_.size(), 1u) << "the list's refusal before asking the relay";
}

TEST_F(NodeRelaysWorkflowTest, WhatIsNotOursOrNotProvenIsRefusedWithItsCode) {
  NodeRelaysWorkflow workflow(store_, Ports());
  EXPECT_EQ(workflow.Add("no link here", OwnerWord::NotGiven).error().message, NodeRelaysWorkflow::kLinkUnreadable);

  relay_.owner = "account:friend";
  EXPECT_EQ(workflow.Add(relay_.Link(), OwnerWord::NotGiven).error().message, NodeRelaysWorkflow::kNotOurs)
      << "a friend's: an invite";
  relay_.owner = "";
  EXPECT_EQ(workflow.Add(relay_.Link(), OwnerWord::NotGiven).error().message, NodeRelaysWorkflow::kNotOurs)
      << "no owner";
  HoldInvite("");
  EXPECT_EQ(workflow.Add(relay_.Link(), OwnerWord::NotGiven).error().message, NodeRelaysWorkflow::kNotOurs)
      << "nor by an invite that names none";

  relay_.owner = kMe;
  identity_error_ = AppError::Network(Err::Network::Timeout, "no answer in time");
  EXPECT_EQ(workflow.Add(relay_.Link(), OwnerWord::NotGiven).error().message, NodeRelaysWorkflow::kUnreachable);
  identity_error_ = AppError::Network(Err::Network::RelayIdentityUnavailable, "another PeerId");
  EXPECT_EQ(workflow.Add(relay_.Link(), OwnerWord::NotGiven).error().message, NodeRelaysWorkflow::kIdentityUnavailable);
  EXPECT_TRUE(store_.List().relays.empty());
  EXPECT_EQ(applied_, 0);

  main_ = false;
  identity_error_ = Error("");
  EXPECT_EQ(workflow.Add(relay_.Link(), OwnerWord::NotGiven).error().message,
            RelayListProblemCode(RelayListProblem::NotMainDevice));
}

TEST_F(NodeRelaysWorkflowTest, AFriendsRelayIsAddedFromItsOwnersInvite) {
  relay_.owner = "account:friend";
  NodeRelaysWorkflow workflow(store_, Ports());
  EXPECT_EQ(workflow.AcceptInvite(relay_.Set().Id()).error().message, NodeRelaysWorkflow::kNoInvite);
  EXPECT_EQ(workflow.Add(relay_.Link(), OwnerWord::NotGiven).error().message, NodeRelaysWorkflow::kNotOurs)
      << "no invite held";

  OurNodeRelaysList list = store_.List();
  list.received.push_back(ReceivedInvite{
      .invite =
          RelayInvite{.relay_id = relay_.Set().Id(), .provider = "account:someone-else", .invitee_account_id = kMe},
      .link = FindRelayLink(relay_.Link()).value()});
  ASSERT_TRUE(store_.Replace(list));
  EXPECT_EQ(workflow.AcceptInvite(relay_.Set().Id()).error().message, NodeRelaysWorkflow::kNotOurs)
      << "an invite not from its owner admits nothing";

  list.received[0].invite.provider = "account:friend";
  ASSERT_TRUE(store_.Replace(list));
  ASSERT_TRUE(workflow.AcceptInvite(relay_.Set().Id())) << "by the link the invite came with";
  ASSERT_EQ(store_.List().relays.size(), 1u);
  EXPECT_EQ(store_.List().relays[0].owner, "account:friend");
  EXPECT_EQ(store_.List().relays[0].joined_by, 0) << "it took no registration of ours since";
  EXPECT_FALSE(workflow.Status()[0].ours);
}

// The invite is looked for when the relay is added, not before it proved itself: one that ended or was another's by then
// admits nothing.
TEST_F(NodeRelaysWorkflowTest, AnInviteThatEndsWhileTheRelayIsAskedAdmitsNothing) {
  relay_.owner = "account:friend";
  for (const char* provider_then : {"", "account:someone-else"}) {
    HoldInvite("account:friend");
    NodeRelaysWorkflow::Ports ports = Ports();
    ports.identity = [&, ask = ports.identity](const NodeRelayLink& link) {
      if (*provider_then == '\0') {
        EXPECT_TRUE(store_.Replace(OurNodeRelaysList{}));
      } else {
        HoldInvite(provider_then);
      }
      return ask(link);
    };
    NodeRelaysWorkflow workflow(store_, std::move(ports));
    EXPECT_EQ(workflow.AcceptInvite(relay_.Set().Id()).error().message, NodeRelaysWorkflow::kNotOurs);
    EXPECT_TRUE(store_.List().relays.empty());
    EXPECT_EQ(applied_, 0);
  }
}

// A relay whose certificate names our account is added with the person's word that it is theirs, and only so.
TEST_F(NodeRelaysWorkflowTest, OurRelayIsAddedOnlyWithThePersonsWord) {
  NodeRelaysWorkflow workflow(store_, Ports());
  EXPECT_EQ(workflow.Add(relay_.Link(), OwnerWord::NotGiven).error().message, NodeRelaysWorkflow::kOwnerWordNeeded);
  ExpectNothingWritten("");
  EXPECT_FALSE(fs::exists(dir_ / "our_node_relays.json"));

  main_ = false;
  EXPECT_EQ(workflow.Add(relay_.Link(), OwnerWord::Mine).error().message,
            RelayListProblemCode(RelayListProblem::NotMainDevice))
      << "the main device alone takes the word";
  main_ = true;

  ASSERT_TRUE(workflow.Add(relay_.Link(), OwnerWord::Mine));
  EXPECT_EQ(store_.List().OwnedBy(kMe), std::vector<RelayId>{relay_.Set().Id()}) << "on the card as ours";
  EXPECT_EQ(applied_, 1);
  OurNodeRelaysStore again(dir_.string());
  ASSERT_EQ(again.Load().relays.size(), 1u);
  EXPECT_TRUE(again.List().relays[0].owner_confirmed) << "kept";
}

// An invite is its sender's word, not the person's: it does not make a relay that names our account ours.
TEST_F(NodeRelaysWorkflowTest, AnInviteIsNoWordForARelayThatNamesOurAccount) {
  NodeRelaysWorkflow workflow(store_, Ports());
  for (const char* provider : {"account:friend", kMe}) {
    HoldInvite(provider);
    const std::string before = File();
    ASSERT_FALSE(before.empty());
    EXPECT_EQ(workflow.AcceptInvite(relay_.Set().Id()).error().message, NodeRelaysWorkflow::kOwnerWordNeeded)
        << provider;
    ExpectNothingWritten(before);
    EXPECT_NE(store_.List().InviteTo(relay_.Set().Id()), nullptr) << "the invite is left as it was";
  }
}

// A friend's relay asks nothing, and a word given for it anyway makes it neither ours nor confirmed.
TEST_F(NodeRelaysWorkflowTest, AFriendsRelayNeedsNoWordAndTakesNone) {
  relay_.owner = "account:friend";
  HoldInvite("account:friend");
  for (const OwnerWord word : {OwnerWord::NotGiven, OwnerWord::Mine}) {
    NodeRelaysWorkflow workflow(store_, Ports());
    ASSERT_TRUE(workflow.Add(relay_.Link(), word));
    ASSERT_EQ(workflow.Status().size(), 1u);
    EXPECT_FALSE(workflow.Status()[0].ours);
    EXPECT_FALSE(workflow.Status()[0].owner_confirmed);
    EXPECT_FALSE(store_.List().relays[0].owner_confirmed);
    ASSERT_TRUE(workflow.Remove(relay_.Set().Id()));
  }
}

// A relay of ours kept before the person was asked: ours and on the card as it was, not confirmed until they say so.
TEST_F(NodeRelaysWorkflowTest, ARelayKeptEarlierIsConfirmedOnceThePersonSaysSo) {
  const RelayId relay_id = relay_.Set().Id();
  ASSERT_TRUE(store_.Replace(OurNodeRelaysList{.relays = {Kept(kMe)}}));
  NodeRelaysWorkflow workflow(store_, Ports());
  ASSERT_EQ(workflow.Status().size(), 1u);
  EXPECT_TRUE(workflow.Status()[0].ours);
  EXPECT_FALSE(workflow.Status()[0].owner_confirmed);
  EXPECT_EQ(store_.List().OwnedBy(kMe), std::vector<RelayId>{relay_id}) << "on the card as it was";

  main_ = false;
  EXPECT_EQ(workflow.ConfirmOwner(relay_id).error().message, RelayListProblemCode(RelayListProblem::NotMainDevice));
  main_ = true;
  EXPECT_EQ(workflow.ConfirmOwner(RelayId::FromRaw(ByteVector(kRelayIdBytes, 0x77)).value()).error().message,
            NodeRelaysWorkflow::kNotListed);
  EXPECT_FALSE(workflow.Status()[0].owner_confirmed);
  EXPECT_EQ(changed_, 0);

  ASSERT_TRUE(workflow.ConfirmOwner(relay_id));
  EXPECT_TRUE(workflow.Status()[0].ours);
  EXPECT_TRUE(workflow.Status()[0].owner_confirmed);
  EXPECT_EQ(changed_, 1) << "the page reads the list again";
  EXPECT_EQ(applied_, 0) << "the card and the services are the same";
  ASSERT_TRUE(workflow.ConfirmOwner(relay_id)) << "said already";
  EXPECT_EQ(changed_, 1);
  EXPECT_TRUE(asked_.empty()) << "the relay is not asked";

  store_.Record(NodeRelayKey(relay_id),
                RelayRegistrationRecord{.state = RelayRegistrationRecord::State::Registered, .at_ms = 5});
  OurNodeRelaysStore again(dir_.string());
  ASSERT_EQ(again.Load().relays.size(), 1u);
  EXPECT_TRUE(again.List().relays[0].owner_confirmed) << "a restart and a registration's answer keep it";
}

// The link of a relay kept earlier is read again, and the person says it is theirs: Add leaves the listed relay as it is
// and says so, and the word given is kept by ConfirmOwner.
TEST_F(NodeRelaysWorkflowTest, TheWordForAListedRelayIsKeptByConfirmOwner) {
  ASSERT_TRUE(store_.Replace(OurNodeRelaysList{.relays = {Kept(kMe)}}));
  NodeRelaysWorkflow workflow(store_, Ports());
  EXPECT_EQ(workflow.Add(relay_.Link(), OwnerWord::Mine).error().message,
            RelayListProblemCode(RelayListProblem::AlreadyListed));
  EXPECT_FALSE(workflow.Status()[0].owner_confirmed);
  EXPECT_EQ(changed_, 0);
  ASSERT_TRUE(workflow.ConfirmOwner(FindRelayLink(relay_.Link()).value().relay_id)) << "by the relay id the link names";
  EXPECT_TRUE(workflow.Status()[0].owner_confirmed);
  EXPECT_EQ(store_.List().relays.size(), 1u);
}

TEST_F(NodeRelaysWorkflowTest, AnotherAccountsRelayCannotBeConfirmedAsOurs) {
  const RelayId relay_id = relay_.Set().Id();
  // A row that says confirmed for another account (this device's account is another one now) is not ours either.
  OurNodeRelay theirs = Kept("account:friend");
  theirs.owner_confirmed = true;
  ASSERT_TRUE(store_.Replace(OurNodeRelaysList{.relays = {theirs}}));
  NodeRelaysWorkflow workflow(store_, Ports());
  EXPECT_FALSE(workflow.Status()[0].ours);
  EXPECT_FALSE(workflow.Status()[0].owner_confirmed);
  EXPECT_EQ(workflow.ConfirmOwner(relay_id).error().message, NodeRelaysWorkflow::kNotListed);

  NodeRelaysWorkflow::Ports no_account = Ports();
  no_account.account_id = [] { return std::string(); };
  NodeRelaysWorkflow early(store_, std::move(no_account));
  EXPECT_EQ(early.ConfirmOwner(relay_id).error().message, NodeRelaysWorkflow::kNotListed) << "no account yet";
  EXPECT_FALSE(early.Status()[0].owner_confirmed);
  ASSERT_TRUE(store_.Replace(OurNodeRelaysList{.relays = {Kept("")}}));
  EXPECT_EQ(early.ConfirmOwner(relay_id).error().message, NodeRelaysWorkflow::kNotListed)
      << "no account and no owner are not the same one";
  EXPECT_FALSE(store_.List().relays[0].owner_confirmed);
}

// "It is not mine" for a relay kept earlier is its removal: our registration there ends and the card lists it no more.
TEST_F(NodeRelaysWorkflowTest, ARelayKeptEarlierGoesWhenThePersonSaysItIsNotTheirs) {
  ASSERT_TRUE(store_.Replace(OurNodeRelaysList{.relays = {Kept(kMe)}}));
  NodeRelaysWorkflow workflow(store_, Ports());
  ASSERT_TRUE(workflow.Remove(relay_.Set().Id()));
  EXPECT_EQ(left_, std::vector<RelayId>{relay_.Set().Id()}) << "our registration there is revoked";
  EXPECT_TRUE(store_.List().OwnedBy(kMe).empty());
  EXPECT_TRUE(store_.List().CardEntries().empty());
  EXPECT_EQ(applied_, 1);
}

TEST_F(NodeRelaysWorkflowTest, AChangeTheServicesDoNotFollowIsUndone) {
  apply_ok_ = false;
  NodeRelaysWorkflow workflow(store_, Ports());
  EXPECT_EQ(workflow.Add(relay_.Link(), OwnerWord::Mine).error().message, NodeRelaysWorkflow::kNotApplied);
  EXPECT_TRUE(store_.List().relays.empty());
  EXPECT_EQ(workflow.ConfirmOwner(relay_.Set().Id()).error().message, NodeRelaysWorkflow::kNotListed)
      << "no relay is left to confirm";

  // One the person confirmed is confirmed still when its removal is undone; one not confirmed is not.
  for (const bool confirmed : {true, false}) {
    OurNodeRelay kept = Kept(kMe);
    kept.owner_confirmed = confirmed;
    ASSERT_TRUE(store_.Replace(OurNodeRelaysList{.relays = {kept}}));
    EXPECT_EQ(workflow.Remove(kept.relay_id).error().message, NodeRelaysWorkflow::kNotApplied);
    ASSERT_EQ(workflow.Status().size(), 1u);
    EXPECT_TRUE(workflow.Status()[0].ours);
    EXPECT_EQ(workflow.Status()[0].owner_confirmed, confirmed);
  }
}

// The services do not follow an add or a delivery: that change is taken back, and what landed meanwhile stays.
TEST_F(NodeRelaysWorkflowTest, AnUndoneChangeLeavesWhatLandedMeanwhile) {
  NodeRelaysWorkflow::Ports ports = Ports();
  int landed = 0;
  ports.apply = [&]() -> Roe<void> {
    (void)store_.Update([&](OurNodeRelaysList& list) -> Roe<bool> {
      list.issued.push_back(
          IssuedInvite{.relay_id = relay_.Set().Id(), .invitee_account_id = std::to_string(landed++)});
      return true;
    });
    return Error("the services did not follow");
  };
  NodeRelaysWorkflow workflow(store_, std::move(ports));
  EXPECT_EQ(workflow.Add(relay_.Link(), OwnerWord::Mine).error().message, NodeRelaysWorkflow::kNotApplied);
  EXPECT_TRUE(store_.List().relays.empty());
  EXPECT_EQ(store_.List().issued.size(), 1u) << "an invite another device of ours sent, filed meanwhile";
  EXPECT_EQ(workflow.SetDelivery(DeliveryMode::All).error().message, NodeRelaysWorkflow::kNotApplied);
  EXPECT_EQ(workflow.Delivery(), DeliveryMode::First);
  EXPECT_EQ(store_.List().issued.size(), 2u);
}

TEST_F(NodeRelaysWorkflowTest, TheDeliveryIsThePersonsChoiceOnTheMainDevice) {
  NodeRelaysWorkflow workflow(store_, Ports());
  EXPECT_EQ(workflow.Delivery(), DeliveryMode::First);
  ASSERT_TRUE(workflow.SetDelivery(DeliveryMode::All));
  EXPECT_EQ(workflow.Delivery(), DeliveryMode::All);
  EXPECT_EQ(applied_, 1) << "the card follows";
  ASSERT_TRUE(workflow.SetDelivery(DeliveryMode::All));
  EXPECT_EQ(applied_, 1) << "the same: nothing to follow";
  main_ = false;
  EXPECT_EQ(workflow.SetDelivery(DeliveryMode::First).error().message,
            RelayListProblemCode(RelayListProblem::NotMainDevice));
  OurNodeRelaysStore again(dir_.string());
  EXPECT_EQ(again.Load().delivery, DeliveryMode::All) << "kept";
}

TEST_F(NodeRelaysWorkflowTest, RemovingLeavesTheRelayFirstAndClosingRefusesChanges) {
  NodeRelaysWorkflow workflow(store_, Ports());
  ASSERT_TRUE(workflow.Add(relay_.Link(), OwnerWord::Mine));
  ASSERT_TRUE(workflow.Remove(relay_.Set().Id()));
  EXPECT_EQ(left_, std::vector<RelayId>{relay_.Set().Id()}) << "our registration there is revoked";
  EXPECT_TRUE(store_.List().relays.empty());
  EXPECT_EQ(workflow.Remove(relay_.Set().Id()).error().message, RelayListProblemCode(RelayListProblem::NotListed));

  workflow.Close();
  EXPECT_EQ(workflow.Add(relay_.Link(), OwnerWord::Mine).error().message, NodeRelaysWorkflow::kClosed);
  EXPECT_EQ(workflow.ConfirmOwner(relay_.Set().Id()).error().message, NodeRelaysWorkflow::kClosed);
  EXPECT_TRUE(workflow.Status().empty());
}

} // namespace
} // namespace pp::delivery

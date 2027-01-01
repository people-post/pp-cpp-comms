// Joining another account's node relay with a new invite after we were removed, on the access itself: a relay that
// answers from memory (its certificate, a registration, a poll, a status), and a worker whose turn the test chooses.

#include "delivery/hub/NodeRelayAccess.h"

#include "common/Utilities.h"
#include "common/ValueJson.h"
#include "core/crypto/CryptoUtil.h"
#include "core/crypto/MlDsa.h"
#include "core/crypto/TypedBlob.h"
#include "core/net/certificate/RelayOwnership.h"
#include "core/net/testing/FakeRelaySigner.h"
#include "crypto/PeerId.h"
#include "delivery/hub/OwnerKey.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <ostream>
#include <random>
#include <string>
#include <utility>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {
namespace {

namespace fs = std::filesystem;
using relay_invite::LineState;

constexpr const char kMe[] = "account:me";
constexpr const char kFriend[] = "account:friend";

MlDsaKeyPair KeysOf(const uint8_t seed) {
  return MlDsa::GenerateKeyPairFromSeed(ByteVector(pp::crypto::kMlDsa65SeedBytes, seed)).value();
}

/** The friend's relay: whose registration it holds, by which invite, and what its owner revoked. */
class FriendsRelay final : public IRelayLink {
public:
  Roe<RelayAnswer> Call(const std::string_view op, const Object& body) override {
    if (auto run = std::exchange(meanwhile, nullptr); run && op == meanwhile_at) {
      run();
    } else if (run) {
      meanwhile = std::move(run);
    }
    Object answer;
    if (op == "relay_identity") {
      answer.set("schema_version", int64_t{2});
      answer.set("relay_id", Set().Id().ToString());
      answer.set("certificate_b64", Certificate().ToBase64());
    } else if (op == "register_start") {
      answer.set("challenge", std::string("c1"));
    } else if (op == "register") {
      const Object* invite = body.getObject("invite");
      registered_with = invite ? invite->getIf<int64_t>("issued_at").value_or(0) : 0;
      revoked = revoked && registered_with <= revoked_at;
      if (revoked) {
        return RelayAnswer{.status = 403, .body = R"({"error":"x","code":"invite_required"})"};
      }
      answer.set("account_id", std::string(kMe));
      answer.set("expires_at", std::string("2099-01-01T00:00:00Z"));
    } else if (op == "poll_inbox") {
      answer.set("next_cursor", std::string("c9"));
      SaysRevoked(answer);
    } else if (op == "offers") {
      answer = RelayOffersAnswerToJson({});
    } else if (op == "pay-quote") {
      answer = RelayPayQuoteToJson(RelayPayQuote{.state = RelayPayState::kNone});
      SaysRevoked(answer);
    } else {
      return Error("no such op");
    }
    return RelayAnswer{.status = 200, .body = pp::common::DumpJson(answer)};
  }
  void Detach() override {}

  void Revoke(const int64_t at) {
    revoked = true;
    revoked_at = at;
  }
  static OperatorSet Set() {
    return MakeOperatorSet(1, {TypedSigningPublicKey(KeysOf(0x31).public_key).value()}).value();
  }
  static std::string PeerId() { return pp::crypto::PeerIdFromMlDsaPublicKey(KeysOf(0x32).public_key).value(); }
  static RelayCertificate Certificate() {
    RelayCertificateBody body{.founding = Set(),
                              .changes = {},
                              .sequence = 1,
                              .issued_at = util::NowUnixMs() - 1000,
                              .expires_at = 0,
                              .origins = {},
                              .transport_key = TypedSigningPublicKey(KeysOf(0x32).public_key).value(),
                              .signing_key = TypedSigningPublicKey(KeysOf(0x7E).public_key).value(),
                              .ext = {}};
    body.version = kRelayCertificateVersion2;
    body.bindings = kRelayBindingAmp;
    body.ext = WithRelayOwner({}, kFriend).value();
    const ByteVector blob =
        SignRelayCertificate(body, {{.signer_index = 0, .secret_key = KeysOf(0x31).secret_key}}).value();
    return *ReceiveRelayCertificate(blob, RelayId{}, util::NowUnixMs(), kRelayCertificateVersion2).certificate;
  }

  bool revoked = false;
  int64_t revoked_at = 0;
  int64_t registered_with = 0;
  /** Runs once, as `meanwhile_at` is asked. */
  std::function<void()> meanwhile;
  std::string meanwhile_at;

private:
  void SaysRevoked(Object& answer) const {
    if (revoked) {
      answer.set("membership", std::string("revoked"));
    }
  }
};

class NoWatch final : public IRelayWatch {
public:
  void Start() override {}
  void Stop() override {}
  bool Watching() const override { return false; }
};

class OneRelay final : public IRelayLinks {
public:
  explicit OneRelay(std::shared_ptr<FriendsRelay> relay) : relay_(std::move(relay)) {}
  std::shared_ptr<IRelayLink> Link(const std::string&, std::vector<std::string>) override { return relay_; }
  std::shared_ptr<IStoreChannelOpener> StoreOpener(const std::string&, std::vector<std::string>) override {
    return nullptr;
  }
  std::shared_ptr<IRelayWatch> Watch(RelayWatchOptions) override { return std::make_shared<NoWatch>(); }
  void NameRelays(const std::string&, const std::vector<std::string>&) override {}

private:
  std::shared_ptr<FriendsRelay> relay_;
};

/** When the worker runs what was posted to it. */
enum class Worker { AtOnce, AfterTheJoin, AfterTheRegistration };

class NodeRelayJoinTest : public ::testing::Test {
protected:
  void SetUp() override {
    ASSERT_GE(sodium_init(), 0);
    fs::remove_all(dir_);
    NodeRelayAccess::Ports ports;
    ports.main_device = [] { return true; };
    ports.account_id = [] { return std::string(kMe); };
    ports.apply = [this]() -> Roe<void> {
      access_.Rebuild(kOwner);
      return {};
    };
    access_.Open(kOwner, dir_.string(), std::move(ports));
    access_.SetAccountPorts(
        kOwner, {.sign = [](const ByteVector& bytes) { return test::FakeRelaySigner()(bytes); },
                 .own_key = []() -> Roe<std::string> {
                   return Base64Encode(TypedSigningPublicKey(KeysOf(0x55).public_key).value());
                 },
                 .account_key = [](const std::string&) -> std::optional<std::string> {
                   return Base64Encode(TypedSigningPublicKey(KeysOf(0x56).public_key).value());
                 },
                 .mark =
                     [this](const std::string& account, const RelayId&, const std::string& invitee,
                            const int64_t through, const LineState state) {
                       marked_.push_back({.account = account, .invitee = invitee, .through = through, .state = state});
                     }});
    access_.SetSigner(kOwner, test::FakeRelaySigner());
    access_.AttachMesh(kOwner, std::make_shared<OneRelay>(relay_), [this](std::function<void()> task) {
      if (worker_ == Worker::AtOnce) {
        task();
      } else {
        posted_.push_back(std::move(task));
      }
    });
  }
  void TearDown() override {
    access_.Close(kOwner);
    fs::remove_all(dir_);
  }

  void HoldInvite(const int64_t issued_at) {
    ASSERT_TRUE(Store().Update([&](OurNodeRelaysList& list) -> Roe<bool> {
      list.received = {ReceivedInvite{.invite = RelayInvite{.relay_id = id_,
                                                            .provider = kFriend,
                                                            .invitee_account_id = kMe,
                                                            .issued_at = issued_at,
                                                            .expires_at = util::NowUnixMs() + 1'000'000,
                                                            .signature = "c2ln"},
                                      .link = NodeRelayLink{.peer_id = FriendsRelay::PeerId(), .relay_id = id_}}};
      return true;
    }));
  }
  /** What the registrations' workflow does for the relay: the register call, and its answer kept. */
  bool Register() {
    const auto relays = access_.Registrations(kOwner);
    if (relays.empty()) {
      return false;
    }
    IRegistrationClient& client = *relays[0].client;
    const auto started = client.StartRegistration("pk", "me", "kem");
    if (!started) {
      return false;
    }
    const auto finished =
        client.FinishRegistration(started->challenge, "pk", "me", SignedRelayCommand{.sign_version = 4}, "kem");
    access_.Record(
        kOwner, relays[0].origin,
        {.state = finished ? RelayRegistrationRecord::State::Registered : RelayRegistrationRecord::State::Failed});
    return bool(finished);
  }
  void Poll() {
    const auto inboxes = access_.Inboxes(kOwner);
    ASSERT_EQ(inboxes.size(), 1u);
    ASSERT_TRUE(inboxes[0].client->PollInbox(kMe, ""));
  }
  void RunPosted() {
    for (auto& task : std::exchange(posted_, {})) {
      task();
    }
  }
  OurNodeRelaysStore& Store() { return *access_.Store(kOwner); }

  struct Marked {
    std::string account;
    std::string invitee;
    int64_t through = 0;
    LineState state;
    bool operator==(const Marked&) const = default;
    friend void PrintTo(const Marked& mark, std::ostream* out) {
      *out << mark.account << " " << mark.invitee << " through " << mark.through << ": "
           << static_cast<int>(mark.state);
    }
  };

  const RelayId id_ = FriendsRelay::Set().Id();
  fs::path dir_ = fs::temp_directory_path() / ("node_relay_join_" + std::to_string(std::random_device{}()));
  std::shared_ptr<FriendsRelay> relay_ = std::make_shared<FriendsRelay>();
  Worker worker_ = Worker::AtOnce;
  std::vector<std::function<void()>> posted_;
  std::vector<Marked> marked_;
  NodeRelayAccess access_;
};

// The Join itself brings the first word that we were removed: the relay is listed still, by the earlier invite. Whenever
// the worker takes its turn, the relay is joined again with the new one.
TEST_F(NodeRelayJoinTest, AJoinThatLearnsOfTheRemovalJoinsWithTheNewInvite) {
  for (const Worker worker : {Worker::AtOnce, Worker::AfterTheJoin, Worker::AfterTheRegistration}) {
    SCOPED_TRACE(static_cast<int>(worker));
    worker_ = worker;
    *relay_ = FriendsRelay();
    marked_.clear();
    ASSERT_TRUE(Store().Replace({}));
    access_.Rebuild(kOwner);
    HoldInvite(100);
    ASSERT_TRUE(access_.AcceptInvite(id_));
    ASSERT_TRUE(Register());
    ASSERT_EQ(Store().List().relays.at(0).joined_by, 100);

    relay_->Revoke(150);
    HoldInvite(200);
    const auto joined = access_.AcceptInvite(id_);
    ASSERT_TRUE(joined) << joined.error().message;
    if (worker == Worker::AfterTheJoin) {
      EXPECT_FALSE(posted_.empty());
      RunPosted();
    }
    ASSERT_TRUE(Register());
    EXPECT_EQ(relay_->registered_with, 200);
    RunPosted();
    Poll();
    RunPosted();
    const OurNodeRelaysList list = Store().List();
    ASSERT_EQ(list.relays.size(), 1u);
    EXPECT_EQ(list.relays[0].joined_by, 200);
    EXPECT_NE(list.InviteTo(id_), nullptr);
    EXPECT_EQ(marked_,
              (std::vector<Marked>{{.account = kFriend, .invitee = kMe, .through = 100, .state = LineState::Joined},
                                   {.account = kFriend, .invitee = kMe, .through = 100, .state = LineState::Ended},
                                   {.account = kFriend, .invitee = kMe, .through = 200, .state = LineState::Joined}}));
  }
}

// With no newer invite the Join that learns of the removal is refused: the invite we were in by ended.
TEST_F(NodeRelayJoinTest, AJoinThatLearnsOfTheRemovalWithNoNewerInviteIsRefused) {
  HoldInvite(100);
  ASSERT_TRUE(access_.AcceptInvite(id_));
  ASSERT_TRUE(Register());
  relay_->Revoke(150);
  const auto joined = access_.AcceptInvite(id_);
  ASSERT_FALSE(joined);
  EXPECT_EQ(joined.error().message, RelayInvites::kInviteEnded);
  EXPECT_TRUE(Store().List().relays.empty());
  EXPECT_TRUE(Store().List().received.empty());
  EXPECT_EQ(marked_.back(), (Marked{.account = kFriend, .invitee = kMe, .through = 100, .state = LineState::Ended}));
}

// The invite we are in by is the one the registration went with, not one that came while the relay was asked.
TEST_F(NodeRelayJoinTest, ARegistrationAnsweredAfterANewerInviteCameIsByTheOneItWentWith) {
  HoldInvite(100);
  ASSERT_TRUE(access_.AcceptInvite(id_));
  ASSERT_TRUE(Register());
  relay_->meanwhile_at = "register";
  relay_->meanwhile = [this] { HoldInvite(200); };
  ASSERT_TRUE(Register()) << "a renewal";
  EXPECT_EQ(relay_->registered_with, 100);
  EXPECT_EQ(Store().List().relays.at(0).joined_by, 100);

  relay_->Revoke(150);
  Poll();
  EXPECT_TRUE(Store().List().relays.empty()) << "the relay goes";
  ASSERT_EQ(access_.PendingInvites().size(), 1u) << "the newer invite stays";
  EXPECT_EQ(access_.PendingInvites()[0].invite.issued_at, 200);
  EXPECT_EQ(marked_.back(), (Marked{.account = kFriend, .invitee = kMe, .through = 100, .state = LineState::Ended}))
      << "the line of the one we were in by";
}

// A registration the relay refused leaves the invite we are in by as it was.
TEST_F(NodeRelayJoinTest, ARefusedRegistrationLeavesTheInviteWeAreInBy) {
  HoldInvite(100);
  ASSERT_TRUE(access_.AcceptInvite(id_));
  ASSERT_TRUE(Register());
  relay_->Revoke(250);
  HoldInvite(200);
  ASSERT_FALSE(Register());
  EXPECT_EQ(Store().List().relays.at(0).joined_by, 100);
}

} // namespace
} // namespace pp::delivery

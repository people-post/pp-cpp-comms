// Signals inside the session (live-products LP002): members of a product with no control lane start their sessions
// on the seat their link names, sign every signal with their device key, and take a signal only from the member whose
// admitted key verifies it, with a number above the last; a forgery, a replay and a second key are refused.

#include "live/hub/LiveHost.h"
#include "live/hub/LiveSession.h"
#include "live/testing/FakeLivePolicy.h"
#include "live/testing/LiveSim.h"
#include "live/testing/SimNet.h"
#include "live/testing/SimPair.h"
#include "live/testing/SimRelay.h"
#include "live/types/MediaRelayStream.h"
#include "common/runtime/OwnerOutbox.h"
#include "common/runtime/OwnerTasks.h"

#include "crypto/MlDsa.h"

#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>
#include "live/types/Names.h"

namespace pp::live::live_testing {
namespace {

constexpr const char* kSession = "game:table-2";
constexpr const char* kRelay = "peerRelay";
constexpr const char* kRelayAddr = "/ip4/1.2.3.4/udp/443/p2p/peerRelay";

/** One member's device: a data-only host, the product's session on it, signing with its device key. */
struct Member {
  Member(LiveSim& sim, SimNet& net, SimRelays& relays, const std::string& name)
      : id(name),
        keys(*pp::crypto::MlDsa::GenerateKeyPair()),
        tasks(sim.Owner()),
        client(net, relays, name),
        dial(net, name),
        session(kSession, (host.UseDevice(nullptr), host.SessionEngine()), policy) {
    host.Device().SetRelay(mesh::MediaRelayAttachPorts{.relay = &client, .dial = &dial});
    // The product's runner: what the session finds comes back on the owner; its own work goes back to it.
    session.SetOutbox(MakeOwnerOutbox<LiveEvent>(tasks, [this](LiveEvent& event) {
      if (auto* work = std::get_if<live_event::Work>(&event)) {
        session.Run(*work->work);
      } else if (std::holds_alternative<live_event::DataWake>(event)) {
        session.OnDataWake();
      } else if (auto* signal = std::get_if<live_event::Signal>(&event)) {
        signals.push_back(*signal);
      } else if (auto* data = std::get_if<live_event::DataMessage>(&event)) {
        data_got.push_back(std::string(data->message.message.begin(), data->message.message.end()));
      }
    }));
    session.SetDataClock(&sim.Clock());
    session.EnableDataChannel(2);
  }

  LiveInBandSpec Spec(LiveSim& sim) {
    LiveInBandSpec spec;
    spec.self = id;
    spec.signing_key = keys.secret_key;
    spec.relay = LiveSeatNotice{kRelay, kRelayAddr, 0};
    spec.key = ByteVector(32, 0x44); // the link's session key
    spec.seat_ports = [device = &host.Device()]() { return device->Relay()->ports; };
    spec.send = host.Device().Relay()->send;
    spec.clock = &sim.Clock();
    return spec;
  }

  std::string id;
  pp::crypto::MlDsaKeyPair keys;
  pp::OwnerTasks tasks;
  SimRelayClient client;
  SimDial dial;
  LiveHost host{LiveHost::Deps{}};
  FakeLivePolicy policy;
  LiveSession session;
  std::vector<live_event::Signal> signals;
  std::vector<std::string> data_got;
};

class LiveInBandTest : public ::testing::Test {
protected:
  void SetUp() override {
    net_.AddEndpoint("relay", kRelay, "1.2.3.4");
    int host = 1;
    for (const char* name : {"A", "B", "C"}) {
      net_.AddEndpoint(name, std::string("peer") + name, "10.0.0." + std::to_string(host++));
      net_.Connect(name, "relay", SimLinkSpec{25, 0, 0});
    }
    relays_.Add(relay_);
    for (const char* name : {"A", "B", "C"}) {
      members_[name] = std::make_unique<Member>(sim_, net_, relays_, name);
    }
    // The link names every member and the key each signs with (members known up front; joining by announcement
    // comes with the relay's publisher announcements).
    for (auto& [name, member] : members_) {
      for (auto& [other_name, other] : members_) {
        if (other_name != name) {
          member->session.Admit(other_name);
          ASSERT_TRUE(member->session.SetIdentityKey(other_name, other->keys.public_key));
        }
      }
    }
    for (auto& [name, member] : members_) {
      std::optional<Roe<void>> seated;
      member->session.StartInBand(member->Spec(sim_), [&seated](Roe<void> r) { seated = std::move(r); });
      ASSERT_TRUE(sim_.AdvanceUntil([&] { return seated.has_value(); }, 20'000)) << sim_.Trace().Text();
      ASSERT_TRUE(*seated) << name << ": " << seated->error().message;
    }
    sim_.Advance(500);
  }
  void TearDown() override {
    members_.clear();
    relays_.Remove(relay_);
  }

  Member& M(const std::string& name) { return *members_.at(name); }

  /** A signed in-band message from `from`, as it would travel. */
  std::vector<uint8_t> Message(Member& from, const LiveInBandSignal& signal, const LiveSessionId& session = kSession) {
    auto message = SignLiveSignal(session, from.keys.secret_key, *EncodeLiveSignalUnsigned(signal));
    EXPECT_TRUE(message);
    return *message;
  }

  LiveSim sim_{37};
  SimNet net_{sim_};
  SimRelays relays_;
  SimRelay relay_{net_, SimRelaySpec{"relay", 4}};
  std::map<std::string, std::unique_ptr<Member>> members_;
};

TEST_F(LiveInBandTest, ASignalSignedByItsSenderReachesEveryMemberWithItsName) {
  M("A").session.InBand()->Send(kSession, {}, LiveSeatTrouble{kRelay, "the relay refused a quote", {}, "r-1"});
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return !M("B").signals.empty() && !M("C").signals.empty(); }, 5'000))
      << sim_.Trace().Text();
  for (const char* name : {"B", "C"}) {
    ASSERT_EQ(M(name).signals.size(), 1u) << name;
    EXPECT_EQ(M(name).signals.front().from, "A");
    EXPECT_TRUE(std::holds_alternative<LiveSeatTrouble>(M(name).signals.front().signal));
  }
}

TEST_F(LiveInBandTest, ASignalForOneMemberIsTakenOnlyByThem) {
  M("A").session.InBand()->Send(kSession, {"C"}, LiveCaps{true, MobilityClass::Stationary});
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return !M("C").signals.empty(); }, 5'000)) << sim_.Trace().Text();
  sim_.Advance(500);
  EXPECT_TRUE(M("B").signals.empty()) << "B reads it and leaves it";
}

TEST_F(LiveInBandTest, AForgedSignalAReplayAndAnotherSessionsAreRefused) {
  Member& b = M("B");
  const uint32_t a_stream = PublisherStreamIdForIdentity("A");
  // Each member's seat notice from the start is already taken: count from here.
  const uint64_t taken = b.session.InBand()->Taken();
  const uint64_t refused = b.session.InBand()->Refused();
  EXPECT_EQ(taken, 2u) << "A's and C's seat notices, each for its own stream";
  // C signs a message that arrives on A's stream: not A's signature.
  b.session.InBand()->OnMessage(a_stream, Message(M("C"), LiveInBandSignal{4'000'000'000u, "", LiveCaps{}}));
  EXPECT_EQ(b.session.InBand()->Taken(), taken);
  // A's own, taken once; the same again (a replay), and an older one, refused.
  const std::vector<uint8_t> genuine = Message(M("A"), LiveInBandSignal{4'000'000'001u, "", LiveCaps{}});
  b.session.InBand()->OnMessage(a_stream, genuine);
  EXPECT_EQ(b.session.InBand()->Taken(), taken + 1);
  b.session.InBand()->OnMessage(a_stream, genuine);
  b.session.InBand()->OnMessage(a_stream, Message(M("A"), LiveInBandSignal{4'000'000'000u, "", LiveCaps{}}));
  EXPECT_EQ(b.session.InBand()->Taken(), taken + 1) << "a replayed and an older number";
  // A's signature for another session's message.
  b.session.InBand()->OnMessage(a_stream,
                                Message(M("A"), LiveInBandSignal{4'000'000'002u, "", LiveCaps{}}, "game:other"));
  EXPECT_EQ(b.session.InBand()->Taken(), taken + 1) << "another session's signature";
  // A seat notice for a stream not A's.
  b.session.InBand()->OnMessage(
      a_stream, Message(M("A"), LiveInBandSignal{4'000'000'003u, "", LiveSeatNotice{kRelay, kRelayAddr, 12345}}));
  EXPECT_EQ(b.session.InBand()->Taken(), taken + 1) << "a seat notice for someone else's stream";
  EXPECT_EQ(b.session.InBand()->Refused(), refused + 5);
}

TEST_F(LiveInBandTest, ASecondKeyForAnAdmittedMemberIsRefused) {
  const auto other = pp::crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(other);
  EXPECT_FALSE(M("B").session.SetIdentityKey("A", other->public_key)) << "trust on first use: no takeover";
  EXPECT_TRUE(M("B").session.SetIdentityKey("A", M("A").keys.public_key)) << "the same key again is fine";
}

TEST_F(LiveInBandTest, TheSignalChannelIsNotTheProducts) {
  const std::vector<uint8_t> bytes{1, 2, 3};
  EXPECT_FALSE(M("A").session.SendData(kLiveSignalChannel, 1'000, bytes)) << "channel 15 is live's";
  const std::string hello = "ready";
  ASSERT_TRUE(M("A").session.SendData(
      2, 1'000, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(hello.data()), hello.size())));
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return !M("B").data_got.empty(); }, 5'000)) << sim_.Trace().Text();
  EXPECT_EQ(M("B").data_got.front(), hello) << "the product's own channels work beside the signals";
}

} // namespace
} // namespace pp::live::live_testing

// Signals inside the session (live-products LP002): members of a product with no control lane start their sessions
// on the seat their link names, sign every signal with their device key, and take a signal only from the member whose
// admitted key verifies it, with a number above the last; a forgery, a replay and a second key are refused. A newcomer
// the link did not name joins by asking (DESIGN § Joining in band): its identity key and a signed JoinAsk, heard from
// its first message once the relay announces its stream; each product admits or refuses it, and the members it was not
// told of ask it in turn.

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

#include <algorithm>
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
  Member(LiveSim& sim, SimNet& net, SimRelays& relays, const std::string& name, const LiveLivenessWindows& windows = {})
      : id(name),
        keys(*pp::crypto::MlDsa::GenerateKeyPair()),
        tasks(sim.Owner()),
        client(net, relays, name),
        dial(net, name),
        session(kSession, (host.UseDevice(nullptr), host.SessionEngine()), policy) {
    host.Device().SetRelay(mesh::MediaRelayAttachPorts{.relay = &client, .dial = &dial});
    policy.liveness = windows;
    // The product's runner: what the session finds comes back on the owner; its own work goes back to it.
    session.SetOutbox(MakeOwnerOutbox<LiveEvent>(tasks, [this](LiveEvent& event) {
      if (auto* work = std::get_if<live_event::Work>(&event)) {
        session.Run(*work->work);
      } else if (std::holds_alternative<live_event::DataWake>(event)) {
        session.OnDataWake();
      } else if (auto* signal = std::get_if<live_event::Signal>(&event)) {
        signals.push_back(*signal);
      } else if (auto* asked_event = std::get_if<live_event::JoinAsked>(&event)) {
        asked.emplace_back(asked_event->who, std::string(asked_event->note.begin(), asked_event->note.end()));
      } else if (auto* refused = std::get_if<live_event::JoinRefused>(&event)) {
        refused_by.emplace_back(refused->by, refused->reason);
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
    spec.public_key = keys.public_key;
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
  /** Who asked to be admitted here, with its note; who refused this device, with the reason. */
  std::vector<std::pair<std::string, std::string>> asked;
  std::vector<std::pair<std::string, std::string>> refused_by;

  bool Asked(const std::string& who) const {
    return std::any_of(asked.begin(), asked.end(), [&who](const auto& a) { return a.first == who; });
  }
  size_t AskedCount(const std::string& who) const {
    return static_cast<size_t>(
        std::count_if(asked.begin(), asked.end(), [&who](const auto& a) { return a.first == who; }));
  }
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
      members_[name] = std::make_unique<Member>(sim_, net_, relays_, name, windows_);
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

  /** A newcomer the link did not name (nobody admitted, no key known): seated on the link's relay, asking with `note`. */
  Member& Join(const std::string& name, const std::string& note) {
    net_.AddEndpoint(name, "peer" + name, "10.0.1." + std::to_string(++joiners_));
    net_.Connect(name, "relay", SimLinkSpec{25, 0, 0});
    auto member = std::make_unique<Member>(sim_, net_, relays_, name, windows_);
    Member& m = *member;
    members_[name] = std::move(member);
    LiveInBandSpec spec = m.Spec(sim_);
    spec.join_note.assign(note.begin(), note.end());
    std::optional<Roe<void>> seated;
    m.session.StartInBand(std::move(spec), [&seated](Roe<void> r) { seated = std::move(r); });
    EXPECT_TRUE(sim_.AdvanceUntil([&] { return seated.has_value(); }, 20'000)) << sim_.Trace().Text();
    EXPECT_TRUE(seated && *seated) << name;
    return m;
  }

  /** `a` and `b` heard each other ask (each not admitted by the other), and both admit. */
  void AdmitEachOther(Member& a, Member& b) {
    ASSERT_TRUE(sim_.AdvanceUntil([&] { return a.Asked(b.id) && b.Asked(a.id); }, 10'000))
        << a.id << " and " << b.id << "\n"
        << sim_.Trace().Text();
    ASSERT_TRUE(a.session.AdmitJoiner(b.id));
    ASSERT_TRUE(b.session.AdmitJoiner(a.id));
  }

  static std::span<const uint8_t> Bytes(const std::string& text) {
    return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
  }

  /** A signed in-band message from `from`, as it would travel. */
  std::vector<uint8_t> Message(Member& from, const LiveInBandSignal& signal, const LiveSessionId& session = kSession) {
    auto message = SignLiveSignal(session, from.keys.secret_key, *EncodeLiveSignalUnsigned(signal));
    EXPECT_TRUE(message);
    return *message;
  }

  LiveSim sim_{37};
  SimNet net_{sim_};
  SimRelays relays_;
  SimRelay relay_{net_, SimRelaySpec{"relay", 6}};
  std::map<std::string, std::unique_ptr<Member>> members_;
  int joiners_ = 0;
  /** The members' liveness windows (the product's policy): none by default. */
  LiveLivenessWindows windows_;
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

// --- Joining in band -------------------------------------------------------------------------------------------------

TEST_F(LiveInBandTest, ANewcomerAsksEveryMemberAndOnceAdmittedIsInTheSession) {
  Member& j = Join("J", "seat 4, please");
  // Each member hears it ask once, with its note; it hears each member ask in turn (it was told of none).
  for (const char* name : {"A", "B", "C"}) {
    ASSERT_TRUE(sim_.AdvanceUntil([&] { return M(name).Asked("J"); }, 10'000)) << name << "\n" << sim_.Trace().Text();
    EXPECT_EQ(M(name).asked.front().second, "seat 4, please");
    ASSERT_TRUE(sim_.AdvanceUntil([&] { return j.Asked(name); }, 10'000)) << name << "\n" << sim_.Trace().Text();
  }
  EXPECT_GT(relay_.RepairsPassed(), 0u) << "its key went before the members subscribed its stream: repaired from seq 1";
  // Not in yet: its data is not taken.
  ASSERT_TRUE(j.session.SendData(2, 1'000, Bytes("too early")));
  sim_.Advance(1'000);
  for (const char* name : {"A", "B", "C"}) {
    EXPECT_TRUE(M(name).data_got.empty()) << name << " took a joiner's data before admitting it";
    EXPECT_EQ(M(name).session.InBand()->Joiners(), 1u) << name;
    EXPECT_EQ(M(name).AskedCount("J"), 1u) << name << ": the product hears an ask once";
  }
  for (const char* name : {"A", "B", "C"}) {
    ASSERT_TRUE(M(name).session.AdmitJoiner("J")) << name;
    ASSERT_TRUE(j.session.AdmitJoiner(name)) << name;
    EXPECT_EQ(M(name).session.InBand()->Joiners(), 0u) << name;
  }
  EXPECT_FALSE(M("A").session.AdmitJoiner("J")) << "admitted already: no ask held";
  sim_.Advance(500);
  // In: its data and signals reach the members, and theirs reach it.
  ASSERT_TRUE(j.session.SendData(2, 1'000, Bytes("hello from J")));
  ASSERT_TRUE(M("A").session.SendData(2, 1'000, Bytes("welcome")));
  ASSERT_TRUE(sim_.AdvanceUntil(
      [&] {
        return std::count(M("B").data_got.begin(), M("B").data_got.end(), "hello from J") == 1 &&
               std::count(j.data_got.begin(), j.data_got.end(), "welcome") == 1;
      },
      5'000))
      << sim_.Trace().Text();
  j.session.InBand()->Send(kSession, {"C"}, LiveCaps{true, MobilityClass::Stationary});
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return !M("C").signals.empty(); }, 5'000)) << sim_.Trace().Text();
  EXPECT_EQ(M("C").signals.back().from, "J");
}

TEST_F(LiveInBandTest, ARefusedNewcomerIsToldSignedAndNotHeardAgain) {
  Member& j = Join("J", "let me in");
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return M("A").Asked("J") && j.Asked("A"); }, 10'000)) << sim_.Trace().Text();
  ASSERT_TRUE(M("A").session.RefuseJoiner("J", "the table is full"));
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return !j.refused_by.empty(); }, 5'000)) << sim_.Trace().Text();
  EXPECT_EQ(j.refused_by.front(), std::make_pair(std::string("A"), std::string("the table is full")));
  EXPECT_FALSE(M("A").session.RefuseJoiner("J", "again")) << "no longer held";
  EXPECT_FALSE(M("A").session.AdmitJoiner("J"));
  // It asks again (another publisher joins): A does not hear it, the others still do once.
  const uint64_t refused = M("A").session.InBand()->Refused();
  Join("K", "");
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return M("A").Asked("K") && M("B").Asked("K"); }, 10'000)) << sim_.Trace().Text();
  sim_.Advance(1'000);
  EXPECT_EQ(M("A").AskedCount("J"), 1u);
  EXPECT_EQ(M("B").AskedCount("J"), 1u);
  EXPECT_EQ(M("A").session.InBand()->Joiners(), 1u) << "K alone";
  EXPECT_GT(M("A").session.InBand()->Refused(), refused) << "J's key again, from an id refused here";
}

TEST_F(LiveInBandTest, OneWhoJoinsLaterHearsAnEarlierNewcomerAsk) {
  Member& j = Join("J", "first");
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return M("A").Asked("J"); }, 10'000)) << sim_.Trace().Text();
  Member& k = Join("K", "second");
  // K was not there when J asked: J asks again as K's stream joins, and the members ask K too.
  for (const char* name : {"J", "A", "B", "C"}) {
    ASSERT_TRUE(sim_.AdvanceUntil([&] { return k.Asked(name); }, 10'000)) << name << "\n" << sim_.Trace().Text();
  }
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return j.Asked("K"); }, 10'000)) << sim_.Trace().Text();
  EXPECT_EQ(std::find_if(k.asked.begin(), k.asked.end(), [](const auto& a) { return a.first == "J"; })->second,
            "first");
  AdmitEachOther(j, k);
  ASSERT_TRUE(k.session.SendData(2, 1'000, Bytes("from K")));
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return std::count(j.data_got.begin(), j.data_got.end(), "from K") == 1; }, 5'000))
      << sim_.Trace().Text();
}

TEST_F(LiveInBandTest, AnIdentityKeyIsHeldOnlyOnItsOwnStreamAndOnlyOnce) {
  Member& a = M("A");
  const auto j_keys = pp::crypto::MlDsa::GenerateKeyPair();
  const auto other = pp::crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(j_keys && other);
  const uint32_t j_stream = a.session.StreamIdOf("J");
  const uint32_t x_stream = a.session.StreamIdOf("X");
  // Neither stream announced: nothing is held.
  const uint64_t refused = a.session.InBand()->Refused();
  a.session.InBand()->OnMessage(j_stream, *EncodeLiveIdentityKey(LiveIdentityKey{"J", j_keys->public_key}));
  EXPECT_EQ(a.session.InBand()->Joiners(), 0u) << "a stream the relay did not announce";
  a.session.InBand()->OnPublisher(j_stream, true);
  a.session.InBand()->OnPublisher(x_stream, true);
  // J's key on X's stream; then on J's own; then another key for J.
  a.session.InBand()->OnMessage(x_stream, *EncodeLiveIdentityKey(LiveIdentityKey{"J", j_keys->public_key}));
  EXPECT_EQ(a.session.InBand()->Joiners(), 0u) << "a stream not computed from the id";
  a.session.InBand()->OnMessage(j_stream, *EncodeLiveIdentityKey(LiveIdentityKey{"J", j_keys->public_key}));
  EXPECT_EQ(a.session.InBand()->Joiners(), 1u);
  a.session.InBand()->OnMessage(j_stream, *EncodeLiveIdentityKey(LiveIdentityKey{"J", other->public_key}));
  a.session.InBand()->OnMessage(j_stream, *EncodeLiveIdentityKey(LiveIdentityKey{"J", j_keys->public_key}));
  EXPECT_EQ(a.session.InBand()->Joiners(), 1u);
  // An admitted member's key, another than the one it was admitted with.
  a.session.InBand()->OnMessage(a.session.StreamIdOf("B"),
                                *EncodeLiveIdentityKey(LiveIdentityKey{"B", other->public_key}));
  EXPECT_EQ(a.session.InBand()->Refused(), refused + 4)
      << "unannounced, wrong stream, a second key for a held joiner, a second key for a member";
  // Its ask signed with another key: not bound.
  LiveInBandSignal ask{4'000'000'000u, "", LiveJoinAsk{ByteVector{'h', 'i'}}};
  a.session.InBand()->OnMessage(j_stream, *SignLiveSignal(kSession, other->secret_key, *EncodeLiveSignalUnsigned(ask)));
  sim_.Advance(200);
  EXPECT_FALSE(a.Asked("J"));
  // Its own: asked, once; anything else from it before admission is not read.
  a.session.InBand()->OnMessage(j_stream,
                                *SignLiveSignal(kSession, j_keys->secret_key, *EncodeLiveSignalUnsigned(ask)));
  a.session.InBand()->OnMessage(
      j_stream, *SignLiveSignal(kSession, j_keys->secret_key,
                                *EncodeLiveSignalUnsigned(LiveInBandSignal{4'000'000'001u, "", LiveCaps{}})));
  sim_.Advance(200);
  EXPECT_EQ(a.AskedCount("J"), 1u);
  EXPECT_TRUE(a.signals.empty()) << "a caps from one not admitted";
}

TEST_F(LiveInBandTest, AnAskBeforeItsKeyIsReadOnceTheKeyComes) {
  Member& a = M("A");
  const auto j_keys = pp::crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(j_keys);
  const uint32_t j_stream = a.session.StreamIdOf("J");
  a.session.InBand()->OnPublisher(j_stream, true);
  LiveInBandSignal ask{4'000'000'000u, "", LiveJoinAsk{ByteVector{'o', 'k'}}};
  a.session.InBand()->OnMessage(j_stream,
                                *SignLiveSignal(kSession, j_keys->secret_key, *EncodeLiveSignalUnsigned(ask)));
  sim_.Advance(200);
  EXPECT_FALSE(a.Asked("J")) << "no key to check it with yet";
  a.session.InBand()->OnMessage(j_stream, *EncodeLiveIdentityKey(LiveIdentityKey{"J", j_keys->public_key}));
  sim_.Advance(200);
  ASSERT_EQ(a.AskedCount("J"), 1u);
  EXPECT_EQ(a.asked.front().second, "ok");
  // Its stream leaving forgets it.
  a.session.InBand()->OnPublisher(j_stream, false);
  EXPECT_EQ(a.session.InBand()->Joiners(), 0u);
  EXPECT_FALSE(a.session.AdmitJoiner("J"));
}

TEST_F(LiveInBandTest, UnaskedCountsWhoIsKnockingUntilItAsksIsDecidedOrLeaves) {
  Member& a = M("A");
  const auto j_keys = pp::crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(j_keys);
  const uint32_t j_stream = a.session.StreamIdOf("J");
  const uint32_t x_stream = a.session.StreamIdOf("X");
  EXPECT_EQ(a.session.UnaskedJoiners(), 0u) << "members the link named are no one knocking";
  a.session.InBand()->OnPublisher(j_stream, true);
  a.session.InBand()->OnPublisher(x_stream, true);
  EXPECT_EQ(a.session.UnaskedJoiners(), 2u);
  a.session.InBand()->OnMessage(j_stream, *EncodeLiveIdentityKey(LiveIdentityKey{"J", j_keys->public_key}));
  EXPECT_EQ(a.session.UnaskedJoiners(), 2u) << "a key alone is no ask";
  LiveInBandSignal ask{4'000'000'000u, "", LiveJoinAsk{}};
  a.session.InBand()->OnMessage(j_stream,
                                *SignLiveSignal(kSession, j_keys->secret_key, *EncodeLiveSignalUnsigned(ask)));
  EXPECT_EQ(a.session.UnaskedJoiners(), 1u) << "J asked; X still knocks";
  a.session.InBand()->OnPublisher(x_stream, false);
  EXPECT_EQ(a.session.UnaskedJoiners(), 0u) << "X left";
  sim_.Advance(200);
  ASSERT_TRUE(a.session.RefuseJoiner("J", "no"));
  EXPECT_EQ(a.session.UnaskedJoiners(), 0u);
  // J's stream comes back and sends its key again: refused here, so nobody waits for it.
  a.session.InBand()->OnPublisher(j_stream, true);
  EXPECT_EQ(a.session.UnaskedJoiners(), 1u);
  a.session.InBand()->OnMessage(j_stream, *EncodeLiveIdentityKey(LiveIdentityKey{"J", j_keys->public_key}));
  EXPECT_EQ(a.session.UnaskedJoiners(), 0u);
}

TEST_F(LiveInBandTest, MembersTheLinkNamedDoNotAskEachOther) {
  sim_.Advance(3'000);
  for (const char* name : {"A", "B", "C"}) {
    EXPECT_TRUE(M(name).asked.empty()) << name << ": an admitted member's ask is nothing new";
    EXPECT_EQ(M(name).session.InBand()->Joiners(), 0u) << name;
  }
}

TEST_F(LiveInBandTest, AnInBandSessionNeedsItsIdentityKeyAndABoundedNote) {
  Member& a = M("A");
  LiveSession other("game:table-3", a.host.SessionEngine(), a.policy);
  LiveInBandSpec spec = a.Spec(sim_);
  spec.public_key.clear();
  std::optional<Roe<void>> seated;
  other.StartInBand(spec, [&seated](Roe<void> r) { seated = std::move(r); });
  ASSERT_TRUE(seated.has_value());
  EXPECT_FALSE(*seated);
  spec = a.Spec(sim_);
  spec.join_note.assign(kLiveJoinNoteMax + 1, 'n');
  seated.reset();
  other.StartInBand(spec, [&seated](Roe<void> r) { seated = std::move(r); });
  ASSERT_TRUE(seated.has_value());
  EXPECT_FALSE(*seated);
}

// --- Heard while idle ---------------------------------------------------------------------------------------------------

/** Members whose others go quiet after 3 s of nothing heard: each sends a keepalive after a second of sending nothing. */
class LiveInBandKeepaliveTest : public LiveInBandTest {
protected:
  LiveInBandKeepaliveTest() { windows_.quiet_ms = 3'000; }
};

TEST_F(LiveInBandKeepaliveTest, AnIdleMemberIsStillHeardAndItsKeepaliveSaysNothingElse) {
  Member& b = M("B");
  const uint32_t a_stream = PublisherStreamIdForIdentity("A");
  sim_.Advance(2'000); // the setup's seat notices are all in
  const uint64_t taken = b.session.InBand()->Taken();
  const uint64_t refused = b.session.InBand()->Refused();
  for (int second = 0; second < 6; ++second) {
    sim_.Advance(1'000);
    EXPECT_GE(b.session.FrameChannel()->LastFreshFrameMs(a_stream), sim_.Clock().NowMs() - 1'500)
        << "A sent nothing for " << second + 1 << " s: its keepalive was heard\n"
        << sim_.Trace().Text();
  }
  EXPECT_TRUE(b.signals.empty());
  EXPECT_TRUE(b.data_got.empty()) << "a keepalive is no message for the product";
  EXPECT_EQ(b.session.InBand()->Taken(), taken);
  EXPECT_EQ(b.session.InBand()->Refused(), refused) << "nor a signal refused";
}

TEST_F(LiveInBandKeepaliveTest, AnythingSentPutsTheKeepaliveOff) {
  Member& a = M("A");
  ASSERT_TRUE(a.session.KeepaliveDueInMs().has_value());
  ASSERT_TRUE(a.session.SendData(2, 1'000, Bytes("a move")));
  EXPECT_EQ(a.session.KeepaliveDueInMs(), std::optional<int64_t>{1'000});
  sim_.Advance(400);
  EXPECT_EQ(a.session.KeepaliveDueInMs(), std::optional<int64_t>{600});
}

TEST_F(LiveInBandTest, WithNoWindowsNobodyJudgesSoNoKeepaliveGoes) {
  EXPECT_FALSE(M("A").session.KeepaliveDueInMs().has_value());
}

// --- A host's own relay ------------------------------------------------------------------------------------------------

/**
 * A host that runs a relay names it as the link's seat (a match on a LAN with no relay of its own): it seats on it
 * locally, two newcomers seat on it through their links to the host, and everyone asks, is admitted and is heard.
 */
TEST(LiveInBandOwnRelayTest, AHostSeatsOnItsOwnRelayAndNewcomersJoinThere) {
  LiveSim sim(11);
  SimNet net(sim);
  SimRelays relays;
  int host = 1;
  for (const char* name : {"H", "J", "K"}) {
    net.AddEndpoint(name, std::string("peer") + name, "10.0.3." + std::to_string(host++));
  }
  for (const char* name : {"J", "K"}) {
    net.Connect(name, "H", SimLinkSpec{5, 0, 0});
  }
  SimRelay relay(net, SimRelaySpec{"H", 6});
  relays.Add(relay);
  std::map<std::string, std::unique_ptr<Member>> m;
  for (const char* name : {"H", "J", "K"}) {
    m[name] = std::make_unique<Member>(sim, net, relays, name);
  }
  m["H"]->client.SetOwnRelay(&relay);
  for (const char* name : {"J", "K"}) {
    m[name]->session.Admit("H");
    ASSERT_TRUE(m[name]->session.SetIdentityKey("H", m["H"]->keys.public_key));
  }
  std::map<std::string, std::optional<Roe<void>>> seated;
  for (auto& [name, member] : m) {
    LiveInBandSpec spec = member->Spec(sim);
    spec.relay = LiveSeatNotice{"peerH", "/ip4/10.0.3.1/udp/443/p2p/peerH", 0};
    if (name != "H") {
      spec.join_note.assign(name.begin(), name.end());
    }
    member->session.StartInBand(std::move(spec), [&seated, n = name](Roe<void> r) { seated[n] = std::move(r); });
  }
  std::map<std::string, size_t> decided; // per member: the asks it admitted
  const auto admit_all = [&]() {
    for (auto& [name, member] : m) {
      for (size_t i = decided[name]; i < member->asked.size(); ++i) {
        (void)member->session.AdmitJoiner(member->asked[i].first);
      }
      decided[name] = member->asked.size();
    }
  };
  ASSERT_TRUE(sim.AdvanceUntil(
      [&]() {
        admit_all();
        return m["H"]->Asked("J") && m["H"]->Asked("K") && m["J"]->Asked("K") && m["K"]->Asked("J");
      },
      20'000))
      << sim.Trace().Text();
  for (const char* name : {"H", "J", "K"}) {
    ASSERT_TRUE(seated[name] && *seated[name]) << name;
  }
  EXPECT_TRUE(m["H"]->client.IsLocalHopAttached()) << "the host's seat is on its own relay";
  EXPECT_EQ(m["J"]->client.AttachedRelay(), "peerH");
  sim.Advance(500);
  const auto bytes = [](const std::string& text) {
    return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size());
  };
  ASSERT_TRUE(m["H"]->session.SendData(2, 1'000, bytes("from the host")));
  ASSERT_TRUE(m["J"]->session.SendData(2, 1'000, bytes("from J")));
  const auto got = [&](const char* who, const std::string& what) {
    const auto& data = m[who]->data_got;
    return std::find(data.begin(), data.end(), what) != data.end();
  };
  EXPECT_TRUE(sim.AdvanceUntil(
      [&]() {
        return got("J", "from the host") && got("K", "from the host") && got("H", "from J") && got("K", "from J");
      },
      5'000))
      << sim.Trace().Text();
  for (auto& [name, member] : m) {
    member.reset();
  }
  relays.Remove(relay);
}

// --- Joining at the same moment ----------------------------------------------------------------------------------------

/**
 * A host and two newcomers whose links name only the host, all starting at once (a product's match: the host admits
 * one and refuses the other; a newcomer admits whoever asks it). Returns what went wrong, empty when nothing did.
 */
std::string RunSimultaneousJoin(const uint64_t seed, const SimLinkSpec link) {
  LiveSim sim(seed);
  SimNet net(sim);
  SimRelays relays;
  SimRelay relay(net, SimRelaySpec{"relay", 6});
  net.AddEndpoint("relay", kRelay, "1.2.3.4");
  int host = 1;
  for (const char* name : {"H", "J", "O"}) {
    net.AddEndpoint(name, std::string("peer") + name, "10.0.2." + std::to_string(host++));
    net.Connect(name, "relay", link);
  }
  relays.Add(relay);
  std::map<std::string, std::unique_ptr<Member>> m;
  for (const char* name : {"H", "J", "O"}) {
    m[name] = std::make_unique<Member>(sim, net, relays, name);
  }
  for (const char* name : {"J", "O"}) {
    m[name]->session.Admit("H");
    if (!m[name]->session.SetIdentityKey("H", m["H"]->keys.public_key)) {
      return "H's key";
    }
  }
  std::map<std::string, std::optional<Roe<void>>> seated;
  for (auto& [name, member] : m) {
    LiveInBandSpec spec = member->Spec(sim);
    if (name != "H") {
      spec.join_note.assign(name.begin(), name.end());
    }
    member->session.StartInBand(std::move(spec), [&seated, n = name](Roe<void> r) { seated[n] = std::move(r); });
  }
  bool decided_j = false;
  bool decided_o = false;
  std::map<std::string, size_t> admitted_from; // per newcomer: the asks it acted on
  const auto step = [&]() {
    Member& h = *m["H"];
    if (!decided_j && h.Asked("J")) {
      decided_j = static_cast<bool>(h.session.AdmitJoiner("J"));
    }
    if (!decided_o && h.Asked("O")) {
      decided_o = static_cast<bool>(h.session.RefuseJoiner("O", "full"));
    }
    for (const char* name : {"J", "O"}) {
      Member& n = *m[name];
      for (size_t i = admitted_from[name]; i < n.asked.size(); ++i) {
        (void)n.session.AdmitJoiner(n.asked[i].first);
      }
      admitted_from[name] = n.asked.size();
    }
  };
  const bool done = sim.AdvanceUntil(
      [&]() {
        step();
        return decided_j && decided_o && !m["O"]->refused_by.empty() && m["H"]->session.UnaskedJoiners() == 0;
      },
      20'000);
  std::string wrong;
  if (!done) {
    wrong += std::string(" H heard J ask: ") + (m["H"]->Asked("J") ? "yes" : "no") +
             "; H heard O ask: " + (m["H"]->Asked("O") ? "yes" : "no") +
             "; O told refused: " + (m["O"]->refused_by.empty() ? "no" : "yes") + ";";
  }
  for (auto& [name, member] : m) {
    member.reset();
  }
  relays.Remove(relay);
  return wrong;
}

TEST(LiveJoinRaceTest, TwoNewcomersAtTheSameMomentAreBothHeardAndDecided) {
  std::vector<std::string> failures;
  int runs = 0;
  for (const SimLinkSpec link : {SimLinkSpec{1, 0, 0}, SimLinkSpec{5, 0, 3}, SimLinkSpec{25, 0, 10}}) {
    for (uint64_t seed = 1; seed <= 40; ++seed) {
      ++runs;
      if (std::string wrong = RunSimultaneousJoin(seed, link); !wrong.empty()) {
        failures.push_back("seed " + std::to_string(seed) + " delay " + std::to_string(link.delay_ms) + ":" + wrong);
      }
    }
  }
  std::string all;
  for (const auto& f : failures) {
    all += "\n  " + f;
  }
  EXPECT_TRUE(failures.empty()) << failures.size() << " of " << runs << " runs:" << all;
}

} // namespace
} // namespace pp::live::live_testing

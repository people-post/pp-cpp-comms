// live-sessions S2: golden traces of today's group path (CallHopPath) on the deterministic simulator — what the path
// reports up and the frames each participant got, per scenario (PHASES S2), in live_traces/hop_*.trace. Each later
// step keeps them equal or changes them in a named commit with the reason (LS004); PP_UPDATE_LIVE_TRACES=1 rewrites
// them.
//
// C is the device under test (a guest on the call's hop: CallHopPath through the simulated relay's client); A and B
// are scripted members seated on the same relay, each sealing a frame every 40 ms with the key epoch it holds and
// opening what the relay forwards them with every key it holds. A trace counts per window what reached C's relay
// client (`frames A:25 B:25`) and what each member opened by sender and epoch (`opened C@1:25`), not each frame.
#include "calls/hub/tests/call_live_sim_fixtures.h"
#include "live/testing/ConfiguredSeeds.h"
#include "live/testing/SessionPaths.h"
#include "calls/CallHopAttachLogic.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <string>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {
namespace {

using live_sim::FrameTally;
using live_sim::MatchesGoldenTrace;
using live_testing::SimLinkSpec;
using live_testing::SimRelay;
using live_testing::SimRelayClient;
using live_testing::SimRelaySpec;
using live_testing::SimSender;

ByteVector EpochKey(uint32_t epoch) {
  ByteVector key(32);
  for (size_t i = 0; i < key.size(); ++i) {
    key[i] = static_cast<uint8_t>(0x40 * epoch + i);
  }
  return key;
}

class HopTraceTest : public live_sim::HopOnTheSimulatorTest {
protected:
  void SetUp() override {
    HopOnTheSimulatorTest::SetUp();
    for (const std::string name : {"A", "B", "C"}) {
      tally_.NameStream(PublisherStreamIdForIdentity("account:" + name), name);
    }
  }

  std::string Golden() { return sim_.Trace().GoldenText(live_sim::PerFrameLines()); }

  /**
   * What reached C's relay client, what each member opened (by sender and epoch), since the last tally; and C's people
   * as its screen's sources give them (S5c's pin).
   */
  void Tally() {
    tally_.Note({"C"});
    live_sim::NotePeople(sim_, "C", sessions_, kCall, "account:C", live_session_.View());
    for (auto& [name, member] : members_) {
      std::string what = "opened";
      for (const auto& [sender, by_epoch] : member.opened) {
        for (const auto& [epoch, n] : by_epoch) {
          const size_t before = opened_tallied_[name][sender][epoch];
          if (n > before) {
            what += " " + sender + "@" + std::to_string(epoch) + ":" + std::to_string(n - before);
          }
          opened_tallied_[name][sender][epoch] = n;
        }
      }
      if (what == "opened") {
        what += " none";
      }
      const uint64_t unopened = member.got->Unopened();
      if (unopened > unopened_tallied_[name]) {
        what += " unopened:" + std::to_string(unopened - unopened_tallied_[name]);
        unopened_tallied_[name] = unopened;
      }
      sim_.Note(name, what);
    }
    const uint64_t c_unopened = topo_->MediaChannelForTest()->UnopenedFrames();
    if (c_unopened > c_unopened_tallied_) {
      sim_.Note("C", "channel unopened:" + std::to_string(c_unopened - c_unopened_tallied_));
      c_unopened_tallied_ = c_unopened;
    }
  }

  /** C attaches; everyone talks. */
  void JoinAndTalk() {
    ASSERT_TRUE(AttachC());
    sim_.Advance(100); // C's subscriptions reach the relay
    StartC();
    for (auto& [name, member] : members_) {
      (void)name;
      member.sender->Start();
    }
  }

  /** The members hold `epoch`'s key (and seal with it when `seal`). */
  void MembersTake(uint32_t epoch, bool seal) {
    for (auto& [name, member] : members_) {
      (void)name;
      member.keys[epoch] = EpochKey(epoch);
      if (seal) {
        member.seal_epoch = epoch;
      }
    }
  }

  /** C's store takes `epoch`'s key as the call's (minted here, or taken from the others), and its path hears it. */
  void CTakes(uint32_t epoch, CallMediaKeyOrigin origin) {
    ASSERT_TRUE(keys_.PutEpochKey(kCall, epoch, EpochKey(epoch)));
    auto session = sessions_.LoadSession(kCall);
    ASSERT_TRUE(session && session->has_value());
    CallSession updated = **session;
    updated.media_epoch = epoch;
    updated.media_key_id = "mk:" + std::to_string(epoch);
    ASSERT_TRUE(sessions_.UpsertSession(updated));
    OnCallsOwner([&] { topo_->OnMediaKeyInstalled(kCall, origin); });
    sim_.Note("C",
              "key epoch " + std::to_string(epoch) + (origin == CallMediaKeyOrigin::Minted ? " minted" : " taken"));
  }

  /** Ends the scenario; checks its golden trace when it has one (`name`), else only stops the senders. */
  void Finish(const std::string& name) {
    Tally();
    for (auto& [member_name, member] : members_) {
      (void)member_name;
      member.sender->Stop();
    }
    if (c_send_) {
      c_send_->Stop();
    }
    if (!name.empty()) {
      EXPECT_TRUE(MatchesGoldenTrace(name, Golden()));
    }
  }

  /** `from`'s seat notice for `hop` (a `call_sfu_attach` naming its stream), as calls decode it. */
  CallSfuAttachDetail NoticeFrom(const std::string& from, const std::string& hop) {
    CallSfuAttachDetail attach;
    attach.call_id = kCall;
    attach.hop_peer_id = hop;
    attach.hop_multiaddr = HopMultiaddr(hop);
    attach.publisher_stream_id = PublisherStreamIdForIdentity("account:" + from);
    return attach;
  }

  /** `from`'s numbered notice of the group's relay (`call_group_relay`, LS009 change 5), as calls decode it. */
  CallGroupRelayDetail GroupRelayFrom(const std::string& from, const uint64_t version, const std::string& hop) {
    CallGroupRelayDetail notice;
    notice.call_id = kCall;
    notice.version = version;
    notice.relay = hop;
    notice.relay_multiaddr = HopMultiaddr(hop);
    notice.owner = "account:" + from;
    return notice;
  }

  /** `who`'s row goes Left (their leave, or V067 took them as gone), as calls' workflow writes it, then tells the path. */
  void Leaves(const std::string& who) {
    auto row = sessions_.FindParticipant(kCall, "account:" + who);
    ASSERT_TRUE(row && row->has_value());
    CallParticipant left = **row;
    left.state = CallParticipantState::Left;
    ASSERT_TRUE(sessions_.UpsertParticipant(left));
    OnCallsOwner([&] { topo_->OnGroupOwnerMayHaveChanged(kCall); });
    sim_.Note("C", who + " left (row)");
  }

  /** C's group path as its screen and calls' tables read it, into the trace. */
  void NoteHopState() {
    std::string what = std::string("seated=") + (topo_->IsSfuAttached() ? "yes" : "no") +
                       " wait=" + (topo_->IsSfuAttachWaitActive() ? "on" : "off") +
                       " flight=" + (topo_->IsSoftMigrateInFlight() ? "on" : "off") +
                       " engine=" + (media_.HealthSnapshot().active ? "runs" : "stopped");
    sim_.Note("C", what);
  }

  FrameTally tally_{sim_};
  std::map<std::string, std::map<std::string, std::map<uint32_t, size_t>>> opened_tallied_;
  std::map<std::string, uint64_t> unopened_tallied_;
  uint64_t c_unopened_tallied_ = 0;
};

TEST_F(HopTraceTest, AGuestAttaches) {
  JoinAndTalk();
  sim_.Advance(1'000);
  Tally();
  sim_.Advance(5'000);
  Finish("hop_guest_attach");
}

TEST_F(HopTraceTest, GuestReattachWithARotationInBetween) {
  // Bug 1 (fixed): C's relay path goes, the others rotate the key while C is away, C reattaches: its frames open under
  // the new epoch (the send function reads the live ring, not the first attach's).
  JoinAndTalk();
  sim_.Advance(1'000);
  Tally();
  net_.SetLinkUp("C", "relay", false);
  sim_.Advance(300);
  MembersTake(2, /*seal=*/true);
  CTakes(2, CallMediaKeyOrigin::Taken);
  sim_.Advance(1'200);
  net_.SetLinkUp("C", "relay", true);
  Tally();
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return c_client_->IsAttached(); }, 10'000)) << sim_.Trace().Text();
  sim_.Advance(200);
  Tally();
  sim_.Advance(2'000);
  Finish("hop_guest_reattach_rotation");
}

TEST_F(HopTraceTest, MeshRewireWhileSending) {
  // Bug 2 (fixed): the mesh stops and starts under a call on its hop while C's engine sends — the deps change in the
  // device's order (unwatch, rewire, watch); the old client goes in between. Sends meet no client or a client not
  // attached: drops, counted where the send function counts them, never a crash. The new client has no session for the
  // call: C reattaches through it at once, as for a lost session.
  JoinAndTalk();
  sim_.Advance(1'000);
  Tally();
  const uint64_t drops_before = media_.HealthSnapshot().outbound_drops;
  OnCallsOwner([&] {
    topo_->UnwatchRelay();
    hops_->SetMediaRelayDeps({});
    topo_->OnRelayDepsChanged();
  });
  sim_.Note("C", "mesh stopped");
  c_client_.reset();
  sim_.Advance(500);
  c_client_ = std::make_unique<SimRelayClient>(net_, relays_, "C");
  OnCallsOwner([&] {
    topo_->UnwatchRelay();
    LiveHopRelayDeps deps;
    deps.relay = c_client_.get();
    deps.dial = &c_dial_;
    hops_->SetMediaRelayDeps(std::move(deps));
    topo_->OnRelayDepsChanged();
  });
  sim_.Note("C", "mesh started");
  sim_.Advance(500);
  sim_.Note("C", "outbound drops " + std::to_string(media_.HealthSnapshot().outbound_drops - drops_before));
  Tally();
  sim_.Advance(10'000);
  sim_.Note("C", "outbound drops " + std::to_string(media_.HealthSnapshot().outbound_drops - drops_before));
  Tally();
  sim_.Advance(35'000); // past V067's windows: the call goes on
  sim_.Note("C", "outbound drops " + std::to_string(media_.HealthSnapshot().outbound_drops - drops_before));
  Finish("hop_mesh_rewire");
}

// --- V067: who is alive ------------------------------------------------------------------------------------------

TEST_F(HopTraceTest, AQuietParticipantComesBack) {
  JoinAndTalk();
  sim_.Advance(1'000);
  members_["A"].sender->Stop();
  sim_.Advance(5'000); // quiet after 3 s
  Tally();
  members_["A"].sender->Start();
  sim_.Advance(3'000);
  Finish("hop_v067_quiet");
}

TEST_F(HopTraceTest, AParticipantSilentForTheWindowIsGone) {
  JoinAndTalk();
  sim_.Advance(1'000);
  members_["A"].sender->Stop();
  sim_.Advance(35'000); // gone after 30 s
  Finish("hop_v067_gone");
}

TEST_F(HopTraceTest, EveryoneQuietAtOnceIsTheCallGoneQuietForUs) {
  // V067 8: the others stop together — it is this device's network, not each of them: nobody is dimmed, the call reads
  // Reconnecting; then they come back.
  JoinAndTalk();
  sim_.Advance(1'000);
  members_["A"].sender->Stop();
  members_["B"].sender->Stop();
  sim_.Advance(10'000);
  Tally();
  members_["A"].sender->Start();
  members_["B"].sender->Start();
  sim_.Advance(3'000);
  Finish("hop_v067_cut_off");
}

TEST_F(HopTraceTest, ShutOutWhenTheKeyMovedOnWithoutUs) {
  // V067: the others rotate to a key C never gets (they took it as gone): frames come and none opens; C asks to rejoin,
  // twice, unanswered, and leaves.
  JoinAndTalk();
  sim_.Advance(1'000);
  MembersTake(3, /*seal=*/true);
  sim_.Note("A", "key epoch 3 without C");
  sim_.Advance(10'000);
  Tally();
  sim_.Advance(35'000);
  Finish("hop_v067_shut_out");
}

// As many of the others on a key C lacks as on the one it has: the call's line says "Reconnecting…", and nothing else changes.
TEST_F(HopTraceTest, BehindTheKeyWithAnotherTheLineSaysReconnectingAndTheCallGoesOn) {
  JoinAndTalk();
  sim_.Advance(1'000);
  EXPECT_EQ(topo_->ShownRecovery(), CallRecovery::None);
  members_["A"].keys[3] = EpochKey(3);
  members_["A"].seal_epoch = 3; // A moved on; B and C did not hear of it
  sim_.Advance(6'500);
  EXPECT_EQ(topo_->ShownRecovery(), CallRecovery::None) << "a late key, and its second resend, say nothing";
  const auto told = [this] { // how often C's path said that what its screen shows changed
    const auto lines = sim_.Trace().Of("C");
    return std::count_if(lines.begin(), lines.end(), [](const auto& line) { return line.what == "report changed"; });
  };
  const auto told_before = told();
  sim_.Advance(4'500);
  EXPECT_EQ(topo_->ShownRecovery(), CallRecovery::BehindKey);
  EXPECT_GT(told(), told_before) << "and the screen is told to look";
  EXPECT_EQ(topo_->Recovery(), CallRecovery::None) << "no decision goes by it";
  const size_t heard = members_["B"].opened["C"][1];
  sim_.Advance(30'000);
  EXPECT_GT(members_["B"].opened["C"][1], heard + 500) << "C is heard all along by whoever has its key";
  EXPECT_TRUE(topo_->IsSfuAttached());
  EXPECT_EQ(topo_->ShownRecovery(), CallRecovery::BehindKey);

  net_.SetLinkUp("C", "relay", false); // its seat goes too: that is what the line is about then
  bool recovering = false;
  for (int step = 0; step < 400 && !recovering; ++step) {
    sim_.Advance(100);
    recovering = topo_->Recovery() != CallRecovery::None;
  }
  ASSERT_TRUE(recovering);
  EXPECT_EQ(topo_->ShownRecovery(), topo_->Recovery());
  net_.SetLinkUp("C", "relay", true);
  sim_.Advance(20'000);
  ASSERT_EQ(topo_->Recovery(), CallRecovery::None);

  MembersTake(3, /*seal=*/true);
  CTakes(3, CallMediaKeyOrigin::Taken);
  sim_.Advance(5'000);
  EXPECT_EQ(topo_->ShownRecovery(), CallRecovery::None) << "the key came";
  Finish("");
}

TEST_F(HopTraceTest, AsleepPastTheWindowLeaves) {
  // V067 6: the device ran nothing for a whole gone window (asleep): the others took it as gone; it leaves.
  JoinAndTalk();
  sim_.Advance(1'000);
  Tally();
  sim_.Note("C", "asleep 31 s");
  sim_.Jump(31'000);
  sim_.Advance(2'000);
  Finish("hop_v067_asleep");
}

// --- V068: a key minted here --------------------------------------------------------------------------------------

TEST_F(HopTraceTest, AMintedKeySealsOnceTheOthersHoldIt) {
  JoinAndTalk();
  sim_.Advance(1'000);
  Tally();
  MembersTake(2, /*seal=*/false); // they hold it, still sealing with epoch 1
  CTakes(2, CallMediaKeyOrigin::Minted);
  sim_.Advance(1'000);
  Tally();
  MembersTake(2, /*seal=*/true);
  sim_.Note("A", "seals epoch 2");
  sim_.Advance(1'000);
  Tally();
  sim_.Advance(2'000);
  Finish("hop_v068_hold_until_held");
}

TEST_F(HopTraceTest, AMintedKeySealsAtTheBoundIfTheOthersNeverShowIt) {
  JoinAndTalk();
  sim_.Advance(1'000);
  Tally();
  MembersTake(2, /*seal=*/false); // they hold it and never seal with it
  CTakes(2, CallMediaKeyOrigin::Minted);
  sim_.Advance(2'000);
  Tally();
  sim_.Advance(3'000);
  Finish("hop_v068_hold_bound");
}

// --- LS002 rule 3: the key ring is the call's, not an attach's ----------------------------------------------------

TEST_F(HopTraceTest, AReattachKeepsThePreviousEpochOpenForItsGrace) {
  // C takes epoch 2 and seals with it; A and B hold it but switch later, on their own receipt (V068: the previous
  // epoch opens for kPreviousEpochGraceMs). The relay drops C's session and C reattaches at once: its frames from A and B,
  // still sealed with epoch 1, keep opening — a reattach changes the seat, not the ring.
  JoinAndTalk();
  sim_.Advance(1'000);
  MembersTake(2, /*seal=*/false);
  CTakes(2, CallMediaKeyOrigin::Taken);
  Tally();
  relay_.DropSession(net_.PeerIdOf("C"));
  sim_.Advance(1);
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return c_client_->IsAttached(); }, 2'000)) << sim_.Trace().Text();
  const uint64_t unopened_before = topo_->MediaChannelForTest()->UnopenedFrames();
  sim_.Advance(400); // still inside epoch 1's grace (3 s from the switch)
  Tally();
  EXPECT_EQ(topo_->MediaChannelForTest()->UnopenedFrames(), unopened_before)
      << sim_.Trace().GoldenText(live_sim::PerFrameLines());
  Finish("");
}

TEST_F(HopTraceTest, AReattachKeepsAMintedKeysHold) {
  // C mints epoch 2 (V068: it seals on with epoch 1 until the others are seen with 2, at most kSealHoldMaxMs); A and B
  // hold it and do not seal with it yet. The relay drops C's session and C reattaches inside the hold: C still seals with
  // epoch 1 — the hold is the ring's, and the reattach keeps the ring.
  JoinAndTalk();
  sim_.Advance(1'000);
  Tally();
  MembersTake(2, /*seal=*/false);
  CTakes(2, CallMediaKeyOrigin::Minted);
  relay_.DropSession(net_.PeerIdOf("C"));
  sim_.Advance(1);
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return c_client_->IsAttached(); }, 2'000)) << sim_.Trace().Text();
  const size_t c2_before = members_["A"].opened["C"][2];
  sim_.Advance(400);
  EXPECT_EQ(members_["A"].opened["C"][2], c2_before) << "C sealed with the held epoch before the others showed it";
  EXPECT_GT(members_["A"].opened["C"][1], 0u);
  Finish("");
}

// --- V050: the owner moves the group onto a hop ----------------------------------------------------------------------

/**
 * C is the call's owner (it joined first) and picks the group's hop; A and B are scripted members who follow its
 * call_sfu_attach fan-out (seated on the hop it names, as a guest's path would). Two relays: the seed `relay` and
 * `relay2`, both in C's hop ranking (bootstrap seeds).
 */
class OwnerTraceTest : public HopTraceTest {
protected:
  static constexpr char kHop2[] = "12D3KooW9xCm2jWjNVrwh51SWCQBMYdMyeU3NpT85QhLVkF6PcNM";

  OwnerTraceTest() { seat_members_at_setup_ = false; }

  void SetUp() override {
    net_.AddEndpoint("relay2", kHop2, "5.6.7.8");
    relays_.Add(relay2_);
    hop_names_[kHop2] = "relay2";
    HopTraceTest::SetUp();
    for (const std::string name : {"A", "B", "C"}) {
      net_.Connect(name, "relay2", SimLinkSpec{25, 0, 0});
    }
    // C joined first: the owner (V050).
    for (const auto& [identity, joined_at] :
         std::vector<std::pair<std::string, int64_t>>{{"account:C", 900}, {"account:A", 1000}, {"account:B", 1001}}) {
      CallParticipant participant;
      participant.call_id = kCall;
      participant.identity = identity;
      participant.state = CallParticipantState::Joined;
      participant.joined_at = joined_at;
      ASSERT_TRUE(sessions_.UpsertParticipant(participant));
    }
    TellSessionWhoIsIn();
    for (const std::string name : {"A", "B"}) {
      MakeMember(name);
    }
    OnCallsOwner([&] {
      topo_->UnwatchRelay();
      LiveHopRelayDeps deps;
      deps.relay = c_client_.get();
      deps.dial = &c_dial_;
      deps.effective_seeds = live::live_testing::ConfiguredSeeds({HopMultiaddr(kHop), HopMultiaddr(kHop2)});
      hops_->SetMediaRelayDeps(std::move(deps));
      topo_->OnRelayDepsChanged();
    });
    // The members follow the owner's call_sfu_attach onto the hop it names, and talk once seated: a fan-out, every
    // member; one sent to a member alone (the owner's retry of its hop, V069), that member.
    on_fan_out_ = [this](CallControlType type, const std::string& detail_json) {
      if (type == CallControlType::CallSfuAttach) {
        FollowAttach(detail_json, {});
      }
    };
    on_send_direct_ = [this](const std::string& peer_identity, CallControlType type, const std::string& detail_json) {
      if (type == CallControlType::CallSfuAttach && peer_identity.rfind("account:", 0) == 0) {
        FollowAttach(detail_json, peer_identity.substr(std::string("account:").size()));
      }
    };
  }

  /** The members (or `only`) take a seat on the hop `detail_json` names, unless there already or on their way. */
  void FollowAttach(const std::string& detail_json, const std::string& only) {
    for (const auto& [peer_id, endpoint] : hop_names_) {
      if (detail_json.find(peer_id) == std::string::npos) {
        continue;
      }
      for (auto& [name, member] : members_) {
        if (!only.empty() && name != only) {
          continue;
        }
        if (member.client->AttachedRelay() == peer_id || seating_[name] == peer_id) {
          continue; // there already, or on its way (a re-announce)
        }
        seating_[name] = peer_id;
        SimSender* sender = member.sender.get();
        SeatMember(name, peer_id, [this, name = name, peer_id = peer_id, sender](bool ok) {
          seating_[name].clear();
          if (ok && !sender->Running()) {
            sender->Start();
          }
          if (!ok && on_seat_failed_) {
            on_seat_failed_(name, peer_id);
          }
        });
      }
    }
  }

  void TearDown() override {
    on_fan_out_ = nullptr;
    on_send_direct_ = nullptr;
    HopTraceTest::TearDown();
    relays_.Remove(relay2_);
  }

  /** B accepts: the third joined (A and C were in a 1:1), and C's path moves the group onto a hop. */
  void ThirdJoins() {
    OnCallsOwner([&] { (void)topo_->OnRemoteAcceptJoined(kCall, 3, "account:B"); });
    sim_.Note("C", "B accepted (3 joined)");
  }

  /** Once C is on a hop: its engine port sends through the hop channel. */
  void TalkOnceAttached() {
    ASSERT_TRUE(sim_.AdvanceUntil([&] { return topo_->IsSfuAttached(); }, 20'000)) << sim_.Trace().Text();
    StartC();
  }

  SimRelay relay2_{net_, SimRelaySpec{"relay2"}};
  /** The hop each member is attaching to now. */
  std::map<std::string, std::string> seating_;
  /** A member could not take its seat on `hop_peer_id` (it would tell the owner). */
  std::function<void(const std::string& name, const std::string& hop_peer_id)> on_seat_failed_;
};

TEST_F(OwnerTraceTest, AnOwnerWhoseRelayIsLostPicksTheNext) {
  // LS009 change 5: C owns the group, on relay (v1). C's link to relay goes: its quick re-takes fail, then the owner
  // leaves the lost relay and picks the next, relay2, which it names at v2 (the members follow that number).
  ThirdJoins();
  TalkOnceAttached();
  sim_.Advance(1'000);
  ASSERT_EQ(topo_->GroupRelay().version, 1u);
  net_.SetLinkUp("C", "relay", false);
  sim_.Note("C", "its link to relay goes");
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return topo_->GroupRelay().version == 2; }, 60'000)) << sim_.Trace().Text();
  EXPECT_EQ(topo_->GroupRelay().relay, kHop2);
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return topo_->IsSfuAttached(); }, 20'000)) << sim_.Trace().Text();
  sim_.Advance(1'000);
  NoteHopState();
  Finish("hop_owner_relay_lost_repick");
}

TEST_F(OwnerTraceTest, PairToHopAtTheThirdJoin) {
  ThirdJoins();
  TalkOnceAttached();
  sim_.Advance(2'000);
  Tally();
  sim_.Advance(3'000);
  Finish("hop_v050_third_join");
}

TEST_F(OwnerTraceTest, APickedHopIsAnnouncedOnceThenOnceMore) {
  // The owner's pick is told to the others once as its seat goes live, and once more 2 s later (a roster still
  // filling): one call_sfu_attach each time, not the pick's and the seat's own side by side.
  ThirdJoins();
  TalkOnceAttached();
  sim_.Advance(3'000);
  std::map<int64_t, int> at;
  for (const auto& line : sim_.Trace().Lines()) {
    if (line.who == "C" && line.what.rfind("fan-out call_sfu_attach", 0) == 0) {
      ++at[line.at_ms];
    }
  }
  ASSERT_EQ(at.size(), 2u) << sim_.Trace().Text();
  EXPECT_EQ(at.begin()->second, 1) << "the seat announced once at its commit";
  EXPECT_EQ(at.rbegin()->second, 1) << "and repeated once";
  EXPECT_EQ(at.rbegin()->first - at.begin()->first, 2'000);
  Finish("");
}

TEST_F(OwnerTraceTest, AFullRelayIsPassedOverForTheNext) {
  relay_.SetFull(true); // the first in C's ranking refuses the seat busy
  ThirdJoins();
  TalkOnceAttached();
  sim_.Advance(2'000);
  Finish("hop_v050_relay_full_next");
}

TEST_F(OwnerTraceTest, EveryRelayFullAndTheOwnerGivesUp) {
  relay_.SetFull(true);
  relay2_.SetFull(true);
  ThirdJoins();
  sim_.Advance(10'000);
  Finish("hop_v050_relays_full");
}

TEST_F(OwnerTraceTest, AJoinerThatCannotReachTheHopMovesTheGroupOnceThenIsRefused) {
  // V050 / V029: B cannot take a seat on the group's hop and tells the owner which hops it can reach; the owner moves
  // everyone there once. When B fails on that hop too, the owner sends B back to it (V069: the hop works for the group,
  // B's network may have been away for a moment) kMaxSameHopRetries times, then refuses B (one hop change per joiner).
  net_.SetLinkUp("B", "relay", false);
  int failures = 0;
  on_seat_failed_ = [this, &failures](const std::string& name, const std::string& hop_peer_id) {
    if (name != "B") {
      return;
    }
    ++failures;
    CallSfuAttachFailedDetail detail;
    detail.call_id = kCall;
    detail.identity = "account:B";
    detail.failed_hop_peer_id = hop_peer_id;
    detail.error = "sim: no seat";
    detail.preferred_hop_peer_ids = {kHop2};
    detail.report_id = "report-" + std::to_string(failures);
    sim_.Note("B", "attach failed: tells the owner");
    if (failures == 1) {
      net_.SetLinkUp("B", "relay2", false); // B's luck does not change: relay2 fails it too
    }
    OnCallsOwner([&] { topo_->OnInboundSfuAttachFailed(detail); });
  };
  ThirdJoins();
  TalkOnceAttached();
  sim_.Advance(15'000);
  Tally();
  sim_.Advance(10'000); // B's two retries on relay2, about 5 s each, then the refusal
  Finish("hop_v050_one_repick");
}

// --- live-sessions S5d step 0: the sequences no trace held yet (LS008 6: pinned before they move) ----------------

TEST_F(HopTraceTest, TheAttachWaitExpires) {
  // V021 / V025: a joiner waits to be told the group's relay (calls: 45 s). C (a guest; A owns the call) accepts as the
  // third: nobody tells it a relay. One of the others leaves meanwhile and C's 1:1 still carries the call: at the
  // deadline the wait clears (a 1:1 call is never failed for a relay it no longer needs). The other comes back, the
  // call is a group again and C waits again; with no relay at the deadline it leaves (no_media_relay_hop).
  for (auto& [name, member] : members_) {
    (void)name;
    member.sender->Start();
  }
  OnCallsOwner([&] { (void)topo_->OnLocalAcceptJoined(kCall, 3, std::nullopt); });
  sim_.Note("C", "accepted as the third (no hint)");
  sim_.Advance(1'000);
  NoteHopState();
  sim_.Advance(1);
  CallParticipant b;
  b.call_id = kCall;
  b.identity = "account:B";
  b.state = CallParticipantState::Left;
  ASSERT_TRUE(sessions_.UpsertParticipant(b));
  TellSessionWhoIsIn();
  ASSERT_TRUE(OnCallsOwner([&] { // the call's 1:1 path's start (its session's engine on the pair)
    return static_cast<bool>(live_session_.StartEngineFor(LivePathKind::Pair, [](const MediaEngine::MediaPacket&) {}));
  }));
  sim_.Note("C", "B left; C's 1:1 carries the call");
  sim_.Advance(45'000);
  NoteHopState();
  sim_.Advance(1);
  OnCallsOwner([&] { live_session_.StopEngine(); });
  b.state = CallParticipantState::Joined;
  b.joined_at = 1001;
  ASSERT_TRUE(sessions_.UpsertParticipant(b));
  TellSessionWhoIsIn();
  OnCallsOwner([&] { topo_->OnJoinedCountObserved(kCall, 3); });
  sim_.Note("C", "B back (3 joined); the 1:1 gone");
  sim_.Advance(1'000);
  NoteHopState();
  sim_.Advance(45'000);
  NoteHopState();
  Finish("hop_attach_wait_expires");
}

/** C a guest, with a second relay: relay2, which everyone reaches too. */
class GuestTwoRelaysTest : public HopTraceTest {
protected:
  static constexpr char kHop2[] = "12D3KooW9xCm2jWjNVrwh51SWCQBMYdMyeU3NpT85QhLVkF6PcNM";

  void SetUp() override {
    net_.AddEndpoint("relay2", kHop2, "5.6.7.8");
    relays_.Add(relay2_);
    hop_names_[kHop2] = "relay2";
    HopTraceTest::SetUp();
    for (const std::string name : {"A", "B", "C"}) {
      net_.Connect(name, "relay2", SimLinkSpec{25, 0, 0});
    }
  }

  void TearDown() override {
    HopTraceTest::TearDown();
    relays_.Remove(relay2_);
  }

  SimRelay relay2_{net_, SimRelaySpec{"relay2"}};
};

TEST_F(GuestTwoRelaysTest, ANoticeDuringAFlightCoalescesOrWaits) {
  // A notice that comes while C's path has a flight (InboundSfuAttachDeferredWhileSoftMigrateInFlight, as a trace):
  // B's accept starts C's move (it waits to be told, A owns the call) and A's notice for relay comes in the same step:
  // it waits and runs when the flight ends — the "do not bump the generation" fix (a parallel attach detached a live
  // one). While that attach runs, A's notice for relay again coalesces into it (no second attach), and B's for relay2
  // waits; the attach to relay succeeds and the waiting one goes.
  for (auto& [name, member] : members_) {
    (void)name;
    member.sender->Start();
  }
  OnCallsOwner([&] {
    (void)topo_->OnRemoteAcceptJoined(kCall, 3, "account:B");
    (void)topo_->OnInboundSfuAttach(kCall, NoticeFrom("A", kHop), "account:A");
  });
  sim_.Note("C", "B accepted; A's notice for relay in the same step");
  sim_.Advance(30); // the flight ended, the notice ran: C's attach to relay is in flight (its quote answered)
  NoteHopState();
  sim_.Advance(1);
  OnCallsOwner([&] { (void)topo_->OnInboundSfuAttach(kCall, NoticeFrom("A", kHop), "account:A"); });
  sim_.Note("C", "A's notice for relay again (attaching it)");
  OnCallsOwner([&] { (void)topo_->OnInboundSfuAttach(kCall, NoticeFrom("B", kHop2), "account:B"); });
  sim_.Note("C", "B's notice for relay2 (attaching relay)");
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return topo_->IsSfuAttached(); }, 10'000)) << sim_.Trace().Text();
  StartC();
  sim_.Advance(1'000);
  NoteHopState();
  Tally();
  sim_.Advance(3'000);
  Finish("hop_notice_during_flight");
}

TEST_F(GuestTwoRelaysTest, TheOwnerMovesTheGroupWhileAGuestIsSeated) {
  // V050: the owner (A) moves the group to relay2 while C is seated on relay: A and B take seats there and A's notice
  // names it. C, a guest, follows the owner's notice only: it leaves its seat on relay, then takes relay2's.
  JoinAndTalk();
  sim_.Advance(1'000);
  Tally();
  SeatMember("A", kHop2);
  SeatMember("B", kHop2);
  sim_.Note("A", "moves the group to relay2");
  sim_.Advance(200); // A and B are seated there
  OnCallsOwner([&] { (void)topo_->OnInboundSfuAttach(kCall, NoticeFrom("A", kHop2), "account:A"); });
  sim_.Note("C", "A's notice for relay2");
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return c_client_->AttachedRelay() == kHop2 && topo_->IsSfuAttached(); }, 10'000))
      << sim_.Trace().Text();
  sim_.Advance(1'000);
  NoteHopState();
  Tally();
  sim_.Advance(3'000);
  Finish("hop_owner_moves_group");
}

TEST_F(GuestTwoRelaysTest, TheOwnersNumberedMoveIsFollowedAndOlderWordsAreNot) {
  // LS009 change 5: the owner (A) moves the group to relay2 and says so by number (v1). C, seated on relay, follows it.
  // Then A's older words arrive late: its seat notice for relay (an owner that numbers its moves moves the group by
  // number only: its attach is its stream) and a repeat of v1. C stays on relay2; a number from B, not the owner,
  // is not followed either.
  JoinAndTalk();
  sim_.Advance(1'000);
  SeatMember("A", kHop2);
  SeatMember("B", kHop2);
  sim_.Note("A", "moves the group to relay2");
  sim_.Advance(200);
  OnCallsOwner([&] { (void)topo_->OnInboundGroupRelay(kCall, GroupRelayFrom("A", 1, kHop2), "account:A"); });
  sim_.Note("C", "A's call_group_relay v1 = relay2");
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return c_client_->AttachedRelay() == kHop2 && topo_->IsSfuAttached(); }, 10'000))
      << sim_.Trace().Text();
  sim_.Advance(500);
  OnCallsOwner([&] { (void)topo_->OnInboundSfuAttach(kCall, NoticeFrom("A", kHop), "account:A"); });
  sim_.Note("C", "A's late seat notice for relay");
  OnCallsOwner([&] { (void)topo_->OnInboundGroupRelay(kCall, GroupRelayFrom("A", 1, kHop2), "account:A"); });
  sim_.Note("C", "A's v1 again");
  OnCallsOwner([&] { (void)topo_->OnInboundGroupRelay(kCall, GroupRelayFrom("B", 9, kHop), "account:B"); });
  sim_.Note("C", "B's call_group_relay v9 = relay (not the owner)");
  sim_.Advance(2'000);
  EXPECT_EQ(c_client_->AttachedRelay(), kHop2) << sim_.Trace().Text();
  EXPECT_EQ(topo_->GroupRelay().version, 1u);
  NoteHopState();
  Tally();
  sim_.Advance(2'000);
  Finish("hop_group_relay_numbered_move");
}

TEST_F(HopTraceTest, AMemberWhosePairFailedTakesTheRelayTheOwnerNamed) {
  // Two answering at once (the comms consumer's lab, group_fourth_answers_late): C counts two joined, the owner (A)
  // counted three, took a relay and said so by number. C's count keeps that notice from moving it (a pair call by its
  // count), but it is recorded. Then C's pair fails (the owner's take closed it): C waits for the group's relay
  // (LS009 change 1, amended) and takes the one the owner named.
  Leaves("B");
  ASSERT_EQ(*sessions_.CountJoined(kCall), 2u);
  for (auto& [name, member] : members_) {
    (void)name;
    member.sender->Start();
  }
  OnCallsOwner([&] { (void)topo_->OnInboundGroupRelay(kCall, GroupRelayFrom("A", 1, kHop), "account:A"); });
  sim_.Note("C", "A's call_group_relay v1 = relay (C counts two)");
  sim_.Advance(1'000);
  EXPECT_FALSE(c_client_->IsAttached()) << "a pair call by C's count: not taken";
  EXPECT_EQ(topo_->GroupRelay().version, 1u) << "recorded";
  OnCallsOwner([&] { topo_->WaitForGroupRelay(kCall); });
  sim_.Note("C", "C's pair failed: waits for the group's relay");
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return c_client_->IsAttached() && topo_->IsSfuAttached(); }, 10'000))
      << sim_.Trace().Text();
  EXPECT_EQ(c_client_->AttachedRelay(), kHop);
}

TEST_F(HopTraceTest, WhenTheOwnersLeaveTheNextByTheRuleTakesOver) {
  // LS009 change 5's hand-over: A owns the group (the earliest joined), then B, then C. A leaves: B is the owner, C
  // says nothing. B leaves too: C is the owner now and names the relay the group is on, by number (v1: it knew none).
  JoinAndTalk();
  sim_.Advance(1'000);
  Leaves("A");
  sim_.Advance(500);
  EXPECT_EQ(topo_->GroupRelay().version, 0u) << "not ours to say";
  Leaves("B");
  sim_.Advance(500);
  EXPECT_EQ(topo_->GroupRelay().version, 1u);
  EXPECT_EQ(topo_->GroupRelay().owner, "account:C");
  EXPECT_EQ(topo_->GroupRelay().relay, kHop);
  NoteHopState();
  Finish("hop_group_relay_hand_over");
}

TEST_F(HopTraceTest, ANewOwnersNoticeThatOvertookTheLeaveIsAppliedWhenTheLeaveLands) {
  // B takes over from A and says so (v1) before A's leave reaches C: C does not take B for the owner yet and keeps the
  // notice; when A's leave lands, B is the owner and its notice is applied (C is on that relay: recorded).
  JoinAndTalk();
  sim_.Advance(1'000);
  CallGroupRelayDetail notice;
  notice.call_id = kCall;
  notice.version = 1;
  notice.relay = kHop;
  notice.relay_multiaddr = HopMultiaddr(kHop);
  notice.owner = "account:B";
  OnCallsOwner([&] { (void)topo_->OnInboundGroupRelay(kCall, notice, "account:B"); });
  sim_.Note("C", "B's call_group_relay v1 = relay (A's leave not here yet)");
  EXPECT_EQ(topo_->GroupRelay().version, 0u) << "B is not the owner here yet";
  Leaves("A");
  EXPECT_EQ(topo_->GroupRelay().version, 1u) << "applied once A's leave landed";
  EXPECT_EQ(topo_->GroupRelay().owner, "account:B");
  sim_.Advance(500);
  NoteHopState();
  Finish("hop_group_relay_overtaking_notice");
}

/** The others can reach relay2; C cannot (its link there is down). */
class GuestCannotReachRelay2Test : public GuestTwoRelaysTest {
protected:
  void SetUp() override {
    GuestTwoRelaysTest::SetUp();
    net_.SetLinkUp("C", "relay2", false);
  }

  /** C seated on relay and talking; then the owner (A) and B move to relay2, and A's notice names it. */
  void OwnerMovesToRelay2() {
    JoinAndTalk();
    sim_.Advance(1'000);
    SeatMember("A", kHop2);
    SeatMember("B", kHop2);
    sim_.Note("A", "moves the group to relay2");
    sim_.Advance(200); // A and B are seated there
    OnCallsOwner([&] { (void)topo_->OnInboundSfuAttach(kCall, NoticeFrom("A", kHop2), "account:A"); });
    sim_.Note("C", "A's notice for relay2 (C cannot reach it)");
  }
  bool Sent(const std::string& what) { return sim_.Trace().Text().find(what) != std::string::npos; }
};

TEST_F(GuestCannotReachRelay2Test, AGuestThatCannotTakeTheOwnersRelayAsksTheOwner) {
  // V029: the owner moves the group to a relay this guest cannot reach. C's take fails and C tells the owner
  // (call_sfu_attach_failed), which decides what follows (V069: it retries its working relay first); C never picks a
  // relay of its own.
  OwnerMovesToRelay2();
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return Sent("call_sfu_attach_failed"); }, 30'000)) << sim_.Trace().Text();
  sim_.Advance(1'000);
  NoteHopState();
  Finish("hop_guest_take_fails_asks_owner");
}

TEST_F(GuestCannotReachRelay2Test, ATakeThatFailsAfterTheStopReportsNothing) {
  // A superseded take tells nobody (FinishSupersededInboundSfuAttach): C's take of relay2 for the owner's notice is in
  // flight when C leaves, which cancels the flight. The take then fails; C does not report it to the owner (a failure
  // reported under a superseded flight made the owner refuse the guest: dogfood). Within a call no event supersedes a
  // guest's take today: an accept joins the flight, a roster count skips it and a notice is parked. As built, the
  // stale failure arms the attach wait again after the stop (S5e step 5's epoch check drops it).
  OwnerMovesToRelay2();
  sim_.Advance(50); // the take of relay2 is in flight
  OnCallsOwner([&] {
    host_.live.Close(kCall, LiveCallEndReason::LocalLeave); // calls' Leave: the call closes, its media stops
    topo_->OnMediaStopped(kCall);
  });
  sim_.Note("C", "left the call");
  sim_.Advance(30'000);
  NoteHopState();
  EXPECT_FALSE(Sent("call_sfu_attach_failed")) << sim_.Trace().Text();
  Finish("hop_guest_stop_mid_take");
}

TEST_F(GuestCannotReachRelay2Test, TheOwnersNoticeDuringAFailingTakeIsParked) {
  // The owner moves the group to relay2, which C cannot reach, then back to relay while C's take of relay2 is in
  // flight. The second notice is parked behind the take (the inbound gate). As built, the take's failure is reported
  // (call_sfu_attach_failed) and the parked notice is dropped: C waits unseated for the owner's next notice. S5e step 4
  // (numbered moves) makes C follow the latest notice instead.
  OwnerMovesToRelay2();
  sim_.Advance(50); // the take of relay2 is in flight
  SeatMember("A", kHop);
  SeatMember("B", kHop);
  OnCallsOwner([&] { (void)topo_->OnInboundSfuAttach(kCall, NoticeFrom("A", kHop), "account:A"); });
  sim_.Note("C", "A's notice for relay (the group moves back)");
  sim_.Advance(30'000);
  NoteHopState();
  Finish("hop_notice_during_failing_take");
}

// S5e 6d: the owner's device dies with its relay. C's seat is lost and its clocks pause, so V067 alone would never take
// the owner as gone. After the gone window C probes: the owner's device cannot be reached while another member's can, so
// C takes the owner as gone (the hand-over runs from there).
TEST_F(HopTraceTest, AnOwnerThatDiedWithItsRelayIsTakenAsGoneAfterAProbe) {
  JoinAndTalk();
  sim_.Advance(1'000);
  probe_answer_ = [](const std::string& identity) { return identity != "account:A"; }; // A (the owner) is gone
  net_.SetLinkUp("C", "relay", false);
  sim_.Advance(40'000);
  EXPECT_EQ(sim_.Trace().Count("C", "report participant-lost account:A"), 1u) << sim_.Trace().Text();
  EXPECT_EQ(sim_.Trace().Count("C", "probe account:A unreachable"), 1u);
  Finish("hop_owner_died_with_its_relay");
}

// The owner's device does not answer the probe at all (a dead device's reach runs its whole dial and circuit budgets):
// the probe's budget (kOwnerProbeBudgetMs) judges it unreachable, and the hand-over runs that much after the gone window.
TEST_F(HopTraceTest, AnOwnerWhoseProbeNeverAnswersIsTakenAsGoneAtTheProbesBudget) {
  JoinAndTalk();
  sim_.Advance(1'000);
  probe_answer_ = [](const std::string&) { return true; };
  probe_silent_ = {"account:A"};
  net_.SetLinkUp("C", "relay", false);
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return sim_.Trace().Count("C", "probe account:A (no answer)") == 1u; }, 40'000))
      << sim_.Trace().Text();
  sim_.Advance(kOwnerProbeBudgetMs - 1'000);
  EXPECT_EQ(sim_.Trace().Count("C", "report participant-lost"), 0u) << "judged before the budget ran out";
  sim_.Advance(2'000);
  EXPECT_EQ(sim_.Trace().Count("C", "report participant-lost account:A"), 1u) << sim_.Trace().Text();
}

// The same loss when it is ours: C's link to the relay is down but the owner's device answers the probe. Nobody is
// taken as gone; C keeps re-taking its seat.
TEST_F(HopTraceTest, ASeatLostOnOurSideTakesNobodyAsGone) {
  JoinAndTalk();
  sim_.Advance(1'000);
  probe_answer_ = [](const std::string&) { return true; };
  net_.SetLinkUp("C", "relay", false);
  sim_.Advance(40'000);
  EXPECT_EQ(sim_.Trace().Count("C", "report participant-lost"), 0u) << sim_.Trace().Text();
  EXPECT_EQ(sim_.Trace().Count("C", "probe account:A reached"), 1u);
}

TEST_F(HopTraceTest, AGuestReattachGoesSteadyThenANetworkMoveStartsItOver) {
  // A guest's lost seat (CallLivePolicy's guest reattach): three quick attempts (at once, then 0.4 s and 0.8 s after
  // a miss; each runs to its quote's timeout), then the "slow" notice and the steady pace (3 s after a miss; the notice
  // again after each). The device's network moves while it waits at that pace: the attempts start over at once, with
  // the quick backoff again. The path comes back and the next attempt takes the seat.
  JoinAndTalk();
  sim_.Advance(1'000);
  Tally();
  net_.SetLinkUp("C", "relay", false);
  sim_.Advance(26'000);
  NoteHopState();
  Tally();
  sim_.Advance(1);
  OnCallsOwner([&] { topo_->OnLocalNetworkMoved(); });
  sim_.Note("C", "network moved");
  sim_.Advance(4'000);
  net_.SetLinkUp("C", "relay", true);
  ASSERT_TRUE(sim_.AdvanceUntil([&] { return c_client_->IsAttached(); }, 20'000)) << sim_.Trace().Text();
  sim_.Advance(1'000);
  NoteHopState();
  Tally();
  sim_.Advance(2'000);
  Finish("hop_reattach_steady_then_network_move");
}

/**
 * C owns the call (OwnerTraceTest) and runs a relay of its own, which it may host the call's seats on (a durable Node:
 * `prefer_local_as_hop`, a public advertise address): its pick puts its own relay first (PreferLocalMediaHop). A and B
 * reach it over their links to C.
 */
class OwnRelayTraceTest : public OwnerTraceTest {
protected:
  void SetUp() override {
    OwnerTraceTest::SetUp();
    relays_.Add(relay_c_);
    hop_names_[net_.PeerIdOf("C")] = "C";
    for (const std::string name : {"A", "B"}) {
      net_.Connect(name, "C", SimLinkSpec{25, 0, 0});
    }
    c_client_->SetOwnRelay(&relay_c_);
    OnCallsOwner([&] {
      topo_->UnwatchRelay();
      LiveHopRelayDeps deps;
      deps.relay = c_client_.get();
      deps.dial = &c_dial_;
      deps.effective_seeds = live::live_testing::ConfiguredSeeds({HopMultiaddr(kHop), HopMultiaddr(kHop2)});
      deps.prefer_local_as_hop = true;
      deps.local_advertise_multiaddrs = {"/ip4/9.9.9.3/udp/443/p2p/" + net_.PeerIdOf("C")};
      hops_->SetMediaRelayDeps(std::move(deps));
      topo_->OnRelayDepsChanged();
    });
  }

  void TearDown() override {
    OwnerTraceTest::TearDown();
    relays_.Remove(relay_c_);
  }

  SimRelay relay_c_{net_, SimRelaySpec{"C"}};
};

TEST_F(OwnRelayTraceTest, ThisDeviceIsTheRelay) {
  // The third joins: C seats the call on its own relay (no quote), announces it before the attach and again as its
  // seat goes live, and once more 3.5 s later (a self hop's late announce, for whoever the first ones missed).
  ThirdJoins();
  TalkOnceAttached();
  sim_.Advance(2'000);
  Tally();
  sim_.Advance(3'000);
  NoteHopState();
  Finish("hop_own_relay");
}

TEST_F(OwnerTraceTest, AStopDuringThePickStartsNothing) {
  // C (the owner) picks relay at the third join; C leaves while that attach is in flight. The relay answers late: the
  // answer is dropped — the seat left, no engine started after the stop (Linux quit dogfood: a StartDuplex after Leave
  // double-freed the SDL device). Calls' arming is bound as the device binds it (CallDevice::MakeHopArmingPorts): the
  // call's pick gates the hop, and the Leave stops the relay path (its stop count fences the attach in the commit).
  host_.live.AdmitPlaced(kCall, {"account:A", "account:B"});
  host_.live.NoteOutboundStarted(kCall);
  host_.live.NotePath(kCall, CallMediaPath::Direct); // the call's pick arms its path (LS009 change 8)
  host_.live.NoteSessionPath(kCall, live_testing::PairPathAt(LiveSessionPath::State::Live)); // the 1:1 carries it
  OnCallsOwner([&] {
    CallHopArmingPorts arming;
    arming.hop_ops_allowed = [this]() { return host_.live.AllowsHopPath(); };
    arming.soft_migrate_may_arm = [this]() { return host_.live.SoftMigrateMayArm(); };
    arming.arming_debug_name = [this]() { return CallMediaStatusName(host_.live.Status()); };
    topo_->SetHopArmingPorts(std::move(arming));
  });
  ThirdJoins();
  sim_.Advance(50); // C's attach to relay is in flight (its quote answered)
  NoteHopState();
  sim_.Advance(1);
  OnCallsOwner([&] {
    host_.live.Close(kCall, LiveCallEndReason::LocalLeave); // calls' Leave: the call closes, its media stops
    topo_->OnMediaStopped(kCall);
  });
  sim_.Note("C", "left the call");
  sim_.Advance(5'000);
  NoteHopState();
  Finish("hop_stop_mid_pick");
}

} // namespace
} // namespace pp::calls

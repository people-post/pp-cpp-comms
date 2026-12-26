// The membership-convergence test bed's scenarios (MC006): a whole call agrees; the field case's paths (DESIGN F6–F9),
// each a known red until the phase that fixes it; seeded drops of call control over the same invariants.

#include "calls_binding/tests/call_group_bed.h"

#include "calls/CallControlCodec.h"
#include "calls/CallMediaKeyExchange.h"
#include "calls/CallSessionLogic.h"

#include <algorithm>
#include <functional>
#include <iostream>
#include <numeric>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {
namespace {

using namespace ::pp::conversation;
using bed::Envelope;
using bed::GroupCallBed;
using bed::Switchboard;

/**
 * A scenario the code does not hold yet: run and printed, not asserted, until the phase named fixes it and removes
 * its line. Its red must be the expected one (`shows`, a piece of a broken invariant's line), so the bed keeps
 * reproducing what the field saw; a known red that holds fails, so the fix takes it off this list.
 */
struct KnownRed {
  std::string scenario;
  std::string fixed_by;
  /** A seeded scenario: its drops may miss what matters on a run, so holding is printed, not failed. */
  bool may_hold = false;
};

const std::vector<KnownRed> kKnownReds = {
    {.scenario = "ACallWhoseAnswersAreLostSettles", .fixed_by = "a step of its own"},
    {.scenario = "SeededControlDrops 21", .fixed_by = "the same: the answers' accepts all lost", .may_hold = true},
};

const KnownRed* KnownRedOf(const std::string& scenario) {
  for (const KnownRed& red : kKnownReds) {
    if (red.scenario == scenario) {
      return &red;
    }
  }
  return nullptr;
}

std::string Lines(const std::vector<std::string>& lines) {
  std::string out;
  for (const std::string& line : lines) {
    out += "\n  " + line;
  }
  return out;
}

/** Judge a scenario's invariants against the known reds. */
void ExpectHolds(const std::string& scenario, const std::vector<std::string>& broken, const std::string& shows = {}) {
  const KnownRed* red = KnownRedOf(scenario);
  if (!red) {
    EXPECT_TRUE(broken.empty()) << scenario << ":" << Lines(broken);
    return;
  }
  if (broken.empty()) {
    if (red->may_hold) {
      std::cout << "[ known red ] " << scenario << " held this run (fixed by " << red->fixed_by << ")\n";
      return;
    }
    ADD_FAILURE() << scenario << " holds now: take it off kKnownReds (" << red->fixed_by << ")";
    return;
  }
  const bool as_expected = shows.empty() || std::any_of(broken.begin(), broken.end(), [&](const std::string& line) {
                             return line.find(shows) != std::string::npos;
                           });
  EXPECT_TRUE(as_expected) << scenario << " is red, but not with '" << shows << "':" << Lines(broken);
  std::cout << "[ known red ] " << scenario << " (fixed by " << red->fixed_by << "):" << Lines(broken) << "\n";
}

class CallMembershipBedTest : public ::testing::Test {
protected:
  /** A roster from `from` to `to` that lists everyone Joined but `left`, as Left, at `from`'s key epoch. */
  /**
   * A device other than `to` and `left` that is not the key's coordinator of a roster listing everyone but `left`
   * joined (the lowest identity among them): its word about `left` is a stranger's (MC003 4). The bed's identities
   * are new each run, so the coordinator is not a fixed device.
   */
  static size_t AStranger(const GroupCallBed& bed, size_t to, size_t left) {
    std::vector<std::string> joined;
    for (size_t i = 0; i < bed.Size(); ++i) {
      if (i != left) {
        joined.push_back(bed.Id(i));
      }
    }
    const std::optional<std::string> coordinator = CallSessionLogic::SelectEpochCoordinator(joined);
    for (size_t i = 0; i < bed.Size(); ++i) {
      if (i != to && i != left && bed.Id(i) != coordinator) {
        return i;
      }
    }
    return to; // fewer than four devices: no stranger
  }

  static void InjectRosterWithLeft(GroupCallBed& bed, const std::string& call_id, size_t from, size_t to, size_t left) {
    CallRosterDetail roster;
    roster.call_id = call_id;
    auto session = bed.Side(from).stack->Sessions()->LoadSession(call_id);
    ASSERT_TRUE(session && session->has_value());
    roster.media_epoch = (*session)->media_epoch;
    for (size_t i = 0; i < bed.Size(); ++i) {
      CallRosterEntry entry;
      entry.identity = bed.Id(i);
      entry.state = i == left ? CallParticipantState::Left : CallParticipantState::Joined;
      roster.participants.push_back(entry);
    }
    auto detail = CallControlCodec::EncodeRoster(roster);
    ASSERT_TRUE(detail);
    bed.Inject(from, to, CallControlType::CallRoster, *detail);
  }

  void SetUp() override {
    EnsureSodiumInit();
    AppRuntime::Initialize(MediaSessionsManualRuntimeConfig());
    AppRuntime::InitializeUI();
  }

  void TearDown() override {
    if (bed_) {
      bed_->SoftStop();
    }
    AppRuntime::ShutdownUI();
    AppRuntime::Shutdown();
    if (bed_) {
      bed_->Destroy();
      bed_.reset();
    }
  }

  GroupCallBed& Make(size_t n) {
    bed_ = std::make_unique<GroupCallBed>(n);
    return *bed_;
  }

  /** The bed with the group's own stack (each device's copy a roster store). */
  GroupCallBed& MakeWithGroups(size_t n) {
    bed_ = std::make_unique<GroupCallBed>(n, GroupCallBed::WithGroups{});
    return *bed_;
  }

  /** Device 0 calls everyone else; each answers in turn; the call runs until every answerer is in it. */
  std::string CallEveryone(GroupCallBed& bed) {
    std::vector<size_t> invitees;
    for (size_t i = 1; i < bed.Size(); ++i) {
      invitees.push_back(i);
    }
    return Call(bed, 0, invitees);
  }

  /** `caller` calls `invitees`; each answers in turn; the call runs until all of them are in it. */
  std::string Call(GroupCallBed& bed, size_t caller, const std::vector<size_t>& invitees) {
    const std::string call_id = bed.StartGroupCall(caller, invitees);
    if (call_id.empty()) {
      return {};
    }
    for (size_t i : invitees) {
      EXPECT_TRUE(bed.Accept(i, call_id)) << "device " << i << " holds no ring";
      bed.RunFor(300);
    }
    bed.RunUntil(
        [&]() {
          if (bed.Side(caller).ui->Phase() != CallPhase::InCall) {
            return false;
          }
          return std::all_of(invitees.begin(), invitees.end(),
                             [&](size_t i) { return bed.Side(i).ui->Phase() == CallPhase::InCall; });
        },
        20000);
    bed.RunFor(2000); // the hop settles; every publisher's frames flow
    return call_id;
  }

  std::unique_ptr<GroupCallBed> bed_;
};

// The bed itself: four devices that hold the same list, nothing dropped — every invariant holds.
TEST_F(CallMembershipBedTest, AWholeCallAgrees) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  ExpectHolds("AWholeCallAgrees", bed.Check(call_id));
}

// The switchboard: a rule matches on kind, sender and receiver, `times` of them; a seed replays the same drops.
TEST(CallMembershipSwitchboardTest, RulesMatchKindSenderAndReceiver) {
  Switchboard board;
  board.Add({.kind = CallControlType::CallRoster, .from = 2, .to = 0, .fate = Switchboard::Fate::Drop, .times = 1});
  board.Add({.kind = CallControlType::CallMediaKey, .fate = Switchboard::Fate::Hold});
  Envelope roster{.from = 2, .to = 0, .kind = CallControlType::CallRoster};
  EXPECT_EQ(board.Judge(roster), Switchboard::Fate::Drop);
  EXPECT_EQ(board.Judge(roster), Switchboard::Fate::Deliver) << "once";
  EXPECT_EQ(board.Judge({.from = 1, .to = 0, .kind = CallControlType::CallRoster}), Switchboard::Fate::Deliver);
  EXPECT_EQ(board.Judge({.from = 1, .to = 3, .kind = CallControlType::CallMediaKey}), Switchboard::Fate::Hold);
  EXPECT_EQ(board.Log(), (std::vector<std::string>{"drop call_roster 2→0", "hold call_media_key 1→3"}));
}

TEST(CallMembershipSwitchboardTest, ASeedReplaysTheSameDrops) {
  auto run = [](uint32_t seed) {
    Switchboard board;
    board.SeedDrops(seed, 0.3);
    std::vector<Switchboard::Fate> fates;
    for (size_t i = 0; i < 50; ++i) {
      fates.push_back(board.Judge({.from = i % 3, .to = (i + 1) % 3, .kind = CallControlType::CallRoster}));
    }
    return fates;
  };
  EXPECT_EQ(run(7), run(7));
  EXPECT_NE(run(7), run(8));
}

// F6, the field case: an admin added M (device 5), then L (device 6); four members' devices (1–4) missed M's add and
// hold a list without her. Device 0 calls everyone. Each of those four dropped her from the call on arrival, so it
// never played her (DESIGN § The field case, symptoms 1, 2 and 4). MC002 5: they keep her, labelled Unverified.
TEST_F(CallMembershipBedTest, AStaleCopyKeepsAMemberOnThoseDevices) {
  GroupCallBed& bed = Make(7);
  for (size_t i = 1; i <= 4; ++i) {
    bed.group_of[i] = std::set<size_t>{0, 1, 2, 3, 4, 6};
  }
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  ExpectHolds("AStaleCopyKeepsAMemberOnThoseDevices", bed.Check(call_id), "(2) device 1 has Joined {0,1,2,3,4,6}");
}

// F1/F2 with the group's own stack (MC002 1, 3): the owner adds device 3 and device 2 misses the statement. Device 3
// calls the group: its invite carries its copy, newer than device 2's, so device 2 rings although its copy does not
// list device 3, catches up from device 3, and the whole call agrees — the group's lists included.
TEST_F(CallMembershipBedTest, ADeviceThatMissedAnAddRingsAndCatchesUp) {
  GroupCallBed& bed = MakeWithGroups(4);
  bed.FoundGroup({0, 1, 2});
  bed.board.Add({.to = 2,
                 .fate = Switchboard::Fate::Drop,
                 .times = 1,
                 .group_kind = GroupMembershipControlType::GroupRosterStatement});
  ASSERT_EQ(bed.OwnerSigns({0, 1, 2, 3}), 2u);
  ASSERT_EQ(bed.CopyOf(2)->statement_epoch, 1u) << "device 2 missed the add";
  ASSERT_EQ(bed.CopyOf(3)->statement_epoch, 2u);
  const std::string call_id = Call(bed, 3, {0, 1, 2});
  ASSERT_FALSE(call_id.empty());
  ExpectHolds("ADeviceThatMissedAnAddRingsAndCatchesUp", bed.Check(call_id));
  EXPECT_EQ(bed.CopyOf(2)->statement_epoch, 2u) << "caught up from the caller";
}

// The other way (MC002 3): device 2 missed the add and calls devices 0 and 1. Their copies are ahead, so each asks it
// for a catch-up; its request back carries what they hold, and device 2 catches up from them.
TEST_F(CallMembershipBedTest, ACallerThatMissedAnAddCatchesUpFromItsInvitees) {
  GroupCallBed& bed = MakeWithGroups(4);
  bed.FoundGroup({0, 1, 2});
  bed.board.Add({.to = 2,
                 .fate = Switchboard::Fate::Drop,
                 .times = 1,
                 .group_kind = GroupMembershipControlType::GroupRosterStatement});
  ASSERT_EQ(bed.OwnerSigns({0, 1, 2, 3}), 2u);
  const std::string call_id = Call(bed, 2, {0, 1});
  ASSERT_FALSE(call_id.empty());
  ExpectHolds("ACallerThatMissedAnAddCatchesUpFromItsInvitees", bed.Check(call_id));
  EXPECT_EQ(bed.CopyOf(2)->statement_epoch, 2u) << "caught up from its invitees";
}

// F8: a decline that names a joined member, sent by someone else, demoted her row on the receiver (and with it her
// stream there). MC003: a decline is its own account's word.
TEST_F(CallMembershipBedTest, ADeclineAboutAJoinedMemberFromAnotherDevice) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  CallDeclineDetail decline;
  decline.call_id = call_id;
  decline.identity = bed.Id(3);
  auto detail = CallControlCodec::EncodeDecline(decline);
  ASSERT_TRUE(detail);
  bed.Inject(1, 0, CallControlType::CallDecline, *detail);
  ExpectHolds("ADeclineAboutAJoinedMemberFromAnotherDevice", bed.Check(call_id));
}

// MC003: a joined account's own decline (another of its devices declining its ring) never takes it out of the call.
TEST_F(CallMembershipBedTest, AJoinedMembersOwnDeclineKeepsHerIn) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  CallDeclineDetail decline;
  decline.call_id = call_id;
  decline.identity = bed.Id(3);
  auto detail = CallControlCodec::EncodeDecline(decline);
  ASSERT_TRUE(detail);
  bed.Inject(3, 0, CallControlType::CallDecline, *detail);
  ExpectHolds("AJoinedMembersOwnDeclineKeepsHerIn", bed.Check(call_id));
}

// F7: a roster from another device that lists a joined member as Left demoted her row on the receiver, with no stamp
// check and no rotation behind it. MC003: only her own word or the key's coordinator's roster takes her out.
TEST_F(CallMembershipBedTest, ARosterFromAnotherDeviceDemotesAJoinedMember) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  InjectRosterWithLeft(bed, call_id, /*from=*/AStranger(bed, 0, 3), /*to=*/0, /*left=*/3);
  ExpectHolds("ARosterFromAnotherDeviceDemotesAJoinedMember", bed.Check(call_id));
}

// F9, symptom 3 as the field saw it: a stranger's roster moved her row off Joined before the receiver's liveness had
// heard her, so live dropped her row without a departure and her stream stayed: her tile went, her audio played on.
// MC003 closes that word; MC005 (live's own tests) drops a stream whatever path took its row.
TEST_F(CallMembershipBedTest, ADemotionBeforeHerFirstFrameKeepsHerAudio) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = bed.StartGroupCall(0, {1, 2, 3});
  ASSERT_FALSE(call_id.empty());
  for (size_t i : {1, 2}) {
    ASSERT_TRUE(bed.Accept(i, call_id));
    bed.RunFor(300);
  }
  bed.RunUntil([&]() { return bed.Side(2).ui->Phase() == CallPhase::InCall; }, 20000);
  bed.RunFor(1500);
  ASSERT_TRUE(bed.Accept(3, call_id));
  InjectRosterWithLeft(bed, call_id, /*from=*/AStranger(bed, 0, 3), /*to=*/0,
                       /*left=*/3); // at once: device 0 has not heard her yet
  bed.RunUntil([&]() { return bed.Side(3).ui->Phase() == CallPhase::InCall; }, 20000);
  bed.RunFor(2000);
  ExpectHolds("ADemotionBeforeHerFirstFrameKeepsHerAudio", bed.Check(call_id));
}

// F10: one device's path lost a member (nothing from her for the gone window there) while the others hear her. That
// device took her as gone and told everyone. MC004: a device that is not the key's coordinator keeps her ("can't
// hear"); nothing changes elsewhere and the whole call still agrees.
TEST_F(CallMembershipBedTest, ADeviceThatCannotHearAMemberKeepsHer) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  const size_t lost = 3;
  const size_t device = AStranger(bed, lost, lost); // not the coordinator of those who would remain
  ASSERT_NE(device, lost);
  bed.Side(device).stack->Device()->Workflow().NoteParticipantLost(call_id, bed.Id(lost));
  bed.RunFor(2000);
  auto row = bed.Side(device).stack->Sessions()->FindParticipant(call_id, bed.Id(lost));
  ASSERT_TRUE(row && row->has_value());
  EXPECT_EQ((*row)->state, CallParticipantState::Joined) << "device " << device << " keeps her";
  ExpectHolds("ADeviceThatCannotHearAMemberKeepsHer", bed.Check(call_id));
}

// MC004 2: the key's coordinator (of those who would remain) is the one whose "gone" counts: it rotates without her,
// and its roster moves her to Left on every other device.
TEST_F(CallMembershipBedTest, TheKeysCoordinatorTakesAGoneMemberOutEverywhere) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  const size_t lost = 3;
  std::vector<std::string> remaining;
  for (size_t i = 0; i < bed.Size(); ++i) {
    if (i != lost) {
      remaining.push_back(bed.Id(i));
    }
  }
  const std::optional<std::string> coordinator_id = CallSessionLogic::SelectEpochCoordinator(remaining);
  ASSERT_TRUE(coordinator_id);
  size_t coordinator = 0;
  while (bed.Id(coordinator) != *coordinator_id) {
    ++coordinator;
  }
  bed.Side(coordinator).stack->Device()->Workflow().NoteParticipantLost(call_id, bed.Id(lost));
  const auto left_on = [&](size_t i) {
    auto row = bed.Side(i).stack->Sessions()->FindParticipant(call_id, bed.Id(lost));
    return row && row->has_value() && (*row)->state == CallParticipantState::Left;
  };
  bed.RunUntil(
      [&]() {
        for (size_t i = 0; i < bed.Size(); ++i) {
          if (i != lost && !left_on(i)) {
            return false;
          }
        }
        return true;
      },
      8000);
  for (size_t i = 0; i < bed.Size(); ++i) {
    if (i == lost) {
      continue;
    }
    EXPECT_TRUE(left_on(i)) << "device " << i << " still has her in the call";
    auto session = bed.Side(i).stack->Sessions()->LoadSession(call_id);
    ASSERT_TRUE(session && session->has_value());
    EXPECT_EQ((*session)->media_epoch, 2u) << "device " << i << ": the key moved on without her";
  }
}

/** Runs a UI intent with a result (`on_done` on UI) to its report, the bed's wire and owners moving meanwhile. */
Roe<void> Intent(GroupCallBed& bed, const std::function<void(std::function<void(Roe<void>)>)>& intent) {
  std::optional<Roe<void>> result;
  intent([&result](Roe<void> done) { result = std::move(done); });
  for (int i = 0; i < 1000 && !result; ++i) {
    AppRuntime::RunUIAndOwnerTasks();
    bed.Pump(1);
  }
  return result ? *result : Roe<void>(Error("the intent did not report"));
}

CallParticipantState StateOn(GroupCallBed& bed, size_t on, const std::string& call_id, size_t who) {
  auto row = bed.Side(on).stack->Sessions()->FindParticipant(call_id, bed.Id(who));
  return row && row->has_value() ? (*row)->state : CallParticipantState::Invited;
}

// MC007: device 2 misses every call_remove of a guest (device 4, brought by device 1); the owner (device 0) took her
// out. The removal rides with the rotated key and every roster, so device 2 holds her Removed too, and a member's
// roster that lists her joined with a newer stamp (as a device on the old key would send it) takes her back nowhere,
// nor does device 2 hand her the key. Before MC007 device 2 held her Left by the coordinator's word, the roster's stamp
// took her back to Joined there, and its key gate let her have the next key.
TEST_F(CallMembershipBedTest, ADeviceThatMissedEveryRemovalLearnsItWithTheKey) {
  GroupCallBed& bed = MakeWithGroups(5);
  bed.FoundGroup({0, 1, 2, 3}); // device 4 is in no group: a guest
  const std::string call_id = Call(bed, 0, {1, 2, 3});
  ASSERT_FALSE(call_id.empty());
  const size_t guest = 4;
  ASSERT_TRUE(Intent(bed, [&](auto done) { bed.Side(1).ui->InviteParticipant(call_id, bed.Id(guest), done); }));
  ASSERT_TRUE(bed.Accept(guest, call_id));
  bed.RunUntil([&]() { return StateOn(bed, 2, call_id, guest) == CallParticipantState::Joined; }, 20000);
  ASSERT_EQ(StateOn(bed, 2, call_id, guest), CallParticipantState::Joined);

  bed.board.Add({.kind = CallControlType::CallRemove, .to = 2, .fate = Switchboard::Fate::Drop});
  ASSERT_TRUE(Intent(bed, [&](auto done) { bed.Side(0).ui->RemoveFromCall(call_id, bed.Id(guest), done); }));
  // Her own device leaves on the removal, and her leave may rotate the key before the coordinator has the removal, or
  // device 2 may be the coordinator itself: each device whose set grows sends it to the coordinator, which sends it on.
  bed.RunUntil([&]() { return StateOn(bed, 2, call_id, guest) == CallParticipantState::Removed; }, 20000);
  ASSERT_EQ(StateOn(bed, 2, call_id, guest), CallParticipantState::Removed) << "learnt with the key or a roster";

  CallRosterDetail roster;
  roster.call_id = call_id;
  auto session = bed.Side(2).stack->Sessions()->LoadSession(call_id);
  ASSERT_TRUE(session && session->has_value());
  roster.media_epoch = (*session)->media_epoch;
  CallRosterEntry back;
  back.identity = bed.Id(guest);
  back.state = CallParticipantState::Joined;
  back.brought_by = bed.Id(1);
  back.joined_at = util::NowUnixMs() + 60'000; // newer than any stay of hers
  roster.participants = {back};
  bed.Inject(3, 2, CallControlType::CallRoster, CallControlCodec::EncodeRoster(roster).value());
  EXPECT_EQ(StateOn(bed, 2, call_id, guest), CallParticipantState::Removed) << "a join stamp takes her back nowhere";
  EXPECT_FALSE(bed.Side(2).stack->Device()->Workflow().MayHoldCallKey(call_id, bed.Id(guest), KeyHandout::ToTheirRow))
      << "device 2 hands her no key";
}

// --- Whose word moves the call's key ----------------------------------------------------------------------------------

class CallKeyAuthorityBedTest : public CallMembershipBedTest {
protected:
  /** The bed's devices by identity, the lowest (the key's coordinator while everyone is in) first. */
  static std::vector<size_t> ByIdentity(const GroupCallBed& bed) {
    std::vector<size_t> order(bed.Size());
    std::iota(order.begin(), order.end(), size_t{0});
    std::sort(order.begin(), order.end(), [&bed](size_t a, size_t b) { return bed.Id(a) < bed.Id(b); });
    return order;
  }

  static uint32_t EpochOn(GroupCallBed& bed, size_t on, const std::string& call_id) {
    auto session = bed.Side(on).stack->Sessions()->LoadSession(call_id);
    return session && session->has_value() ? (*session)->media_epoch : 0;
  }

  /** The key device `on` holds for its session's epoch. */
  static std::optional<ByteVector> KeyOn(GroupCallBed& bed, size_t on, const std::string& call_id) {
    auto key = bed.Side(on).stack->MediaKeys()->LoadEpochKey(call_id, EpochOn(bed, on, call_id));
    return key ? *key : std::nullopt;
  }

  /** `from`'s roster at `epoch`, everyone joined. */
  static void SendRoster(GroupCallBed& bed, const std::string& call_id, size_t from, size_t to, uint32_t epoch) {
    CallRosterDetail roster;
    roster.call_id = call_id;
    roster.media_epoch = epoch;
    for (size_t i = 0; i < bed.Size(); ++i) {
      CallRosterEntry entry;
      entry.identity = bed.Id(i);
      entry.state = CallParticipantState::Joined;
      roster.participants.push_back(entry);
    }
    bed.Inject(from, to, CallControlType::CallRoster, CallControlCodec::EncodeRoster(roster).value());
  }

  /** A key of `from`'s own at `epoch`, with its roster, as a rotation sends the two. */
  static void SendPair(GroupCallBed& bed, const std::string& call_id, size_t from, size_t to, uint32_t epoch,
                       uint8_t key_byte) {
    CallMediaKeyDetail key;
    key.call_id = call_id;
    key.media_epoch = epoch;
    key.media_key_id = "mk:bed";
    key.media_key_b64 = Base64Encode(ByteVector(kCallMediaKeyBytes, key_byte));
    SendRoster(bed, call_id, from, to, epoch);
    bed.Inject(from, to, CallControlType::CallMediaKey, CallControlCodec::EncodeMediaKey(key).value());
  }

  /** The key `from` holds now and the roster it sends with it, as they went out: for a relay to hand over again. */
  struct Pair {
    std::string roster;
    std::string key;
    ByteVector bytes;
    uint32_t epoch = 0;
  };
  static Pair PairOf(GroupCallBed& bed, const std::string& call_id, size_t from) {
    Pair pair;
    pair.epoch = EpochOn(bed, from, call_id);
    pair.bytes = KeyOn(bed, from, call_id).value_or(ByteVector{});
    CallRosterDetail roster;
    roster.call_id = call_id;
    roster.media_epoch = pair.epoch;
    if (auto rows = bed.Side(from).stack->Sessions()->ListParticipants(call_id)) {
      for (const CallParticipant& row : *rows) {
        CallRosterEntry entry;
        entry.identity = row.identity;
        entry.state = row.state;
        entry.joined_at = row.joined_at;
        roster.participants.push_back(entry);
      }
    }
    pair.roster = CallControlCodec::EncodeRoster(roster).value();
    CallMediaKeyDetail key;
    key.call_id = call_id;
    key.media_epoch = pair.epoch;
    key.media_key_id = "mk:bed";
    key.media_key_b64 = Base64Encode(pair.bytes);
    pair.key = CallControlCodec::EncodeMediaKey(key).value();
    return pair;
  }
  static void Redeliver(GroupCallBed& bed, const Pair& pair, size_t from, size_t to) {
    bed.Redeliver(from, to, CallControlType::CallRoster, pair.roster);
    bed.Redeliver(from, to, CallControlType::CallMediaKey, pair.key);
  }

  /** `from`'s keys and rosters to `to` wait in the relay until ReleaseHeld (later ones too, until board.Clear). */
  static void HoldPairs(GroupCallBed& bed, size_t from, size_t to) {
    for (CallControlType kind : {CallControlType::CallMediaKey, CallControlType::CallRoster}) {
      bed.board.Add({.kind = kind, .from = from, .to = to, .fate = Switchboard::Fate::Hold});
    }
  }

  static bool InCallWith(GroupCallBed& bed, size_t on, const std::string& call_id, size_t who) {
    return bed.Side(on).ui->Phase() == CallPhase::InCall &&
           StateOn(bed, on, call_id, who) == CallParticipantState::Joined;
  }

  /** Each of `devices`, in their order, lives `ms` more of its call's clock at once: its sweep second by second. */
  static void Advance(GroupCallBed& bed, const std::vector<size_t>& devices, int64_t& offset_ms, const int64_t ms) {
    const int64_t end = offset_ms + ms;
    for (; offset_ms < end;) {
      offset_ms += 1'000;
      const int64_t now = util::MonotonicNowMs() + offset_ms;
      for (size_t i : devices) {
        bed.Side(i).stack->RunOnOwner([now](CallDevice& device) { device.Workflow().ResendsForTest(now); });
        bed.Pump(2);
      }
    }
  }

  /** No call control from `device` reaches anyone, nor any reaches it; its frames go on. */
  static void CutControl(GroupCallBed& bed, const size_t device) {
    bed.board.Add({.from = device, .fate = Switchboard::Fate::Drop});
    bed.board.Add({.to = device, .fate = Switchboard::Fate::Drop});
  }

  /** The invariants, and one key everywhere in the call. */
  static std::vector<std::string> CheckWithKeys(GroupCallBed& bed, const std::string& call_id) {
    std::vector<std::string> broken = bed.Check(call_id);
    std::optional<size_t> first;
    for (size_t i = 0; i < bed.Size(); ++i) {
      if (bed.Side(i).ui->Phase() != CallPhase::InCall) {
        continue;
      }
      if (!first) {
        first = i;
      } else if (KeyOn(bed, i, call_id) != KeyOn(bed, *first, call_id)) {
        broken.push_back("(5) device " + std::to_string(i) + " holds another key than device " +
                         std::to_string(*first));
      }
    }
    return broken;
  }
};

// A key from a member who is not its coordinator changes nothing on the device it reaches.
TEST_F(CallKeyAuthorityBedTest, AKeyFromAMemberWhoIsNotTheCoordinator) {
  GroupCallBed& bed = Make(4);
  const std::vector<size_t> by_id = ByIdentity(bed);
  // The coordinator calls: whoever let a device in may bring its key up to date, so the sender is not that one.
  const std::string call_id = Call(bed, by_id[0], {by_id[1], by_id[2], by_id[3]});
  ASSERT_FALSE(call_id.empty());
  SendPair(bed, call_id, /*from=*/by_id[3], /*to=*/by_id[2], EpochOn(bed, by_id[2], call_id) + 5, 0x51);
  bed.RunFor(4000);
  ExpectHolds("AKeyFromAMemberWhoIsNotTheCoordinator", CheckWithKeys(bed, call_id), "(3) device");
}

// The coordinator's key counts for as long as the coordinator is in the call: once it left, the next one's replaces it
// on every device, whatever epoch each holds.
TEST_F(CallKeyAuthorityBedTest, TheNextCoordinatorsKeyReplacesTheLastOnes) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  const std::vector<size_t> by_id = ByIdentity(bed);
  SendPair(bed, call_id, /*from=*/by_id[0], /*to=*/by_id[2], EpochOn(bed, by_id[2], call_id) + 5, 0x52);
  bed.Side(by_id[0]).ui->Apply(CallLifecycleEvent::LeaveClicked, call_id);
  bed.RunFor(20000); // past the rotation's last resend
  ExpectHolds("TheNextCoordinatorsKeyReplacesTheLastOnes", CheckWithKeys(bed, call_id), "(3) device");
}

// Two members' keys at one epoch: the lower identity's stands everywhere, whichever came first.
TEST_F(CallKeyAuthorityBedTest, TwoKeysAtOneEpochSettleOnTheLowerIdentitys) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  const std::vector<size_t> by_id = ByIdentity(bed);
  const uint32_t epoch = EpochOn(bed, by_id[3], call_id) + 1;
  SendPair(bed, call_id, by_id[1], by_id[3], epoch, 0x53);
  SendPair(bed, call_id, by_id[0], by_id[3], epoch, 0x54);
  SendPair(bed, call_id, by_id[0], by_id[2], epoch, 0x54); // and the other way round
  SendPair(bed, call_id, by_id[1], by_id[2], epoch, 0x53);
  bed.RunFor(1000);
  std::vector<std::string> broken;
  for (size_t on : {by_id[2], by_id[3]}) {
    if (KeyOn(bed, on, call_id) != ByteVector(kCallMediaKeyBytes, 0x54)) {
      broken.push_back("(5) device " + std::to_string(on) + " does not hold the lower identity's key");
    }
  }
  ExpectHolds("TwoKeysAtOneEpochSettleOnTheLowerIdentitys", broken, "(5) device");
}

// A roster says who is in the call; the epoch moves with a key only.
TEST_F(CallKeyAuthorityBedTest, ARosterMovesNoEpoch) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  const std::vector<size_t> by_id = ByIdentity(bed);
  SendRoster(bed, call_id, by_id[1], by_id[2], EpochOn(bed, by_id[2], call_id) + 5);
  bed.RunFor(1000);
  ExpectHolds("ARosterMovesNoEpoch", CheckWithKeys(bed, call_id), "(3) device");
}

// A leave is its sender's own word: one that names someone else moves nobody.
TEST_F(CallKeyAuthorityBedTest, ALeaveIsOnlyAboutItsSender) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  const std::vector<size_t> by_id = ByIdentity(bed);
  bed.Inject(by_id[1], by_id[2], CallControlType::CallLeave,
             CallControlCodec::EncodeLeave({call_id, bed.Id(by_id[3])}).value());
  bed.RunFor(1000);
  ExpectHolds("ALeaveIsOnlyAboutItsSender", CheckWithKeys(bed, call_id), "(2) device");
}

// The coordinator is gone but its frames still come (nobody takes it as silent), and a member leaves: the key that is due
// comes from the next in line.
TEST_F(CallKeyAuthorityBedTest, ACoordinatorWhoseFramesStillComeButWhoSendsNoKey) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  const std::vector<size_t> by_id = ByIdentity(bed);
  const uint32_t before = EpochOn(bed, by_id[1], call_id);
  CutControl(bed, by_id[0]);
  bed.Side(by_id[3]).ui->Apply(CallLifecycleEvent::LeaveClicked, call_id);
  bed.RunFor(500);
  int64_t clock = 0;
  Advance(bed, {by_id[1], by_id[2]}, clock, 40'000);
  EXPECT_EQ(EpochOn(bed, by_id[1], call_id), before);
  EXPECT_EQ(StateOn(bed, by_id[1], call_id, by_id[0]), CallParticipantState::Joined);
  Advance(bed, {by_id[1], by_id[2]}, clock, 8'000);
  bed.RunFor(500);
  for (size_t on : {by_id[1], by_id[2]}) {
    EXPECT_EQ(EpochOn(bed, on, call_id), before + 1) << "device " << on;
    EXPECT_EQ(StateOn(bed, on, call_id, by_id[0]), CallParticipantState::Left) << "device " << on;
    EXPECT_EQ(StateOn(bed, on, call_id, by_id[3]), CallParticipantState::Left) << "device " << on;
  }
  EXPECT_EQ(KeyOn(bed, by_id[1], call_id), KeyOn(bed, by_id[2], call_id));
}

// A member tells one device alone that it leaves. That device follows the call's key all the same; once its turn comes
// it makes one without them, and the call ends up on one key and one roster.
TEST_F(CallKeyAuthorityBedTest, ALeaveToldToOneDeviceAlone) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  const std::vector<size_t> by_id = ByIdentity(bed);
  bed.Inject(by_id[3], by_id[1], CallControlType::CallLeave,
             CallControlCodec::EncodeLeave({call_id, bed.Id(by_id[3])}).value());
  ASSERT_EQ(StateOn(bed, by_id[1], call_id, by_id[3]), CallParticipantState::Left);
  int64_t clock = 0;
  Advance(bed, {by_id[1]}, clock, 46'000);
  EXPECT_EQ(StateOn(bed, by_id[2], call_id, by_id[3]), CallParticipantState::Left) << "a real leave now";
  bed.RunFor(45'000); // who was left out is shut out, and asks back in
  ExpectHolds("ALeaveToldToOneDeviceAlone", CheckWithKeys(bed, call_id));
}

// Two devices take their turn at once, one of them not hearing the other: the lower identity's key stands, and who was
// taken as gone comes back in.
TEST_F(CallKeyAuthorityBedTest, TwoDevicesTakeTheirTurnAtOnce) {
  GroupCallBed& bed = Make(5);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  const std::vector<size_t> by_id = ByIdentity(bed);
  bed.board.Add({.kind = CallControlType::CallMediaKey, .from = by_id[0], .fate = Switchboard::Fate::Drop});
  bed.Side(by_id[2]).stack->RunOnOwner(
      [&](CallDevice& device) { device.Workflow().NoteParticipantLost(call_id, bed.Id(by_id[1])); });
  bed.board.Add(
      {.from = by_id[4], .to = by_id[0], .fate = Switchboard::Fate::Drop}); // the coordinator misses the leave
  bed.Side(by_id[4]).ui->Apply(CallLifecycleEvent::LeaveClicked, call_id);
  bed.RunFor(500);
  int64_t clock = 0;
  Advance(bed, {by_id[2], by_id[1]}, clock, 46'000); // the one that does not hear the other goes first
  bed.RunFor(45'000);
  ExpectHolds("TwoDevicesTakeTheirTurnAtOnce", CheckWithKeys(bed, call_id));
}

/** Known not to hold: run with the larger set (`ctest -L membership-full`), out of CI. */
// A device leaves, the key moves on, and somebody who is not its coordinator lets the device back in. The relay hands it
// the coordinator's old pair again before the fresh one: it never goes back to the old key, and ends on the call's.
TEST_F(CallKeyAuthorityBedTest, AnOldPairAgainAfterALeaveAndARejoin) {
  GroupCallBed& bed = Make(4);
  const std::vector<size_t> by_id = ByIdentity(bed);
  const size_t coordinator = by_id[0], inviter = by_id[1], back = by_id[2];
  const std::string call_id = Call(bed, inviter, {coordinator, back, by_id[3]}); // the earliest joiner answers an ask
  ASSERT_FALSE(call_id.empty());
  const Pair old = PairOf(bed, call_id, coordinator);
  ASSERT_EQ(KeyOn(bed, back, call_id), old.bytes);
  HoldPairs(bed, coordinator, back);
  bed.Side(back).ui->Apply(CallLifecycleEvent::LeaveClicked, call_id);
  bed.RunUntil([&]() { return EpochOn(bed, inviter, call_id) > old.epoch; }, 5000);
  ASSERT_GT(EpochOn(bed, inviter, call_id), old.epoch) << "the key moved on";
  bed.Side(back).stack->RunOnOwner([&](CallDevice& device) { EXPECT_TRUE(device.Workflow().JoinCall(call_id)); });
  bed.RunUntil([&]() { return InCallWith(bed, back, call_id, coordinator); }, 20000);
  ASSERT_TRUE(InCallWith(bed, back, call_id, coordinator));
  const std::optional<ByteVector> current = KeyOn(bed, inviter, call_id);
  ASSERT_EQ(KeyOn(bed, back, call_id), current);

  Redeliver(bed, old, coordinator, back);
  std::vector<std::string> broken;
  if (KeyOn(bed, back, call_id) != current) {
    broken.push_back("(5) the device went back to the key it held before it left");
  }
  bed.board.Clear();
  bed.ReleaseHeld();
  bed.RunFor(1000);
  for (std::string& line : CheckWithKeys(bed, call_id)) {
    broken.push_back(std::move(line));
  }
  ExpectHolds("AnOldPairAgainAfterALeaveAndARejoin", broken);
}

// The same for a device that gives up at its turn's end: no key that was due came to it, so it leaves and asks back in.
// The ask is answered before the key has moved on, or after: either way it comes back, and ends on the call's key.
class CallKeyGiveUpBedTest : public CallKeyAuthorityBedTest, public ::testing::WithParamInterface<bool> {};

TEST_P(CallKeyGiveUpBedTest, AnOldPairAgainAfterGivingUp) {
  const bool asks_late = GetParam();
  GroupCallBed& bed = Make(5);
  const std::vector<size_t> by_id = ByIdentity(bed);
  const size_t coordinator = by_id[0], inviter = by_id[1], back = by_id[2], leaver = by_id[4];
  const std::string call_id = Call(bed, inviter, {coordinator, back, by_id[3], leaver});
  ASSERT_FALSE(call_id.empty());
  const Pair old = PairOf(bed, call_id, coordinator);
  // The leave reaches one device alone, so a key is due to it that nobody makes. It hears the next in line: not its turn.
  bed.Inject(leaver, back, CallControlType::CallLeave,
             CallControlCodec::EncodeLeave({call_id, bed.Id(leaver)}).value());
  HoldPairs(bed, coordinator, back);
  if (asks_late) {
    bed.board.Add({.kind = CallControlType::CallJoinRequest, .from = back, .fate = Switchboard::Fate::Hold});
  }
  int64_t clock = 0;
  Advance(bed, {back}, clock, 88'000);
  EXPECT_EQ(StateOn(bed, back, call_id, back), CallParticipantState::Joined) << "not before its time";
  EXPECT_EQ(EpochOn(bed, inviter, call_id), old.epoch);
  Advance(bed, {back}, clock, 4'000);
  bed.RunUntil([&]() { return EpochOn(bed, inviter, call_id) > old.epoch; }, 5000);
  ASSERT_GT(EpochOn(bed, inviter, call_id), old.epoch) << "it left: the key moved on";
  if (asks_late) {
    bed.board.Clear();
    bed.ReleaseHeld();
    HoldPairs(bed, coordinator, back);
  }
  const auto is_back = [&]() {
    return bed.Side(back).ui->Phase() == CallPhase::InCall &&
           StateOn(bed, back, call_id, back) == CallParticipantState::Joined &&
           StateOn(bed, coordinator, call_id, back) == CallParticipantState::Joined;
  };
  bed.RunUntil(is_back, 20000);
  ASSERT_TRUE(is_back()) << "and came back in";

  Redeliver(bed, old, coordinator, back);
  std::vector<std::string> broken;
  if (asks_late && KeyOn(bed, back, call_id) != KeyOn(bed, inviter, call_id)) {
    broken.push_back("(5) the device went back to the key it held before it left");
  }
  bed.board.Clear();
  bed.ReleaseHeld();
  bed.RunFor(500);
  Redeliver(bed, old, coordinator, back);
  bed.RunFor(500);
  for (std::string& line : CheckWithKeys(bed, call_id)) {
    broken.push_back(std::move(line));
  }
  ExpectHolds("AnOldPairAgainAfterGivingUp", broken);

  // The coordinator's roster that the inviter did not follow is answered by nothing that asks for another.
  const auto rosters = [&]() {
    return bed.board.Sent(CallControlType::CallRoster, inviter, coordinator) +
           bed.board.Sent(CallControlType::CallRoster, coordinator, inviter);
  };
  const int before = rosters();
  EXPECT_LE(before, 20) << "since the call began";
  bed.RunFor(3000);
  EXPECT_LE(rosters() - before, 2) << "settled: the resends of a key at most";
  std::cout << "[ rosters   ] between the two: " << before << " in all, then " << rosters() - before << " in 3 s\n";
}

INSTANTIATE_TEST_SUITE_P(AskAnswered, CallKeyGiveUpBedTest, ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool>& info) {
                           return std::string(info.param ? "AfterTheKeyMoved" : "BeforeTheKeyMoved");
                         });

// A device that left takes no key for the call: neither its store nor its session moves.
TEST_F(CallKeyAuthorityBedTest, AKeyAfterALeaveIsNotTaken) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  const std::vector<size_t> by_id = ByIdentity(bed);
  const uint32_t epoch = EpochOn(bed, by_id[2], call_id);
  const std::optional<ByteVector> held = KeyOn(bed, by_id[2], call_id);
  bed.Side(by_id[2]).ui->Apply(CallLifecycleEvent::LeaveClicked, call_id);
  bed.RunFor(500);
  SendPair(bed, call_id, by_id[0], by_id[2], epoch + 5, 0x55);
  bed.RunFor(500);
  EXPECT_EQ(EpochOn(bed, by_id[2], call_id), epoch);
  EXPECT_EQ(KeyOn(bed, by_id[2], call_id), held);
  auto stored = bed.Side(by_id[2]).stack->MediaKeys()->LoadEpochKey(call_id, epoch + 5);
  ASSERT_TRUE(stored);
  EXPECT_FALSE(stored->has_value());
}

class CallMembershipLostAnswersTest : public CallMembershipBedTest, public ::testing::WithParamInterface<uint32_t> {};

// Three of the four answers lost on their way to the caller, and some of the rosters after them: what is left of the
// answerers' rosters tells who is in, and the call settles.
TEST_P(CallMembershipLostAnswersTest, ACallWhoseAnswersAreLostSettles) {
  GroupCallBed& bed = Make(5);
  const auto drop = [&bed](const CallControlType kind, const size_t from, const size_t to) {
    bed.board.Add({.kind = kind, .from = from, .to = to, .fate = Switchboard::Fate::Drop, .times = 1});
  };
  drop(CallControlType::CallRoster, 1, 0);
  drop(CallControlType::CallRoster, 1, 4);
  drop(CallControlType::CallAccept, 2, 0);
  drop(CallControlType::CallRoster, 2, 4);
  drop(CallControlType::CallAccept, 3, 0);
  drop(CallControlType::CallRoster, 3, 4);
  drop(CallControlType::CallAccept, 4, 0);
  drop(CallControlType::CallRoster, 4, 2);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  bed.RunFor(5000);
  ExpectHolds("ACallWhoseAnswersAreLostSettles", bed.Check(call_id));
}

INSTANTIATE_TEST_SUITE_P(SeedsFull, CallMembershipLostAnswersTest, ::testing::Values(0u));

// Seeded drops (MC006): a share of the call's accepts, rosters and keys lost between devices, replayed by seed. Every
// invariant must hold once the call settles: what one device missed, the others' later messages repair.
class CallMembershipSeededTest : public CallMembershipBedTest, public ::testing::WithParamInterface<uint32_t> {};

TEST_P(CallMembershipSeededTest, SeededControlDrops) {
  GroupCallBed& bed = Make(5);
  bed.board.SeedDrops(GetParam(), 0.3,
                      {CallControlType::CallAccept, CallControlType::CallRoster, CallControlType::CallMediaKey});
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  bed.RunFor(5000); // time to repair
  std::vector<std::string> broken = bed.Check(call_id);
  if (!broken.empty()) {
    broken.push_back("seed " + std::to_string(GetParam()) + ", dropped:");
    for (const std::string& line : bed.board.Log()) {
      broken.push_back("  " + line);
    }
  }
  ExpectHolds("SeededControlDrops " + std::to_string(GetParam()), broken);
}

INSTANTIATE_TEST_SUITE_P(Seeds, CallMembershipSeededTest, ::testing::Values(1u, 2u, 3u));
// The larger set: run by `ctest -L membership-full`, left out of CI.
INSTANTIATE_TEST_SUITE_P(SeedsFull, CallMembershipSeededTest, ::testing::Range(4u, 24u));

} // namespace
} // namespace pp::calls

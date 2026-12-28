// The call bed over the records' own group (MC006): what a call's messages do to a device's copy of its group, and what
// that copy says about who is in the call. The bed's other cases are calls' own (calls/hub/tests).

#include "calls_binding/tests/records_group.h"

#include "calls/CallControlCodec.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "calls_binding/types/Names.h"

namespace pp::calls_binding {
namespace {

using namespace ::pp::calls;
using bed::GroupCallBed;
using bed::Switchboard;
using conversation::GroupMembershipControlType;
using conversation::GroupMembershipControlTypeToWire;
using records_bed::RecordsGroup;

const std::string kStatement = GroupMembershipControlTypeToWire(GroupMembershipControlType::GroupRosterStatement);

class CallRecordsGroupTest : public bed::GroupCallBedTest {
protected:
  void TearDown() override {
    GroupCallBedTest::TearDown();
    group_.reset(); // the stacks read it to their end
  }

  RecordsGroup& Found(GroupCallBed& bed) {
    group_ = std::make_unique<RecordsGroup>(bed);
    return *group_;
  }

private:
  std::unique_ptr<RecordsGroup> group_;
};

// F1/F2 with the group's own stack (MC002 1, 3): the owner adds device 3 and device 2 misses the statement. Device 3
// calls the group: its invite carries its copy, newer than device 2's, so device 2 rings although its copy does not
// list device 3, catches up from device 3, and the whole call agrees — the group's lists included.
TEST_F(CallRecordsGroupTest, ADeviceThatMissedAnAddRingsAndCatchesUp) {
  GroupCallBed& bed = Make(4);
  RecordsGroup& group = Found(bed);
  group.FoundGroup({0, 1, 2});
  bed.board.Add({.to = 2, .fate = Switchboard::Fate::Drop, .times = 1, .group_kind = kStatement});
  ASSERT_EQ(group.OwnerSigns({0, 1, 2, 3}), 2u);
  ASSERT_EQ(group.CopyOf(2)->statement_epoch, 1u) << "device 2 missed the add";
  ASSERT_EQ(group.CopyOf(3)->statement_epoch, 2u);
  const std::string call_id = Call(bed, 3, {0, 1, 2});
  ASSERT_FALSE(call_id.empty());
  EXPECT_EQ(bed.Check(call_id), std::vector<std::string>());
  EXPECT_EQ(group.CopyOf(2)->statement_epoch, 2u) << "caught up from the caller";
}

// The other way (MC002 3): device 2 missed the add and calls devices 0 and 1. Their copies are ahead, so each asks it
// for a catch-up; its request back carries what they hold, and device 2 catches up from them.
TEST_F(CallRecordsGroupTest, ACallerThatMissedAnAddCatchesUpFromItsInvitees) {
  GroupCallBed& bed = Make(4);
  RecordsGroup& group = Found(bed);
  group.FoundGroup({0, 1, 2});
  bed.board.Add({.to = 2, .fate = Switchboard::Fate::Drop, .times = 1, .group_kind = kStatement});
  ASSERT_EQ(group.OwnerSigns({0, 1, 2, 3}), 2u);
  const std::string call_id = Call(bed, 2, {0, 1});
  ASSERT_FALSE(call_id.empty());
  EXPECT_EQ(bed.Check(call_id), std::vector<std::string>());
  EXPECT_EQ(group.CopyOf(2)->statement_epoch, 2u) << "caught up from its invitees";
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

// MC007: device 2 misses every call_remove of a guest (device 4, brought by device 1); the owner (device 0) took her
// out. The removal rides with the rotated key and every roster, so device 2 holds her Removed too, and a member's
// roster that lists her joined with a newer stamp (as a device on the old key would send it) takes her back nowhere,
// nor does device 2 hand her the key. Before MC007 device 2 held her Left by the coordinator's word, the roster's stamp
// took her back to Joined there, and its key gate let her have the next key.
TEST_F(CallRecordsGroupTest, ADeviceThatMissedEveryRemovalLearnsItWithTheKey) {
  GroupCallBed& bed = Make(5);
  RecordsGroup& group = Found(bed);
  group.FoundGroup({0, 1, 2, 3}); // device 4 is in no group: a guest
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

} // namespace
} // namespace pp::calls_binding

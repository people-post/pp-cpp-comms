// A control-lane message's freshness (ControlLaneFresh): the sender's signed time within an hour of ours and, through
// the relay, a wait no longer than its family's age; a week-lane family's (kWeekLaneMaxAgeMs) bounds both by a week.
#include "messaging/RelayReceivePipeline.h"

#include "delivery/types/SystemControl.h"

#include <gtest/gtest.h>

#include <cstdint>
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

constexpr int64_t kNow = 2'000'000'000'000;
constexpr int64_t kHourMs = 60 * 60 * 1000;
constexpr int64_t kDayMs = 24 * kHourMs;

RelayEnvelope SignedAt(const int64_t timestamp, const int64_t waited_ms) {
  RelayEnvelope envelope;
  envelope.timestamp = timestamp;
  envelope.relay_created_at_ms = timestamp;
  envelope.relay_server_time_ms = timestamp + waited_ms;
  return envelope;
}

TEST(ControlLaneFreshTest, AnHoursFamilyRefusesWhatWaitedOrWasSignedLonger) {
  const int64_t age = kControlLaneRelayTtlMs;
  EXPECT_TRUE(ControlLaneFresh(SignedAt(kNow - kHourMs / 2, kHourMs / 2), age, kNow));
  EXPECT_FALSE(ControlLaneFresh(SignedAt(kNow - 2 * kHourMs, kHourMs / 2), age, kNow)) << "signed two hours ago";
  EXPECT_FALSE(ControlLaneFresh(SignedAt(kNow - kHourMs / 2, age + 1), age, kNow)) << "waited past its age";
}

TEST(ControlLaneFreshTest, AWeekLaneFamilyTakesWhatWaitedDaysAndNoMoreThanAWeek) {
  EXPECT_TRUE(ControlLaneFresh(SignedAt(kNow - 3 * kDayMs, 3 * kDayMs), kWeekLaneMaxAgeMs, kNow))
      << "the asked device was off three days";
  EXPECT_FALSE(ControlLaneFresh(SignedAt(kNow - 8 * kDayMs, kHourMs), kWeekLaneMaxAgeMs, kNow))
      << "signed more than a week ago";
  EXPECT_FALSE(ControlLaneFresh(SignedAt(kNow - kHourMs, kWeekLaneMaxAgeMs + 1), kWeekLaneMaxAgeMs, kNow))
      << "waited past a week";
  EXPECT_FALSE(ControlLaneFresh(SignedAt(kNow + 8 * kDayMs, 0), kWeekLaneMaxAgeMs, kNow)) << "signed in the future";
}

// Call signaling's age is derived from its kinds (DeclareKinds, as the call family declares them): two minutes, its relay
// tier. A call_ lane message that waited 2–5 minutes (taken before, at five) is dropped; one under two is taken.
TEST(ControlLaneFreshTest, CallSignalingIsTakenUnderTwoMinutesAndDroppedPastThem) {
  constexpr int64_t kMinuteMs = 60 * 1000;
  SystemControlFamily calls;
  DeclareKinds(calls, {"call_invite", "call_accept", "call_ended"});
  ASSERT_EQ(calls.lane_max_age_ms, 2 * kMinuteMs);
  for (const int64_t waited : {int64_t{0}, kMinuteMs, 2 * kMinuteMs - 1000}) {
    EXPECT_TRUE(ControlLaneFresh(SignedAt(kNow - waited, waited), calls.lane_max_age_ms, kNow)) << waited;
  }
  for (const int64_t waited : {2 * kMinuteMs + 1000, 3 * kMinuteMs, 5 * kMinuteMs - 1000}) {
    EXPECT_FALSE(ControlLaneFresh(SignedAt(kNow - waited, waited), calls.lane_max_age_ms, kNow)) << waited;
  }
}

} // namespace
} // namespace pp::messaging

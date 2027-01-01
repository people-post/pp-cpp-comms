// A control-lane message's freshness (ControlLaneFresh): the sender's signed time within an hour of ours and, through
// the relay, a wait no longer than its family's age; a week-lane family's (kWeekLaneMaxAgeMs) bounds both by a week.
#include "messaging/RelayReceivePipeline.h"

#include "delivery/types/SystemControl.h"
#include "delivery/testing/TypedBlobFakes.h"
#include "delivery/types/MessagingJson.h"

#include "common/ValueJson.h"
#include "crypto/SodiumUtil.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <string>
#include <vector>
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

// The times a sender and a relay state, read from the wire at the least and the most a number holds.
TEST(ControlLaneFreshTest, AStatedTimeAtTheLeastOrTheMostIsNotFresh) {
  constexpr int64_t kLeast = std::numeric_limits<int64_t>::min();
  constexpr int64_t kMost = std::numeric_limits<int64_t>::max();
  const auto read = [](const int64_t signed_at, const int64_t created_at, const int64_t server_time) {
    RelayEnvelope sent;
    sent.envelope_version = kRelayEnvelopeVersion;
    sent.message_id = "11111111-2222-3333-4444-555555555555";
    sent.sender_contact_id = "account:peer";
    sent.sender_device = "QmPeer";
    sent.route.kind = kRelayRouteDirect;
    sent.route.channel = ThreadChannel::E2ePublic;
    sent.body.e2e.payload_b64 = test::FakePayloadB64();
    sent.signature = test::FakeSignatureB64();
    sent.timestamp = signed_at;
    const std::string blob = DumpJson(RelayEnvelopeToApplicationJson(sent));
    Object message;
    message.set("sender_account_id", "account:peer");
    message.set("stream_id", "s");
    message.set("index_key", int64_t{1});
    message.set("created_at", created_at);
    message.set("blob_b64", ::pp::crypto::Base64Encode(std::vector<uint8_t>(blob.begin(), blob.end())));
    auto record = ParseRelayInboundRecord(message);
    EXPECT_TRUE(record);
    auto envelope = RelayEnvelopeFromInboundRecord(*record);
    EXPECT_TRUE(envelope) << envelope.error().message;
    envelope->relay_server_time_ms = server_time;
    return *envelope;
  };
  EXPECT_TRUE(ControlLaneFresh(read(kNow, kNow, kNow), kControlLaneRelayTtlMs, kNow));
  for (const int64_t stated : {kLeast, kMost}) {
    EXPECT_FALSE(ControlLaneFresh(read(stated, kNow, kNow), kControlLaneRelayTtlMs, kNow)) << "signed at " << stated;
    EXPECT_EQ(ControlLaneFresh(read(kNow, stated, kNow), kControlLaneRelayTtlMs, kNow), stated == kMost)
        << "the relay took it at " << stated;
  }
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

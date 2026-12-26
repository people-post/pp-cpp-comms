// Call control as delivery's family: its kinds as declared (MessageKinds: Signals on the two-minute tier, and the summary's
// line), what it takes and what it does not, and what it hands to calls.
#include "calls_binding/CallControlFamily.h"

#include "calls/testing/CallControlRows.h"
#include "calls_binding/CallMessages.h"
#include "delivery/types/MessageKinds.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <optional>
#include <string>
#include <vector>
#include "calls_binding/types/Names.h"

namespace pp::calls_binding {
namespace {

using calls::CallControlType;
using calls::InboundCallControl;
using calls::control_rows::Row;
using calls::control_rows::Rows;
using delivery::SystemControlContext;
using delivery::SystemControlFamily;
using delivery::SystemControlRegistry;
using delivery::ThreadMessage;

TEST(CallControlFamilyTest, EveryCallControlTypeIsDeclaredAndTheFamilyOwnsIt) {
  const SystemControlFamily family = MakeCallControlFamily({});
  for (int type = static_cast<int>(CallControlType::CallInvite);
       type <= static_cast<int>(CallControlType::CallGroupRelay); ++type) {
    const std::string wire = calls::CallControlTypeToWire(static_cast<CallControlType>(type));
    SCOPED_TRACE(wire);
    const delivery::MessageKind* kind = delivery::FindMessageKind(wire);
    ASSERT_NE(kind, nullptr) << "not declared";
    EXPECT_EQ(kind->owner, family.name);
    EXPECT_NE(std::find(family.kinds.begin(), family.kinds.end(), wire), family.kinds.end());
    if (static_cast<CallControlType>(type) == CallControlType::CallSummary) {
      EXPECT_EQ(kind->category, delivery::MessageCategory::Fact);
      EXPECT_EQ(delivery::CarrierOf(*kind), delivery::MessageCarrier::Stream);
    } else {
      EXPECT_EQ(kind->category, delivery::MessageCategory::Signal);
      EXPECT_EQ(delivery::RelayTtlSecondsOf(*kind), 120) << "a live session's tier";
    }
  }
  EXPECT_EQ(family.lane_max_age_ms, 2 * 60 * 1000) << "taken up to two minutes old: as long as the relay keeps it";
}

/** The family bound in a registry over a call stack that notes what it is given. */
class CallInboundPortTest : public ::testing::Test {
protected:
  void SetUp() override {
    port_.bind({.receive = [this](InboundCallControl received) { got_.push_back(std::move(received)); },
                .has_active_local_call = [this]() { return in_call_; }});
  }
  ThreadMessage MessageOf(const CallControlType type, const std::string& detail) const {
    return CallMessageOf({.type = type, .detail_json = detail, .words = "words", .from = "account:said"});
  }
  /** As the receive path does: to the family that owns it; false when none does. */
  bool Receive(ThreadMessage message, const SystemControlContext& context) {
    const auto family = controls_.Find(message);
    if (!family) {
      return false;
    }
    EXPECT_TRUE(family->apply(message, context)) << "refused";
    return true;
  }

  SystemControlRegistry controls_;
  calls::CallInboundPort port_ = MakeCallInboundPort(controls_);
  std::vector<InboundCallControl> got_;
  bool in_call_ = false;
};

TEST_F(CallInboundPortTest, EachTypeReachesCallsAsItCame) {
  for (const Row& row : Rows()) {
    SCOPED_TRACE(calls::CallControlTypeToWire(row.type));
    got_.clear();
    ThreadMessage message = MessageOf(row.type, row.bytes);
    message.id = "id-1";
    message.timestamp = 1'700'000'000'001;
    ASSERT_TRUE(Receive(message, {.sender_identity = "account:signed",
                                  .relay_created_at_ms = 1'700'000'000'002,
                                  .relay_server_time_ms = 1'700'000'000'003,
                                  .sender_device = "12D3KooWDevice"}));
    if (row.type == CallControlType::CallSummary) {
      EXPECT_TRUE(got_.empty()) << "a chat's line: nothing for a call to do";
      EXPECT_FALSE(controls_.OnLane(message));
      continue;
    }
    EXPECT_TRUE(controls_.OnLane(message));
    ASSERT_EQ(got_.size(), 1u);
    const InboundCallControl& got = got_.front();
    EXPECT_EQ(got.control.type, row.type);
    EXPECT_EQ(got.control.detail_json, row.bytes);
    EXPECT_EQ(got.control.from, "account:signed") << "who the envelope is from, not who the message says";
    EXPECT_EQ(got.id, "id-1");
    EXPECT_EQ(got.sent_at_ms, 1'700'000'000'001);
    EXPECT_EQ(got.relay_created_at_ms, 1'700'000'000'002);
    EXPECT_EQ(got.relay_server_time_ms, 1'700'000'000'003);
  }
}

TEST_F(CallInboundPortTest, NoRelaySaidWhenIsNoTime) {
  ASSERT_TRUE(Receive(MessageOf(CallControlType::CallLeave, "{}"), {.sender_identity = "account:signed"}));
  ASSERT_EQ(got_.size(), 1u);
  EXPECT_FALSE(got_.front().relay_created_at_ms);
  EXPECT_FALSE(got_.front().relay_server_time_ms);
}

// A control type this build does not know (removed, or from a newer peer) is no family's: calls never hear of it.
TEST_F(CallInboundPortTest, AnUnknownTypeIsNotTheFamilys) {
  for (const char* type : {"call_sdp", "call_ice", "call_join", "call_from_the_future"}) {
    ThreadMessage unknown = MessageOf(CallControlType::CallInvite, "{}");
    unknown.payload_json = std::string(R"({"control_type":")") + type + R"(","detail":"{\"call_id\":\"call:x\"}"})";
    EXPECT_FALSE(Receive(unknown, {.sender_identity = "account:peer"})) << type;
  }
  EXPECT_TRUE(got_.empty());
}

TEST_F(CallInboundPortTest, OneWithoutADetailIsTakenAndGoesNoFurther) {
  for (const char* payload : {R"({"control_type":"call_invite"})", R"({"control_type":"call_invite","detail":{}})"}) {
    ThreadMessage bare = MessageOf(CallControlType::CallInvite, "{}");
    bare.payload_json = payload;
    EXPECT_TRUE(Receive(bare, {.sender_identity = "account:peer"})) << payload;
  }
  EXPECT_TRUE(got_.empty());
  // One whose detail says nothing is calls' to refuse: the binding holds no rule of a call.
  EXPECT_TRUE(Receive(MessageOf(CallControlType::CallInvite, "{"), {.sender_identity = "account:peer"}));
  EXPECT_EQ(got_.size(), 1u);
}

TEST_F(CallInboundPortTest, OnlyAMissedCallsLineIsNews) {
  const auto summary = [this](const char* outcome) {
    return MessageOf(CallControlType::CallSummary,
                     std::string(R"({"call_id":"call:1","media_mode":"voice","outcome":")") + outcome + R"("})");
  };
  ASSERT_TRUE(CallSummaryOf(summary("missed")) && CallSummaryOf(summary("declined")));
  EXPECT_FALSE(controls_.Quiet(summary("missed")));
  EXPECT_TRUE(controls_.Quiet(summary("declined")));
  const auto family = controls_.Find(summary("missed"));
  ASSERT_TRUE(family);
  EXPECT_EQ(family->line(summary("missed"), {}), CallSummaryLineOf(summary("missed")));
}

TEST_F(CallInboundPortTest, ACallThatGoesOnHoldsWhatItWouldSufferFrom) {
  EXPECT_FALSE(controls_.LiveFamily());
  in_call_ = true;
  EXPECT_EQ(controls_.LiveFamily(), std::optional<std::string>("call"));
}

TEST_F(CallInboundPortTest, UnboundNothingOfACallIsTaken) {
  port_.unbind();
  EXPECT_FALSE(Receive(MessageOf(CallControlType::CallLeave, "{}"), {.sender_identity = "account:peer"}));
  EXPECT_TRUE(controls_.Snapshot()->empty());
  EXPECT_TRUE(got_.empty());
}

} // namespace
} // namespace pp::calls_binding

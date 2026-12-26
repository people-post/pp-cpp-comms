// What the client sends in calls' own message, and where a call's summary goes: into the chat, or kept on this device; and
// that a record of a group call that is there and cannot be read is never written over.
#include "calls/hub/CallControlClient.h"

#include "calls/CallSummaryLogic.h"
#include "calls/testing/FakeCallMessages.h"
#include "calls/testing/InMemoryCallStores.h"

#include <gtest/gtest.h>

#include <optional>
#include <string>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {
namespace {

class FakeAccount final : public ILocalAccount {
public:
  std::string id = "account:me";
  Roe<std::string> GetAccountId() const override {
    return id.empty() ? Roe<std::string>(Error("locked")) : Roe<std::string>(id);
  }
  Roe<int64_t> InitiationFloor() const override { return int64_t{0}; }
};

class CallControlClientTest : public ::testing::Test {
protected:
  struct Sent {
    std::string peer;
    CallControl control;
    bool urgent = false;
    bool operator==(const Sent&) const = default;
  };
  void SetUp() override {
    delivery_.send_control = [this](const std::string& peer, const CallControl& control,
                                    const bool urgent) -> Roe<void> {
      sent_.push_back({peer, control, urgent});
      return peer == "account:gone" ? Roe<void>(Error("no route")) : Roe<void>{};
    };
    delivery_.send_control_to_many = ControlSendsOneByOne(delivery_.send_control);
  }
  static CallSummaryDetail Missed(const bool group) {
    CallSummaryDetail summary;
    summary.call_id = "call:1";
    summary.outcome = CallOutcome::Missed;
    summary.group = group;
    return summary;
  }

  FakeCallLines lines_;
  FakeAccount account_;
  InMemoryCallSessionStore sessions_;
  CallDeliveryPorts delivery_;
  CallControlClient client_{lines_, account_, sessions_, delivery_};
  std::vector<Sent> sent_;
};

TEST_F(CallControlClientTest, AControlSaysItsTypeItsDetailAndOurAccount) {
  ASSERT_TRUE(client_.SendDirect("account:bob", CallControlType::CallInvite, "{1}", "Incoming call"));
  ASSERT_TRUE(client_.SendDirect("account:bob", CallControlType::CallInvite, "{2}", "Incoming call", /*urgent=*/false));
  ASSERT_TRUE(client_.SendDirect("account:bob", CallControlType::CallLeave, "{3}", "Left"));
  EXPECT_FALSE(client_.SendDirect("account:gone", CallControlType::CallLeave, "{3}", "Left"));
  const auto control = [](CallControlType type, const char* detail, const char* words) {
    return CallControl{.type = type, .detail_json = detail, .words = words, .from = "account:me"};
  };
  const std::vector<Sent> expected{{"account:bob", control(CallControlType::CallInvite, "{1}", "Incoming call"), true},
                                   {"account:bob", control(CallControlType::CallInvite, "{2}", "Incoming call"), false},
                                   {"account:bob", control(CallControlType::CallLeave, "{3}", "Left"), false},
                                   {"account:gone", control(CallControlType::CallLeave, "{3}", "Left"), false}};
  EXPECT_EQ(sent_, expected);
}

TEST_F(CallControlClientTest, ToEachGoesTheSameAndOneThatFailsHoldsUpNobody) {
  client_.SendToEach({"account:gone", "account:bob"}, CallControlType::CallInvite, "{1}", "Incoming call");
  ASSERT_EQ(sent_.size(), 2u);
  EXPECT_EQ(sent_[1].peer, "account:bob");
  EXPECT_EQ(sent_[0].control, sent_[1].control);
  EXPECT_EQ(sent_[1].control.from, "account:me");
  EXPECT_TRUE(sent_[1].urgent) << "an invite rings";
}

TEST_F(CallControlClientTest, WithNoAccountNothingGoes) {
  account_.id.clear();
  EXPECT_FALSE(client_.SendDirect("account:bob", CallControlType::CallLeave, "{}", "Left"));
  client_.SendToEach({"account:bob"}, CallControlType::CallLeave, "{}", "Left");
  EXPECT_TRUE(sent_.empty());
}

TEST_F(CallControlClientTest, ASummaryGoesIntoTheChatAndIsNotKeptBeside) {
  ASSERT_TRUE(client_.SendSummary("chat", Missed(false)));
  const auto sent = lines_.Sent();
  ASSERT_EQ(sent.size(), 1u);
  EXPECT_EQ(sent[0].chat_id, "chat");
  EXPECT_EQ(sent[0].line.type, CallControlType::CallSummary);
  EXPECT_EQ(sent[0].line.detail_json, CallControlCodec::EncodeSummary(Missed(false)).value());
  EXPECT_EQ(sent[0].line.words, "Voice call");
  EXPECT_TRUE(sent[0].wake) << "a call missed is news";
  CallSummaryDetail video = Missed(false);
  video.media_mode = CallMediaMode::Video;
  video.outcome = CallOutcome::Declined;
  ASSERT_TRUE(client_.SendSummary("chat", video));
  EXPECT_EQ(lines_.Sent()[1].line.words, "Video call");
  EXPECT_FALSE(lines_.Sent()[1].wake) << "one they turned down is not";
  EXPECT_TRUE(lines_.KeptIn("chat").empty());
}

TEST_F(CallControlClientTest, OneThatDoesNotGoIsKeptHereANewLineEachTime) {
  lines_.RefuseSends(true);
  ASSERT_TRUE(client_.SendSummary("chat", Missed(false)));
  ASSERT_TRUE(client_.SendSummary("chat", Missed(false)));
  EXPECT_EQ(lines_.KeptIn("chat").size(), 2u);
}

TEST_F(CallControlClientTest, WithNoChatStreamALineIsKeptWithoutTrying) {
  lines_.NowhereToSend();
  ASSERT_TRUE(client_.SendSummary("chat", Missed(false)));
  EXPECT_EQ(lines_.SendTries(), 0);
  EXPECT_EQ(lines_.KeptIn("chat").size(), 1u);
}

TEST_F(CallControlClientTest, OneForThisDeviceAloneIsNeverSent) {
  ASSERT_TRUE(client_.SendSummary("chat", Missed(false), /*local_only=*/true));
  ASSERT_TRUE(client_.SendSummary("chat", Missed(true), /*local_only=*/true));
  EXPECT_TRUE(lines_.Sent().empty());
  EXPECT_EQ(lines_.KeptIn("chat").size(), 2u);
}

TEST_F(CallControlClientTest, WithNoAccountASummaryIsStillSentAndNeverKept) {
  account_.id.clear();
  EXPECT_TRUE(client_.SendSummary("chat", Missed(false)));
  EXPECT_FALSE(client_.SendSummary("chat", Missed(false), /*local_only=*/true));
  EXPECT_TRUE(lines_.KeptIn("chat").empty());
}

TEST_F(CallControlClientTest, AGroupsRecordIsOneLineWrittenAgain) {
  CallSummaryDetail left = Missed(true);
  left.outcome = CallOutcome::Completed;
  left.talk_started_at = 1'000;
  left.duration_ms = 5'000;
  ASSERT_TRUE(client_.SendSummary("chat", left, true, SummaryWrite::Leave));
  left.duration_ms = 9'000;
  ASSERT_TRUE(client_.SendSummary("chat", left, true, SummaryWrite::Leave));
  ASSERT_TRUE(client_.SendSummary("chat", Missed(true), true)) << "the call's end, after this device left: it stands";
  const auto kept = lines_.KeptIn("chat");
  ASSERT_EQ(kept.size(), 1u);
  EXPECT_EQ(kept[0].outcome, CallOutcome::Completed);
  EXPECT_EQ(kept[0].duration_ms, 9'000);
  ASSERT_TRUE(lines_.Kept("chat", GroupCallSummaryMessageId("call:1")).value());
}

TEST_F(CallControlClientTest, AGroupsRecordThatCannotBeReadIsNotWrittenOver) {
  const std::string record = GroupCallSummaryMessageId("call:1");
  for (const char* there : {"", "{"}) {
    ASSERT_TRUE(lines_.Keep("chat", {.type = CallControlType::CallSummary, .detail_json = there}, record));
    EXPECT_FALSE(client_.SendSummary("chat", Missed(true), true)) << "'" << there << "'";
    EXPECT_EQ(lines_.Kept("chat", record).value(), there);
  }
  lines_.FailReads(true);
  EXPECT_FALSE(client_.SendSummary("chat", Missed(true), true)) << "not known whether one is there";
  lines_.FailReads(false);
  EXPECT_EQ(lines_.Kept("chat", record).value(), "{");
}

} // namespace
} // namespace pp::calls

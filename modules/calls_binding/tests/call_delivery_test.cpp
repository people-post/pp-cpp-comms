// What calls send, over delivery's sends and the transcript: each control a message of its own, each answer calls', and a
// call's line in its chat as sent or as kept on this device.
#include "calls_binding/CallDelivery.h"

#include "calls_binding/CallMessages.h"
#include "conversation/testing/InMemoryConversationStore.h"

#include <gtest/gtest.h>

#include <optional>
#include <string>
#include <thread>
#include <vector>
#include "calls_binding/types/Names.h"

namespace pp::calls_binding {
namespace {

using calls::CallControl;
using calls::CallControlSend;
using calls::CallControlSent;
using calls::CallControlType;
using calls::CallDeliveryPorts;
using delivery::ControlSend;
using delivery::ControlSendResult;
using delivery::SendRelayOptions;
using delivery::ThreadMessage;

const CallControl kInvite{.type = CallControlType::CallInvite,
                          .detail_json = R"({"call_id":"call:1"})",
                          .words = "Incoming call",
                          .from = "account:me"};

void ExpectIsInvite(const ThreadMessage& message) {
  EXPECT_EQ(message.payload_json, CallMessageOf(kInvite).payload_json);
  EXPECT_EQ(message.text, "Incoming call");
  EXPECT_EQ(message.sender_contact_id, "account:me");
  EXPECT_FALSE(message.id.empty());
}

TEST(CallControlSendsTest, OneToAPeerGoesAsAMessageAndItsAnswerComesBack) {
  CallDeliveryPorts ports;
  std::string to;
  std::vector<bool> urgent;
  Roe<void> answer;
  BindCallControlSends(ports, {.to_peer = [&](const std::string& peer, const ThreadMessage& control, const bool rings) {
                         to = peer;
                         urgent.push_back(rings);
                         ExpectIsInvite(control);
                         return answer;
                       }});
  EXPECT_TRUE(ports.send_control("account:bob", kInvite, true));
  EXPECT_EQ(to, "account:bob");
  answer = Error("no route");
  const auto refused = ports.send_control("account:bob", kInvite, false);
  ASSERT_FALSE(refused);
  EXPECT_EQ(refused.error().message, "no route");
  EXPECT_EQ(urgent, (std::vector<bool>{true, false}));
}

TEST(CallControlSendsTest, ToManyEachHasAMessageOfItsOwnAndItsOwnAnswer) {
  CallDeliveryPorts ports;
  std::vector<ControlSend> sent;
  BindCallControlSends(ports, {.to_many = [&](std::vector<ControlSend> sends, const delivery::ControlSendsDone& done) {
                         sent = std::move(sends);
                         if (done) {
                           done({{.peer_identity = sent[0].peer_identity, .queued = {}},
                                 {.peer_identity = sent[1].peer_identity, .queued = Error("no session")}});
                         }
                       }});
  std::vector<CallControlSent> answers;
  const std::vector<CallControlSend> sends{{.peer_identity = "account:bob", .control = kInvite, .urgent = true},
                                           {.peer_identity = "account:cat", .control = kInvite, .urgent = false}};
  ports.send_control_to_many(sends, [&](std::vector<CallControlSent> results) { answers = std::move(results); });
  ASSERT_EQ(sent.size(), 2u);
  EXPECT_EQ(sent[0].peer_identity, "account:bob");
  EXPECT_EQ(sent[1].peer_identity, "account:cat");
  EXPECT_TRUE(sent[0].urgent);
  EXPECT_FALSE(sent[1].urgent);
  for (const ControlSend& one : sent) {
    ExpectIsInvite(one.control);
    EXPECT_FALSE(one.with_card);
    EXPECT_FALSE(one.keep);
  }
  EXPECT_NE(sent[0].control.id, sent[1].control.id) << "the receiver's dedupe goes by it";
  ASSERT_EQ(answers.size(), 2u);
  EXPECT_EQ(answers[0].peer_identity, "account:bob");
  EXPECT_TRUE(answers[0].queued);
  EXPECT_EQ(answers[1].peer_identity, "account:cat");
  ASSERT_FALSE(answers[1].queued);
  EXPECT_EQ(answers[1].queued.error().message, "no session");
  ports.send_control_to_many(sends, {}); // nobody waits for the answers
}

TEST(CallControlSendsTest, OurOtherDevicesAreToldWithAMessage) {
  CallDeliveryPorts ports;
  int told = 0;
  BindCallControlSends(ports, {.to_own_devices = [&](const ThreadMessage& control) -> Roe<void> {
                         ExpectIsInvite(control);
                         ++told;
                         return Error("no other device");
                       }});
  EXPECT_FALSE(ports.notify_own_devices(kInvite));
  EXPECT_EQ(told, 1);
}

TEST(CallControlSendsTest, ASendThatIsNotThereStaysUnset) {
  CallDeliveryPorts ports;
  BindCallControlSends(ports, {});
  EXPECT_FALSE(ports.send_control);
  EXPECT_FALSE(ports.send_control_to_many);
  EXPECT_FALSE(ports.notify_own_devices);
}

const CallControl kLine{.type = CallControlType::CallSummary,
                        .detail_json = R"({"call_id":"call:1","media_mode":"voice","outcome":"missed"})",
                        .words = "Voice call",
                        .from = "account:me"};

/** A store that cannot be read or written on cue. */
class FailingStore : public conversation::InMemoryConversationStore {
public:
  bool fail = false;
  Roe<std::optional<ThreadMessage>> GetMessage(const std::string& thread_id, const std::string& id) const override {
    return fail ? Roe<std::optional<ThreadMessage>>(Error("store locked"))
                : InMemoryConversationStore::GetMessage(thread_id, id);
  }
  Roe<ThreadMessage> AppendMessage(const ThreadMessage& message) override {
    return fail ? Roe<ThreadMessage>(Error("store locked")) : InMemoryConversationStore::AppendMessage(message);
  }
};

class CallLinesTest : public ::testing::Test {
protected:
  void SetUp() override { ASSERT_TRUE(store_.ListThreads()); }
  std::vector<ThreadMessage> Rows() const { return store_.GetMessages("chat").value(); }
  FailingStore store_;
};

TEST_F(CallLinesTest, ALineIsSentIntoItsChatAsASystemMessage) {
  std::optional<SendRelayOptions> options;
  const auto lines = MakeCallLines(
      store_,
      [&](const std::string& thread_id, const std::string& text, const SendRelayOptions& with) -> Roe<ThreadMessage> {
        EXPECT_EQ(thread_id, "chat");
        EXPECT_EQ(text, "Voice call");
        options = with;
        return ThreadMessage{};
      });
  ASSERT_TRUE(lines->Send("chat", kLine, true));
  ASSERT_TRUE(options);
  EXPECT_EQ(options->content_type, delivery::ChatContentType::System);
  const std::string payload =
      R"({"control_type":"call_summary","detail":"{\"call_id\":\"call:1\",\"media_mode\":\"voice\",\"outcome\":\"missed\"}"})";
  EXPECT_EQ(options->payload_json, payload);
  EXPECT_EQ(options->generation, "system");
  EXPECT_EQ(options->wake, true);
  EXPECT_FALSE(options->sender_contact_id);
  EXPECT_FALSE(options->message_id);
  EXPECT_FALSE(options->critical_lane);
  ASSERT_TRUE(lines->Send("chat", kLine, false));
  EXPECT_EQ(options->wake, false);
  EXPECT_TRUE(Rows().empty()) << "the send keeps its own row";
}

TEST_F(CallLinesTest, OneThatDoesNotGoSaysSoAndNothingIsKept) {
  const auto refused = MakeCallLines(store_, [](const std::string&, const std::string&, const SendRelayOptions&) {
    return Roe<ThreadMessage>(Error("no route"));
  });
  const auto sent = refused->Send("chat", kLine, true);
  ASSERT_FALSE(sent);
  EXPECT_EQ(sent.error().message, "no route");
  EXPECT_TRUE(refused->Sends());
  EXPECT_FALSE(MakeCallLines(store_, {})->Sends());
  EXPECT_FALSE(MakeCallLines(store_, {})->Send("chat", kLine, true)) << "no stream to send it into";
  EXPECT_TRUE(Rows().empty());
}

TEST_F(CallLinesTest, ALineKeptHereIsOurOwnRowAndNewEachTime) {
  const auto lines = MakeCallLines(store_, {});
  ASSERT_TRUE(lines->Keep("chat", kLine, ""));
  ASSERT_TRUE(lines->Keep("chat", kLine, ""));
  const auto rows = Rows();
  ASSERT_EQ(rows.size(), 2u);
  EXPECT_NE(rows[0].id, rows[1].id);
  EXPECT_EQ(rows[0].sender_contact_id, delivery::kLocalSelfContactId) << "a reader's 'ours'";
  EXPECT_EQ(rows[0].text, "Voice call");
  EXPECT_EQ(rows[0].payload_json, CallMessageOf(kLine).payload_json);
  EXPECT_FALSE(rows[0].relay_visible);
}

TEST_F(CallLinesTest, ARecordIsReadBackAndWrittenOver) {
  const auto lines = MakeCallLines(store_, {});
  auto kept = lines->Kept("chat", "record");
  ASSERT_TRUE(kept);
  EXPECT_FALSE(*kept) << "none yet";
  ASSERT_TRUE(lines->Keep("chat", kLine, "record"));
  kept = lines->Kept("chat", "record");
  ASSERT_TRUE(kept);
  EXPECT_EQ(*kept, kLine.detail_json);
  CallControl changed = kLine;
  changed.detail_json = R"({"call_id":"call:1","media_mode":"voice","outcome":"declined"})";
  ASSERT_TRUE(lines->Keep("chat", changed, "record"));
  kept = lines->Kept("chat", "record");
  ASSERT_TRUE(kept);
  EXPECT_EQ(*kept, changed.detail_json);
  ASSERT_EQ(Rows().size(), 1u);
  EXPECT_EQ(Rows().front().id, "record");
}

// A record that is there and says nothing (its content deleted here) is no "none": calls would write over it.
TEST_F(CallLinesTest, ARecordThatCannotBeReadIsThereAllTheSame) {
  const auto lines = MakeCallLines(store_, {});
  ASSERT_TRUE(lines->Keep("chat", kLine, "record"));
  ASSERT_TRUE(store_.DeleteMessageContent("chat", "record").value());
  const auto kept = lines->Kept("chat", "record");
  ASSERT_TRUE(kept);
  ASSERT_TRUE(*kept) << "a row is there";
  EXPECT_EQ(**kept, "");
}

TEST_F(CallLinesTest, AStoreThatFailsIsAnError) {
  const auto lines = MakeCallLines(store_, {});
  store_.fail = true;
  EXPECT_FALSE(lines->Kept("chat", "record"));
  EXPECT_FALSE(lines->Keep("chat", kLine, ""));
}

// Two writers of the same record (the leave, the call's end, a restart cleanup) leave one row.
TEST_F(CallLinesTest, WritersOfOneRecordAtOnceMakeOneRow) {
  const auto lines = MakeCallLines(store_, {});
  std::vector<std::thread> writers;
  for (int i = 0; i < 4; ++i) {
    writers.emplace_back([&lines, i]() {
      CallControl line = kLine;
      line.words = "write " + std::to_string(i);
      EXPECT_TRUE(lines->Keep("chat", line, "record"));
    });
  }
  for (std::thread& writer : writers) {
    writer.join();
  }
  EXPECT_EQ(Rows().size(), 1u);
}

} // namespace
} // namespace pp::calls_binding

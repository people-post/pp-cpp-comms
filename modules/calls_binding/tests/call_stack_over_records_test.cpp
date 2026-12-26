// A real call stack over the records' own objects: what comes through delivery's registry rings, what the call leaves is a
// row of the transcript, and a stack whose sessions are gone has nothing bound.
#include "calls/CallControlCodec.h"
#include "calls/CallSummaryLogic.h"
#include "calls/testing/call_stack_compose_support.h"
#include "calls_binding/CallControlFamily.h"
#include "calls_binding/CallDelivery.h"
#include "calls_binding/CallMessages.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "live/types/MediaSessionsOwner.h"

#include <gtest/gtest.h>

#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "calls_binding/types/Names.h"

namespace pp::calls_binding {
namespace {

using calls::CallControl;
using calls::CallControlCodec;
using calls::CallControlType;
using calls::CallInviteDetail;
using calls::CallLifecycleEvent;
using calls::CallPhase;
using core::test::DrainUntil;
using delivery::SystemControlContext;
using delivery::ThreadMessage;

class CallStackOverRecordsTest : public ::testing::Test {
protected:
  void SetUp() override {
    EnsureSodiumInit();
    AppRuntime::Initialize(live::MediaSessionsManualRuntimeConfig());
    AppRuntime::InitializeUI();
    ASSERT_TRUE(store_.ListThreads());
    core::test::StackSideOptions options;
    options.deps = [this](calls::CallStackDeps& deps) {
      // The kit's own port hears it is bound too: BuildStackSide checks it.
      deps.inbound = {.bind =
                          [kit = deps.inbound, ours = MakeCallInboundPort(controls_)](calls::CallInbound inbound) {
                            kit.bind(inbound);
                            ours.bind(std::move(inbound));
                          },
                      .unbind = MakeCallInboundPort(controls_).unbind};
      deps.lines = MakeCallLines(store_,
                                 [this](const std::string& thread_id, const std::string& text,
                                        const delivery::SendRelayOptions& with) -> Roe<ThreadMessage> {
                                   lines_sent_.push_back({thread_id, text, with});
                                   return ThreadMessage{};
                                 });
      BindCallControlSends(
          deps.delivery, {.to_peer = [this](const std::string& peer, const ThreadMessage& control, bool) -> Roe<void> {
                            sent_.push_back({peer, control});
                            return {};
                          },
                          .to_own_devices = [this](const ThreadMessage& control) -> Roe<void> {
                            told_own_.push_back(control);
                            return {};
                          }});
      deps.delivery.send_control_to_many = calls::ControlSendsOneByOne(deps.delivery.send_control);
    };
    core::test::BuildStackSide(side_, "over_records", 0x41, options);
  }
  void TearDown() override {
    core::test::SoftStopStackSide(side_);
    AppRuntime::ShutdownUI();
    AppRuntime::Shutdown();
    core::test::DestroyStackSide(side_);
  }

  Roe<void> Receive(ThreadMessage message, const std::string& sender) {
    const auto family = controls_.Find(message);
    if (!family) {
      return Error("no family");
    }
    auto applied = family->apply(message, SystemControlContext{.sender_identity = sender});
    AppRuntime::RunUIAndOwnerTasks();
    return applied;
  }
  ThreadMessage InviteFrom(const std::string& inviter, const std::string& call_id) const {
    CallInviteDetail invite;
    invite.call_id = call_id;
    invite.inviter_identity = inviter;
    invite.invitee_identity = side_.local_identity;
    invite.media_epoch = 1;
    invite.media_key_id = "mk:1";
    invite.expires_at = util::NowUnixMs() + calls::kDefaultCallInviteTtlMs;
    return CallMessageOf({.type = CallControlType::CallInvite,
                          .detail_json = CallControlCodec::EncodeInvite(invite).value(),
                          .words = "Incoming call",
                          .from = inviter});
  }

  struct Line {
    std::string thread_id;
    std::string text;
    delivery::SendRelayOptions options;
  };
  delivery::SystemControlRegistry controls_;
  conversation::InMemoryConversationStore store_;
  std::vector<std::pair<std::string, ThreadMessage>> sent_;
  std::vector<ThreadMessage> told_own_;
  std::vector<Line> lines_sent_;
  core::test::StackSide side_;
};

TEST_F(CallStackOverRecordsTest, AnInviteRingsAndADeclineGoesBackAsAMessage) {
  EXPECT_FALSE(controls_.LiveFamily());
  ASSERT_TRUE(Receive(InviteFrom("account:peer", "call:1"), "account:peer"));
  DrainUntil([&]() { return side_.ui->Phase() == CallPhase::Ringing; });
  ASSERT_EQ(side_.ui->Phase(), CallPhase::Ringing);
  side_.ui->Apply(CallLifecycleEvent::DeclineClicked, "call:1");
  DrainUntil([&]() { return !sent_.empty() && !told_own_.empty(); });
  ASSERT_EQ(sent_.size(), 1u);
  EXPECT_EQ(sent_[0].first, "account:peer");
  EXPECT_EQ(CallControlTypeOf(sent_[0].second), CallControlType::CallDecline);
  EXPECT_EQ(sent_[0].second.sender_contact_id, side_.local_identity);
  EXPECT_EQ(CallControlCodec::DecodeDecline(CallDetailOf(sent_[0].second).value()).value().call_id, "call:1");
  ASSERT_EQ(told_own_.size(), 1u);
  EXPECT_EQ(CallControlTypeOf(told_own_[0]), CallControlType::CallAnsweredElsewhere);
}

TEST_F(CallStackOverRecordsTest, WhatNamesAnotherSenderDoesNotRing) {
  ASSERT_TRUE(
      Receive(InviteFrom("account:peer", "call:1"), "account:mallory")); // the message says peer, mallory signed it
  ThreadMessage bare = InviteFrom("account:peer", "call:2");
  bare.payload_json = R"({"control_type":"call_invite"})";
  EXPECT_TRUE(Receive(bare, "account:peer")) << "taken, and nothing of it";
  bare.payload_json = R"({"control_type":"call_invite","detail":"{"})";
  EXPECT_TRUE(Receive(bare, "account:peer")) << "taken, and refused by calls";
  bare.payload_json = R"({"control_type":"call_from_the_future","detail":"{}"})";
  EXPECT_FALSE(Receive(bare, "account:peer")) << "nobody's";
  AppRuntime::RunUIAndOwnerTasks();
  EXPECT_EQ(side_.ui->Phase(), CallPhase::Idle);
  EXPECT_TRUE(sent_.empty());
}

TEST_F(CallStackOverRecordsTest, ACallNobodyAnsweredIsALineInItsChat) {
  calls::CallChat chat;
  chat.id = "chat";
  chat.kind = calls::CallChatKind::Direct;
  side_.chats->Put(chat);
  const auto started = core::test::StartCallNow(*side_.ui, "chat", false, {"account:peer"});
  ASSERT_TRUE(started) << started.error().message;
  EXPECT_EQ(controls_.LiveFamily(), std::optional<std::string>("call"));
  ASSERT_FALSE(sent_.empty());
  EXPECT_EQ(CallControlTypeOf(sent_.front().second), CallControlType::CallInvite);
  side_.ui->Apply(CallLifecycleEvent::LeaveClicked, started->call_id);
  DrainUntil([&]() { return !lines_sent_.empty(); });
  ASSERT_EQ(lines_sent_.size(), 1u);
  EXPECT_EQ(lines_sent_[0].thread_id, "chat");
  EXPECT_EQ(lines_sent_[0].text, "Voice call");
  EXPECT_EQ(lines_sent_[0].options.wake, true);
  ThreadMessage row;
  row.content_type = lines_sent_[0].options.content_type.value();
  row.payload_json = lines_sent_[0].options.payload_json.value();
  row.sender_contact_id = "account:caller";
  ASSERT_TRUE(CallSummaryOf(row));
  EXPECT_EQ(CallSummaryOf(row)->call_id, started->call_id);
  EXPECT_TRUE(CallSummaryIsNews(row)) << "missed, as the other side reads it";
}

TEST_F(CallStackOverRecordsTest, AStackWhoseSessionsAreGoneTakesNothingMore) {
  ASSERT_FALSE(controls_.Snapshot()->empty());
  side_.stack->ResetSessions();
  EXPECT_TRUE(controls_.Snapshot()->empty());
  EXPECT_FALSE(Receive(InviteFrom("account:peer", "call:1"), "account:peer"));
}

// A host may shut the stack down with its sessions still there; what was bound asks the stack, so it goes first.
TEST_F(CallStackOverRecordsTest, AStackShutDownTakesNothingMore) {
  ASSERT_FALSE(controls_.Snapshot()->empty());
  side_.stack->Shutdown();
  EXPECT_TRUE(controls_.Snapshot()->empty());
  EXPECT_FALSE(controls_.LiveFamily());
  EXPECT_FALSE(Receive(InviteFrom("account:peer", "call:1"), "account:peer"));
}

} // namespace
} // namespace pp::calls_binding

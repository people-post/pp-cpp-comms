// The chats and the conversation a call belongs to, over the thread catalog and conversation's own answers.
#include "calls_binding/CallChats.h"
#include "calls_binding/CallWords.h"

#include "conversation/testing/FakeLiveSessionConversation.h"
#include "conversation/testing/InMemoryConversationStore.h"

#include <gtest/gtest.h>

#include <memory>
#include <optional>
#include <set>
#include <string>
#include "calls_binding/types/Names.h"

namespace pp::calls_binding {
namespace {

using calls::CallChat;
using calls::CallChatKind;
using calls::CallGroupCopy;
using calls::CallGroupCopyOrder;
using calls::CallGroupStanding;
using conversation::GroupCopyOrder;
using conversation::GroupCopyState;
using conversation::SessionGroupStanding;
using conversation::Thread;
using conversation::ThreadKind;

TEST(CallChatsTest, AThreadIsTheChatItIs) {
  conversation::InMemoryConversationStore store;
  ASSERT_TRUE(store.ListThreads());
  const auto chats = MakeCallChats(store);
  Thread dm;
  dm.id = "dm";
  dm.kind = ThreadKind::Direct;
  dm.peer_identity_value = "account:bob";
  Thread group;
  group.id = "group";
  group.kind = ThreadKind::Group;
  group.group_id = "group:g1";
  Thread assistant;
  assistant.id = "ai";
  assistant.kind = ThreadKind::Ai;
  for (const Thread& thread : {dm, group, assistant}) {
    ASSERT_TRUE(store.UpsertThread(thread));
  }
  EXPECT_EQ(chats->ChatOf("dm").value(), (CallChat{.id = "dm", .kind = CallChatKind::Direct, .peer = "account:bob"}));
  EXPECT_EQ(chats->ChatOf("group").value(),
            (CallChat{.id = "group", .kind = CallChatKind::Group, .group_id = "group:g1"}));
  EXPECT_EQ(chats->ChatOf("ai").value()->kind, CallChatKind::Other);
  const auto none = chats->ChatOf("nobody's");
  ASSERT_TRUE(none);
  EXPECT_FALSE(*none);
}

class CallConversationTest : public ::testing::Test {
protected:
  std::shared_ptr<conversation::FakeLiveSessionConversation> theirs_ =
      std::make_shared<conversation::FakeLiveSessionConversation>();
  std::shared_ptr<calls::ICallConversation> ours_ = MakeCallConversation(theirs_);
};

TEST_F(CallConversationTest, WhereACallLandsIsConversationsAnswerAnErrorToo) {
  theirs_->group_thread = [](const std::string& group) { return std::optional<std::string>("chat of " + group); };
  EXPECT_EQ(ours_->ChatFor("account:bob", std::nullopt).value(), "dm:account:bob");
  EXPECT_EQ(ours_->ChatFor("account:bob", "group:g1").value(), "chat of group:g1");
  EXPECT_FALSE(ours_->ChatFor("", std::nullopt));
}

TEST_F(CallConversationTest, AGroupNotHeldHereStaysUnknown) {
  EXPECT_EQ(ours_->GroupMembers("group:g1"), std::nullopt);
  EXPECT_EQ(ours_->StandingIn("group:g1", "account:bob"), std::nullopt);
  EXPECT_EQ(ours_->CopyOf("group:g1"), std::nullopt);
}

TEST_F(CallConversationTest, EachPartOfAStandingIsItsOwn) {
  theirs_->group_members = [](const std::string&) { return std::optional<std::set<std::string>>({"account:bob"}); };
  EXPECT_EQ(ours_->GroupMembers("group:g1"), (std::set<std::string>{"account:bob"}));
  const std::pair<SessionGroupStanding, CallGroupStanding> each[] = {
      {{}, {}},
      {{.member = true}, {.member = true}},
      {{.may_bring_guest = true}, {.may_bring_guest = true}},
      {{.may_remove_guest = true}, {.may_remove_guest = true}},
      {{.may_invite_to_group = true}, {.may_invite_to_group = true}}};
  for (const auto& [said, read] : each) {
    theirs_->standing = [&said](const std::string&, const std::string&) { return std::optional(said); };
    EXPECT_EQ(ours_->StandingIn("group:g1", "account:bob"), read);
  }
}

TEST_F(CallConversationTest, ACopyGoesBothWaysWhole) {
  theirs_->copy_state = [](const std::string&) {
    return std::optional(GroupCopyState{.statement_epoch = 7, .changes_hash = "abcd"});
  };
  EXPECT_EQ(ours_->CopyOf("group:g1"), (CallGroupCopy{.statement_epoch = 7, .changes_hash = "abcd"}));

  theirs_->compare = [](const std::string&, const GroupCopyState&, const std::string&) {
    return GroupCopyOrder::Behind;
  };
  EXPECT_EQ(ours_->NoteCopy("group:g1", {.statement_epoch = 9, .changes_hash = "ef"}, "account:bob"),
            CallGroupCopyOrder::Behind);
  const auto noted = theirs_->Noted();
  ASSERT_EQ(noted.size(), 1u);
  EXPECT_EQ(noted.front().group_id, "group:g1");
  EXPECT_EQ(noted.front().theirs, (GroupCopyState{.statement_epoch = 9, .changes_hash = "ef"}));
  EXPECT_EQ(noted.front().peer, "account:bob");
}

TEST(CallConversationNoneTest, NoneStaysNone) {
  EXPECT_EQ(MakeCallConversation(nullptr), nullptr) << "calls then check no group";
}

TEST(CallWordsTest, KindsAndOrders) {
  EXPECT_EQ(ChatKindOf(ThreadKind::Direct), CallChatKind::Direct);
  EXPECT_EQ(ChatKindOf(ThreadKind::Group), CallChatKind::Group);
  EXPECT_EQ(ChatKindOf(ThreadKind::Ai), CallChatKind::Other);
  EXPECT_EQ(CopyOrderOf(GroupCopyOrder::Unknown), CallGroupCopyOrder::Unknown);
  EXPECT_EQ(CopyOrderOf(GroupCopyOrder::Same), CallGroupCopyOrder::Same);
  EXPECT_EQ(CopyOrderOf(GroupCopyOrder::Behind), CallGroupCopyOrder::Behind);
  EXPECT_EQ(CopyOrderOf(GroupCopyOrder::Ahead), CallGroupCopyOrder::Ahead);
}

} // namespace
} // namespace pp::calls_binding

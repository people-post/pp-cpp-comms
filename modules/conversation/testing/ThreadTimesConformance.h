#pragma once

// What a thread store makes of a message's two times (ThreadMessage::timestamp and received_at) and of a message that
// fills a gap: where its chat goes in the list, and where its row goes in the chat. Each store runs these cases, the
// in-memory one in conversation's tests and the app's in its storage tests. Include this in one test file of a binary
// and instantiate the suite:
//   INSTANTIATE_TEST_SUITE_P(Sqlite, ThreadTimesConformance, ::testing::Values(ThreadTimesKind{"Sqlite", make}),
//                            ThreadTimesKindName);
#include "conversation/types/IThreadStore.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <ostream>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

struct ThreadTimesKind {
  std::string name;
  /** An empty store, ready for use; what it needs beside itself goes with it. */
  std::function<std::shared_ptr<IThreadStore>()> make;
};

inline std::string ThreadTimesKindName(const ::testing::TestParamInfo<ThreadTimesKind>& info) {
  return info.param.name;
}
inline void PrintTo(const ThreadTimesKind& kind, std::ostream* os) {
  *os << kind.name;
}

class ThreadTimesConformance : public ::testing::TestWithParam<ThreadTimesKind> {
protected:
  void SetUp() override {
    store_ = GetParam().make();
    ASSERT_TRUE(store_);
  }

  /** A direct chat with `peer`, made for a message on its way: not listed yet. */
  std::string Chat(const std::string& peer) {
    const DirectChatTarget target{
        .peer_identity_kind = "account", .peer_identity_value = peer, .channel = ThreadChannel::E2ePublic};
    auto thread = store_->FindOrCreateDirectThread(target, peer, peer);
    EXPECT_TRUE(thread);
    return thread ? thread->id : std::string();
  }
  /** A message from `chat`'s peer, sent at `sent` and got at `got` (0: a row written here at `sent`). */
  static ThreadMessage Message(const std::string& chat, const std::string& id, const int64_t sent, const int64_t got) {
    ThreadMessage message;
    message.id = id;
    message.thread_id = chat;
    message.sender_contact_id = got == 0 ? kLocalSelfContactId : "account:peer";
    message.text = id;
    message.timestamp = sent;
    message.received_at = got;
    message.delivery = MessageDelivery::Relayed;
    return message;
  }
  Thread ThreadOf(const std::string& chat) const {
    const auto thread = store_->GetThread(chat);
    EXPECT_TRUE(thread && thread->has_value());
    return thread && thread->has_value() ? **thread : Thread{};
  }
  /** The chats, as the list shows them. */
  std::vector<std::string> List() const {
    std::vector<std::string> out;
    const auto threads = store_->ListThreads();
    EXPECT_TRUE(threads);
    for (const Thread& thread : threads.valueOr(std::vector<Thread>{})) {
      out.push_back(thread.id);
    }
    return out;
  }
  /** The chat's messages, in their order, which is a strict one. */
  std::vector<std::string> Rows(const std::string& chat) const {
    std::vector<std::string> out;
    int64_t last = std::numeric_limits<int64_t>::min();
    const auto rows = store_->GetMessages(chat);
    EXPECT_TRUE(rows);
    for (const ThreadMessage& row : rows.valueOr(std::vector<ThreadMessage>{})) {
      EXPECT_GT(row.display_order, last) << row.id;
      last = row.display_order;
      out.push_back(row.id);
    }
    return out;
  }
  ThreadMessage Row(const std::string& chat, const std::string& id) const {
    const auto row = store_->GetMessage(chat, id);
    EXPECT_TRUE(row && row->has_value()) << id;
    return row && row->has_value() ? **row : ThreadMessage{};
  }

  std::shared_ptr<IThreadStore> store_;
};

TEST_P(ThreadTimesConformance, AMessageKeepsBothItsTimes) {
  const std::string chat = Chat("account:a");
  ASSERT_TRUE(store_->AppendMessage(Message(chat, "m1", 500, 900)));
  EXPECT_EQ(Row(chat, "m1").timestamp, 500);
  EXPECT_EQ(Row(chat, "m1").received_at, 900);
  const auto page = store_->GetMessagesPage(chat, std::nullopt);
  ASSERT_TRUE(page && page->size() == 1);
  EXPECT_EQ(page->front().received_at, 900);
}

TEST_P(ThreadTimesConformance, AChatGoesByWhenItsLastMessageCame) {
  const std::string late = Chat("account:late");
  const std::string other = Chat("account:other");
  ASSERT_TRUE(store_->AppendMessage(Message(other, "o1", 800, 800)));
  ASSERT_TRUE(store_->AppendMessage(Message(late, "l1", 500, 900)));
  EXPECT_EQ(List(), (std::vector<std::string>{late, other})) << "sent before the other, got after it";
  EXPECT_EQ(ThreadOf(late).updated_at, 900);
  EXPECT_EQ(ThreadOf(late).last_sent_at, 500);
}

TEST_P(ThreadTimesConformance, ASendersTimeMovesNoChat) {
  const std::string chat = Chat("account:a");
  const std::string other = Chat("account:b");
  ASSERT_TRUE(store_->AppendMessage(Message(chat, "ahead", std::numeric_limits<int64_t>::max(), 800)));
  ASSERT_TRUE(store_->AppendMessage(Message(other, "behind", std::numeric_limits<int64_t>::min(), 900)));
  EXPECT_EQ(List(), (std::vector<std::string>{other, chat}));
  EXPECT_EQ(ThreadOf(chat).updated_at, 800);
  EXPECT_EQ(ThreadOf(chat).last_sent_at, 800) << "no later than it came";
}

TEST_P(ThreadTimesConformance, AmongMessagesOfOneTimeTheLaterSentIsFirst) {
  const std::string older = Chat("account:older");
  const std::string newer = Chat("account:newer");
  ASSERT_TRUE(store_->AppendMessage(Message(newer, "n1", 700, 900)));
  ASSERT_TRUE(store_->AppendMessage(Message(older, "o1", 600, 900)));
  EXPECT_EQ(List(), (std::vector<std::string>{newer, older}));
  ASSERT_TRUE(store_->AppendMessage(Message(older, "o2", 750, 900)));
  EXPECT_EQ(List(), (std::vector<std::string>{older, newer}));
  ASSERT_TRUE(store_->AppendMessage(Message(newer, "n2", 100, 901)));
  EXPECT_EQ(List(), (std::vector<std::string>{newer, older})) << "what came after them is above them";
}

TEST_P(ThreadTimesConformance, AChatNeverMovesBack) {
  const std::string chat = Chat("account:a");
  ASSERT_TRUE(store_->AppendMessage(Message(chat, "m1", 850, 900)));
  ASSERT_TRUE(store_->AppendMessage(Message(chat, "here", 700, 0)));
  EXPECT_EQ(ThreadOf(chat).updated_at, 900);
  EXPECT_EQ(ThreadOf(chat).last_sent_at, 850);
  EXPECT_EQ(ThreadOf(chat).preview, "here");
  ASSERT_TRUE(store_->AppendMessage(Message(chat, "m2", 800, 900)));
  EXPECT_EQ(ThreadOf(chat).last_sent_at, 850) << "nor within one time";
}

// A chat made for the message has no place of its own, whatever its row says: the message gives it one.
TEST_P(ThreadTimesConformance, AChatNotListedYetTakesItsFirstMessagesTime) {
  const std::string chat = Chat("account:a");
  ASSERT_GT(ThreadOf(chat).updated_at, 900);
  ASSERT_TRUE(store_->AppendMessage(Message(chat, "m1", 850, 900)));
  EXPECT_EQ(ThreadOf(chat).updated_at, 900);
  EXPECT_EQ(ThreadOf(chat).last_sent_at, 850);
  EXPECT_TRUE(ThreadOf(chat).listed);
}

TEST_P(ThreadTimesConformance, AMessageThatFillsAGapGoesToItsPlaceAndMovesNoChat) {
  const std::string chat = Chat("account:a");
  for (const char* id : {"m1", "m3", "m4"}) {
    ASSERT_TRUE(store_->AppendMessage(Message(chat, id, 800, 900)));
  }
  const auto placed = store_->InsertMessageBefore(Message(chat, "m2", 790, 950), "m3");
  ASSERT_TRUE(placed) << placed.error().message;
  EXPECT_EQ(Rows(chat), (std::vector<std::string>{"m1", "m2", "m3", "m4"}));
  EXPECT_EQ(Row(chat, "m2").display_order, placed->display_order);
  EXPECT_EQ(Row(chat, "m2").received_at, 950);
  EXPECT_EQ(ThreadOf(chat).updated_at, 900);
  EXPECT_EQ(ThreadOf(chat).last_sent_at, 800);
  EXPECT_EQ(ThreadOf(chat).preview, "m4");

  ASSERT_TRUE(store_->InsertMessageBefore(Message(chat, "m0", 700, 950), "m1"));
  ASSERT_TRUE(store_->AppendMessage(Message(chat, "m5", 960, 970)));
  EXPECT_EQ(Rows(chat), (std::vector<std::string>{"m0", "m1", "m2", "m3", "m4", "m5"}));
  EXPECT_EQ(ThreadOf(chat).updated_at, 970);
}

TEST_P(ThreadTimesConformance, APlaceBeforeARowNotHeldIsTheNewest) {
  const std::string chat = Chat("account:a");
  ASSERT_TRUE(store_->AppendMessage(Message(chat, "m1", 800, 900)));
  ASSERT_TRUE(store_->InsertMessageBefore(Message(chat, "m2", 790, 950), "gone"));
  EXPECT_EQ(Rows(chat), (std::vector<std::string>{"m1", "m2"}));
  EXPECT_EQ(ThreadOf(chat).updated_at, 950);
  EXPECT_EQ(ThreadOf(chat).preview, "m2");
}

TEST_P(ThreadTimesConformance, AMessageHeldAlreadyIsNotPlacedAgain) {
  const std::string chat = Chat("account:a");
  const ThreadMessage first = Message(chat, "m1", 800, 900);
  ASSERT_TRUE(store_->AppendMessage(first));
  ASSERT_TRUE(store_->AppendMessage(Message(chat, "m2", 800, 900)));
  const int64_t order = Row(chat, "m2").display_order;
  EXPECT_FALSE(store_->InsertMessageBefore(first, "m2"));
  EXPECT_EQ(Rows(chat), (std::vector<std::string>{"m1", "m2"}));
  EXPECT_EQ(Row(chat, "m2").display_order, order) << "no row moved for it";
}

TEST_P(ThreadTimesConformance, ASummaryThatCoversThePlaceIsForgotten) {
  const std::string chat = Chat("account:a");
  for (const char* id : {"m1", "m3", "m4"}) {
    ASSERT_TRUE(store_->AppendMessage(Message(chat, id, 800, 900)));
  }
  const auto through = [&](const char* id) {
    ConversationSummary summary;
    summary.text = "so far";
    summary.compacted_through_display_order = Row(chat, id).display_order;
    EXPECT_TRUE(store_->SetThreadMemory(chat, summary));
  };
  const auto summary = [&] { return store_->GetThreadMemory(chat).value(); };
  through("m1");
  ASSERT_TRUE(store_->InsertMessageBefore(Message(chat, "m2", 790, 950), "m3"));
  ASSERT_TRUE(summary()) << "it ends before the place";
  EXPECT_EQ(summary()->compacted_through_display_order.value(), Row(chat, "m1").display_order);
  through("m3");
  ASSERT_TRUE(store_->InsertMessageBefore(Message(chat, "m2b", 790, 950), "m3"));
  EXPECT_FALSE(summary()) << "it ends at the row after the place";
  through("m4");
  ASSERT_TRUE(store_->InsertMessageBefore(Message(chat, "m0", 700, 950), "m1"));
  EXPECT_FALSE(summary());
}

// A chat's row read before a message came and written after it does not take the chat back.
TEST_P(ThreadTimesConformance, AnOlderRowWrittenBackLeavesTheChatsTimesAndPreview) {
  const std::string chat = Chat("account:a");
  ASSERT_TRUE(store_->AppendMessage(Message(chat, "m1", 800, 900)));
  Thread before = ThreadOf(chat);
  ASSERT_TRUE(store_->AppendMessage(Message(chat, "m2", 850, 950)));
  before.unread_count = 3;
  ASSERT_TRUE(store_->UpsertThread(before));
  EXPECT_EQ(ThreadOf(chat).updated_at, 950);
  EXPECT_EQ(ThreadOf(chat).last_sent_at, 850);
  EXPECT_EQ(ThreadOf(chat).preview, "m2");
  EXPECT_EQ(ThreadOf(chat).unread_count, 3) << "the rest is written";

  Thread now = ThreadOf(chat);
  now.updated_at = 1000;
  now.preview = "later";
  ASSERT_TRUE(store_->UpsertThread(now));
  EXPECT_EQ(ThreadOf(chat).updated_at, 1000);
  EXPECT_EQ(ThreadOf(chat).preview, "later");
}

TEST_P(ThreadTimesConformance, ARewrittenRowKeepsWhenItCameAndItsPlace) {
  const std::string chat = Chat("account:a");
  ASSERT_TRUE(store_->AppendMessage(Message(chat, "m1", 800, 900)));
  ASSERT_TRUE(store_->AppendMessage(Message(chat, "m2", 800, 900)));
  const int64_t order = Row(chat, "m1").display_order;
  for (const int64_t got : {int64_t{0}, int64_t{100}, int64_t{2000}}) {
    ThreadMessage again = Message(chat, "m1", 800, got);
    again.text = "again";
    ASSERT_TRUE(store_->UpdateMessage(again));
    EXPECT_EQ(Row(chat, "m1").received_at, 900) << got;
    ASSERT_TRUE(store_->UpsertMessage(again));
    EXPECT_EQ(Row(chat, "m1").received_at, 900) << got;
  }
  EXPECT_EQ(Row(chat, "m1").text, "again");
  EXPECT_EQ(Row(chat, "m1").display_order, order);
}

} // namespace pp::conversation

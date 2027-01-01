#pragma once

// What a store of unread mentions does (IThreadMentionsStore): each one runs these cases, the in-memory one in
// messaging's tests and the app's in its storage tests. Include this in one test file of a binary and instantiate the
// suite:
//   INSTANTIATE_TEST_SUITE_P(Sqlite, ThreadMentionsConformance, ::testing::Values(ThreadMentionsKind{"Sqlite", make}),
//                            ThreadMentionsKindName);
#include "messaging/types/IThreadMentionsStore.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <set>
#include <string>
#include "messaging/types/Names.h"

namespace pp::messaging {

struct ThreadMentionsKind {
  std::string name;
  /** An empty store; what it needs beside itself goes with it. */
  std::function<std::shared_ptr<IThreadMentionsStore>()> make;
};

inline std::string ThreadMentionsKindName(const ::testing::TestParamInfo<ThreadMentionsKind>& info) {
  return info.param.name;
}
inline void PrintTo(const ThreadMentionsKind& kind, std::ostream* os) {
  *os << kind.name;
}

class ThreadMentionsConformance : public ::testing::TestWithParam<ThreadMentionsKind> {
protected:
  using Mention = IThreadMentionsStore::Mention;

  void SetUp() override {
    store_ = GetParam().make();
    ASSERT_TRUE(store_);
  }
  /** Notes `id` in `chat`, sent at `sent` and got at `got`. */
  void Add(const std::string& chat, const std::string& id, const int64_t got, const int64_t sent) {
    ASSERT_TRUE(store_->Add({.thread_id = chat, .message_id = id, .received_at = got, .sent_at = sent}));
  }
  std::string Oldest(const std::string& chat) const { return store_->Oldest(chat).value().value_or("none"); }
  std::string Latest() const {
    const std::optional<Mention> latest = store_->Latest().value();
    return latest ? latest->message_id : "none";
  }

  std::shared_ptr<IThreadMentionsStore> store_;
};

TEST_P(ThreadMentionsConformance, MentionsGoByWhenTheyCame) {
  Add("hike", "came-second", 900, 100);
  Add("hike", "came-first", 800, std::numeric_limits<int64_t>::max());
  Add("books", "came-third", 950, std::numeric_limits<int64_t>::min());
  EXPECT_EQ(Oldest("hike"), "came-first");
  EXPECT_EQ(Latest(), "came-third");
}

TEST_P(ThreadMentionsConformance, MentionsOfOneTimeGoByWhenTheyWereSent) {
  Add("hike", "later", 900, 700);
  Add("hike", "sooner", 900, 600);
  Add("books", "last", 900, 800);
  EXPECT_EQ(Oldest("hike"), "sooner");
  EXPECT_EQ(Latest(), "last");
}

TEST_P(ThreadMentionsConformance, MentionsWithTheSameTimesGoByTheirIds) {
  Add("hike", "b", 900, 700);
  Add("hike", "a", 900, 700);
  Add("books", "c", 900, 700);
  EXPECT_EQ(Oldest("hike"), "a");
  EXPECT_EQ(Latest(), "c");
}

TEST_P(ThreadMentionsConformance, TheLatestHasItsTimes) {
  Add("hike", "m1", 900, 700);
  EXPECT_EQ(store_->Latest().value(),
            (Mention{.thread_id = "hike", .message_id = "m1", .received_at = 900, .sent_at = 700}));
  ASSERT_TRUE(store_->MarkThreadRead("hike"));
  EXPECT_EQ(store_->Latest().value(),
            (Mention{.thread_id = "hike", .message_id = "m1", .received_at = 900, .sent_at = 700}))
      << "the newest read one too";
  EXPECT_EQ((Mention{.received_at = 900, .sent_at = 700}.SentShownMs()), 700);
  EXPECT_EQ((Mention{.received_at = 900, .sent_at = 2000}.SentShownMs()), 900) << "never later than it came";
}

TEST_P(ThreadMentionsConformance, AMessageIsNotedOnce) {
  Add("hike", "m1", 900, 700);
  Add("hike", "m2", 950, 710);
  Add("hike", "m1", 990, 700);
  EXPECT_EQ(Latest(), "m2") << "a copy coming again does not move it";
  EXPECT_EQ(store_->Counts().value(), (std::map<std::string, int>{{"hike", 2}}));
}

TEST_P(ThreadMentionsConformance, AnOpenedChatKeepsItsNewestReadOne) {
  Add("hike", "newest", 900, 100);
  Add("hike", "older", 800, 500);
  ASSERT_TRUE(store_->MarkThreadRead("hike"));
  EXPECT_TRUE(store_->Threads()->empty());
  EXPECT_EQ(Oldest("hike"), "none");
  EXPECT_EQ(Latest(), "newest");
  Add("hike", "held-back", 850, 950);
  ASSERT_TRUE(store_->MarkThreadRead("hike"));
  EXPECT_EQ(Latest(), "newest") << "read after it, came before it";
}

TEST_P(ThreadMentionsConformance, ADeletedMessageOrChatLeavesNone) {
  Add("hike", "m1", 800, 800);
  Add("hike", "m2", 900, 900);
  Add("books", "b1", 700, 700);
  ASSERT_TRUE(store_->DropMessage("hike", "m1"));
  EXPECT_EQ(Oldest("hike"), "m2");
  ASSERT_TRUE(store_->MarkThreadRead("hike"));
  ASSERT_TRUE(store_->DropMessage("hike", "m2"));
  EXPECT_EQ(Latest(), "b1");
  ASSERT_TRUE(store_->DropThread("books"));
  EXPECT_EQ(Latest(), "none");
  EXPECT_TRUE(store_->Threads()->empty());
}

} // namespace pp::messaging

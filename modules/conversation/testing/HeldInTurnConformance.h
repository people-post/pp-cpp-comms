#pragma once

// How far a store holds a sender's numbers one after another (IThreadSync::LastHeldInTurn). Each store runs these
// cases, the in-memory one in conversation's tests and the app's in its storage tests. Include this in one test file of
// a binary and instantiate the suite:
//   INSTANTIATE_TEST_SUITE_P(Sqlite, HeldInTurnConformance, ::testing::Values(HeldInTurnKind{"Sqlite", make}),
//                            HeldInTurnKindName);
#include "conversation/types/IThreadStore.h"
#include "delivery/types/MessagingLimits.h"
#include "delivery/types/ThreadChannel.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include "conversation/types/Names.h"

namespace pp::conversation {

struct HeldInTurnKind {
  std::string name;
  /** An empty store; what it needs beside itself goes with it. */
  std::function<std::shared_ptr<IThreadStore>()> make;
};

inline std::string HeldInTurnKindName(const ::testing::TestParamInfo<HeldInTurnKind>& info) {
  return info.param.name;
}
inline void PrintTo(const HeldInTurnKind& kind, std::ostream* os) {
  *os << kind.name;
}

class HeldInTurnConformance : public ::testing::TestWithParam<HeldInTurnKind> {
protected:
  void SetUp() override {
    store_ = GetParam().make();
    ASSERT_TRUE(store_);
    chat_ = Chat("account:peer");
  }

  std::string Chat(const std::string& peer) {
    const DirectChatTarget target{
        .peer_identity_kind = "account", .peer_identity_value = peer, .channel = ThreadChannel::E2e};
    const auto thread = store_->FindOrCreateDirectThread(target, "contact:" + peer, "A chat");
    EXPECT_TRUE(thread);
    return thread ? thread->id : std::string();
  }
  /** A message of the peer's at `seq`, changed by `change` before it is stored. */
  void Hold(const uint64_t seq, const std::function<void(ThreadMessage&)>& change = {}) {
    ThreadMessage row;
    row.id = "message-" + std::to_string(++rows_);
    row.thread_id = chat_;
    row.text = "text";
    row.sender_contact_id = kPeer;
    row.timestamp = 1'760'000'000'000 + static_cast<int64_t>(rows_);
    row.relay_visible = true;
    row.delivery = MessageDelivery::Local;
    row.session_epoch = 1;
    row.sender_seq = seq;
    if (change) {
      change(row);
    }
    ASSERT_TRUE(store_->AppendMessage(row));
  }
  uint64_t Last(const std::optional<uint64_t> first, const std::optional<uint64_t> last = std::nullopt,
                const std::string& device = {}) const {
    SeqRangeQuery query;
    query.session_epoch = 1;
    query.seq_owner_contact_id = kPeer;
    query.sender_device = device;
    query.min_sender_seq = first;
    query.max_sender_seq = last;
    query.limit = 1;         // neither is read
    query.ascending = false; //
    const auto through = store_->LastHeldInTurn(chat_, query);
    EXPECT_TRUE(through);
    return through.valueOr(0);
  }

  static constexpr const char* kPeer = "contact:account:peer";
  std::shared_ptr<IThreadStore> store_;
  std::string chat_;
  size_t rows_ = 0;
};

TEST_P(HeldInTurnConformance, TheLastBeforeTheFirstMissing) {
  for (const uint64_t seq : {3u, 1u, 2u, 5u, 6u}) { // in the order they came, not their numbers'
    Hold(seq);
  }
  EXPECT_EQ(Last(1), 3u);
  EXPECT_EQ(Last(2), 3u);
  EXPECT_EQ(Last(5), 6u);
  EXPECT_EQ(Last(std::nullopt), 3u) << "from 1";
  EXPECT_EQ(Last(0), 3u) << "no message has 0";
}

TEST_P(HeldInTurnConformance, TheOneBeforeTheFirstWhenThatIsNotHeld) {
  EXPECT_EQ(Last(1), 0u) << "an empty chat";
  Hold(5);
  EXPECT_EQ(Last(4), 3u);
  EXPECT_EQ(Last(6), 5u);
  EXPECT_EQ(Last(kMaxSenderSeq), kMaxSenderSeq - 1);
}

TEST_P(HeldInTurnConformance, NoFurtherThanItIsAsked) {
  for (uint64_t seq = 1; seq <= 5; ++seq) {
    Hold(seq);
  }
  EXPECT_EQ(Last(1, 3), 3u);
  EXPECT_EQ(Last(2, 2), 2u);
  EXPECT_EQ(Last(1, 9), 5u);
  EXPECT_EQ(Last(3, 2), 2u) << "no number is asked about: the one before the first";
  EXPECT_EQ(Last(4, 1), 3u);
}

TEST_P(HeldInTurnConformance, OverManyMessages) {
  for (uint64_t seq = 1; seq <= 320; ++seq) {
    if (seq != 251) {
      Hold(seq);
    }
  }
  EXPECT_EQ(Last(1), 250u);
  EXPECT_EQ(Last(252), 320u);
}

TEST_P(HeldInTurnConformance, TwoMessagesAtOneNumberCountOnce) {
  for (const uint64_t seq : {1u, 2u, 2u, 3u}) {
    Hold(seq);
  }
  EXPECT_EQ(Last(1), 3u);
}

TEST_P(HeldInTurnConformance, TheHighestNumberIsReached) {
  Hold(kMaxSenderSeq - 1);
  Hold(kMaxSenderSeq);
  EXPECT_EQ(Last(kMaxSenderSeq - 1), kMaxSenderSeq);
  EXPECT_EQ(Last(kMaxSenderSeq, kMaxSenderSeq), kMaxSenderSeq);
}

// Another sender's, epoch's or device's, one that is this device's alone, and another chat's do not fill a place.
TEST_P(HeldInTurnConformance, OnlyTheNumberingAskedAbout) {
  Hold(1);
  Hold(3);
  Hold(2, [](ThreadMessage& row) { row.sender_contact_id = kLocalSelfContactId; });
  Hold(2, [](ThreadMessage& row) { row.session_epoch = 2; });
  Hold(2, [](ThreadMessage& row) { row.sender_device = "a-device"; });
  Hold(2, [](ThreadMessage& row) { row.relay_visible = false; });
  Hold(2, [other = Chat("account:other")](ThreadMessage& row) { row.thread_id = other; });
  EXPECT_EQ(Last(1), 1u);
  EXPECT_EQ(Last(2, std::nullopt, "a-device"), 2u);
  EXPECT_EQ(Last(1, std::nullopt, "a-device"), 0u);
}

// A deleted message keeps its place.
TEST_P(HeldInTurnConformance, ADeletedOneIsHeld) {
  Hold(1);
  Hold(2, [](ThreadMessage& row) {
    row.content_type = ChatContentType::Deleted;
    row.text.clear();
  });
  Hold(3);
  EXPECT_EQ(Last(1), 3u);
}

} // namespace pp::conversation

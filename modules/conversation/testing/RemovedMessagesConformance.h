#pragma once

// What a thread store remembers of a chat that was cleared or deleted (IThreadTranscript::WasMessageRemoved). Each store
// runs these cases, the in-memory one in conversation's tests and the app's in its storage tests. Include this in one
// test file of a binary and instantiate the suite:
//   INSTANTIATE_TEST_SUITE_P(Sqlite, RemovedMessagesConformance, RemovedMessagesCases({"Sqlite", make}),
//                            RemovedMessagesCaseName);
// A store that is kept on disk also answers after it was closed and opened again: `reopen`.
#include "conversation/types/IThreadStore.h"
#include "delivery/types/ReactionTypes.h"
#include "delivery/types/ThreadChannel.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <ostream>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include "conversation/types/Names.h"

namespace pp::conversation {

struct RemovedMessagesKind {
  std::string name;
  /** An empty store; what it needs beside itself goes with it. */
  std::function<std::shared_ptr<IThreadStore>()> make;
  /** The same store, closed and opened again. Empty: it is kept in memory only. */
  std::function<std::shared_ptr<IThreadStore>(std::shared_ptr<IThreadStore>)> reopen = {};
};
enum class RemovedChat { Public, Private, Group };
enum class RemovedBy { Clear, Delete };
using RemovedMessagesCase = std::tuple<RemovedMessagesKind, RemovedChat, RemovedBy>;

inline void PrintTo(const RemovedMessagesKind& kind, std::ostream* os) {
  *os << kind.name;
}
inline void PrintTo(const RemovedChat& chat, std::ostream* os) {
  static constexpr const char* kChats[] = {"Public", "Private", "Group"};
  *os << kChats[static_cast<int>(chat)];
}
inline void PrintTo(const RemovedBy& by, std::ostream* os) {
  *os << (by == RemovedBy::Clear ? "Cleared" : "Deleted");
}
inline std::string RemovedMessagesCaseName(const ::testing::TestParamInfo<RemovedMessagesCase>& info) {
  std::ostringstream name;
  PrintTo(std::get<0>(info.param), &name);
  PrintTo(std::get<1>(info.param), &name);
  PrintTo(std::get<2>(info.param), &name);
  return name.str();
}
/** Every chat, cleared and deleted, on `kind`. */
inline auto RemovedMessagesCases(RemovedMessagesKind kind) {
  return ::testing::Combine(::testing::Values(std::move(kind)),
                            ::testing::Values(RemovedChat::Public, RemovedChat::Private, RemovedChat::Group),
                            ::testing::Values(RemovedBy::Clear, RemovedBy::Delete));
}

class RemovedMessagesConformance : public ::testing::TestWithParam<RemovedMessagesCase> {
protected:
  void SetUp() override {
    store_ = std::get<0>(GetParam()).make();
    ASSERT_TRUE(store_);
    chat_ = Chat();
  }

  /** The chat, made when there is none. */
  std::string Chat() {
    const RemovedChat kind = std::get<1>(GetParam());
    const DirectChatTarget peer{
        .peer_identity_kind = "account",
        .peer_identity_value = kPeer,
        .channel = kind == RemovedChat::Private ? ThreadChannel::E2e : ThreadChannel::E2ePublic};
    const auto thread = kind == RemovedChat::Group
                            ? store_->FindOrCreateGroupThread("group-1", "A group", {kPeer, kOther})
                            : store_->FindOrCreateDirectThread(peer, "contact:peer", "A chat");
    EXPECT_TRUE(thread);
    return thread ? thread->id : std::string();
  }
  /** `sender`'s message as a row of the chat holds it: a direct chat's names the peer by its contact id. */
  ThreadMessage Row(const std::string& id, const std::string& sender) {
    ThreadMessage row;
    row.id = id;
    row.thread_id = chat_;
    row.text = "text";
    row.sender_contact_id =
        sender == kPeer && std::get<1>(GetParam()) != RemovedChat::Group ? std::string("contact:peer") : sender;
    row.timestamp = 1'760'000'000'000 + static_cast<int64_t>(++rows_);
    row.relay_visible = true;
    row.delivery = MessageDelivery::Relayed;
    row.session_epoch = 1;
    row.sender_seq = rows_;
    return row;
  }
  /** A row of `sender` about its message `target`: a withdrawal, a reaction or an edit. */
  ThreadMessage About(const std::string& target, const char* annotation, const std::string& sender) {
    ThreadMessage row = Row("about-" + target, sender);
    row.content_type = ChatContentType::Annotation;
    row.text.clear();
    row.target_message_id = target;
    row.payload_json = BuildReactionPayloadJson(annotation, target, "");
    return row;
  }
  void Remove() {
    if (std::get<2>(GetParam()) == RemovedBy::Clear) {
      ASSERT_TRUE(store_->ClearMessages(chat_, ClearMessagesOptions{}));
    } else {
      ASSERT_TRUE(store_->DeleteThread(chat_));
    }
    if (const auto& reopen = std::get<0>(GetParam()).reopen) {
      store_ = reopen(std::move(store_));
      ASSERT_TRUE(store_);
    }
    chat_ = Chat();
  }
  bool Removed(const std::string& sender, const std::string& id) const {
    const auto removed = store_->WasMessageRemoved(sender, id);
    EXPECT_TRUE(removed);
    return removed && *removed;
  }

  static constexpr const char* kPeer = "account:peer";
  static constexpr const char* kOther = "account:other";
  std::shared_ptr<IThreadStore> store_;
  std::string chat_;
  uint64_t rows_ = 0;
};

TEST_P(RemovedMessagesConformance, AMessageOfTheChatIsNotStoredAgain) {
  ASSERT_TRUE(store_->AppendMessage(Row("message-1", kPeer)));
  Remove();
  EXPECT_TRUE(Removed(kPeer, "message-1"));
  EXPECT_FALSE(store_->AppendMessage(Row("message-1", kPeer)));
  EXPECT_FALSE(Removed(kOther, "message-1")) << "an id is its sender's";
  EXPECT_FALSE(Removed(kPeer, "message-2"));
  EXPECT_TRUE(store_->AppendMessage(Row("message-2", kPeer)));
}

TEST_P(RemovedMessagesConformance, AMessageWithdrawnBeforeItCameStaysWithdrawn) {
  ASSERT_TRUE(store_->AppendMessage(About("message-1", kAnnotationTypeRetract, kPeer)));
  Remove();
  EXPECT_TRUE(Removed(kPeer, "message-1"));
  EXPECT_FALSE(store_->AppendMessage(Row("message-1", kPeer)));
  EXPECT_FALSE(Removed(kOther, "message-1")) << "a withdrawal is of its sender's own message";
}

TEST_P(RemovedMessagesConformance, OurMessageWithdrawnFromAnotherDeviceStaysWithdrawn) {
  ASSERT_TRUE(store_->AppendMessage(About("message-1", kAnnotationTypeRetract, kLocalSelfContactId)));
  Remove();
  EXPECT_TRUE(Removed(kLocalSelfContactId, "message-1"));
  EXPECT_FALSE(Removed(kPeer, "message-1"));
}

TEST_P(RemovedMessagesConformance, AMessageAReactionNamesIsNotRemoved) {
  ASSERT_TRUE(store_->AppendMessage(About("message-1", kAnnotationTypeReaction, kPeer)));
  Remove();
  EXPECT_FALSE(Removed(kPeer, "message-1"));
  EXPECT_TRUE(store_->AppendMessage(Row("message-1", kPeer)));
}

TEST_P(RemovedMessagesConformance, AMessageEditedBeforeItCameIsRemovedInAPrivateChatOnly) {
  ASSERT_TRUE(store_->AppendMessage(About("message-1", kAnnotationTypeEdit, kPeer)));
  Remove();
  const bool removed = std::get<1>(GetParam()) == RemovedChat::Private;
  EXPECT_EQ(Removed(kPeer, "message-1"), removed);
  EXPECT_EQ(static_cast<bool>(store_->AppendMessage(Row("message-1", kPeer))), !removed);
  EXPECT_FALSE(Removed(kOther, "message-1")) << "an edit is of its sender's own message";
}

} // namespace pp::conversation

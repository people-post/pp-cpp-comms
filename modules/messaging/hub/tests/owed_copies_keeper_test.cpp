// What a recipient's devices are owed: which copies go when a link is up or a relay takes mail for them again, in what
// portions, what is judged before they go, and what each end of a send does to the row that remembers it.
#include "messaging/hub/OwedCopies.h"

#include "conversation/OwedCopyMemory.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "core/crypto/CryptoConstants.h"

#include <gtest/gtest.h>

#include <deque>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

constexpr int64_t kNow = 1'800'000'000'000;
constexpr char kBo[] = "account:bo";
constexpr char kGroup[] = "group:g";
using End = OwedCopies::End;
using May = OwedCopies::May;
using Way = OwedCopies::Way;

/** The rows, with a delete that may fail. */
class Rows final : public OwedCopyMemory {
public:
  Roe<void> Forget(const OwedCopy& copy) const override {
    return stuck ? Roe<void>(Error("disk full")) : OwedCopyMemory::Forget(copy);
  }
  bool stuck = false;
};

class OwedCopiesKeeperTest : public ::testing::Test {
protected:
  OwedCopiesKeeperTest() {
    EXPECT_TRUE(store_.SetDek(ByteVector(kDataEncryptionKeySize, 3)));
    chat_ = *store_.FindOrCreateDirectThread(
        {.peer_identity_kind = "account", .peer_identity_value = kBo, .channel = ThreadChannel::E2ePublic}, "", "Bo");
    group_ = *store_.FindOrCreateGroupThread(kGroup, "g", {});
    Open();
  }

  /** The device's start: nothing of an earlier run but the stores. */
  void Open() {
    owed_.reset();
    jobs_.clear();
    owed_ = std::make_unique<OwedCopies>(
        &rows_, store_,
        OwedCopies::Ports{
            .devices =
                [this](const std::string&) {
                  std::vector<AccountCardDevice> listed;
                  for (const std::string& device : card_) {
                    listed.push_back({.peer_id = device});
                  }
                  return listed;
                },
            .linked = [this](const std::string& device) { return links_.contains(device); },
            .may_send = [this](
                            const Thread& thread,
                            const std::string&) { return thread.kind == ThreadKind::Group ? may_group_ : may_chat_; },
            .grant_held = [this](const std::string&) { return grant_; },
            .send = [this](const OwedCopies::Owed& owed, const Way way) -> Roe<void> {
              if (!sends_) {
                return Error("not sealed");
              }
              EXPECT_EQ(owed.message.thread_id, owed.thread.id);
              sent_.push_back(owed.device.peer_id + " " + owed.message.id + (way == Way::Link ? " link" : " relay"));
              return {};
            },
            .post = [this](std::function<void()> job) { jobs_.push_back(std::move(job)); },
            .now_ms = [this] { return now_; }});
  }

  void Run() {
    for (int n = 0; n < 10'000 && !jobs_.empty(); ++n) {
      const auto job = std::move(jobs_.front());
      jobs_.pop_front();
      job();
    }
    ASSERT_TRUE(jobs_.empty()) << "it goes on for ever";
  }

  void Write(const std::string& id, const Thread& thread, const int64_t at = kNow,
             const ChatContentType type = ChatContentType::Text) {
    ThreadMessage message;
    message.id = id;
    message.thread_id = thread.id;
    message.sender_contact_id = kLocalSelfContactId;
    message.content_type = type;
    message.text = "text " + id;
    message.timestamp = at;
    message.delivery = MessageDelivery::Relayed;
    message.relay_visible = true;
    ASSERT_TRUE(store_.AppendMessage(message));
  }
  void Mark(const std::string& id, const MessageDelivery delivery) {
    ASSERT_TRUE(store_.UpdateMessageDelivery(chat_.id, id, delivery, std::nullopt, /*unless_delivered=*/false));
  }
  /** `id` went out in Bo's chat, and not to `devices`. */
  void Owe(const std::string& id, const std::vector<std::string>& devices, const int64_t at = kNow) {
    Write(id, chat_, at);
    owed_->Unreached(chat_, kBo, id, devices);
  }
  void Sync() {
    owed_->LinksUp();
    Run();
  }
  void RelayTakesMail() {
    owed_->RelayTook(kBo);
    Run();
  }
  void Ends(const std::string& device, const std::string& id, const End end) {
    owed_->Ended(device, id, end);
    Run();
  }
  using Sent = std::vector<std::string>;
  Sent TakeSent() { return std::exchange(sent_, {}); }
  size_t RowCount() { return rows_.ListFor(kBo)->size(); }

  InMemoryConversationStore store_;
  Rows rows_;
  Thread chat_;
  Thread group_;
  std::vector<std::string> card_ = {"phone", "laptop"};
  std::set<std::string> links_;
  May may_chat_ = May::Go;
  May may_group_ = May::Go;
  bool sends_ = true;
  bool grant_ = true;
  int64_t now_ = kNow;
  std::deque<std::function<void()>> jobs_;
  Sent sent_;
  std::unique_ptr<OwedCopies> owed_;
};

TEST_F(OwedCopiesKeeperTest, ASyncSendsToTheLinkedDevicesAlone) {
  Owe("m1", {"phone", "laptop"}, kNow - 2);
  Owe("m2", {"laptop"}, kNow - 1);
  EXPECT_EQ(TakeSent(), Sent{}) << "nothing goes when it is noted";
  Sync();
  EXPECT_EQ(TakeSent(), Sent{});
  links_ = {"laptop"};
  Sync();
  EXPECT_EQ(TakeSent(), (Sent{"laptop m1 link", "laptop m2 link"})) << "oldest first";
  Sync();
  EXPECT_EQ(TakeSent(), Sent{}) << "on their way";
  Ends("laptop", "m1", End::Took);
  Ends("laptop", "m2", End::Took);
  EXPECT_EQ(TakeSent(), Sent{});
  EXPECT_EQ(RowCount(), 1u) << "the phone's";
  EXPECT_TRUE(owed_->Any());
}

TEST_F(OwedCopiesKeeperTest, ARelayThatTakesMailGetsAllOfItTenAtATime) {
  for (int n = 0; n < 23; ++n) {
    Owe("m" + std::to_string(100 + n), {"laptop"}, kNow - 100 + n);
  }
  RelayTakesMail();
  size_t next = 100;
  for (const size_t portion : {10u, 10u, 3u}) {
    const Sent sent = TakeSent();
    ASSERT_EQ(sent.size(), portion);
    for (size_t n = 0; n < portion; ++n, ++next) {
      EXPECT_EQ(sent[n], "laptop m" + std::to_string(next) + " relay");
      EXPECT_EQ(sent_.size(), 0u) << "the next go once these have ended";
      Ends("laptop", "m" + std::to_string(next), End::Took);
    }
  }
  EXPECT_EQ(TakeSent(), Sent{});
  EXPECT_EQ(RowCount(), 0u);
  EXPECT_FALSE(owed_->Any());
}

TEST_F(OwedCopiesKeeperTest, OneThatDoesNotGoWaitsWithTheRestForTheNextOccasion) {
  for (int n = 0; n < 12; ++n) {
    Owe("m" + std::to_string(100 + n), {"laptop"}, kNow - 100 + n);
  }
  RelayTakesMail();
  for (int n = 0; n < 10; ++n) {
    Ends("laptop", "m" + std::to_string(100 + n), n == 4 ? End::NotNow : End::Took);
  }
  EXPECT_EQ(TakeSent().size(), 10u) << "no more of them, and not the one again";
  EXPECT_EQ(RowCount(), 3u);
  RelayTakesMail();
  EXPECT_EQ(TakeSent(), (Sent{"laptop m104 relay", "laptop m110 relay", "laptop m111 relay"}));
}

TEST_F(OwedCopiesKeeperTest, OneThatCannotBeSealedStopsThePortion) {
  Owe("m1", {"laptop"});
  sends_ = false;
  RelayTakesMail();
  EXPECT_EQ(RowCount(), 1u);
  sends_ = true;
  RelayTakesMail();
  EXPECT_EQ(TakeSent(), (Sent{"laptop m1 relay"}));
}

TEST_F(OwedCopiesKeeperTest, ARelayAskedWhileALinksPortionRunsIsNotLost) {
  Owe("m1", {"phone", "laptop"});
  links_ = {"phone"};
  Sync();
  EXPECT_EQ(TakeSent(), (Sent{"phone m1 link"}));
  RelayTakesMail();
  Sync();
  EXPECT_EQ(TakeSent(), Sent{}) << "after what is on its way";
  Ends("phone", "m1", End::Took);
  EXPECT_EQ(TakeSent(), (Sent{"laptop m1 relay"}));
}

TEST_F(OwedCopiesKeeperTest, WhatMayGoNoMoreIsForgottenWhenItsTurnComes) {
  Owe("deleted", {"laptop"});
  ThreadMessage gone = **store_.GetMessage(chat_.id, "deleted");
  gone.thread_id = chat_.id;
  gone.content_type = ChatContentType::Deleted;
  ASSERT_TRUE(store_.UpdateMessage(gone));
  Owe("failed", {"laptop"});
  Mark("failed", MessageDelivery::Failed);
  Owe("dropped device", {"tablet"});
  Owe("old", {"laptop"}, kNow - kOwedCopyKeptMs - 1);
  Owe("just in time", {"laptop"}, kNow - kOwedCopyKeptMs);
  EXPECT_EQ(RowCount(), 5u);
  RelayTakesMail();
  EXPECT_EQ(TakeSent(), (Sent{"laptop just in time relay"}));
  EXPECT_EQ(RowCount(), 1u);
}

TEST_F(OwedCopiesKeeperTest, WhatIsTooOldEndsThoughNoCardIsKeptNow) {
  Owe("old", {"laptop"}, kNow - kOwedCopyKeptMs - 1);
  card_.clear();
  Sync();
  EXPECT_EQ(RowCount(), 0u);
  EXPECT_FALSE(owed_->Any());
}

TEST_F(OwedCopiesKeeperTest, WhatOnlyCannotGoNowStays) {
  Owe("m1", {"laptop"});
  Mark("m1", MessageDelivery::Pending); // another device's copy is still on its way
  RelayTakesMail();
  EXPECT_EQ(TakeSent(), Sent{});
  Mark("m1", MessageDelivery::Relayed);
  may_chat_ = May::NotNow;
  RelayTakesMail();
  EXPECT_EQ(TakeSent(), Sent{});
  may_chat_ = May::Go;
  const auto card = std::exchange(card_, {}); // not read
  RelayTakesMail();
  EXPECT_EQ(TakeSent(), Sent{});
  EXPECT_EQ(RowCount(), 1u);
  card_ = card;
  RelayTakesMail();
  EXPECT_EQ(TakeSent(), (Sent{"laptop m1 relay"}));
}

TEST_F(OwedCopiesKeeperTest, EachChatIsJudgedForItself) {
  Owe("m1", {"laptop"}, kNow - 2);
  Write("g1", group_, kNow - 1);
  owed_->Unreached(group_, kBo, "g1", {"laptop"});
  may_group_ = May::Never; // no member any more
  RelayTakesMail();
  EXPECT_EQ(TakeSent(), (Sent{"laptop m1 relay"}));
  EXPECT_EQ(RowCount(), 1u);
  Ends("laptop", "m1", End::Took);

  may_group_ = May::Go;
  Write("g2", group_);
  owed_->Unreached(group_, kBo, "g2", {"laptop"});
  may_chat_ = May::Never;
  RelayTakesMail();
  EXPECT_EQ(TakeSent(), (Sent{"laptop g2 relay"}));
}

TEST_F(OwedCopiesKeeperTest, OnlyMessagesThatAreSentAgainAsThemselvesAreKept) {
  Write("reaction", chat_, kNow, ChatContentType::Annotation);
  owed_->Unreached(chat_, kBo, "reaction", {"laptop"});
  Write("failed", chat_);
  Mark("failed", MessageDelivery::Failed);
  owed_->Unreached(chat_, kBo, "failed", {"laptop"});
  owed_->Unreached(chat_, kBo, "no such message", {"laptop"});
  EXPECT_EQ(RowCount(), 0u);
  EXPECT_FALSE(owed_->Any());
}

TEST_F(OwedCopiesKeeperTest, ARefusalForGoodAndACopyTheDeviceGotAnotherWayEndIt) {
  Owe("m1", {"laptop"}, kNow - 1);
  Owe("m2", {"laptop"});
  owed_->Reached(kBo, "laptop", "m2");
  EXPECT_EQ(RowCount(), 1u);
  RelayTakesMail();
  EXPECT_EQ(TakeSent(), (Sent{"laptop m1 relay"}));
  Ends("laptop", "m1", End::Refused);
  EXPECT_EQ(RowCount(), 0u);
  EXPECT_FALSE(owed_->Any());
}

// Without the account's grant a relay takes few of our messages: what goes by itself goes over links alone.
TEST_F(OwedCopiesKeeperTest, WithoutTheirGrantNothingGoesByRelay) {
  Owe("m1", {"laptop"}, kNow - 1);
  Owe("m2", {"phone"});
  grant_ = false;
  RelayTakesMail();
  EXPECT_EQ(TakeSent(), Sent{});
  links_ = {"phone"};
  RelayTakesMail();
  EXPECT_EQ(TakeSent(), (Sent{"phone m2 link"}));
  Ends("phone", "m2", End::Took);
  EXPECT_EQ(RowCount(), 1u);
  grant_ = true;
  RelayTakesMail();
  EXPECT_EQ(TakeSent(), (Sent{"laptop m1 relay"}));
}

TEST_F(OwedCopiesKeeperTest, NothingIsKeptOfAPrivateChat) {
  Thread secret = chat_;
  secret.id = "private";
  secret.channel = ThreadChannel::E2e;
  secret = store_.UpsertThread(secret).value();
  Write("m1", secret);
  owed_->Unreached(secret, kBo, "m1", {"laptop"});
  EXPECT_EQ(RowCount(), 0u);
  EXPECT_FALSE(owed_->Any());
}

TEST_F(OwedCopiesKeeperTest, WhatAnEarlierRunLeftGoesAfterTheFirstSync) {
  Owe("m1", {"laptop"});
  Open();
  EXPECT_FALSE(owed_->Any());
  Sync();
  EXPECT_TRUE(owed_->Any());
  EXPECT_EQ(TakeSent(), Sent{}) << "no link";
  RelayTakesMail();
  EXPECT_EQ(TakeSent(), (Sent{"laptop m1 relay"}));
}

TEST_F(OwedCopiesKeeperTest, ARowThatDoesNotGoFromTheStoreDoesNotBringTheMessageAtOnce) {
  Owe("m1", {"laptop"});
  rows_.stuck = true;
  RelayTakesMail();
  EXPECT_EQ(TakeSent().size(), 1u);
  Ends("laptop", "m1", End::Took);
  EXPECT_EQ(TakeSent(), Sent{});
}

} // namespace
} // namespace pp::messaging

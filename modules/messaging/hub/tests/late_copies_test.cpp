// The group messages a member did not get for want of a key: which go once their card is known, in what portions, and
// what each end of a send does to the row that remembers it.
#include "messaging/hub/LateCopies.h"

#include "conversation/GroupMissedMemory.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "conversation/testing/InMemoryGroupStores.h"
#include "core/crypto/CryptoConstants.h"
#include "core/people/testing/InMemoryPeerCards.h"
#include "messaging/hub/WatchedPeerCards.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

constexpr int64_t kNow = 1'800'000'000'000;
constexpr char kGroup[] = "group:g";
using End = LateCopies::End;

/** The rows, with a delete that may fail. */
class Rows final : public GroupMissedMemory {
public:
  Roe<void> Forget(const GroupMissedCopy& copy) const override {
    return stuck ? Roe<void>(Error("disk full")) : GroupMissedMemory::Forget(copy);
  }
  bool stuck = false;
};

class LateCopiesTest : public ::testing::Test {
protected:
  LateCopiesTest() : roster_(store_) {
    EXPECT_TRUE(store_.SetDek(ByteVector(kDataEncryptionKeySize, 3)));
    AddGroup(kGroup, {"account:me", "account:bo", "account:cy"});
    Open();
  }

  void AddGroup(const std::string& group_id, const std::vector<std::string>& members) {
    EXPECT_TRUE(roster_.UpsertMetadata({.group_id = group_id, .owner_identity = members.front(), .roster_epoch = 1}));
    for (const std::string& member : members) {
      EXPECT_TRUE(roster_.UpsertMember(group_id, {.member_identity = member}));
    }
    EXPECT_TRUE(store_.FindOrCreateGroupThread(group_id, "g", {}));
  }

  /** The device's start: nothing of an earlier run but the stores. */
  void Open() {
    jobs_.clear();
    late_ = std::make_unique<LateCopies>(
        &rows_, roster_, store_,
        LateCopies::Ports{.known = [this](const std::string& account) { return known_.contains(account); },
                          .send = [this](const LateCopies::Late& late) -> Roe<size_t> {
                            sent_.push_back(late.member.member_identity.substr(8) + " " + late.message.id +
                                            (late.with_card ? " card" : ""));
                            if (on_send_) {
                              on_send_(late.message.id);
                            }
                            return sends_;
                          },
                          .takes =
                              [this](const LateCopies::Late& late) {
                                const auto own = sizes_.find(late.message.id);
                                const size_t bytes = own != sizes_.end() ? own->second : bytes_;
                                return LateTakes{.bytes = bytes + (late.with_card ? card_ : 0), .records = records_};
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

  ThreadMessage Message(const std::string& id, const int64_t at = kNow, const std::string& group_id = kGroup,
                        const ChatContentType type = ChatContentType::Text) {
    ThreadMessage message;
    message.id = id;
    message.thread_id = (*store_.FindGroupThread(group_id))->id;
    message.sender_contact_id = kLocalSelfContactId;
    message.content_type = type;
    message.text = "text " + id;
    message.timestamp = at;
    message.delivery = MessageDelivery::Relayed;
    message.relay_visible = true;
    EXPECT_TRUE(store_.AppendMessage(message));
    return message;
  }

  void Delete(const std::string& id) {
    const std::string thread_id = (*store_.FindGroupThread(kGroup))->id;
    ThreadMessage message = **store_.GetMessage(thread_id, id);
    message.thread_id = thread_id;
    message.content_type = ChatContentType::Deleted;
    ASSERT_TRUE(store_.UpdateMessage(message));
  }

  void BoMisses(const std::string& id, const int64_t at = kNow) {
    late_->Missed(kGroup, "account:bo", Message(id, at));
  }
  /** m<from> to m<to - 1>, in that order. */
  void BoMissesFrom(const int from, const int to) {
    for (int n = from; n < to; ++n) {
      BoMisses("m" + std::to_string(n), kNow - 100 + n);
    }
  }
  void BosCardComes() {
    known_.insert("account:bo");
    late_->CardChanged("account:bo");
    Run();
  }
  /** One send of `id` ends; out, it was taken by `relay`. */
  bool BosEnds(const std::string& id, const End end, const std::string& relay = "a") {
    if (end == End::Out) {
      late_->Accepted("account:bo", id, relay);
    }
    const bool late = late_->Ended(kGroup, "account:bo", id, end);
    Run();
    return late;
  }
  size_t BosRows() { return rows_.ListFor("account:bo")->size(); }
  using Sent = std::vector<std::string>;
  Sent TakeSent() { return std::exchange(sent_, {}); }

  InMemoryConversationStore store_;
  InMemoryGroupRosterStore roster_;
  Rows rows_;
  std::set<std::string> known_;
  std::deque<std::function<void()>> jobs_;
  std::vector<std::string> sent_;
  Roe<size_t> sends_ = size_t{1};
  size_t bytes_ = 1000;
  size_t card_ = 20'000;
  size_t records_ = 1;
  std::map<std::string, size_t> sizes_; // `bytes_` for the rest
  std::function<void(const std::string&)> on_send_;
  int64_t now_ = kNow;
  std::unique_ptr<LateCopies> late_;
};

TEST_F(LateCopiesTest, WhatAMemberMissedGoesOnceTheirCardIsKnownOldestFirst) {
  BoMisses("m2", kNow - 1);
  BoMisses("m1", kNow - 2);
  Run();
  EXPECT_EQ(TakeSent(), Sent{});
  EXPECT_TRUE(late_->WaitsFor("account:bo"));
  EXPECT_FALSE(late_->WaitsFor("account:cy"));
  BosCardComes();
  EXPECT_EQ(TakeSent(), Sent{"bo m1 card"}) << "alone, until our card is there";
  EXPECT_EQ(BosRows(), 2u) << "kept until it is out";
  EXPECT_TRUE(BosEnds("m1", End::Out));
  EXPECT_EQ(TakeSent(), Sent{"bo m2"});
  EXPECT_EQ(BosRows(), 1u);
  EXPECT_TRUE(BosEnds("m2", End::Out));
  EXPECT_EQ(BosRows(), 0u);
  EXPECT_FALSE(late_->WaitsFor("account:bo"));
  EXPECT_EQ(TakeSent(), Sent{}) << "each once";
  EXPECT_FALSE(BosEnds("m3", End::Out)) << "an ordinary send";
}

TEST_F(LateCopiesTest, ACardThatComesWhileTheMessageIsSealedIsNotMissed) {
  known_.insert("account:bo"); // after the sealing found none, before the row
  BoMisses("m1");
  Run();
  EXPECT_EQ(TakeSent(), Sent{"bo m1 card"});
}

TEST_F(LateCopiesTest, TenAtATimeAndTheNextWhenAllOfThoseEnded) {
  BoMissesFrom(10, 35);
  BosCardComes();
  EXPECT_EQ(TakeSent(), Sent{"bo m10 card"});
  EXPECT_TRUE(BosEnds("m10", End::Out));
  EXPECT_EQ(TakeSent().size(), kLateAtOnce);
  for (int n = 11; n < 20; ++n) {
    EXPECT_TRUE(BosEnds("m" + std::to_string(n), End::Out));
    EXPECT_EQ(TakeSent(), Sent{});
  }
  EXPECT_TRUE(BosEnds("m20", End::Out));
  const Sent second = TakeSent();
  ASSERT_EQ(second.size(), kLateAtOnce);
  EXPECT_EQ(second.front(), "bo m21");
  for (int n = 21; n < 31; ++n) {
    EXPECT_TRUE(BosEnds("m" + std::to_string(n), End::Out));
  }
  EXPECT_EQ(TakeSent().size(), 4u);
}

TEST_F(LateCopiesTest, TheNewestThatFitThisDevicesShareGo) {
  for (size_t members = 0; members <= 50; ++members) {
    const size_t senders = std::max<size_t>(members, 2) - 1;
    EXPECT_LE(senders * LateShare(members).bytes, kMaxLateBytesToMember);
    EXPECT_LE(senders * LateShare(members).records, kMaxLateRecordsToMember);
    EXPECT_GT(LateShare(members).records, 0u);
  }
  EXPECT_EQ(LateShare(3).bytes, kMaxLateBytesToMember / 2);
  BoMissesFrom(10, 30);
  bytes_ = LateShare(3).bytes / 5;
  card_ = bytes_;
  BosCardComes();
  EXPECT_EQ(TakeSent(), Sent{"bo m26 card"});
  EXPECT_EQ(BosRows(), 4u) << "the others are given up";
  EXPECT_TRUE(BosEnds("m26", End::Out));
  EXPECT_EQ(TakeSent(), (Sent{"bo m27", "bo m28", "bo m29"}));
  for (const char* id : {"m27", "m28", "m29"}) {
    EXPECT_TRUE(BosEnds(id, End::Out));
  }
  BoMisses("m30");
  Run();
  EXPECT_EQ(TakeSent(), Sent{}) << "the share is used";
  EXPECT_EQ(BosRows(), 0u);
}

TEST_F(LateCopiesTest, TheShareIsOneOfRecordsToo) {
  BoMissesFrom(10, 30);
  records_ = LateShare(3).records / 4;
  BosCardComes();
  EXPECT_EQ(TakeSent(), Sent{"bo m26 card"});
  EXPECT_EQ(BosRows(), 4u);
}

TEST_F(LateCopiesTest, NothingGoesOverTheShareNorOlderThanTheFirstThatDoesNotFit) {
  BoMisses("small", kNow - 3);
  BoMisses("large", kNow - 2);
  BoMisses("newest", kNow - 1);
  sizes_ = {{"small", 1}, {"large", LateShare(3).bytes}, {"newest", 1}};
  BosCardComes();
  EXPECT_EQ(TakeSent(), Sent{"bo newest card"});
  EXPECT_EQ(BosRows(), 1u);
}

TEST_F(LateCopiesTest, OneThatFitsOnlyWithoutOurCardDoesNotGoAlone) {
  BoMisses("m1");
  sizes_ = {{"m1", LateShare(3).bytes - card_ + 1}};
  BosCardComes();
  EXPECT_EQ(TakeSent(), Sent{});
  EXPECT_EQ(BosRows(), 0u);
}

// Without our card the member's device drops the rest.
TEST_F(LateCopiesTest, OurCardGoesUntilOneThatCarriesItIsOut) {
  BoMissesFrom(10, 14);
  sends_ = size_t{2};
  BosCardComes();
  EXPECT_EQ(TakeSent(), Sent{"bo m10 card"});
  EXPECT_TRUE(BosEnds("m10", End::Out));
  EXPECT_EQ(TakeSent(), Sent{}) << "one of their devices has it not yet";
  EXPECT_TRUE(BosEnds("m10", End::Refused));
  EXPECT_EQ(TakeSent(), Sent{"bo m11 card"});
  sends_ = size_t{1};
  EXPECT_TRUE(BosEnds("m11", End::Out));
  EXPECT_TRUE(BosEnds("m11", End::Out));
  EXPECT_EQ(TakeSent(), (Sent{"bo m12", "bo m13"}));
  EXPECT_TRUE(BosEnds("m12", End::Out));
  late_->GoTo("account:bo");
  EXPECT_TRUE(BosEnds("m13", End::NotNow));
  EXPECT_EQ(TakeSent(), Sent{"bo m13 card"}) << "a new try shows it again";
}

// Another relay took it: their device may read that one first.
TEST_F(LateCopiesTest, OneThatWentAnotherWayThanOurCardGoesAgainWithIt) {
  BoMissesFrom(10, 13);
  BosCardComes();
  EXPECT_TRUE(BosEnds("m10", End::Out, "a"));
  EXPECT_EQ(TakeSent(), (Sent{"bo m10 card", "bo m11", "bo m12"}));
  EXPECT_TRUE(BosEnds("m11", End::Out, "b"));
  EXPECT_TRUE(BosEnds("m12", End::Out, "a"));
  EXPECT_EQ(BosRows(), 1u) << "m12 is behind our card, m11 is not";
  EXPECT_EQ(TakeSent(), Sent{"bo m11 card"});
  EXPECT_TRUE(BosEnds("m11", End::Out, "b"));
  EXPECT_EQ(BosRows(), 0u);
}

TEST_F(LateCopiesTest, OneThatSeveralRelaysTookNeedsOneOfThoseWithOurCard) {
  BoMissesFrom(10, 12);
  BosCardComes();
  late_->Accepted("account:bo", "m10", "b");
  EXPECT_TRUE(BosEnds("m10", End::Out, "c"));
  late_->Accepted("account:bo", "m11", "a");
  EXPECT_TRUE(BosEnds("m11", End::Out, "b"));
  EXPECT_EQ(BosRows(), 0u);
}

// Its parts for two devices went to two relays: neither has our card for both.
TEST_F(LateCopiesTest, OurCardIsWhereEveryPartOfItsMessageIs) {
  BoMissesFrom(10, 12);
  sends_ = size_t{2};
  BosCardComes();
  EXPECT_TRUE(BosEnds("m10", End::Out, "a"));
  EXPECT_TRUE(BosEnds("m10", End::Out, "b"));
  EXPECT_EQ(TakeSent(), (Sent{"bo m10 card", "bo m11 card"}));
}

TEST_F(LateCopiesTest, OverALinkOurCardGoesByTheLink) {
  BoMissesFrom(10, 13);
  BosCardComes();
  EXPECT_TRUE(BosEnds("m10", End::OutDirect));
  EXPECT_EQ(TakeSent(), (Sent{"bo m10 card", "bo m11", "bo m12"}));
  EXPECT_TRUE(BosEnds("m11", End::OutDirect));
  EXPECT_TRUE(BosEnds("m12", End::Out)); // the link went; the relay has not our card
  EXPECT_EQ(TakeSent(), Sent{"bo m12 card"});
}

TEST_F(LateCopiesTest, NotNowKeepsTheRowUntilTheNextMessageReachesThemOrTheNextStart) {
  BoMisses("m1", kNow - 2);
  BoMisses("m2", kNow - 1);
  BosCardComes();
  EXPECT_EQ(TakeSent(), Sent{"bo m1 card"});
  EXPECT_TRUE(BosEnds("m1", End::Trying)) << "a late copy's, so nobody is told";
  EXPECT_TRUE(BosEnds("m1", End::NotNow));
  EXPECT_EQ(BosRows(), 2u);
  EXPECT_EQ(TakeSent(), Sent{}) << "not at once again";
  late_->GoTo("account:bo"); // a new message reached them
  Run();
  EXPECT_EQ(TakeSent(), Sent{"bo m1 card"});
  EXPECT_TRUE(BosEnds("m1", End::Out));
  EXPECT_EQ(TakeSent(), Sent{"bo m2"});
  EXPECT_TRUE(BosEnds("m2", End::NotNow));
  EXPECT_EQ(BosRows(), 1u);
  EXPECT_EQ(TakeSent(), Sent{});

  Open();
  late_->GoTo("account:bo");
  Run();
  EXPECT_EQ(TakeSent(), Sent{}) << "nothing before the start has read the rows";
  late_->Start();
  Run();
  EXPECT_EQ(TakeSent(), Sent{"bo m2 card"});
}

// They were reached while the last tries failed: once more, and no more than that.
TEST_F(LateCopiesTest, AMessageThatReachesThemMeanwhileIsAReasonToTryOnceMore) {
  BoMisses("m1");
  BosCardComes();
  EXPECT_EQ(TakeSent(), Sent{"bo m1 card"});
  late_->GoTo("account:bo");
  Run();
  EXPECT_EQ(TakeSent(), Sent{}) << "not beside the one on its way";
  EXPECT_TRUE(BosEnds("m1", End::NotNow));
  EXPECT_EQ(TakeSent(), Sent{"bo m1 card"});
  EXPECT_TRUE(BosEnds("m1", End::NotNow));
  EXPECT_EQ(TakeSent(), Sent{});
}

TEST_F(LateCopiesTest, AStartSendsOnlyToThoseWhoseCardIsKnown) {
  BoMisses("m1");
  late_->Missed(kGroup, "account:cy", Message("m2"));
  Open();
  known_.insert("account:cy");
  late_->Start();
  Run();
  EXPECT_EQ(TakeSent(), Sent{"cy m2 card"});
  BosCardComes();
  EXPECT_EQ(TakeSent(), Sent{"bo m1 card"});
}

TEST_F(LateCopiesTest, RefusedForGoodTheRowGoesAndTheOthersGoOn) {
  BoMissesFrom(10, 13);
  BosCardComes();
  EXPECT_TRUE(BosEnds("m10", End::Refused));
  EXPECT_EQ(BosRows(), 2u);
  EXPECT_EQ(TakeSent(), (Sent{"bo m10 card", "bo m11 card"}));
  EXPECT_TRUE(BosEnds("m11", End::Out));
  EXPECT_TRUE(BosEnds("m12", End::Refused));
  EXPECT_EQ(BosRows(), 0u);
}

TEST_F(LateCopiesTest, AMessageInSeveralSendsIsOverWhenAllHaveEnded) {
  sends_ = size_t{3};
  BoMisses("m1");
  // One may end before the others are handed over.
  on_send_ = [this](const std::string& id) {
    late_->Accepted("account:bo", id, "a");
    EXPECT_TRUE(late_->Ended(kGroup, "account:bo", id, End::Out));
  };
  BosCardComes();
  EXPECT_EQ(BosRows(), 1u);
  EXPECT_TRUE(BosEnds("m1", End::Out));
  EXPECT_EQ(BosRows(), 1u);
  EXPECT_TRUE(BosEnds("m1", End::Out));
  EXPECT_EQ(BosRows(), 0u);

  on_send_ = nullptr;
  BoMisses("m2");
  Run();
  EXPECT_TRUE(BosEnds("m2", End::Out));
  EXPECT_TRUE(BosEnds("m2", End::NotNow));
  EXPECT_TRUE(BosEnds("m2", End::Out));
  EXPECT_EQ(BosRows(), 1u) << "a device of theirs has it not";
}

TEST_F(LateCopiesTest, WhatMayGoNoMoreIsForgotten) {
  BoMisses("old", kNow - kMissedCopyKeptMs - 1);
  late_->Missed(kGroup, "account:bo", {.id = "gone", .timestamp = kNow}); // no such message in the chat
  BoMisses("failed");
  BoMisses("deleted");
  late_->Missed(kGroup, "account:bo", Message("reaction", kNow, kGroup, ChatContentType::Annotation));
  BoMisses("good", kNow - kMissedCopyKeptMs);
  ASSERT_TRUE(store_.UpdateMessageDelivery((*store_.FindGroupThread(kGroup))->id, "failed", MessageDelivery::Failed,
                                           std::nullopt, false));
  Delete("deleted");
  BosCardComes();
  EXPECT_EQ(TakeSent(), Sent{"bo good card"});
  EXPECT_EQ(BosRows(), 1u);
}

TEST_F(LateCopiesTest, AMemberWhoIsGoneGetsNothingAndAGroupThatIsOverSendsNothing) {
  AddGroup("group:h", {"account:me", "account:bo"});
  BoMisses("m1");
  late_->Missed("group:h", "account:bo", Message("h1", kNow, "group:h"));
  ASSERT_TRUE(roster_.RemoveMember(kGroup, "account:bo"));
  late_->Gone(kGroup, "account:bo");
  Run();
  EXPECT_EQ(BosRows(), 1u) << "the other group's stays";
  late_->Gone("group:h", "");
  Run();
  EXPECT_EQ(BosRows(), 0u);
  EXPECT_FALSE(late_->WaitsFor("account:bo"));

  // Not told of it: the send looks for itself.
  ASSERT_TRUE(rows_.Put({.group_id = kGroup, .member_identity = "account:bo", .message_id = "m1", .sent_at = kNow}));
  late_->Start();
  BosCardComes();
  EXPECT_EQ(TakeSent(), Sent{});
  EXPECT_EQ(BosRows(), 0u);
}

TEST_F(LateCopiesTest, AMemberInAgainKeepsWhatTheyMissedSince) {
  BoMisses("m1");
  late_->Gone(kGroup, "account:bo"); // heard after they came back
  Run();
  EXPECT_EQ(BosRows(), 1u);
}

TEST_F(LateCopiesTest, WhileTheGroupIsCheckedItsRowsWait) {
  auto metadata = **roster_.LoadMetadata(kGroup);
  metadata.sync_state = GroupSyncState::Checking;
  ASSERT_TRUE(roster_.UpsertMetadata(metadata));
  BoMisses("m1");
  BosCardComes();
  EXPECT_EQ(TakeSent(), Sent{});
  EXPECT_EQ(BosRows(), 1u);
  metadata.sync_state = GroupSyncState::Active;
  ASSERT_TRUE(roster_.UpsertMetadata(metadata));
  late_->GoTo("account:bo");
  Run();
  EXPECT_EQ(TakeSent(), Sent{"bo m1 card"});
}

TEST_F(LateCopiesTest, ASendCalledOffHoldsNothingUp) {
  BoMisses("m1", kNow - 2);
  BoMisses("m2", kNow - 1);
  BosCardComes();
  EXPECT_EQ(TakeSent(), Sent{"bo m1 card"});
  Delete("m1");
  late_->Cancelled("m1");
  Run();
  EXPECT_EQ(TakeSent(), Sent{});
  BoMisses("m3");
  Run();
  EXPECT_EQ(TakeSent(), Sent{"bo m2 card"});
  EXPECT_EQ(BosRows(), 2u);
}

TEST_F(LateCopiesTest, AChatWhoseSendsWereDroppedIsNotSentToAtOnceAgain) {
  BoMisses("m1");
  BosCardComes();
  EXPECT_EQ(TakeSent(), Sent{"bo m1 card"});
  late_->ThreadDropped((*store_.FindGroupThread(kGroup))->id);
  Run();
  EXPECT_EQ(TakeSent(), Sent{});
  EXPECT_EQ(BosRows(), 1u);
}

TEST_F(LateCopiesTest, AMemberGoneWhileCopiesAreOnTheirWayHoldsNothingUp) {
  BoMisses("m1");
  BosCardComes();
  EXPECT_EQ(TakeSent(), Sent{"bo m1 card"});
  const auto member = **roster_.FindMember(kGroup, "account:bo");
  ASSERT_TRUE(roster_.RemoveMember(kGroup, "account:bo"));
  late_->Gone(kGroup, "account:bo");
  Run();
  EXPECT_TRUE(BosEnds("m1", End::Out));
  ASSERT_TRUE(roster_.UpsertMember(kGroup, member));
  BoMisses("m2");
  Run();
  EXPECT_EQ(TakeSent(), Sent{"bo m2 card"});
}

TEST_F(LateCopiesTest, ARowThatCannotBeForgottenDoesNotBringItsMessageAgainAndAgain) {
  BoMisses("m1");
  BosCardComes();
  rows_.stuck = true;
  EXPECT_TRUE(BosEnds("m1", End::Out));
  EXPECT_EQ(TakeSent(), Sent{"bo m1 card"});
}

TEST_F(LateCopiesTest, ASendThatHandsNothingOverEndsTheRunAndKeepsTheRows) {
  sends_ = Error("no key");
  BoMisses("m1", kNow - 2);
  BoMisses("m2", kNow - 1);
  BosCardComes();
  EXPECT_EQ(TakeSent(), Sent{"bo m1 card"}) << "the rest would fare the same";
  EXPECT_EQ(BosRows(), 2u);
  sends_ = size_t{1};
  late_->GoTo("account:bo");
  Run();
  EXPECT_EQ(TakeSent(), Sent{"bo m1 card"});
}

TEST_F(LateCopiesTest, SentAgainByHandTheRowGoes) {
  BoMisses("m1");
  EXPECT_FALSE(BosEnds("m1", End::NotNow));
  EXPECT_EQ(BosRows(), 1u);
  EXPECT_FALSE(BosEnds("m1", End::Out));
  EXPECT_EQ(BosRows(), 0u);
}

TEST(GroupMissedMemoryTest, KeepsTheNewestOfEachMemberAndGroupAndARowOnce) {
  GroupMissedMemory rows;
  const auto row = [](const int n, const std::string& group = "g", const std::string& member = "bo") {
    return GroupMissedCopy{group, member, "m" + std::to_string(100 + n), 1000 + n};
  };
  for (int n = 0; n < 60; ++n) {
    ASSERT_TRUE(rows.Put(row(n)));
  }
  ASSERT_TRUE(rows.Put(row(0, "h")));
  ASSERT_TRUE(rows.Put(row(0, "g", "cy")));
  auto kept = *rows.ListFor("bo");
  ASSERT_EQ(kept.size(), kMaxMissedCopies + 1);
  EXPECT_EQ(kept[0].group_id, "h");
  EXPECT_EQ(kept[1].message_id, "m110");
  EXPECT_EQ(*rows.ListMembers(), (std::vector<std::string>{"bo", "cy"}));
  GroupMissedCopy again = row(20);
  again.sent_at = 5;
  ASSERT_TRUE(rows.Put(again));
  EXPECT_EQ((*rows.ListFor("bo"))[11].sent_at, 1020) << "as it was first kept";
  ASSERT_TRUE(rows.Forget(again)) << "whatever its time";
  EXPECT_EQ(rows.ListFor("bo")->size(), kMaxMissedCopies);
  EXPECT_FALSE(rows.ForgetMember("g", ""));
  EXPECT_FALSE(rows.ForgetGroup(""));
  EXPECT_FALSE(rows.Put({"g", "", "m", 1}));
  ASSERT_TRUE(rows.ForgetBefore(1030));
  EXPECT_EQ(rows.ListFor("bo")->size(), 30u);
  ASSERT_TRUE(rows.ForgetMember("g", "bo"));
  EXPECT_TRUE(rows.ListFor("bo")->empty());
}

TEST(WatchedPeerCardsTest, TellsOfAWantedAccountsRowOnlyWhenItChanged) {
  InMemoryPeerCardStore rows;
  WatchedPeerCards cards(rows);
  PeerCardRecord record;
  record.keys.account_id = "account:bo";
  record.nickname = "Bo";
  ASSERT_TRUE(cards.Put(record)); // nobody watches
  std::vector<std::string> told;
  cards.Watch([](const std::string& account) { return account == "account:bo"; },
              [&](const std::string& account) {
                EXPECT_EQ((*rows.Get(account))->nickname, "Bob") << "kept first";
                told.push_back(account);
              });
  ASSERT_TRUE(cards.Put(record));
  EXPECT_TRUE(told.empty()) << "the same row";
  record.nickname = "Bob";
  ASSERT_TRUE(cards.Put(record));
  PeerCardRecord other;
  other.keys.account_id = "account:cy";
  ASSERT_TRUE(cards.Put(other));
  EXPECT_EQ(told, (std::vector<std::string>{"account:bo"}));
  cards.Watch(nullptr, nullptr);
  record.nickname = "Bobby";
  ASSERT_TRUE(cards.Put(record));
  EXPECT_EQ(told.size(), 1u);
}

} // namespace
} // namespace pp::messaging

// The receive pipeline's membership step on its own (InboundMembership): which messages it takes, how its failures
// read, the groups a copy's sender shares with us and the one its stream id names, an owner's rename applied with
// its line (and one for a group we left ignored), a copy whose sender holds a newer roster asking for a catch-up, and
// an owner's setting whose roster drops us (or leaves the owner changes to fold) telling the caller so, and a bare
// statement that leaves us out telling us we were removed (once; our own leave is no removal).
// The membership controls themselves run through messaging's receive pipeline (group_invite_ingest and the rest).
#include "conversation/GroupChangePlaces.h"
#include "conversation/InboundMembership.h"
#include "conversation/GroupRosterSyncCodec.h"
#include "conversation/testing/InMemoryGroupStores.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "conversation/testing/LogLines.h"
#include "conversation/tests/GroupChangeTestKit.h"

#include "delivery/types/RelayStreamKey.h"

#include <gtest/gtest.h>

#include <set>

#include <memory>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

constexpr char kMe[] = "account:me";
constexpr char kOwner[] = "account:owner";
constexpr char kBob[] = "account:bob";

class InboundMembershipTest : public ::testing::Test {
protected:
  void SetUp() override {
    roster_ = std::make_unique<InMemoryGroupRosterStore>(threads_);
    local_keys_.account_id = []() -> Roe<std::string> { return std::string(kMe); };
    membership_ = std::make_unique<InboundMembership>(threads_, *roster_, sender_, local_keys_);
  }

  /** A group with its members and its chat; returns the chat's id. */
  std::string AddGroup(const std::string& group_id, const std::vector<std::string>& members) {
    GroupMetadata metadata;
    metadata.group_id = group_id;
    metadata.owner_identity = kOwner;
    metadata.title = "Group " + group_id;
    metadata.sync_state = GroupSyncState::Active;
    EXPECT_TRUE(roster_->UpsertMetadata(metadata));
    for (const std::string& identity : members) {
      GroupRosterMember member;
      member.member_identity = identity;
      EXPECT_TRUE(roster_->UpsertMember(group_id, member));
    }
    auto thread = threads_.FindOrCreateGroupThread(group_id, metadata.title, {});
    EXPECT_TRUE(thread);
    return thread ? thread->id : std::string();
  }

  /** A rename of `group_id` as it arrives in the direct chat with `actor`. */
  static ThreadMessage Rename(const std::string& group_id, const std::string& title, const std::string& actor) {
    auto detail = GroupMembershipCodec::EncodeGroupRenamed(group_id, title, 1, 2);
    EXPECT_TRUE(detail);
    auto message = GroupMembershipCodec::BuildSystemMessage("direct", GroupMembershipControlType::GroupRenamed,
                                                            "Group renamed", detail ? *detail : "{}", actor);
    EXPECT_TRUE(message);
    return message ? *message : ThreadMessage{};
  }

  std::string Title(const std::string& group_id) {
    auto metadata = roster_->LoadMetadata(group_id);
    return metadata && *metadata ? (*metadata)->title : std::string();
  }

  size_t Lines(const std::string& thread_id) {
    auto rows = threads_.GetMessages(thread_id);
    return rows ? rows->size() : 0;
  }

  InMemoryConversationStore threads_;
  std::unique_ptr<InMemoryGroupRosterStore> roster_;
  InboundSender sender_{[](const std::string&) { return std::optional<AccountCard>(); }};
  LocalKeys local_keys_;
  std::unique_ptr<InboundMembership> membership_;
};

TEST_F(InboundMembershipTest, OnlyMembershipControlsApplyOutOfOrder) {
  EXPECT_TRUE(InboundMembership::Applies(Rename("g1", "New", kOwner)));
  ThreadMessage text;
  text.content_type = ChatContentType::Text;
  text.payload_json = R"({"text":"hi"})";
  EXPECT_FALSE(InboundMembership::Applies(text));
}

TEST_F(InboundMembershipTest, AnInviteFromANonContactIsToldApart) {
  EXPECT_EQ(InboundMembership::FailureOf(Error(kGroupInviteNeedsContactError)),
            ReceiveFailure::GroupInviteNeedsContact);
  EXPECT_EQ(InboundMembership::FailureOf(Error("anything else")), ReceiveFailure::MembershipUpdateFailed);
}

TEST_F(InboundMembershipTest, SharedGroupsAreTheOnesBothAreOn) {
  AddGroup("both", {kOwner, kMe, kBob});
  AddGroup("mine", {kOwner, kMe});
  AddGroup("bobs", {kOwner, kBob});
  EXPECT_EQ(membership_->GroupsSharedWith(kBob, kMe), (std::vector<std::string>{"both"}));
  EXPECT_TRUE(membership_->GroupsSharedWith("", kMe).empty());
  EXPECT_TRUE(membership_->GroupsSharedWith(kBob, "").empty());
}

TEST_F(InboundMembershipTest, TheStreamIdNamesTheGroupAmongTheCandidates) {
  RelayEnvelope envelope;
  envelope.sender_contact_id = kBob;
  envelope.sender_device = "device-bob";
  envelope.stream_key = BuildGroupRelayStreamKey("g2", kBob, kMe, "device-bob");
  EXPECT_EQ(InboundMembership::GroupOfStream(envelope, {"g1", "g2"}, kMe), std::optional<std::string>("g2"));
  EXPECT_EQ(InboundMembership::GroupOfStream(envelope, {"g1"}, kMe), std::nullopt);
  envelope.stream_key.clear();
  EXPECT_EQ(InboundMembership::GroupOfStream(envelope, {"g1", "g2"}, kMe), std::nullopt);
}

TEST_F(InboundMembershipTest, TheOwnersRenameAppliesWithALine) {
  const std::string thread_id = AddGroup("g1", {kOwner, kMe});
  ThreadMessage message = Rename("g1", "Renamed", kOwner);
  MembershipOutcome outcome;
  ASSERT_TRUE(membership_->Apply(message, kOwner, &outcome));
  EXPECT_EQ(Title("g1"), "Renamed");
  EXPECT_EQ(Lines(thread_id), 1u);
  EXPECT_EQ(outcome.about_us, MembershipOutcome::AboutUs::None);

  ThreadMessage forged = Rename("g1", "Forged", kBob);
  EXPECT_FALSE(membership_->Apply(forged, kBob, &outcome)); // only the owner renames
  EXPECT_EQ(Title("g1"), "Renamed");
}

TEST_F(InboundMembershipTest, AnEventForAGroupWeLeftIsIgnored) {
  const std::string thread_id = AddGroup("left", {kOwner, kBob});
  ThreadMessage message = Rename("left", "Renamed", kOwner);
  LogLines& lines = LogLines::Start();
  EXPECT_TRUE(membership_->Apply(message, kOwner, nullptr));
  EXPECT_TRUE(lines.Has("group_renamed refused (not our group any more) group_id=left")) << "MC001 6: it says why";
  EXPECT_EQ(Title("left"), "Group left");
  EXPECT_EQ(Lines(thread_id), 0u);
}

TEST_F(InboundMembershipTest, ACopyWhoseSenderHoldsANewerRosterAsksForACatchUp) {
  AddGroup("g1", {kOwner, kMe, kBob});
  MembershipOutcome same;
  membership_->NoteCopyState("g1", GroupCopyState{}, kBob, same); // what we hold: nothing to ask
  EXPECT_FALSE(same.catch_up_group_id);

  MembershipOutcome newer;
  membership_->NoteCopyState("g1", GroupCopyState{.statement_epoch = 3, .changes_hash = {}}, kBob, newer);
  EXPECT_EQ(newer.catch_up_group_id, std::optional<std::string>("g1"));
  EXPECT_EQ(newer.catch_up_ask, kBob);
}

// An owner's role or preset change carries its signed roster, which applies with the changes held.
class GroupSettingTest : public ::testing::Test {
protected:
  test::Person& alice = test::Named("alice"); // the owner
  test::Person& bob = test::Named("bob");
  test::Person& carol = test::Named("carol");
  test::Person& erin = test::Named("erin");

  /** `local`'s device in the group (alice, bob, carol) at epoch 4 with no statement held, and its chat. */
  void Join(const std::string& local) {
    roster_ = std::make_unique<InMemoryGroupRosterStore>(threads_);
    local_keys_.account_id = [local]() -> Roe<std::string> { return local; };
    membership_ = std::make_unique<InboundMembership>(threads_, *roster_, sender_, local_keys_);
    GroupMetadata metadata;
    metadata.group_id = test::kGroupId;
    metadata.owner_identity = alice.Id();
    metadata.roster_epoch = 4;
    metadata.sync_state = GroupSyncState::Active;
    ASSERT_TRUE(roster_->UpsertMetadata(metadata));
    for (const auto& [identity, role] : {std::pair<std::string, MemberRole>{alice.Id(), MemberRole::Owner},
                                         {bob.Id(), MemberRole::Member},
                                         {carol.Id(), MemberRole::Member}}) {
      ASSERT_TRUE(roster_->UpsertMember(test::kGroupId, GroupRosterMember{.member_identity = identity, .role = role}));
    }
    auto thread = threads_.FindOrCreateGroupThread(test::kGroupId, "Weekend hike", {});
    ASSERT_TRUE(thread);
    group_thread_id_ = thread->id;
  }

  /** A change held as received ahead of the statement it builds on (not applied yet: no statement held). */
  void Hold(GroupChange change, const test::Person& signer) {
    change.signer_card = signer.Card();
    auto held = group_roster_sync::HoldChange(*roster_, change, sender_.AccountCards(), test::kNowMs);
    ASSERT_TRUE(held);
    ASSERT_EQ(*held, group_roster_sync::ChangeHeld::Proved);
  }

  /** The owner sets the preset to managed, with its roster at epoch 5 (alice, bob, carol) signed into the event. */
  Roe<void> ReceiveManaged(MembershipOutcome& outcome) {
    GroupRosterStatement draft;
    draft.roster_epoch = 5;
    draft.preset = GroupPreset::Managed;
    draft.members = {test::Row(alice.Id(), MemberRole::Owner), test::Row(bob.Id()), test::Row(carol.Id())};
    const std::string detail =
        group_roster_sync_codec::WithStatement(
            GroupMembershipCodec::EncodeGroupPresetChanged({test::kGroupId, GroupPreset::Managed, 5}).value(),
            test::SignedStatement(alice, draft))
            .value();
    ThreadMessage message =
        GroupMembershipCodec::BuildSystemMessage("direct", GroupMembershipControlType::GroupPresetChanged,
                                                 "Group set to managed", detail, alice.Id())
            .value();
    return membership_->Apply(message, alice.Id(), &outcome);
  }

  /** The owner's bare roster statement at `epoch` listing `members` (the owner first), as the direct chat carries it. */
  Roe<void> ReceiveStatement(const uint64_t epoch, const std::vector<std::string>& members,
                             MembershipOutcome& outcome) {
    GroupRosterStatement draft;
    draft.roster_epoch = epoch;
    draft.members = {test::Row(alice.Id(), MemberRole::Owner)};
    for (const std::string& identity : members) {
      draft.members.push_back(test::Row(identity));
    }
    ThreadMessage message =
        GroupMembershipCodec::BuildSystemMessage(
            "direct", GroupMembershipControlType::GroupRosterStatement, "Roster",
            group_roster_sync_codec::EncodeStatement(test::SignedStatement(alice, draft)), alice.Id())
            .value();
    return membership_->Apply(message, alice.Id(), &outcome);
  }

  /** `signer`'s change as their device sends it in the direct chat. */
  Roe<void> ReceiveChange(GroupChange change, const test::Person& signer, MembershipOutcome& outcome) {
    change.signer_card = signer.Card();
    ThreadMessage message =
        GroupMembershipCodec::BuildSystemMessage("direct", GroupMembershipControlType::GroupChange, "Group change",
                                                 group_roster_sync_codec::EncodeChange(change), signer.Id())
            .value();
    return membership_->Apply(message, signer.Id(), &outcome);
  }

  /** The group chat's member_removed lines, as stored. */
  std::vector<GroupMembershipCodec::MemberRemovedPayload> RemovedLines() {
    std::vector<GroupMembershipCodec::MemberRemovedPayload> lines;
    auto rows = threads_.GetMessages(group_thread_id_);
    EXPECT_TRUE(rows);
    for (const ThreadMessage& row : rows ? *rows : std::vector<ThreadMessage>{}) {
      if (GroupMembershipCodec::ControlTypeFromMessage(row) == GroupMembershipControlType::MemberRemoved) {
        lines.push_back(GroupMembershipCodec::DecodeMemberRemovedFromMessage(row).value());
      }
    }
    return lines;
  }

  InMemoryConversationStore threads_;
  std::unique_ptr<InMemoryGroupRosterStore> roster_;
  InboundSender sender_{[](const std::string&) { return std::optional<AccountCard>(); }};
  LocalKeys local_keys_;
  std::unique_ptr<InboundMembership> membership_;
  std::string group_thread_id_;
};

TEST_F(GroupSettingTest, ASettingWhoseRosterDropsUsTellsUsWeWereRemoved) {
  Join(bob.Id());
  Hold(alice.Remove(bob.Id()), alice); // our removal came ahead of the roster it builds on
  MembershipOutcome outcome;
  ASSERT_TRUE(ReceiveManaged(outcome));
  EXPECT_FALSE(roster_->IsMember(test::kGroupId, bob.Id()).value());
  EXPECT_EQ(roster_->LoadMetadata(test::kGroupId).value()->sync_state, GroupSyncState::Removed);
  EXPECT_EQ(outcome.about_us, MembershipOutcome::AboutUs::Removed) << "the group's chat tells us, as a removal does";
  EXPECT_EQ(outcome.about_us_group_thread_id, group_thread_id_);
}

// A newer owner statement that no longer lists us (our removal lost, or not here yet) is our removal, with no one named
// as its signer: the removed state and its line ("You were removed from the group").
TEST_F(GroupSettingTest, AStatementThatLeavesUsOutTellsUsWeWereRemoved) {
  Join(carol.Id());
  MembershipOutcome outcome;
  ASSERT_TRUE(ReceiveStatement(5, {bob.Id()}, outcome));
  EXPECT_FALSE(roster_->IsMember(test::kGroupId, carol.Id()).value());
  EXPECT_EQ(roster_->LoadMetadata(test::kGroupId).value()->sync_state, GroupSyncState::Removed);
  EXPECT_EQ(outcome.about_us, MembershipOutcome::AboutUs::Removed) << "the group's chat tells us, as a removal does";
  EXPECT_EQ(outcome.about_us_group_thread_id, group_thread_id_);
  const auto lines = RemovedLines();
  ASSERT_EQ(lines.size(), 1u) << "one line in the group's chat";
  EXPECT_EQ(lines[0].member_identity, carol.Id());
  EXPECT_EQ(lines[0].removed_by, "") << "who removed us is not known: \"You were removed from the group\"";
}

TEST_F(GroupSettingTest, TheRemovalComingAfterTheStatementAddsNoSecondLine) {
  Join(carol.Id());
  MembershipOutcome first;
  ASSERT_TRUE(ReceiveStatement(5, {bob.Id()}, first));
  ASSERT_EQ(first.about_us, MembershipOutcome::AboutUs::Removed);

  // The owner's removal of us at epoch 5 (member_removed with the statement), and an admin's remove change.
  GroupRosterStatement draft;
  draft.roster_epoch = 5;
  draft.members = {test::Row(alice.Id(), MemberRole::Owner), test::Row(bob.Id())};
  const std::string detail =
      group_roster_sync_codec::WithStatement(
          GroupMembershipCodec::EncodeMemberRemoved(test::kGroupId, carol.Id(), 5, alice.Id()).value(),
          test::SignedStatement(alice, draft))
          .value();
  ThreadMessage removed = GroupMembershipCodec::BuildSystemMessage("direct", GroupMembershipControlType::MemberRemoved,
                                                                   "Member removed", detail, alice.Id())
                              .value();
  MembershipOutcome second;
  ASSERT_TRUE(membership_->Apply(removed, alice.Id(), &second));
  EXPECT_EQ(second.about_us, MembershipOutcome::AboutUs::None);
  EXPECT_EQ(RemovedLines().size(), 1u);
}

TEST_F(GroupSettingTest, OurOwnLeaveFromASiblingIsNoRemoval) {
  Join(carol.Id());
  Hold(carol.Leave(), carol); // our other device left; its leave came ahead of the statement it builds on
  MembershipOutcome outcome;
  ASSERT_TRUE(ReceiveStatement(5, {bob.Id(), carol.Id()}, outcome));
  EXPECT_FALSE(roster_->IsMember(test::kGroupId, carol.Id()).value());
  EXPECT_EQ(outcome.about_us, MembershipOutcome::AboutUs::None);
  EXPECT_TRUE(RemovedLines().empty()) << "the leave's own line says we left";
}

TEST_F(GroupSettingTest, TheOwnersSiblingDevicesSettingFoldsTheChangesHeld) {
  Join(alice.Id());
  Hold(bob.Add(erin.Id()), bob); // a member's add on top of the statement, for the owner to fold
  MembershipOutcome outcome;
  ASSERT_TRUE(ReceiveManaged(outcome));
  EXPECT_EQ(outcome.fold_group_id, std::optional<std::string>(test::kGroupId));
  EXPECT_EQ(outcome.about_us, MembershipOutcome::AboutUs::None);
}

// MC001 2: a change signed over a newer statement than the one held shows this device is behind: it asks the change's
// sender for a catch-up, as a newer copy state does. One over the statement held asks nothing.
TEST_F(GroupSettingTest, AChangeOverANewerStatementAsksForACatchUp) {
  Join(bob.Id());
  MembershipOutcome statement;
  ASSERT_TRUE(ReceiveStatement(5, {bob.Id(), carol.Id()}, statement));
  MembershipOutcome current;
  ASSERT_TRUE(ReceiveChange(carol.Rename("Hike", 1), carol, current)); // over epoch 5, the one held
  EXPECT_FALSE(current.catch_up_group_id);

  GroupChange ahead = carol.Draft(GroupChangeKind::Rename);
  ahead.base_epoch = 6;
  ahead.title = "Hike";
  ahead.title_version = 2;
  MembershipOutcome newer;
  ASSERT_TRUE(ReceiveChange(carol.Signed(ahead), carol, newer));
  EXPECT_EQ(newer.catch_up_group_id, std::optional<std::string>(test::kGroupId));
  EXPECT_EQ(newer.catch_up_ask, carol.Id());
}

/** The group's roster on a clock the test steps: a recompute takes `cost` ms. What waits is taken in by TimeComes. */
class GroupBurstTest : public GroupSettingTest {
protected:
  void Start() {
    Join(bob.Id());
    membership_ = std::make_unique<InboundMembership>(threads_, *roster_, sender_, local_keys_, nullptr, [this] {
      return now += cost; // read before and after a recompute
    });
    membership_->SetTakeInLater([this](const std::string& group_id, const int64_t delay_ms) {
      EXPECT_EQ(group_id, test::kGroupId);
      waits.push_back(delay_ms);
    });
    sender_.SetOnSenderCard([this](const AccountCard& card) { kept.insert(card.keys.account_id); });
    sender_.SetOnUnknownSenderDevice(
        [this](const std::string& account, const std::string&, int64_t) { asked.insert(account); });
    membership_->SetOnRosterMember(
        [this](const GroupMembershipCodec::MemberJoinedEntry& entry) { newcomers.insert(entry.member_identity); });
    MembershipOutcome outcome;
    ASSERT_TRUE(ReceiveStatement(5, {bob.Id(), carol.Id()}, outcome));
  }
  /** A recompute that took 100 ms, so that what comes next queues. */
  void SlowOne() {
    cost = 100;
    MembershipOutcome outcome;
    ASSERT_TRUE(ReceiveChange(alice.LinkAdd("slow-" + std::to_string(slow++)), alice, outcome));
    cost = 0;
  }
  Roe<bool> TimeComes(MembershipOutcome& outcome) {
    now += RecomputeSpacer::kMostMs;
    return membership_->TakeInQueued(test::kGroupId, &outcome);
  }
  /** `signer`'s change with the newcomer's card beside it, without the signer's own. */
  Roe<void> ReceiveAdd(const GroupChange& add, const test::Person& signer) {
    ThreadMessage message =
        GroupMembershipCodec::BuildSystemMessage(
            "direct", GroupMembershipControlType::GroupChange, "Group change",
            group_roster_sync_codec::EncodeChange(
                add, group_roster_sync_codec::ChangeNewcomer{.member_identity = add.member, .card = Object{}}),
            signer.Id())
            .value();
    MembershipOutcome outcome;
    auto applied = membership_->Apply(message, signer.Id(), &outcome);
    EXPECT_EQ(message.payload_json.find("newcomer"), std::string::npos) << "what is stored keeps no card";
    return applied;
  }
  /** `change` without its signer's card, from `sender`: its signer, or a member handing it on. */
  Roe<void> ReceiveWithoutCard(const GroupChange& change, const test::Person& sender, MembershipOutcome& outcome) {
    ThreadMessage message =
        GroupMembershipCodec::BuildSystemMessage("direct", GroupMembershipControlType::GroupChange, "Group change",
                                                 group_roster_sync_codec::EncodeChange(change), sender.Id())
            .value();
    return membership_->Apply(message, sender.Id(), &outcome);
  }
  std::string Title() { return threads_.GetThread(group_thread_id_).value()->title; }
  size_t Held() { return roster_->ListGroupChanges(test::kGroupId).value().size(); }
  bool In(const std::string& account) { return *roster_->IsMember(test::kGroupId, account); }

  const test::Person& frank = test::Named("frank");
  int64_t now = 1'000;
  int64_t cost = 0;
  int slow = 0;
  std::vector<int64_t> waits;
  std::set<std::string> kept, asked, newcomers;
};

TEST_F(GroupBurstTest, QuickRecomputesAreNeverPutOff) {
  Start();
  cost = RecomputeSpacer::kNoticeableMs - 1;
  for (uint64_t n = 1; n <= 20; ++n) {
    MembershipOutcome outcome;
    ASSERT_TRUE(ReceiveChange(carol.Rename("T" + std::to_string(n), n), carol, outcome));
    EXPECT_EQ(Title(), "T" + std::to_string(n));
  }
  EXPECT_TRUE(waits.empty());
}

TEST_F(GroupBurstTest, WithNobodyToTakeThemInLaterNoChangeWaits) {
  Start();
  membership_->SetTakeInLater({});
  SlowOne();
  MembershipOutcome outcome;
  ASSERT_TRUE(ReceiveChange(carol.Rename("T1", 1), carol, outcome));
  EXPECT_EQ(Title(), "T1");
}

TEST_F(GroupBurstTest, TheChangesOfABurstQueueAndGoIntoOneRecompute) {
  Start();
  for (int burst = 0; burst < 3; ++burst) {
    waits.clear();
    SlowOne();
    const size_t held = Held();
    const std::string before = Title();
    for (uint64_t n = 1; n <= 20; ++n) {
      MembershipOutcome outcome;
      ASSERT_TRUE(ReceiveChange(
          carol.Rename("B" + std::to_string(burst) + "/" + std::to_string(n), static_cast<uint64_t>(burst) * 20 + n),
          carol, outcome));
    }
    EXPECT_EQ(waits, std::vector<int64_t>{100 * RecomputeSpacer::kRest}) << "one timer for all of them";
    EXPECT_EQ(Title(), before);
    EXPECT_EQ(Held(), held) << "nothing is held that has not been through a recompute";
    MembershipOutcome outcome;
    EXPECT_TRUE(TimeComes(outcome).value()) << "it wrote what the user sees";
    EXPECT_EQ(Title(), "B" + std::to_string(burst) + "/20");
    EXPECT_FALSE(TimeComes(outcome).value()) << "a second timer finds nothing";
  }
}

TEST_F(GroupBurstTest, WhateverElseComesABurstEndsWithItsTimerInTheSameFinish) {
  // Nothing more, or once the wait is over but the timer still on its way: a member's change, a stranger's, a forged one.
  for (int by = 0; by < 4; ++by) {
    Start();
    SlowOne();
    MembershipOutcome outcome;
    ASSERT_TRUE(ReceiveChange(carol.Rename("New name", 1), carol, outcome));
    // Our removal, handed on without its signer's card: not proved when it comes, so it queues as others do.
    ASSERT_TRUE(ReceiveWithoutCard(alice.Remove(bob.Id()), carol, outcome));
    now += RecomputeSpacer::kMostMs;
    GroupChange forged = carol.Rename("Forged", 9);
    forged.signature_b64 = frank.Signed(forged).signature_b64;
    if (by > 0) {
      EXPECT_TRUE(by == 1   ? ReceiveChange(alice.LinkAdd("L"), alice, outcome)
                  : by == 2 ? ReceiveChange(frank.Rename("Frank's", 9), frank, outcome)
                            : ReceiveChange(forged, carol, outcome))
          << "it joins the queue";
    }
    EXPECT_EQ(outcome.about_us, MembershipOutcome::AboutUs::None) << by;
    EXPECT_EQ(waits.size(), 1u);
    waits.clear();
    EXPECT_TRUE(TimeComes(outcome).value()) << by;
    EXPECT_EQ(Title(), "New name") << by;
    EXPECT_EQ(outcome.about_us, MembershipOutcome::AboutUs::Removed) << by;
    EXPECT_EQ(outcome.about_us_group_thread_id, group_thread_id_) << by;
    EXPECT_EQ(roster_->LoadMetadata(test::kGroupId).value()->sync_state, GroupSyncState::Removed) << by;
  }
}

TEST_F(GroupBurstTest, ALostTimerIsSetAgainByWhatComesLater) {
  Start();
  SlowOne();
  MembershipOutcome outcome;
  ASSERT_TRUE(ReceiveChange(carol.Rename("T1", 1), carol, outcome));
  ASSERT_EQ(waits.size(), 1u);
  now += waits.front() + RecomputeSpacer::kMostMs; // due, and a while more: a busy runtime is not a lost one
  ASSERT_TRUE(ReceiveChange(carol.Rename("T2", 2), carol, outcome));
  EXPECT_EQ(waits.size(), 1u);
  now += 1;
  ASSERT_TRUE(ReceiveChange(carol.Rename("T3", 3), carol, outcome));
  ASSERT_TRUE(ReceiveChange(carol.Rename("T4", 4), carol, outcome));
  EXPECT_EQ(waits, (std::vector<int64_t>{100 * RecomputeSpacer::kRest, 0})) << "one more";
  ASSERT_TRUE(TimeComes(outcome));
  EXPECT_EQ(Title(), "T4");
}

TEST_F(GroupBurstTest, AFullQueuesLostTimerIsSetAgainToo) {
  Start();
  SlowOne();
  MembershipOutcome outcome;
  for (size_t n = 0; n < kPlacesForAny; ++n) {
    ASSERT_TRUE(ReceiveChange(carol.Rename("T" + std::to_string(n), 1 + n), carol, outcome)) << n;
  }
  EXPECT_FALSE(ReceiveChange(carol.Rename("One more", 999), carol, outcome));
  ASSERT_EQ(waits.size(), 1u);
  now += waits.front() + RecomputeSpacer::kMostMs + 1;
  EXPECT_FALSE(ReceiveChange(carol.Rename("One more", 999), carol, outcome)) << "the queue is as full as before";
  EXPECT_EQ(waits.size(), 2u);
  ASSERT_TRUE(TimeComes(outcome));
  EXPECT_FALSE(Title().empty());
  EXPECT_EQ(Held(), kPlacesForAny);
}

TEST_F(GroupBurstTest, AStatementThatComesInABurstLeavesItsChangesTheirLines) {
  Start();
  SlowOne();
  MembershipOutcome outcome;
  const GroupChange rename = carol.Rename("New name", 1);
  ASSERT_TRUE(ReceiveChange(rename, carol, outcome));
  ASSERT_TRUE(ReceiveStatement(6, {bob.Id(), carol.Id()}, outcome));
  const size_t lines = threads_.GetMessages(group_thread_id_).value().size();
  ASSERT_TRUE(TimeComes(outcome));
  EXPECT_EQ(Title(), "New name");
  EXPECT_EQ(threads_.GetMessages(group_thread_id_).value().size(), lines + 1);
}

TEST_F(GroupBurstTest, WhatAChangeBringsIsKeptInABurstAsOutsideOne) {
  for (const bool burst : {false, true}) {
    Start();
    kept.clear();
    asked.clear();
    newcomers.clear();
    if (burst) {
      SlowOne();
      kept.clear();
    }
    ASSERT_TRUE(ReceiveAdd(carol.AddByLink(frank.Id(), "slow-0"), carol)); // no card of hers here: hers is asked for
    MembershipOutcome outcome;
    ASSERT_TRUE(ReceiveChange(alice.Add(test::Named("gina").Id()), alice, outcome)); // with hers beside it
    if (burst) {
      EXPECT_TRUE(kept.empty() && asked.empty() && newcomers.empty());
      ASSERT_TRUE(TimeComes(outcome));
    }
    EXPECT_TRUE(asked.contains(carol.Id())) << burst;
    EXPECT_TRUE(kept.contains(alice.Id())) << burst;
    EXPECT_FALSE(newcomers.contains(frank.Id())) << "his add does not count before her card is here";
  }
  Start();
  SlowOne();
  GroupChange add = carol.AddByLink(frank.Id(), "slow-0");
  add.signer_card = carol.Card();
  ASSERT_TRUE(ReceiveAdd(add, carol));
  MembershipOutcome outcome;
  ASSERT_TRUE(ReceiveWithoutCard(frank.Rename("Frank's", 1), frank, outcome)); // his card is not here
  ASSERT_TRUE(TimeComes(outcome));
  EXPECT_TRUE(In(frank.Id()));
  EXPECT_TRUE(newcomers.contains(frank.Id()));
  EXPECT_TRUE(asked.contains(frank.Id())) << "brought in by the same burst";
}

TEST_F(GroupBurstTest, ChangesByPeopleTheGroupDoesNotKnowTakeNoRoomInABurst) {
  Start();
  SlowOne();
  constexpr size_t kMost = kPlacesOfOutsiders;
  size_t taken = 0;
  for (uint64_t n = 0; n < kMost + 40; ++n) {
    MembershipOutcome outcome;
    taken += ReceiveChange(frank.Rename("F" + std::to_string(n), n + 1), frank, outcome) ? 1 : 0;
  }
  EXPECT_EQ(taken, kMost) << "a few places are theirs";
  MembershipOutcome queued;
  EXPECT_TRUE(ReceiveChange(alice.Rename("Alice's", 2), alice, queued));
  EXPECT_TRUE(ReceiveChange(carol.Leave(), carol, queued)) << "a leave and a removal are taken all the same";
  EXPECT_TRUE(ReceiveChange(alice.Remove(test::Named("gina").Id()), alice, queued));
  MembershipOutcome outcome;
  ASSERT_TRUE(TimeComes(outcome));
  EXPECT_EQ(Title(), "Alice's");
  EXPECT_FALSE(In(carol.Id()));
  EXPECT_EQ(Held(), 4u) << "none of Frank's are left";
}

TEST_F(GroupBurstTest, WhatTakesAMemberOutDoesNotWait) {
  // The owner removes us; another device of ours leaves; a member leaves.
  for (int who = 0; who < 3; ++who) {
    Start();
    SlowOne();
    const std::string name = "New name " + std::to_string(who);
    MembershipOutcome outcome;
    ASSERT_TRUE(ReceiveChange(alice.Rename(name, 1), alice, outcome));
    const std::string out = who < 2 ? bob.Id() : carol.Id();
    if (who == 0) {
      ASSERT_TRUE(ReceiveChange(alice.Remove(bob.Id()), alice, outcome));
    } else {
      const test::Person& leaver = who == 1 ? bob : carol;
      ASSERT_TRUE(ReceiveChange(leaver.Leave(), leaver, outcome));
    }
    EXPECT_FALSE(In(out)) << who;
    EXPECT_NE(Title(), name) << "what had queued waits for its timer";
    const size_t held = Held();
    EXPECT_EQ(TimeComes(outcome).value(), who >= 2) << who;
    EXPECT_EQ(Title() == name, who >= 2) << "a group we are out of gets nothing more";
    EXPECT_EQ(Held(), who >= 2 ? held + 1 : held);
  }
}

TEST_F(GroupBurstTest, NobodyGetsARecomputeWithACloseThatTakesNobodyOut) {
  Start();
  MembershipOutcome outcome;
  SlowOne();
  ASSERT_TRUE(ReceiveChange(alice.Rename("New name", 1), alice, outcome));
  waits.clear();
  const size_t held = Held();
  GroupChange forged = alice.Remove(bob.Id());
  forged.signature_b64 = carol.Signed(forged).signature_b64;
  ASSERT_TRUE(ReceiveWithoutCard(carol.Leave(), carol, outcome)) << "a leave that is not proved here, her own too";
  ASSERT_TRUE(ReceiveChange(carol.Remove(bob.Id()), carol, outcome)) << "a member may remove no one";
  ASSERT_TRUE(ReceiveChange(alice.Remove(frank.Id()), alice, outcome)) << "he is not in";
  ASSERT_TRUE(ReceiveChange(forged, alice, outcome));
  ASSERT_TRUE(ReceiveWithoutCard(alice.Remove(bob.Id()), carol, outcome)) << "handed on, and not proved here";
  EXPECT_EQ(Held(), held);
  EXPECT_NE(Title(), "New name");
  EXPECT_TRUE(In(bob.Id()) && In(carol.Id()));
}

TEST_F(GroupBurstTest, AChangeLostWhileItQueuedShowsInTheNextGroupCopy) {
  Start();
  SlowOne();
  MembershipOutcome outcome;
  const GroupChange rename = carol.Rename("New name", 1);
  ASSERT_TRUE(ReceiveChange(rename, carol, outcome));
  membership_ = std::make_unique<InboundMembership>(threads_, *roster_, sender_, local_keys_); // the app ended
  EXPECT_NE(Title(), "New name");

  InMemoryConversationStore other_threads; // Carol's device, which holds what Bob's does, and the rename
  InMemoryGroupRosterStore others(other_threads);
  ASSERT_TRUE(others.UpsertMetadata(roster_->LoadMetadata(test::kGroupId).value().value()));
  const auto rows = roster_->ListGroupChanges(test::kGroupId).value();
  for (const StoredGroupChange& row : rows) {
    ASSERT_TRUE(others.UpsertGroupChange(row));
  }
  ASSERT_EQ(group_roster_sync::CopyState(others, test::kGroupId),
            group_roster_sync::CopyState(*roster_, test::kGroupId));
  GroupChange held = rename;
  held.signer_card = carol.Card();
  ASSERT_TRUE(group_roster_sync::HoldChange(others, held, sender_.AccountCards(), test::kNowMs));
  MembershipOutcome copy;
  membership_->NoteCopyState(test::kGroupId, group_roster_sync::CopyState(others, test::kGroupId), carol.Id(), copy);
  EXPECT_EQ(copy.catch_up_ask, carol.Id());
}

TEST_F(GroupBurstTest, SomeoneWhoJoinsInABurstJoinsAndWhatTheySignCounts) {
  Start();
  SlowOne();
  MembershipOutcome outcome;
  ASSERT_TRUE(ReceiveChange(frank.Rename("Frank's", 1), frank, outcome)) << "before the add that brings him in";
  ASSERT_TRUE(ReceiveChange(carol.AddByLink(frank.Id(), "slow-0"), carol, outcome));
  ASSERT_TRUE(TimeComes(outcome));
  EXPECT_TRUE(In(frank.Id()));
  EXPECT_EQ(Title(), "Frank's");
}

TEST_F(GroupBurstTest, ARecomputeTheProcessStoodStillInPutsTheNextOffForSecondsAtMost) {
  Start();
  cost = 20 * 60'000; // twenty minutes asleep in the middle of one
  MembershipOutcome outcome;
  ASSERT_TRUE(ReceiveChange(carol.Rename("T1", 1), carol, outcome));
  cost = 0;
  ASSERT_TRUE(ReceiveChange(carol.Rename("T2", 2), carol, outcome));
  ASSERT_EQ(waits.size(), 1u);
  EXPECT_LE(waits.front(), RecomputeSpacer::kMostMs);
  ASSERT_TRUE(TimeComes(outcome));
  ASSERT_TRUE(ReceiveChange(carol.Rename("T3", 3), carol, outcome));
  EXPECT_EQ(Title(), "T3") << "at once again";
}

} // namespace
} // namespace pp::conversation

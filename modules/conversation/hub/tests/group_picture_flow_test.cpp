// A group's picture from one member's device to another's: the real membership workflow, inbound step and picture
// bytes on each device, a relay in memory between them, and the messages carried by the test.
#include "conversation/hub/tests/GroupFlowKit.h"

#include <algorithm>
#include <limits>

namespace pp::conversation {
namespace {

using namespace flow_test;

class GroupPictureFlowTest : public ::testing::Test {
protected:
  void SetUp() override {
    relay_->limits.anyone_allowed = true;
    const std::vector<const Party*> all = {&alice, &bob, &carol};
    for (Party* p : {&alice, &bob, &carol}) {
      p->Knows(alice, all);
    }
    ASSERT_TRUE(alice.groups.SignAndSendRoster(kGroup));
    Carry();
  }

  /** Every message to whom it is for, and what each device then does. */
  void Carry() {
    while (!mail_.empty()) {
      const Sent sent = mail_.front();
      mail_.pop_front();
      for (Party* p : {&alice, &bob, &carol}) {
        if (p->id == sent.to) {
          const auto taken = p->Take(sent);
          EXPECT_TRUE(taken) << taken.error().message;
        }
      }
    }
    for (Party* p : {&alice, &bob, &carol}) {
      p->Work();
    }
  }

  std::deque<Sent> mail_;
  std::shared_ptr<InMemoryStoreRelay> relay_ = InMemoryStoreRelay::Make();
  Party alice{"alice", mail_, relay_};
  Party bob{"bob", mail_, relay_};
  Party carol{"carol", mail_, relay_};
};

TEST_F(GroupPictureFlowTest, AMembersPictureReachesEveryoneAndStaysOnceTheOwnerFoldedIt) {
  using Kind = GroupMembershipControlType;
  const auto set = bob.pictures->SetPicture(kGroup, Png(1));
  ASSERT_TRUE(set) << set.error().message;
  Carry();
  for (Party* p : {&alice, &bob, &carol}) {
    EXPECT_EQ(FileOf(*p->pictures), Png(1));
    EXPECT_EQ(p->Lines(), std::vector<Kind>{Kind::GroupPictureChanged}) << "one line, and none about the title";
    EXPECT_EQ(p->roster.LoadMetadata(kGroup).value()->title, "Hikers");
  }

  ASSERT_TRUE(alice.groups.FoldNow(kGroup).value());
  Carry();
  EXPECT_FALSE(alice.groups.FoldNow(kGroup).value()) << "said once";
  for (Party* p : {&alice, &bob, &carol}) {
    EXPECT_TRUE(p->roster.ListGroupChanges(kGroup).value().empty());
    EXPECT_EQ(FileOf(*p->pictures), Png(1));
    EXPECT_EQ(p->Lines().size(), 1u);
  }
  EXPECT_EQ(bob.assets.ListHolds().value().size(), 1u) << "bob's account holds it on";

  ASSERT_TRUE(alice.pictures->SetPicture(kGroup, Png(2))); // the owner's goes the same way
  Carry();
  EXPECT_EQ(FileOf(*carol.pictures), Png(2));
  EXPECT_TRUE(bob.assets.ListHolds().value().empty()) << "another counts: bob's is let go";

  ASSERT_TRUE(carol.pictures->ClearPicture(kGroup));
  Carry();
  for (Party* p : {&alice, &bob, &carol}) {
    EXPECT_FALSE(p->pictures->Picture(kGroup));
    EXPECT_EQ(p->Lines().size(), 3u);
  }
}

TEST_F(GroupPictureFlowTest, APictureLineFromTheWireIsRefused) {
  const auto line = GroupMembershipCodec::BuildSystemMessage(
      "direct", GroupMembershipControlType::GroupPictureChanged, "x",
      GroupMembershipCodec::EncodeGroupPictureChanged({.group_id = kGroup}), bob.id);
  ASSERT_TRUE(line);
  EXPECT_FALSE(carol.Take({.from = bob.id, .to = carol.id, .payload_json = line->payload_json}));
  EXPECT_TRUE(carol.Lines().empty());
}

TEST_F(GroupPictureFlowTest, TheOwnersRenameGoesOutAsAMessage) {
  const uint64_t epoch = alice.Metadata().roster_epoch;
  ASSERT_TRUE(alice.groups.RenameGroupShared(kGroup, "Walkers"));
  EXPECT_EQ(mail_.size(), 2u);
  Carry();
  for (Party* p : {&alice, &bob, &carol}) {
    EXPECT_EQ(p->Metadata().title, "Walkers");
    EXPECT_EQ(p->Metadata().roster_epoch, epoch) << "no statement was needed";
  }
}

TEST_F(GroupPictureFlowTest, TheOwnerRenamesAGroupWhoseTitleVersionHasNoRoom) {
  const GroupRosterStatement worn = alice.Says("Worn", group_title::kLastVersion);
  alice.Hears(worn);
  bob.Hears(worn); // Carol was away
  ASSERT_TRUE(alice.groups.RenameGroupShared(kGroup, "Walkers"));
  std::reverse(mail_.begin(), mail_.end()); // the later statement first
  Carry();
  for (Party* p : {&alice, &bob, &carol}) {
    EXPECT_EQ(p->Metadata().title, "Walkers");
    EXPECT_TRUE(group_title::HasRoom(p->Metadata().title_version));
  }
  ASSERT_TRUE(bob.groups.RenameGroupShared(kGroup, "Climbers"));
  Carry();
  for (Party* p : {&alice, &bob, &carol}) {
    EXPECT_EQ(p->Metadata().title, "Climbers") << "and the group can be renamed as before";
  }
}

TEST_F(GroupPictureFlowTest, TheOwnersRenamePastTheReachOfTheStatementIsSaidByOne) {
  const uint64_t stated = group_roster_sync::Held(alice.Metadata())->title_version;
  for (Party* p : {&alice, &bob, &carol}) { // the last version within reach is taken
    GroupMetadata metadata = p->Metadata();
    metadata.title = "Edge";
    metadata.title_version = stated + group_title::kMaxVersionStep;
    ASSERT_TRUE(p->roster.UpsertMetadata(metadata));
  }
  ASSERT_TRUE(alice.groups.RenameGroupShared(kGroup, "Walkers"));
  std::reverse(mail_.begin(), mail_.end());
  Carry();
  for (Party* p : {&alice, &bob, &carol}) {
    EXPECT_EQ(p->Metadata().title, "Walkers");
  }
}

TEST_F(GroupPictureFlowTest, TheOwnersRenameNeverPutsAnOlderStatementBack) {
  std::atomic<bool> done = false;
  std::thread signs([&] { // the fold's thread, while the owner renames on another
    while (!done) {
      EXPECT_TRUE(alice.groups.SignRoster(kGroup));
    }
  });
  uint64_t newest = 0;
  for (int n = 0; n < 300; ++n) {
    ASSERT_TRUE(alice.groups.RenameGroupShared(kGroup, "Title " + std::to_string(n)));
    const auto held = group_roster_sync::Held(alice.Metadata());
    ASSERT_TRUE(held);
    EXPECT_GE(held->roster_epoch, newest);
    newest = std::max(newest, held->roster_epoch);
  }
  done = true;
  signs.join();
  EXPECT_EQ(alice.Metadata().title, "Title 299");
  EXPECT_GE(group_roster_sync::Held(alice.Metadata())->roster_epoch, newest);
}

/** The owner's device with an older statement put back over the one everyone has (what v0.64.1 and before could do). */
class OwnerBehindTest : public GroupPictureFlowTest {
protected:
  void SetUp() override {
    GroupPictureFlowTest::SetUp();
    const GroupMetadata older = alice.Metadata();
    ASSERT_TRUE(bob.groups.RenameGroupShared(kGroup, "Walkers"));
    Carry();
    ASSERT_TRUE(alice.groups.SignAndSendRoster(kGroup));
    Carry();
    newest = group_roster_sync::Held(bob.Metadata())->roster_epoch;
    ASSERT_GT(newest, older.roster_epoch);
    ASSERT_TRUE(alice.roster.UpsertMetadata(older));
  }
  GroupCopyState State(Party& p) { return group_roster_sync::CopyState(p.roster, kGroup); }
  /** The member check's request and reply, as the control lane carries them. */
  void AsksForTheRoster(Party& who, Party& member) {
    const auto request = group_roster_sync::BeginCatchUp(who.roster, kGroup, util::NowUnixMs()).value().value();
    const auto reply = group_roster_sync::Answer(member.roster, request, who.id).value().value();
    ASSERT_TRUE(group_roster_sync::ApplyReply(who.roster, reply, who.id, member.id, {}, util::NowUnixMs()));
  }

  uint64_t newest = 0;
};

TEST_F(OwnerBehindTest, TheNextCheckWithAMemberPutsItRight) {
  EXPECT_TRUE(group_roster_sync::NeedsCatchUp(State(alice), State(bob))) << "so a member's next copy asks";
  AsksForTheRoster(alice, bob);
  EXPECT_EQ(State(alice), State(bob));
  EXPECT_EQ(alice.Metadata().title, "Walkers");
}

TEST_F(OwnerBehindTest, WithoutACheckTheOwnersLaterStatementsPutItRight) {
  const auto renamed = [this](const std::string& title) {
    ASSERT_TRUE(carol.groups.RenameGroupShared(kGroup, title));
    Carry();
    ASSERT_TRUE(alice.groups.SignAndSendRoster(kGroup));
    Carry();
    for (Party* p : {&alice, &bob, &carol}) {
      EXPECT_EQ(p->Metadata().title, title);
    }
  };
  renamed("Climbers"); // at the epoch the others already have: one of the two stands on each device
  renamed("Runners");
  EXPECT_GT(State(alice).statement_epoch, newest);
  EXPECT_EQ(State(alice), State(bob));
  EXPECT_EQ(State(alice), State(carol));
}

TEST_F(GroupPictureFlowTest, AMemberHasTwoLinksAndMakesRoomByRevokingOne) {
  const auto live = [&](Party& p) { return p.links.LiveLinks(kGroup).size(); };
  const auto fold = [&] {
    ASSERT_TRUE(alice.groups.FoldNow(kGroup));
    Carry();
  };
  const auto first = bob.links.MakeLink(kGroup);
  ASSERT_TRUE(first) << first.error().message;
  ASSERT_TRUE(bob.links.MakeLink(kGroup));
  Carry();
  const auto third = bob.links.MakeLink(kGroup);
  ASSERT_FALSE(third);
  EXPECT_EQ(third.error().message, kGroupLinksAtMostError);
  EXPECT_TRUE(mail_.empty()) << "nothing was signed";
  EXPECT_TRUE(carol.links.MakeLink(kGroup)) << "each member has their own";
  Carry();

  ASSERT_TRUE(bob.links.RevokeLink(kGroup, first->link_id));
  const auto again = bob.links.MakeLink(kGroup);
  ASSERT_TRUE(again) << "at once after his own revoke";
  Carry();
  fold();
  for (Party* p : {&alice, &bob, &carol}) {
    EXPECT_EQ(live(*p), 3u);
  }

  ASSERT_TRUE(alice.links.RevokeLink(kGroup, again->link_id));
  Carry();
  EXPECT_EQ(bob.links.MakeLink(kGroup).error().message, kGroupLinkPlaceSoonError);
  fold();
  EXPECT_TRUE(bob.links.MakeLink(kGroup)) << "the owner's statement no longer lists it";
}

TEST_F(GroupPictureFlowTest, ALinkIsMadeForAWeekAtMost) {
  constexpr int64_t kDay = 24LL * 60 * 60 * 1000;
  for (const int64_t asked : {std::numeric_limits<int64_t>::min(), int64_t{0}, kDay, 7 * kDay, 7 * kDay + 1, 30 * kDay,
                              std::numeric_limits<int64_t>::max()}) {
    SCOPED_TRACE(asked);
    const int64_t lives = asked > 0 ? std::min(asked, 7 * kDay) : 7 * kDay;
    const int64_t before = util::NowUnixMs();
    const auto made = bob.links.MakeLink(kGroup, 0, asked);
    const int64_t after = util::NowUnixMs();
    ASSERT_TRUE(made) << made.error().message;
    EXPECT_GE(made->expires_at, before + lives);
    EXPECT_LE(made->expires_at, after + lives);
    const auto text = group_invite_link::Find(made->text);
    ASSERT_TRUE(text);
    EXPECT_EQ(text->expires_at, made->expires_at);
    ASSERT_TRUE(bob.links.RevokeLink(kGroup, made->link_id));
    Carry();
  }
}

TEST_F(GroupPictureFlowTest, ExpiredLinksOfOursAreRevokedWhenANewOneNeedsTheirPlace) {
  const int64_t now = util::NowUnixMs();
  const auto stated = [&](const std::string& id, const int64_t ago) {
    return GroupInviteLink{.link_id = id, .secret_hash = "hash", .maker = bob.id, .expires_at = now - ago};
  };
  const GroupRosterStatement with = alice.Lists({stated("newer", 1000), stated("older", 2000)});
  for (Party* p : {&alice, &bob, &carol}) {
    p->Hears(with);
    EXPECT_TRUE(p->links.LiveLinks(kGroup).empty());
  }
  const auto made = bob.links.MakeLink(kGroup);
  ASSERT_TRUE(made) << made.error().message;
  EXPECT_EQ(mail_.size(), 4u) << "one revoke and the link, to Alice and Carol";
  std::vector<std::string> revoked;
  for (const GroupChange& change : group_roster_sync::HeldChanges(bob.roster, kGroup)) {
    if (change.kind == GroupChangeKind::LinkRevoke) {
      revoked.push_back(change.link_id);
    }
  }
  EXPECT_EQ(revoked, std::vector<std::string>{"older"}) << "the first to expire, and no more than it takes";
  Carry();
  for (Party* p : {&alice, &bob, &carol}) {
    const auto rows = p->links.LiveLinks(kGroup);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows.front().link_id, made->link_id);
  }
}

/** The owner's folds as they are scheduled, and the statements they send. */
class ScheduledFoldTest : public GroupPictureFlowTest {
protected:
  void SetUp() override {
    GroupPictureFlowTest::SetUp();
    ASSERT_TRUE(alice.roster.UpsertMember(kGroup, {.member_identity = zoe.Id(), .role = MemberRole::Member}));
    ASSERT_TRUE(alice.groups.SignRoster(kGroup, {zoe.Id()}));
    mail_.clear();
    alice.groups.SetFoldLater([this](int64_t, std::function<void()> job) { folds.push_back(std::move(job)); });
  }

  void Holds(const size_t renames, const uint64_t base_epoch) {
    for (size_t n = 0; n < renames; ++n) {
      GroupChange change = zoe.Draft(GroupChangeKind::Rename);
      change.group_id = kGroup;
      change.base_epoch = base_epoch;
      change.title = "T" + std::to_string(n);
      change.title_version = 1;
      change = zoe.Signed(std::move(change));
      change.signer_card = zoe.Card();
      ASSERT_TRUE(alice.roster.UpsertGroupChange({.group_id = kGroup,
                                                  .change_id = group_change::Id(change),
                                                  .change_json = DumpJson(group_change::ToJson(change))}));
    }
  }
  uint64_t Epoch() { return group_roster_sync::Held(alice.Metadata())->roster_epoch; }

  /** Every fold that comes, each run once its wait is over; how many statements went out. */
  size_t RunsFolds() {
    const uint64_t before = Epoch();
    mail_.clear();
    alice.groups.ScheduleFold(kGroup);
    alice.groups.ScheduleFold(kGroup);
    size_t rounds = 0;
    for (; !folds.empty() && rounds < 10; ++rounds) {
      EXPECT_EQ(folds.size(), 1u) << "one at a time";
      auto job = std::move(folds.front());
      folds.pop_front();
      job();
    }
    const size_t statements = Epoch() - before;
    EXPECT_LE(rounds, 2u) << "none is scheduled once there is nothing left";
    EXPECT_EQ(mail_.size(), statements * 3) << "to Bob, Carol and Zoe, once each";
    return statements;
  }

  test::Person& zoe = test::Named("zoe");
  std::deque<std::function<void()>> folds;
};

TEST_F(ScheduledFoldTest, OneFoldSettlesAllThatIsHeldAndThenThereIsNone) {
  for (const uint64_t made_at : {Epoch(), uint64_t{1'000'000}}) {
    Holds(kMaxFolded, made_at);
    EXPECT_EQ(RunsFolds(), 1u);
    EXPECT_TRUE(alice.roster.ListGroupChanges(kGroup).value().empty());
    EXPECT_EQ(RunsFolds(), 0u) << "asked again, it signs nothing";
  }
}

} // namespace
} // namespace pp::conversation

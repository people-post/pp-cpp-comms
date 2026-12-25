// A group's picture from one member's device to another's: the real membership workflow, inbound step and picture
// bytes on each device, a relay in memory between them, and the messages carried by the test.
#include "conversation/hub/GroupAssets.h"
#include "conversation/hub/GroupInviteLinkWorkflow.h"
#include "conversation/hub/GroupMembershipWorkflow.h"
#include "conversation/hub/MembershipFollowUp.h"

#include "content/testing/InMemoryStoreRelay.h"
#include "conversation/GroupMembershipCodec.h"
#include "conversation/GroupRosterSync.h"
#include "conversation/GroupTitle.h"
#include "conversation/InboundMembership.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "conversation/testing/InMemoryGroupStores.h"
#include "conversation/tests/GroupChangeTestKit.h"
#include "core/crypto/CryptoConstants.h"
#include "core/net/SwitchableDirectoryClient.h"
#include "core/net/testing/FakeRelaySigner.h"
#include "core/people/OwnCards.h"
#include "core/people/testing/InMemoryPeerCards.h"

#include "common/Utilities.h"
#include "common/ValueJson.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <thread>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

using content::NodeRelayStore;
using content::testing::InMemoryStoreRelay;
constexpr char kGroup[] = "group:hikers";

const RelayId& TheRelay() {
  static const RelayId id = RelayId::FromRaw(ByteVector(kRelayIdBytes, 1)).value();
  return id;
}

std::vector<uint8_t> Png(const uint8_t n) {
  std::vector<uint8_t> file = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
  file.resize(2000, n);
  return file;
}

/** The file a device shows; empty when it shows none. */
std::vector<uint8_t> FileOf(const GroupAssets& assets) {
  auto shown = assets.Picture(kGroup);
  return shown ? std::move(shown->file) : std::vector<uint8_t>{};
}

struct Sent {
  std::string from;
  std::string to;
  std::string payload_json;
};

/** What the workflow sends, for the test to carry. */
class Post final : public IGroupMembershipMessaging {
public:
  Post(std::deque<Sent>& mail, InMemoryConversationStore& threads, OwnCards& own, GroupCardLookup cards)
      : mail_(mail), threads_(threads), own_(own), cards_(std::move(cards)) {}

  Roe<ThreadMessage> SendUserMessage(const std::string& thread_id, const std::string&,
                                     const SendRelayOptions& options) override {
    auto thread = threads_.GetThread(thread_id);
    if (!thread || !*thread) {
      return Error("no thread");
    }
    mail_.push_back(
        {.from = me, .to = (*thread)->peer_identity_value, .payload_json = options.payload_json.value_or("")});
    return ThreadMessage{};
  }
  Roe<void> SendControl(const std::string&, const ThreadMessage&, bool, bool) override { return {}; }
  void SendControlToMany(std::vector<ControlSend>, ControlSendsDone, WorkerLane) override {}
  Roe<void> NotifyOwnDevices(const ThreadMessage&) override { return {}; }
  OwnCards& OwnAccountCards() override { return own_; }
  GroupCardLookup GroupChangeCards() override { return cards_; }
  void SurfaceGroupDissolved(const std::string&) override {}

  std::string me;

private:
  std::deque<Sent>& mail_;
  InMemoryConversationStore& threads_;
  OwnCards& own_;
  GroupCardLookup cards_;
};

class Party {
public:
  Party(const std::string& name, std::deque<Sent>& mail, std::shared_ptr<InMemoryStoreRelay> relay)
      : dir_(std::filesystem::temp_directory_path() / ("pp_picture_flow_" + name + "_" + util::GenerateUuid())),
        identity_((std::filesystem::create_directories(dir_), dir_.string()), name),
        contacts_(dir_.string()),
        relay_(std::move(relay)),
        post_(mail, threads, own_, [](const std::string&) { return std::optional<AccountCard>(); }) {
    EXPECT_TRUE(identity_.SetDek(ByteVector(kDataEncryptionKeySize, 7)));
    EXPECT_TRUE(identity_.LoadOrCreate());
    EXPECT_TRUE(threads.ListThreads());
    id = own_.Card(util::NowUnixMs()).value().keys.account_id;
    post_.me = id;
    relay_->Register(id);
    keys_local_.account_id = [this]() -> Roe<std::string> { return id; };
    pictures = std::make_unique<GroupAssets>(
        assets, GroupAssets::Ports{
                    .relays = []() { return std::vector<GroupAssets::Relay>{{TheRelay(), true}}; },
                    .store = [this](const RelayId&) { return Store(); },
                    .groups = []() { return std::vector<std::string>{kGroup}; },
                    .counted = [this](const std::string& group) { return groups.PictureOf(group); },
                    .may_set = [this](const std::string& group) { return groups.MaySetPicture(group); },
                    .sign = [this](const std::string& group, const std::optional<content::SealedPicture>& picture,
                                   const std::vector<RelayId>& at) { return groups.SignPicture(group, picture, at); },
                    .changed = [](const std::string&) {},
                    .post = [this](std::function<void()> job) { jobs_.push_back(std::move(job)); },
                    .later = [](int64_t, std::function<void()>) {},
                    .now_ms = []() { return util::NowUnixMs(); },
                    .monotonic_ms = [this]() { return monotonic += GroupAssets::kFetchGapMs; }});
    groups.SetOnPicture([this](const std::string& group) { pictures->Follow(group); });
  }
  ~Party() {
    pictures.reset();
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  /** The group as `owner` has it, with its members; the statement comes by Take. */
  void Knows(const Party& owner, const std::vector<const Party*>& members) {
    GroupMetadata metadata;
    metadata.group_id = kGroup;
    metadata.owner_identity = owner.id;
    metadata.title = "Hikers";
    ASSERT_TRUE(roster.UpsertMetadata(metadata));
    for (const Party* member : members) {
      ASSERT_TRUE(roster.UpsertMember(
          kGroup, {.member_identity = member->id, .role = member == &owner ? MemberRole::Owner : MemberRole::Member}));
    }
    ASSERT_TRUE(threads.FindOrCreateGroupThread(kGroup, "Hikers", {}));
  }

  Roe<void> Take(const Sent& sent) {
    ThreadMessage message;
    message.id = util::GenerateUuid();
    message.content_type = ChatContentType::System;
    message.payload_json = sent.payload_json;
    message.sender_contact_id = sent.from;
    MembershipOutcome outcome;
    auto applied = inbound_.Apply(message, sent.from, &outcome);
    FollowUpMembershipAfterIngest(&groups, outcome);
    return applied;
  }

  void Work() {
    while (!jobs_.empty()) {
      auto job = std::move(jobs_.front());
      jobs_.pop_front();
      job();
    }
  }

  GroupMetadata Metadata() { return roster.LoadMetadata(kGroup).value().value(); }

  /** On the owner's device: the statement after the held one, with `title` at `version`, whatever that is. */
  GroupRosterStatement Says(const std::string& title, const uint64_t version) {
    GroupRosterStatement next = group_roster_sync::Held(Metadata()).value();
    next.roster_epoch += 1;
    next.title = title;
    next.title_version = version;
    const std::string key = identity_.Get().value().account_signing_public_key_b64;
    return group_roster_statement::SignStatement(identity_, key, std::move(next)).value();
  }
  /** The same with these links. */
  GroupRosterStatement Lists(std::vector<GroupInviteLink> with) {
    GroupRosterStatement next = group_roster_sync::Held(Metadata()).value();
    next.roster_epoch += 1;
    next.links = std::move(with);
    const std::string key = identity_.Get().value().account_signing_public_key_b64;
    return group_roster_statement::SignStatement(identity_, key, std::move(next)).value();
  }
  void Hears(const GroupRosterStatement& statement) {
    ASSERT_TRUE(group_roster_sync::KeepAndCatchUp(roster, statement, {}, util::NowUnixMs()));
  }

  /** The kinds of the lines in the group's chat. */
  std::vector<GroupMembershipControlType> Lines() {
    std::vector<GroupMembershipControlType> kinds;
    const auto thread = threads.FindGroupThread(kGroup).value();
    const auto rows = threads.GetMessages(thread->id).value();
    for (const ThreadMessage& row : rows) {
      if (const auto kind = GroupMembershipCodec::ControlTypeFromMessage(row)) {
        kinds.push_back(*kind);
      }
    }
    return kinds;
  }

private:
  std::shared_ptr<NodeRelayStore> Store() {
    return std::make_shared<NodeRelayStore>(
        NodeRelayStore::Parts{.relay_id = TheRelay(),
                              .transport = relay_->Transport(),
                              .audience = std::make_shared<FixedRelayAudience>("12D3KooWRelay"),
                              .opener = relay_->Opener(),
                              .account_id = id,
                              .sign = test::FakeRelaySigner(),
                              .now_ms = []() { return util::NowUnixMs(); }});
  }

  std::filesystem::path dir_;
  IdentityStore identity_;
  ContactsStore contacts_;
  std::shared_ptr<InMemoryStoreRelay> relay_;
  InMemoryPeerCardStore card_rows_;
  PeerCards cards_{card_rows_};
  PeerSigningKeyStore signing_keys_;
  PeerKemKeyStore kem_keys_;
  SwitchableDirectoryClient directory_;
  AccountKeyResolver keys_{signing_keys_, kem_keys_, cards_, directory_};
  OwnCards own_{identity_, keys_};
  std::deque<std::function<void()>> jobs_;
  LocalKeys keys_local_;
  InboundSender sender_{[](const std::string&) { return std::optional<AccountCard>(); }};

public:
  std::string id;
  int64_t monotonic = 0;
  InMemoryConversationStore threads;
  InMemoryGroupRosterStore roster{threads};
  InMemoryGroupAssetStore assets;

private:
  GroupInviteGate gate_{[](const std::string&) { return GroupInviteGate::InviterStanding::Contact; }, roster};
  Post post_;
  InboundMembership inbound_{threads, roster, sender_, keys_local_};

public:
  GroupMembershipWorkflow groups{threads, contacts_, identity_, roster, gate_, post_, keys_};
  InMemoryGroupInviteLinkStore own_links;
  GroupInviteLinkWorkflow links{roster, &own_links, groups, post_, identity_};
  std::unique_ptr<GroupAssets> pictures;
};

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

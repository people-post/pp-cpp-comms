#include "conversation/LiveSessionConversation.h"

#include "conversation/testing/InMemoryConversationStore.h"
#include "conversation/testing/InMemoryGroupStores.h"
#include "delivery/types/ThreadChannel.h"
#include "core/people/types/DirectoryJson.h"

#include <gtest/gtest.h>

#include <map>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

// V062: who brings and removes guests in a group's live session, by role and preset.
TEST(LiveSessionConversationTest, RolesAndPresetsInTheGroupsSession) {
  const SessionGroupStanding open_member = GroupStandingOfMember(MemberRole::Member, GroupPreset::Open);
  EXPECT_TRUE(open_member.member);
  EXPECT_TRUE(open_member.may_bring_guest) << "Open: any member brings a guest";
  EXPECT_FALSE(open_member.may_remove_guest);
  EXPECT_TRUE(open_member.may_invite_to_group) << "Open: any member adds a guest to the group";

  const SessionGroupStanding managed_member = GroupStandingOfMember(MemberRole::Member, GroupPreset::Managed);
  EXPECT_FALSE(managed_member.may_bring_guest) << "Managed: the owner and admins only";
  EXPECT_FALSE(managed_member.may_remove_guest);
  EXPECT_FALSE(managed_member.may_invite_to_group);

  const SessionGroupStanding managed_admin = GroupStandingOfMember(MemberRole::Admin, GroupPreset::Managed);
  EXPECT_TRUE(managed_admin.may_bring_guest);
  EXPECT_TRUE(managed_admin.may_remove_guest);
  EXPECT_TRUE(managed_admin.may_invite_to_group) << "Managed: admins invite";

  const SessionGroupStanding owner = GroupStandingOfMember(MemberRole::Owner, GroupPreset::Managed);
  EXPECT_TRUE(owner.may_bring_guest);
  EXPECT_TRUE(owner.may_remove_guest);
  EXPECT_TRUE(owner.may_invite_to_group);
}

GroupRosterMember Member(const std::string& identity, const MemberRole role) {
  GroupRosterMember member;
  member.member_identity = identity;
  member.role = role;
  return member;
}

/** Group "group:1" (Managed, owned by alice, bob a member) and a dissolved "group:2", in the stores in memory. */
class LiveSessionGroupsTest : public ::testing::Test {
protected:
  void SetUp() override {
    GroupMetadata metadata;
    metadata.group_id = "group:1";
    metadata.owner_identity = "account:alice";
    metadata.policy.preset = GroupPreset::Managed;
    ASSERT_TRUE(rosters_.UpsertMetadata(metadata));
    ASSERT_TRUE(rosters_.UpsertMember("group:1", Member("account:alice", MemberRole::Owner)));
    ASSERT_TRUE(rosters_.UpsertMember("group:1", Member("account:bob", MemberRole::Member)));

    metadata.group_id = "group:2";
    metadata.sync_state = GroupSyncState::Dissolved;
    ASSERT_TRUE(rosters_.UpsertMetadata(metadata));
  }

  InMemoryConversationStore threads_;
  InMemoryGroupRosterStore rosters_{threads_};
};

// V062: the standing read from the roster store — none for a group not held here (a guest's device), a non-member for
// someone the held roster does not list, nobody in a dissolved group.
TEST_F(LiveSessionGroupsTest, StandingFromTheRosterThisDeviceHolds) {
  EXPECT_FALSE(GroupStandingOf(rosters_, "group:other", "account:bob")) << "no roster here";
  const auto erin = GroupStandingOf(rosters_, "group:1", "account:erin");
  ASSERT_TRUE(erin);
  EXPECT_FALSE(erin->member);
  const auto bob = GroupStandingOf(rosters_, "group:1", "account:bob");
  ASSERT_TRUE(bob);
  EXPECT_TRUE(bob->member);
  EXPECT_FALSE(bob->may_bring_guest) << "the preset is the group's";
  const auto alice = GroupStandingOf(rosters_, "group:1", "account:alice");
  ASSERT_TRUE(alice);
  EXPECT_TRUE(alice->may_remove_guest);

  const auto dissolved = GroupStandingOf(rosters_, "group:2", "account:alice");
  ASSERT_TRUE(dissolved);
  EXPECT_FALSE(dissolved->member);
}

// Who is in a group now: the roster held here, nobody in a dissolved group, none for a group not held.
TEST_F(LiveSessionGroupsTest, MembersFromTheRosterThisDeviceHolds) {
  const auto members = GroupMembersNow(rosters_, "group:1");
  ASSERT_TRUE(members);
  EXPECT_EQ(*members, (std::set<std::string>{"account:alice", "account:bob"}));

  const auto dissolved = GroupMembersNow(rosters_, "group:2");
  ASSERT_TRUE(dissolved) << "a dissolved group says something: nobody is in it";
  EXPECT_TRUE(dissolved->empty());

  EXPECT_FALSE(GroupMembersNow(rosters_, "group:other")) << "a group not held here says nothing";
}

/** People's contacts with nobody in them (the port's threads are tested below, through the resolution). */
class NoContacts : public IContactBook {
public:
  Roe<std::vector<Contact>> List() const override { return std::vector<Contact>{}; }
  Roe<std::optional<Contact>> FindByIdentity(const std::string& /*identity_value*/,
                                             std::optional<mesh::ContactIdKind> /*kind*/) const override {
    return std::optional<Contact>();
  }
  Roe<Contact> Upsert(const Contact& contact) override { return contact; }
};

// The port reads the roster store where it is at each question: none while there is none (the profile closed), the
// group's once there is one.
TEST_F(LiveSessionGroupsTest, ThePortReadsTheRostersWhereTheyAreNow) {
  NoContacts contacts;
  IGroupRosterStore* rosters = nullptr;
  LiveSessionConversation conversation(threads_, contacts, [&rosters]() { return rosters; });
  EXPECT_FALSE(conversation.GroupMembers("group:1"));
  EXPECT_FALSE(conversation.StandingIn("group:1", "account:alice"));

  rosters = &rosters_;
  const auto members = conversation.GroupMembers("group:1");
  ASSERT_TRUE(members);
  EXPECT_EQ(members->size(), 2u);
  const auto alice = conversation.StandingIn("group:1", "account:alice");
  ASSERT_TRUE(alice);
  EXPECT_EQ(*alice, GroupStandingOfMember(MemberRole::Owner, GroupPreset::Managed));

  auto dm = conversation.ThreadFor("account:bob", std::nullopt);
  ASSERT_TRUE(dm && *dm) << "the pair's DM, made";
  auto group = conversation.ThreadFor("account:bob", std::string("group:1"));
  ASSERT_TRUE(group);
  EXPECT_FALSE(*group) << "no thread for the group here";
}

// MC002 1/3: the copy an invite carries is the one held here; a caller's that differs (behind or ahead) asks the
// caller for a catch-up, one that is the same, or a group not held here, asks nothing.
TEST_F(LiveSessionGroupsTest, ACallersCopyThatDiffersAsksForACatchUp) {
  NoContacts contacts;
  std::vector<std::pair<std::string, std::string>> asked;
  LiveSessionConversation conversation(
      threads_, contacts, [this]() { return &rosters_; },
      [&asked](const std::string& group_id, const std::string& peer) { asked.emplace_back(group_id, peer); });
  EXPECT_FALSE(conversation.CopyStateOf("group:other")) << "no roster here";
  const std::optional<GroupCopyState> ours = conversation.CopyStateOf("group:1");
  ASSERT_TRUE(ours);

  EXPECT_EQ(conversation.NoteCopyState("group:1", *ours, "account:bob"), GroupCopyOrder::Same);
  EXPECT_EQ(conversation.NoteCopyState("group:other", *ours, "account:bob"), GroupCopyOrder::Unknown);
  EXPECT_TRUE(asked.empty());

  GroupCopyState newer = *ours;
  newer.statement_epoch += 1;
  EXPECT_EQ(conversation.NoteCopyState("group:1", newer, "account:bob"), GroupCopyOrder::Behind);
  const GroupCopyState none; // a caller that holds no statement and no changes
  EXPECT_EQ(conversation.NoteCopyState("group:1", none, "account:alice"), GroupCopyOrder::Ahead);
  EXPECT_EQ(asked, (std::vector<std::pair<std::string, std::string>>{{"group:1", "account:bob"},
                                                                     {"group:1", "account:alice"}}));
}

/** People's contact book, in memory: what the resolution reads (a contact's id and name). */
class FakeContactBook : public IContactBook {
public:
  Roe<std::vector<Contact>> List() const override {
    std::vector<Contact> all;
    for (const auto& [identity, contact] : by_identity_) {
      all.push_back(contact);
    }
    return all;
  }
  Roe<std::optional<Contact>> FindByIdentity(const std::string& identity_value,
                                             std::optional<mesh::ContactIdKind> /*kind*/) const override {
    const auto it = by_identity_.find(identity_value);
    return it == by_identity_.end() ? std::optional<Contact>() : std::optional<Contact>(it->second);
  }
  Roe<Contact> Upsert(const Contact& contact) override { return contact; }

  void Add(const std::string& identity, const std::string& id, const std::string& display_name,
           const std::string& server_nickname) {
    Contact contact;
    contact.id = id;
    contact.display_name = display_name;
    contact.server_nickname = server_nickname;
    by_identity_[identity] = contact;
  }

private:
  std::map<std::string, Contact> by_identity_;
};

class SessionThreadTest : public ::testing::Test {
protected:
  Thread Dm(const std::string& peer, const ThreadChannel channel) {
    DirectChatTarget target;
    target.peer_identity_kind = ContactIdKindToString(mesh::ContactIdKind::Account);
    target.peer_identity_value = peer;
    target.channel = channel;
    auto thread = threads_.FindOrCreateDirectThread(target, "", peer);
    EXPECT_TRUE(thread);
    return thread ? *thread : Thread{};
  }

  InMemoryConversationStore threads_;
  FakeContactBook contacts_;
};

// The pair's session lands in the private DM when there is one (the one the user chats in).
TEST_F(SessionThreadTest, ThePairsPrivateDmFirst) {
  const Thread open = Dm("account:bob", ThreadChannel::E2ePublic);
  const Thread priv = Dm("account:bob", ThreadChannel::E2e);
  auto resolved = ResolveSessionThread(threads_, contacts_, "account:bob", std::nullopt);
  ASSERT_TRUE(resolved) << resolved.error().message;
  ASSERT_TRUE(*resolved);
  EXPECT_EQ(**resolved, priv.id);
  EXPECT_NE(**resolved, open.id);
}

// Without one, the public DM, made when missing and titled by the contact (its nickname when it has no name).
TEST_F(SessionThreadTest, ThePairsPublicDmMadeWithTheContactsName) {
  contacts_.Add("account:carol", "c-carol", "", "carol_nick");
  auto resolved = ResolveSessionThread(threads_, contacts_, "account:carol", std::nullopt);
  ASSERT_TRUE(resolved) << resolved.error().message;
  ASSERT_TRUE(*resolved);
  auto thread = threads_.GetThread(**resolved);
  ASSERT_TRUE(thread && *thread);
  EXPECT_EQ((*thread)->kind, ThreadKind::Direct);
  EXPECT_EQ(DirectChatTargetOf(**thread).channel, ThreadChannel::E2ePublic);
  EXPECT_EQ((*thread)->title, "carol_nick");

  auto again = ResolveSessionThread(threads_, contacts_, "account:carol", std::nullopt);
  ASSERT_TRUE(again && *again);
  EXPECT_EQ(**again, **resolved) << "made once";

  EXPECT_FALSE(ResolveSessionThread(threads_, contacts_, "", std::nullopt)) << "a pair needs its peer";
}

// A group's session lands in the group's thread; a device without one gets none — never the pair's DM (V062 4: a
// guest of the group's session has no thread for it).
TEST_F(SessionThreadTest, AGroupsThreadOrNone) {
  auto group = threads_.FindOrCreateGroupThread("group:1", "Group", {});
  ASSERT_TRUE(group);
  Dm("account:bob", ThreadChannel::E2e);

  auto resolved = ResolveSessionThread(threads_, contacts_, "account:bob", std::string("group:1"));
  ASSERT_TRUE(resolved);
  ASSERT_TRUE(*resolved);
  EXPECT_EQ(**resolved, group->id);

  auto none = ResolveSessionThread(threads_, contacts_, "account:bob", std::string("group:other"));
  ASSERT_TRUE(none);
  EXPECT_FALSE(*none) << "no DM fallback for a group's session";
}

// Two threads carry the group's id: the session lands in the one the store files the group's messages in (its target,
// as the receive's membership step finds it), not in the one the thread list shows first.
TEST_F(SessionThreadTest, AGroupsSessionLandsInTheGroupsTarget) {
  auto target = threads_.FindOrCreateGroupThread("group:1", "Group", {});
  ASSERT_TRUE(target);
  threads_.SetGroupTarget("group:1", target->id, 1, 1);
  Thread other;
  other.id = "thread-group-1-other";
  other.kind = ThreadKind::Group;
  other.title = "Group";
  other.group_id = "group:1";
  other.updated_at = target->updated_at + 60'000; // newer: listed first
  ASSERT_TRUE(threads_.UpsertThread(other));
  auto listed = threads_.ListThreads();
  ASSERT_TRUE(listed && !listed->empty());
  ASSERT_EQ(listed->front().id, other.id) << "the list shows the other thread first";

  auto resolved = ResolveSessionThread(threads_, contacts_, "account:bob", std::string("group:1"));
  ASSERT_TRUE(resolved) << resolved.error().message;
  ASSERT_TRUE(*resolved);
  EXPECT_EQ(**resolved, target->id);
}

} // namespace
} // namespace pp::conversation

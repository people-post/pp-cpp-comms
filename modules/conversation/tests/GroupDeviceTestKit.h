#pragma once

// One group, and the devices that hold its roster: what reaches each of them, and what it makes of it.

#include "conversation/GroupMembershipApply.h"
#include "conversation/GroupRosterSync.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "conversation/testing/InMemoryGroupStores.h"
#include "conversation/tests/GroupChangeTestKit.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::core::test {

/** Alice owns; Bob is an admin; Carol, Dave and Erin are members. */
struct Hikers {
  Hikers() {
    for (Person* p : {&alice, &bob, &carol, &dave, &erin}) {
      book.Hold(p->Card());
    }
  }

  GroupRosterStatement Statement(const uint64_t title_version, const std::string& title = "Hikers",
                                 const uint64_t epoch = 5) {
    GroupRosterStatement s;
    s.roster_epoch = epoch;
    s.title = title;
    s.title_version = title_version;
    s.members = {Row(alice.Id(), MemberRole::Owner), Row(bob.Id(), MemberRole::Admin), Row(carol.Id()), Row(dave.Id()),
                 Row(erin.Id())};
    return test::SignedStatement(alice, s);
  }

  Person& alice = Named("alice");
  Person& bob = Named("bob");
  Person& carol = Named("carol");
  Person& dave = Named("dave");
  Person& erin = Named("erin");
  test::CardBook book;
};

/** One member's device: its roster, and what reaches it. */
class Device {
public:
  explicit Device(Hikers& hikers) : hikers_(hikers) {
    EXPECT_TRUE(threads_.ListThreads());
    GroupMetadata metadata;
    metadata.group_id = kGroupId;
    metadata.owner_identity = hikers.alice.Id();
    EXPECT_TRUE(roster.UpsertMetadata(metadata));
  }

  void Hears(const GroupRosterStatement& statement) {
    EXPECT_TRUE(group_roster_sync::KeepAndCatchUp(roster, statement, Cards(), now));
  }
  void Hears(const GroupChange& change) { EXPECT_TRUE(group_roster_sync::ReceiveChange(roster, change, Cards(), now)); }
  /** The owner's `group_renamed`; whether it was taken. */
  bool Hears(const std::string& title, const uint64_t version) {
    return ApplyGroupRenamedToRoster(roster, {.group_id = kGroupId, .title = title, .title_version = version},
                                     hikers_.alice.Id())
        .value();
  }
  /** What an app without the rule left here. */
  void Kept(const std::string& title, const uint64_t version) {
    GroupMetadata metadata = Metadata();
    metadata.title = title;
    metadata.title_version = version;
    ASSERT_TRUE(roster.UpsertMetadata(metadata));
  }
  void Recompute() { ASSERT_TRUE(group_roster_sync::ApplyView(roster, kGroupId, Cards(), now)); }

  GroupMetadata Metadata() const { return roster.LoadMetadata(kGroupId).value().value(); }
  std::string Title() const { return Metadata().title; }
  uint64_t Version() const { return Metadata().title_version; }
  GroupChangeReason Reason(const GroupChange& change) const {
    const auto view = group_roster_sync::CurrentView(roster, kGroupId, Cards(), now);
    const GroupChangeVerdict* verdict = view ? view->Verdict(group_change::Id(change)) : nullptr;
    return verdict ? verdict->reason : GroupChangeReason::Folded;
  }
  size_t HeldCount() const { return roster.ListGroupChanges(kGroupId).value().size(); }
  bool Holds(const GroupChange& change) const {
    const auto rows = roster.ListGroupChanges(kGroupId).value();
    return std::any_of(rows.begin(), rows.end(),
                       [&](const StoredGroupChange& row) { return row.change_id == group_change::Id(change); });
  }
  GroupCopyState State() const { return group_roster_sync::CopyState(roster, kGroupId); }
  GroupRosterView View() const { return *group_roster_sync::CurrentView(roster, kGroupId, Cards(), now); }
  /** Asks `other` for what this device lacks, every page of it, as after a group copy that says another state. */
  void CatchesUpFrom(Device& other, const Person& me, const Person& them) {
    std::string after;
    do {
      const auto request = group_roster_sync::BeginCatchUp(roster, kGroupId, now, after).value().value();
      const auto reply = group_roster_sync::Answer(other.roster, request, me.Id()).value().value();
      ASSERT_TRUE(group_roster_sync::ApplyReply(roster, reply, me.Id(), them.Id(), Cards(), now));
      after = reply.more && !reply.changes.empty() ? group_change::Id(reply.changes.back()) : std::string();
    } while (!after.empty());
  }
  bool HoldsFoldable() const { return group_roster_sync::HoldsFoldable(roster, kGroupId, Cards(), now); }
  Roe<GroupChange> Renames(const Person& who, const std::string& title) {
    auto draft = group_roster_sync::DraftRename(roster, kGroupId, who.Id(), who.Device().peer_id, title, Cards(), now);
    if (!draft) {
      return draft.error();
    }
    return who.Signed(std::move(*draft));
  }

  /** On the owner's device: its next statement, signed and kept. */
  GroupRosterStatement Folds(group_roster_sync::OwnerDraftLeftOut* left_out = nullptr) {
    std::vector<GroupRosterStatementMember> rows;
    const auto members = roster.ListMembers(kGroupId).value();
    for (const GroupRosterMember& m : members) {
      rows.push_back({m.member_identity, m.role, m.joined_at, m.added_by});
    }
    const Person& alice = hikers_.alice;
    using Chain = std::vector<GroupOwnerTransfer>;
    const auto held = group_roster_sync::Held(Metadata());
    GroupRosterStatement next = test::SignedStatement(
        hikers_.alice, group_roster_sync::OwnerDraft(roster, Metadata(), rows, {}, held ? held->owner_chain : Chain{},
                                                     alice.Id(), alice.Key(), Cards(), now, nullptr, left_out));
    Hears(next);
    return next;
  }

private:
  GroupCardLookup Cards() const { return hikers_.book.Lookup(); }

  Hikers& hikers_;
  InMemoryConversationStore threads_;

public:
  mutable InMemoryGroupRosterStore roster{threads_};
  /** This device's clock. */
  int64_t now = kNowMs;
};

} // namespace pp::core::test

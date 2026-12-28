#pragma once

// A group for the call bed (calls/testing/call_group_bed.h) out of the records: each device's copy is a real roster
// store, which its call stack reads through the real LiveSessionConversation. The owner (device 0) signs statements with
// its account key, and the statements and the catch-up's requests and replies go through the bed's switchboard, handled
// by the conversation's group_roster_sync as the membership workflow does (BeginCatchUp, Answer, ApplyReply, one limiter
// per device).

#include "calls/testing/call_group_bed.h"
#include "calls_binding/CallChats.h"
#include "conversation/GroupRosterStatement.h"
#include "conversation/GroupRosterSync.h"
#include "conversation/GroupRosterSyncCodec.h"
#include "conversation/LiveSessionConversation.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "conversation/testing/InMemoryGroupStores.h"
#include "conversation/types/GroupTypes.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "calls_binding/types/Names.h"

namespace pp::calls_binding::records_bed {

using namespace ::pp::calls;
using namespace ::pp::conversation;
using calls::bed::GroupCallBed;

/** Handed in to `bed` on construction. It goes after the bed's stacks are destroyed: they read its stores. */
class RecordsGroup {
public:
  explicit RecordsGroup(GroupCallBed& bed)
      : bed_(bed), stores_(bed.Size()), rosters_(bed.Size()), limiters_(bed.Size()) {
    for (size_t i = 0; i < bed.Size(); ++i) {
      ReadRosterStore(i);
    }
    bed.HandIn({.deliver = [this](size_t from, size_t to, const std::string& kind,
                                  const std::string& detail) { Deliver(from, to, kind, detail); },
                .check = [this]() { return CheckGroups(); }});
  }

  /** The owner (device 0) founds the group with `members` (indexes, the owner among them) at epoch 1; each holds it. */
  void FoundGroup(const std::vector<size_t>& members) {
    const GroupRosterStatement statement = Sign(1, members);
    for (size_t i : members) {
      Hold(i, statement);
    }
  }

  /**
   * The owner signs the next statement listing `members` and sends it to each of them but itself (through the
   * switchboard: a statement can be dropped). Returns its epoch.
   */
  uint64_t OwnerSigns(const std::vector<size_t>& members) {
    const uint64_t epoch = group_roster_sync::CopyState(*rosters_[0], GroupCallBed::kGroupId).statement_epoch + 1;
    const GroupRosterStatement statement = Sign(epoch, members);
    Hold(0, statement);
    for (size_t i : members) {
      if (i != 0) {
        Send(0, i, GroupMembershipControlType::GroupRosterStatement,
             group_roster_sync_codec::EncodeStatement(statement));
      }
    }
    bed_.Pump();
    return epoch;
  }

  /** Device `i`'s copy of the group (none: it holds no roster for it). */
  std::optional<GroupCopyState> CopyOf(size_t i) const {
    return group_roster_sync::HeldCopyState(*rosters_[i], GroupCallBed::kGroupId);
  }

  /** (1) Every device that holds the group holds the same copy and the same members. One line per break. */
  std::vector<std::string> CheckGroups() const {
    std::vector<std::string> broken;
    std::optional<size_t> first;
    for (size_t i = 0; i < bed_.Size(); ++i) {
      const std::optional<GroupCopyState> copy = CopyOf(i);
      if (!copy) {
        continue;
      }
      if (!first) {
        first = i;
        continue;
      }
      const GroupCopyState theirs = *CopyOf(*first);
      if (!(*copy == theirs)) {
        broken.push_back("(1) device " + std::to_string(i) + " holds statement " +
                         std::to_string(copy->statement_epoch) + ", device " + std::to_string(*first) + " " +
                         std::to_string(theirs.statement_epoch) +
                         (copy->statement_epoch == theirs.statement_epoch ? " (other changes)" : ""));
      }
      if (GroupMembersNow(*rosters_[i], GroupCallBed::kGroupId) !=
          GroupMembersNow(*rosters_[*first], GroupCallBed::kGroupId)) {
        broken.push_back("(1) device " + std::to_string(i) + " lists other members than device " +
                         std::to_string(*first));
      }
    }
    return broken;
  }

private:
  /** Device `i`'s call stack reads the group through the real conversation over its own roster store. */
  void ReadRosterStore(size_t i) {
    core::test::StackSide& side = bed_.Side(i);
    stores_[i] = std::make_unique<InMemoryConversationStore>();
    ASSERT_TRUE(stores_[i]->ListThreads());
    rosters_[i] = std::make_unique<InMemoryGroupRosterStore>(*stores_[i]);
    InMemoryGroupRosterStore* rosters = rosters_[i].get();
    const std::shared_ptr<ICallConversation> real = MakeCallConversation(std::make_shared<LiveSessionConversation>(
        *stores_[i], *side.contacts, [rosters]() { return rosters; },
        [this, i](const std::string& /*group_id*/, const std::string& peer) { AskCatchUp(i, peer); }));
    FakeCallConversation& fake = *side.conversation; // the stack holds it: its answers become the real ones
    fake.group_members = [real](const std::string& group_id) { return real->GroupMembers(group_id); };
    fake.standing = [real](const std::string& group_id, const std::string& account) {
      return real->StandingIn(group_id, account);
    };
    fake.copy = [real](const std::string& group_id) { return real->CopyOf(group_id); };
    fake.compare = [real](const std::string& group_id, const CallGroupCopy& theirs, const std::string& peer) {
      return real->NoteCopy(group_id, theirs, peer);
    };
  }

  /** The owner's statement at `epoch` listing `members`, signed with its account key. */
  GroupRosterStatement Sign(uint64_t epoch, const std::vector<size_t>& members) {
    GroupRosterStatement draft;
    draft.group_id = GroupCallBed::kGroupId;
    draft.roster_epoch = epoch;
    draft.owner_identity = bed_.Id(0);
    for (size_t i : members) {
      draft.members.push_back({.identity = bed_.Id(i), .role = i == 0 ? MemberRole::Owner : MemberRole::Member});
    }
    const std::string key = bed_.Side(0).identity->Get().value().account_signing_public_key_b64;
    auto signed_ = group_roster_statement::SignStatement(*bed_.Side(0).identity, key, std::move(draft));
    EXPECT_TRUE(signed_) << (signed_ ? "" : signed_.error().message);
    return signed_ ? *signed_ : GroupRosterStatement{};
  }

  /** Device `i` takes `statement` (a device that held no roster for the group joins it, as an add's newcomer). */
  void Hold(size_t i, const GroupRosterStatement& statement) {
    if (!CopyOf(i)) {
      GroupMetadata metadata;
      metadata.group_id = GroupCallBed::kGroupId;
      metadata.owner_identity = bed_.Id(0);
      metadata.sync_state = GroupSyncState::Active;
      ASSERT_TRUE(rosters_[i]->UpsertMetadata(metadata));
    }
    auto kept = group_roster_sync::KeepAndCatchUp(*rosters_[i], statement, {}, util::NowUnixMs());
    ASSERT_TRUE(kept) << kept.error().message;
  }

  /** Device `i` asks `peer` for the group's roster (GroupMembershipWorkflow::StartCatchUp: one fresh ask per gap). */
  void AskCatchUp(size_t i, const std::string& peer) {
    const std::optional<size_t> to = bed_.IndexOf(peer);
    if (!to || !limiters_[i].Allow(GroupCallBed::kGroupId, util::MonotonicNowMs())) {
      return;
    }
    auto request = group_roster_sync::BeginCatchUp(*rosters_[i], GroupCallBed::kGroupId, util::NowUnixMs());
    if (request && *request) {
      Send(i, *to, GroupMembershipControlType::GroupRosterRequest, group_roster_sync_codec::EncodeRequest(**request));
    }
  }

  /**
   * A group message reaches device `to`: a statement is kept, a request answered (and an asker ahead asked back), a
   * reply applied.
   */
  void Deliver(size_t from, size_t to, const std::string& kind, const std::string& detail) {
    InMemoryGroupRosterStore& roster = *rosters_[to];
    switch (GroupMembershipControlTypeFromWire(kind).value()) {
      case GroupMembershipControlType::GroupRosterStatement:
        if (auto statement = group_roster_sync_codec::DecodeStatement(detail)) {
          Hold(to, *statement);
        }
        return;
      case GroupMembershipControlType::GroupRosterRequest: {
        auto request = group_roster_sync_codec::DecodeRequest(detail);
        if (!request) {
          return;
        }
        if (auto answer = group_roster_sync::Answer(roster, *request, bed_.Id(from)); answer && *answer) {
          Send(to, from, GroupMembershipControlType::GroupRosterReply, group_roster_sync_codec::EncodeReply(**answer));
        }
        if (group_roster_sync::AskerHoldsWhatWeLack(*request,
                                                    group_roster_sync::CopyState(roster, GroupCallBed::kGroupId))) {
          AskCatchUp(to, bed_.Id(from));
        }
        return;
      }
      case GroupMembershipControlType::GroupRosterReply:
        if (auto reply = group_roster_sync_codec::DecodeReply(detail)) {
          (void)group_roster_sync::ApplyReply(roster, *reply, bed_.Id(to), bed_.Id(from), {}, util::NowUnixMs());
        }
        return;
      default:
        ADD_FAILURE() << "no group message of that kind in the bed";
    }
  }

  void Send(size_t from, size_t to, GroupMembershipControlType kind, std::string detail) {
    bed_.SendGroup(from, to, GroupMembershipControlTypeToWire(kind), std::move(detail));
  }

  GroupCallBed& bed_;
  // Each device's stores, its chats' and the rosters over them, and its catch-up limiter.
  std::vector<std::unique_ptr<InMemoryConversationStore>> stores_;
  std::vector<std::unique_ptr<InMemoryGroupRosterStore>> rosters_;
  std::vector<group_roster_sync::CatchUpLimiter> limiters_;
};

} // namespace pp::calls_binding::records_bed

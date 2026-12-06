#pragma once

// Conversation's roster logic over a roster store (CR030): each store a roster is kept in runs these cases, the
// in-memory one in conversation's tests and the app's SQLite one in its storage tests. Include this in one test file of
// a binary and instantiate the suite with the store's kind:
//   INSTANTIATE_TEST_SUITE_P(Sqlite, GroupRosterConformance, ::testing::Values(RosterKind{"Sqlite", make}),
//                            RosterKindName);
#include "common/Utilities.h"
#include "conversation/GroupMembershipApply.h"
#include "conversation/types/IGroupRosterStore.h"

#include <gtest/gtest.h>

#include <atomic>
#include <functional>
#include <memory>
#include <ostream>
#include <string>
#include <thread>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

/** Where one roster is kept, and a store over it for each user of it. */
class RosterBackend {
public:
  virtual ~RosterBackend() = default;
  /** A store over the roster, each call its own (on the app's storage, a connection of its own, as each worker has). */
  virtual std::shared_ptr<IGroupRosterStore> Open() = 0;
};

struct RosterKind {
  std::string name;
  std::function<std::unique_ptr<RosterBackend>()> make;
};

inline std::string RosterKindName(const ::testing::TestParamInfo<RosterKind>& info) {
  return info.param.name;
}
inline void PrintTo(const RosterKind& kind, std::ostream* os) {
  *os << kind.name;
}

class GroupRosterConformance : public ::testing::TestWithParam<RosterKind> {
protected:
  void SetUp() override {
    backend_ = GetParam().make();
    rosters_ = backend_->Open();
    GroupMetadata metadata;
    metadata.group_id = "group:g";
    metadata.owner_identity = "account:me";
    metadata.roster_epoch = 3;
    ASSERT_TRUE(rosters_->UpsertMetadata(metadata));
    ASSERT_TRUE(rosters_->UpsertMember("group:g", {"account:bob", "contact:bob", MemberRole::Member, 1}));
  }
  void TearDown() override {
    rosters_.reset(); // every store closed before the backend lets its storage go
    backend_.reset();
  }

  std::unique_ptr<RosterBackend> backend_;
  std::shared_ptr<IGroupRosterStore> rosters_;
};

// The owner's accepts, each applied by a worker over its own store at the same time, all land: the read-then-write of
// each is one at a time (IGroupRosterStore::LockForUpdate) and the store keeps every write.
TEST_P(GroupRosterConformance, ConcurrentAcceptsOverTheirOwnStoresAllLand) {
  constexpr int kInvitees = 8;
  for (int i = 0; i < kInvitees; ++i) {
    PendingGroupInvite pending;
    pending.invite_nonce = "nonce-" + std::to_string(i);
    pending.group_id = "group:g";
    pending.inviter_identity = "account:me";
    pending.invitee_identity = "account:member" + std::to_string(i);
    pending.created_at = util::NowUnixMs();
    pending.outbound = true;
    ASSERT_TRUE(rosters_->UpsertPendingInvite(pending));
  }
  std::atomic<int> applied{0};
  std::vector<std::thread> workers;
  for (int i = 0; i < kInvitees; ++i) {
    workers.emplace_back([this, i, &applied]() {
      const std::shared_ptr<IGroupRosterStore> own = backend_->Open();
      auto accepted =
          ApplyInviteAcceptToRoster(*own, "nonce-" + std::to_string(i), "account:member" + std::to_string(i), "group:g",
                                    "account:me", util::NowUnixMs());
      if (accepted && *accepted == InviteAccepted::Added) {
        applied.fetch_add(1);
      }
    });
  }
  for (std::thread& worker : workers) {
    worker.join();
  }
  EXPECT_EQ(applied.load(), kInvitees);
  EXPECT_EQ(rosters_->LoadMetadata("group:g").value()->roster_epoch, 3u + kInvitees) << "every accept moved the epoch";
}

} // namespace pp::conversation

#include "calls/CallRemovedSet.h"

#include <gtest/gtest.h>

#include <string>

namespace pp::calls {
namespace {

const CallRemovedSet::HasRow kNoRows = [](const std::string&) { return false; };
const CallRemovedSet::HasRow kAllRows = [](const std::string&) { return true; };

// Odd is removed, even readmitted; the merge keeps the larger, so order and repeats do not matter.
TEST(CallRemovedSetTest, TheLargerCountWins) {
  CallRemovedSet set;
  EXPECT_EQ(set.Merge({"account:erin", 1}, kAllRows), CallRemovedSet::Taken::Changed);
  EXPECT_TRUE(set.IsRemoved("account:erin"));
  EXPECT_EQ(set.Merge({"account:erin", 2}, kAllRows), CallRemovedSet::Taken::Changed);
  EXPECT_FALSE(set.IsRemoved("account:erin"));
  // A stale removal after the lift changes nothing.
  EXPECT_EQ(set.Merge({"account:erin", 1}, kAllRows), CallRemovedSet::Taken::Same);
  EXPECT_FALSE(set.IsRemoved("account:erin"));
  EXPECT_EQ(set.Merge({"account:erin", 2}, kAllRows), CallRemovedSet::Taken::Same);
  EXPECT_EQ(set.Count("account:erin"), 2u);
}

// What is not said is not a lift: a set without the identity leaves it as it was.
TEST(CallRemovedSetTest, AbsenceLiftsNothing) {
  CallRemovedSet set;
  set.Merge({"account:erin", 3}, kAllRows);
  set.Merge({"account:finn", 1}, kAllRows);
  EXPECT_TRUE(set.IsRemoved("account:erin"));
  EXPECT_EQ(set.Count("account:nobody"), 0u);
  EXPECT_FALSE(set.IsRemoved("account:nobody"));
}

// A removal of someone already removed, and a lift of someone not removed, change nothing: resends never count twice.
TEST(CallRemovedSetTest, RemovingTheRemovedAndLiftingTheUnremovedAreNoOps) {
  CallRemovedSet set;
  EXPECT_EQ(set.NextRemoval("account:erin"), 1u);
  EXPECT_EQ(set.NextLift("account:erin"), 0u); // never removed: nothing to lift
  set.Merge({"account:erin", set.NextRemoval("account:erin")}, kAllRows);
  EXPECT_EQ(set.NextRemoval("account:erin"), 1u); // again: the same number
  EXPECT_EQ(set.NextLift("account:erin"), 2u);
  set.Merge({"account:erin", set.NextLift("account:erin")}, kAllRows);
  EXPECT_EQ(set.NextLift("account:erin"), 2u);    // again: the same number
  EXPECT_EQ(set.NextRemoval("account:erin"), 3u); // removed again: past the lift
}

TEST(CallRemovedSetTest, MalformedCountsAreIgnored) {
  CallRemovedSet set;
  EXPECT_EQ(set.Merge({"", 1}, kAllRows), CallRemovedSet::Taken::Same);
  EXPECT_EQ(set.Merge({"account:erin", 0}, kAllRows), CallRemovedSet::Taken::Same);
  EXPECT_TRUE(set.empty());
}

// Full: an identity with no row here gives way; full of identities with rows, a new one is refused.
TEST(CallRemovedSetTest, TheBoundGivesWayForIdentitiesWithNoRowFirst) {
  CallRemovedSet set;
  for (size_t i = 0; i < CallRemovedSet::kMaxIdentities; ++i) {
    set.Merge({"account:" + std::to_string(i), 1}, kAllRows);
  }
  const auto row_for_all_but_seven = [](const std::string& identity) { return identity != "account:7"; };
  EXPECT_EQ(set.Merge({"account:new", 1}, row_for_all_but_seven), CallRemovedSet::Taken::Changed);
  EXPECT_EQ(set.Count("account:7"), 0u);
  EXPECT_TRUE(set.IsRemoved("account:new"));
  EXPECT_EQ(set.Merge({"account:newer", 1}, kAllRows), CallRemovedSet::Taken::Full);
  EXPECT_EQ(set.Count("account:newer"), 0u);
  EXPECT_EQ(set.Snapshot().size(), CallRemovedSet::kMaxIdentities);
  // One already held still moves when full.
  EXPECT_EQ(set.Merge({"account:new", 2}, kAllRows), CallRemovedSet::Taken::Changed);
  EXPECT_EQ(set.Merge({"account:other", 1}, kNoRows), CallRemovedSet::Taken::Changed);
}

TEST(CallRemovedSetTest, TheSnapshotIsTheWholeSet) {
  CallRemovedSet set;
  set.Merge({"account:finn", 2}, kAllRows);
  set.Merge({"account:erin", 1}, kAllRows);
  const CallRemovals expected = {{"account:erin", 1}, {"account:finn", 2}};
  EXPECT_EQ(set.Snapshot(), expected);
}

TEST(CallRemovedSetTest, ACountAboveTheBoundIsIgnoredAndAtTheBoundTheyStayRemoved) {
  CallRemovedSet set;
  EXPECT_EQ(set.Merge({"account:gus", 0xFFFFFFFFu}, kAllRows), CallRemovedSet::Taken::Same);
  EXPECT_EQ(set.Merge({"account:gus", CallRemovedSet::kMaxCount + 1}, kAllRows), CallRemovedSet::Taken::Same);
  EXPECT_EQ(set.Count("account:gus"), 0u);
  // The bound is odd: from the last even count a removal still lands on it, and a lift past it is ignored.
  EXPECT_EQ(set.Merge({"account:gus", CallRemovedSet::kMaxCount - 1}, kAllRows), CallRemovedSet::Taken::Changed);
  EXPECT_EQ(set.Merge({"account:gus", set.NextRemoval("account:gus")}, kAllRows), CallRemovedSet::Taken::Changed);
  EXPECT_EQ(set.Count("account:gus"), CallRemovedSet::kMaxCount);
  EXPECT_EQ(set.Merge({"account:gus", set.NextLift("account:gus")}, kAllRows), CallRemovedSet::Taken::Same);
  EXPECT_TRUE(set.IsRemoved("account:gus"));
}

} // namespace
} // namespace pp::calls

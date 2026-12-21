#include "delivery/types/FactField.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <vector>

namespace pp::delivery {
namespace {

// Copies of an author's changes arrive late, twice and out of order: every order leaves the newest.
TEST(FactFieldTest, EveryOrderOfArrivalKeepsTheHighestVersion) {
  std::vector<FactField> changes = {{"issued", 1}, {"renewed", 2}, {"revoked", 3}, {"renewed", 2}};
  std::sort(changes.begin(), changes.end(), [](const FactField& a, const FactField& b) {
    return a.version < b.version || (a.version == b.version && a.state < b.state);
  });
  do {
    std::optional<FactField> held;
    for (const FactField& change : changes) {
      KeepNewer(held, change);
    }
    ASSERT_TRUE(held);
    EXPECT_EQ(*held, (FactField{"revoked", 3}));
  } while (std::next_permutation(changes.begin(), changes.end(), [](const FactField& a, const FactField& b) {
    return a.version < b.version || (a.version == b.version && a.state < b.state);
  }));
}

TEST(FactFieldTest, AnOlderOrRepeatedCopyChangesNothing) {
  std::optional<FactField> held = FactField{"accepted", 2};
  EXPECT_FALSE(KeepNewer(held, {"declined", 1}));
  EXPECT_FALSE(KeepNewer(held, {"accepted", 2}));
  EXPECT_EQ(held->state, "accepted");
  EXPECT_TRUE(KeepNewer(held, {"declined", 3}));
  EXPECT_EQ(held->state, "declined");
}

// Two devices of one author changed it at once: both receivers settle on the same state.
TEST(FactFieldTest, TwoChangesAtOneVersionSettleAlikeEverywhere) {
  const FactField a{"renewed", 4};
  const FactField b{"revoked", 4};
  std::optional<FactField> first;
  KeepNewer(first, a);
  KeepNewer(first, b);
  std::optional<FactField> second;
  KeepNewer(second, b);
  KeepNewer(second, a);
  EXPECT_EQ(first, second);
}

TEST(FactFieldTest, AnAuthorRaisesItsOwnVersion) {
  EXPECT_EQ(NextFactField(std::nullopt, "issued"), (FactField{"issued", 1}));
  EXPECT_EQ(NextFactField(FactField{"issued", 5}, "revoked"), (FactField{"revoked", 6}));
}

TEST(FactFieldTest, ItsJsonRoundTripsAndRefusesAFieldWithoutStateOrVersion) {
  const FactField field{"accepted", 7};
  auto back = FactFieldFromJson(FactFieldToJson(field));
  ASSERT_TRUE(back) << back.error().message;
  EXPECT_EQ(*back, field);
  common::Object no_version;
  no_version.set("state", "accepted");
  EXPECT_FALSE(FactFieldFromJson(no_version));
  common::Object no_state;
  no_state.set("version", int64_t{1});
  EXPECT_FALSE(FactFieldFromJson(no_state));
}

// "Handed over at version n": behind while the field is newer; a hand-over of an older copy that ends later never
// moves the mark down.
TEST(FactFieldTest, AHandOverMarkIsBehindUntilItsVersionIsHandedOver) {
  HandOverMark mark;
  FactField field{"renewed", 2};
  EXPECT_TRUE(mark.Behind(field)) << "nothing handed over";
  mark.Handed(1);
  EXPECT_TRUE(mark.Behind(field));
  mark.Handed(2);
  EXPECT_FALSE(mark.Behind(field)) << "current: a start sends nothing";
  mark.Handed(1);
  EXPECT_EQ(mark.version, 2) << "never down";
  field = NextFactField(field, "revoked");
  EXPECT_TRUE(mark.Behind(field)) << "a new state of ours: behind again";
}

} // namespace
} // namespace pp::delivery

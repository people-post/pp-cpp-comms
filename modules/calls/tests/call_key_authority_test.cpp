// MC008: whose key is a call's on one device — the lowest identity joined has the word, a key comes with its sender's
// roster, and one that is due and does not come is noticed.
#include "calls/CallKeyAuthority.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {
namespace {

using Verdict = CallKeyAuthority::Verdict;

const std::vector<std::string> kEveryone = {"a", "b", "c", "d"};

ByteVector KeyOf(uint8_t fill) {
  return ByteVector(32, fill);
}

CallKeyOffer Offer(const std::string& sender, uint32_t epoch, uint8_t fill) {
  return CallKeyOffer{sender, epoch, "mk", KeyOf(fill)};
}

CallRosterDetail Roster(uint32_t epoch) {
  CallRosterDetail roster;
  roster.media_epoch = epoch;
  return roster;
}

TEST(CallKeyAuthorityTest, WithNoKeyAnyJoinedMembersIsTaken) {
  const CallKeyAuthority authority;
  EXPECT_EQ(authority.Judge(Offer("d", 7, 1), kEveryone), Verdict::Take);
  EXPECT_EQ(authority.Judge(Offer("z", 7, 1), kEveryone), Verdict::Refuse) << "not joined";
}

TEST(CallKeyAuthorityTest, TheLowestJoinedHasTheWord) {
  CallKeyAuthority authority;
  authority.Hold(5, KeyOf(1), "a");
  EXPECT_EQ(authority.Judge(Offer("a", 6, 2), kEveryone), Verdict::Take) << "newer";
  EXPECT_EQ(authority.Judge(Offer("a", 5, 2), kEveryone), Verdict::Refuse) << "its own, not newer";
  EXPECT_EQ(authority.Judge(Offer("b", 6, 2), kEveryone), Verdict::Refuse);
  EXPECT_EQ(authority.Judge(Offer("a", 5, 1), kEveryone), Verdict::Same);
}

TEST(CallKeyAuthorityTest, AKeyWhoseIssuerIsOutOrHigherGivesWayAtAnyEpoch) {
  CallKeyAuthority authority;
  authority.Hold(900, KeyOf(1), "a");
  EXPECT_EQ(authority.Judge(Offer("b", 2, 2), {"b", "c", "d"}), Verdict::Take) << "a is out: b has the word";
  authority.Hold(900, KeyOf(3), "c");
  EXPECT_EQ(authority.Judge(Offer("b", 2, 2), {"b", "c", "d"}), Verdict::Take) << "c gave way to b";
  EXPECT_EQ(authority.Judge(Offer("d", 2, 2), {"b", "c", "d"}), Verdict::Refuse);
}

// The one who let this device in may bring its key up to date, until the coordinator gives one.
TEST(CallKeyAuthorityTest, TheInviterUpdatesItsOwnKey) {
  CallKeyAuthority authority;
  authority.Hold(3, KeyOf(1), "c");
  EXPECT_EQ(authority.Judge(Offer("c", 4, 2), kEveryone), Verdict::Take);
  EXPECT_EQ(authority.Judge(Offer("c", 2, 2), kEveryone), Verdict::Refuse) << "older";
  EXPECT_EQ(authority.Judge(Offer("b", 4, 2), kEveryone), Verdict::Refuse) << "neither";
  authority.NoteSame("a", kEveryone);
  EXPECT_EQ(authority.Issuer(), "a");
  EXPECT_EQ(authority.Judge(Offer("c", 4, 2), kEveryone), Verdict::Refuse) << "a gives it now";
}

TEST(CallKeyAuthorityTest, TheSameKeyFromAHigherIdentityChangesNoIssuer) {
  CallKeyAuthority authority;
  authority.Hold(3, KeyOf(1), "b");
  authority.NoteSame("c", kEveryone);
  EXPECT_EQ(authority.Issuer(), "b");
  authority.NoteSame("c", {"c", "d"});
  EXPECT_EQ(authority.Issuer(), "c") << "b is out";
}

TEST(CallKeyAuthorityTest, AKeyHeldBeforeIsNeverTakenAgain) {
  CallKeyAuthority authority;
  authority.Hold(1, KeyOf(1), "b");
  authority.Hold(2, KeyOf(2), "b");
  EXPECT_FALSE(authority.IsNew(KeyOf(1)));
  EXPECT_FALSE(authority.IsNew(KeyOf(2)));
  EXPECT_EQ(authority.Judge(Offer("a", 9, 1), kEveryone), Verdict::Refuse) << "at any epoch";
}

// A stay ends: what was held in it is remembered, and nothing else of it.
TEST(CallKeyAuthorityTest, TheKeysOfAnEarlierStayAreHeldBefore) {
  CallKeyAuthority authority;
  authority.Hold(2, KeyOf(2), "b");
  authority.Hold(3, KeyOf(3), "a");
  authority.NoteDeparted("d", 100);
  authority.KeepKey(Offer("a", 4, 4), 100);
  authority.KeepRoster("a", Roster(4), 100);
  authority.NoteMarkedGone("c", "b");
  authority.EndStay();
  EXPECT_FALSE(authority.Holds());
  EXPECT_FALSE(authority.DueSince());
  EXPECT_FALSE(authority.PairFrom("a", 100));
  EXPECT_TRUE(authority.MarkedBy("b").empty());
  EXPECT_EQ(authority.Judge(Offer("a", 2, 2), kEveryone), Verdict::Refuse) << "with no key held too";

  authority.EndStay(); // a leave and the call's end: once more changes nothing
  authority.Hold(4, KeyOf(4), "c");
  EXPECT_EQ(authority.Judge(Offer("a", 3, 3), kEveryone), Verdict::Refuse) << "the key it left with";
  EXPECT_EQ(authority.Judge(Offer("a", 5, 5), kEveryone), Verdict::Take);
}

// An invite may bring the key this device left with: it is held again, and gives way to the next like any other. Without
// one it is not taken, however much newer it is than the key an invite brought.
TEST(CallKeyAuthorityTest, OnlyAnInviteBringsAKeyOfAnEarlierStayAgain) {
  CallKeyAuthority authority;
  authority.Hold(900, KeyOf(9), "a");
  authority.EndStay();
  authority.Hold(2, KeyOf(2), "c");
  EXPECT_EQ(authority.Judge(Offer("a", 900, 9), kEveryone), Verdict::Refuse);
  EXPECT_EQ(authority.Judge(Offer("a", 3, 3), kEveryone), Verdict::Take);
  authority.EndStay();
  authority.Hold(900, KeyOf(9), "c");
  EXPECT_EQ(authority.Judge(Offer("a", 900, 9), kEveryone), Verdict::Same);
  EXPECT_EQ(authority.Judge(Offer("a", 901, 1), kEveryone), Verdict::Take);
}

TEST(CallKeyAuthorityTest, AnEpochFarAheadIsRefused) {
  CallKeyAuthority authority;
  authority.Hold(1, KeyOf(1), "a");
  EXPECT_EQ(authority.Judge(Offer("a", 1 + CallKeyAuthority::kMaxEpochAhead, 2), kEveryone), Verdict::Take);
  EXPECT_EQ(authority.Judge(Offer("a", 2 + CallKeyAuthority::kMaxEpochAhead, 2), kEveryone), Verdict::Refuse);
}

TEST(CallKeyAuthorityTest, AKeyWaitsForItsRosterAndTheOtherWayRound) {
  constexpr int64_t kWait = CallKeyAuthority::kPairWaitMs;
  CallKeyAuthority authority;
  authority.KeepKey(Offer("a", 2, 2), 1000);
  EXPECT_FALSE(authority.PairFrom("a", 1000));
  authority.KeepRoster("a", Roster(1), 1000);
  EXPECT_FALSE(authority.PairFrom("a", 1000)) << "another epoch's";
  authority.KeepRoster("b", Roster(2), 1000);
  EXPECT_FALSE(authority.PairFrom("a", 1000)) << "another sender's";
  authority.KeepRoster("a", Roster(2), 2000);
  ASSERT_TRUE(authority.PairFrom("a", 2000));
  EXPECT_TRUE(authority.PairFrom("a", 1000 + kWait));
  EXPECT_FALSE(authority.PairFrom("a", 1001 + kWait)) << "the first half is too old";
  authority.DropPair("a");
  EXPECT_FALSE(authority.PairFrom("a", 2000));

  authority.KeepRoster("c", Roster(5), 0);
  authority.KeepRoster("c", Roster(4), 10); // came late: the later one still waits for its key
  authority.KeepKey(Offer("c", 5, 5), 20);
  EXPECT_TRUE(authority.PairFrom("c", 20));
}

TEST(CallKeyAuthorityTest, ARotationIsDueUntilAKeyMadeWithoutThem) {
  CallKeyAuthority authority;
  authority.Hold(1, KeyOf(1), "a");
  EXPECT_FALSE(authority.DueSince());
  authority.NoteDeparted("d", 100);
  authority.NoteDeparted("c", 200);
  authority.NoteDeparted("d", 300);
  EXPECT_EQ(authority.DueSince(), 100) << "each from its own departure, the first counts";
  authority.Hold(2, KeyOf(2), "a", {"d"});
  EXPECT_EQ(authority.DueSince(), 200) << "c is still owed";
  authority.Hold(3, KeyOf(3), "a", {"c", "d"});
  EXPECT_FALSE(authority.DueSince());
  authority.NoteDeparted("d", 400);
  EXPECT_FALSE(authority.DueSince()) << "their leave, heard after the key made without them";
  authority.NoteJoined("d");
  authority.NoteDeparted("d", 500);
  EXPECT_EQ(authority.DueSince(), 500) << "in again, and out again";
}

TEST(CallKeyAuthorityTest, AnyNewKeySettlesADeviceThatDeparted) {
  CallKeyAuthority authority;
  authority.Hold(1, KeyOf(1), "a");
  authority.NoteDeparted("", 100);
  EXPECT_EQ(authority.DueSince(), 100);
  authority.RestartDue(700);
  EXPECT_EQ(authority.DueSince(), 700);
  authority.Hold(2, KeyOf(2), "a");
  EXPECT_FALSE(authority.DueSince());
}

TEST(CallKeyAuthorityTest, ThoseMarkedGoneReturnWithTheirMarkerOut) {
  CallKeyAuthority authority;
  authority.NoteMarkedGone("a", "c");
  authority.NoteMarkedGone("b", "c");
  authority.NoteMarkedGone("d", "b");
  authority.NoteOwnWord("b"); // b left itself since
  EXPECT_EQ(authority.MarkedBy("c"), std::vector<std::string>{"a"});
  EXPECT_TRUE(authority.MarkedBy("c").empty());
  EXPECT_EQ(authority.MarkedBy("b"), std::vector<std::string>{"d"});
}

} // namespace
} // namespace pp::calls

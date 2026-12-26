// The offers of first contacts over the per-peer book: what is due, what can be paid, our floor, and the pair opened
// (payment rails are not live yet).
#include "pricing/InitiationOffers.h"

#include "common/Utilities.h"
#include "pricing/InitiationBillingStore.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <optional>
#include <string>
#include "pricing/types/Names.h"

namespace pp::pricing {
namespace {

/** This device's account: an id and the floor a stranger's offer must meet. */
class FakeAccount final : public ILocalAccount {
public:
  Roe<std::string> GetAccountId() const override { return std::string("me"); }
  Roe<int64_t> InitiationFloor() const override {
    return unreadable ? Roe<int64_t>(Error("locked")) : Roe<int64_t>(floor);
  }
  int64_t floor = 0;
  bool unreadable = false;
};

class InitiationOffersTest : public ::testing::Test {
protected:
  ~InitiationOffersTest() override {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  std::filesystem::path dir_ =
      std::filesystem::temp_directory_path() / ("pp_comms_initiation_offers_" + util::GenerateUuid());
  FakeAccount account_;
  InitiationBillingStore store_{dir_.string()};
  InitiationOffers offers_{&store_, account_};
};

TEST(InitiationOffersNoBookTest, ContactIsFreeAndNothingIsBooked) {
  FakeAccount account;
  account.floor = 10;
  InitiationOffers offers(nullptr, account);
  EXPECT_FALSE(offers.Priced());
  const auto due = offers.OfferTo("peer");
  ASSERT_TRUE(due);
  EXPECT_FALSE(*due);
  EXPECT_TRUE(offers.Take("peer", 0)) << "no book: our floor is not applied";
  offers.NoteOffered("peer", {.amount_minor = 5});
  offers.NoteOpen("peer");
  EXPECT_EQ(offers.OfferFrom("peer"), 0);
}

TEST_F(InitiationOffersTest, AnOfferDueCannotBePaidUntilThePairIsOpen) {
  ASSERT_TRUE(store_.SetFloor("paid", 5));
  EXPECT_FALSE(offers_.OfferTo("paid"));
  const auto free = offers_.OfferTo("free");
  ASSERT_TRUE(free && *free);
  EXPECT_EQ(**free, InitiationOffer{});

  offers_.NoteOpen("paid");
  EXPECT_TRUE(store_.IsOpen("paid"));
  const auto open = offers_.OfferTo("paid");
  ASSERT_TRUE(open);
  EXPECT_FALSE(*open) << "an open peer is owed nothing";
}

TEST_F(InitiationOffersTest, WhatIsDueNeedsTheBookAloneAndBooksNothing) {
  ASSERT_TRUE(store_.SetFloor("paid", 5));
  EXPECT_FALSE(InitiationOfferDue(&store_, "paid"));
  EXPECT_EQ(InitiationOfferDue(&store_, "free").value(), InitiationOffer{});
  EXPECT_FALSE(store_.IsOpen("free")) << "asking opens no pair";
  EXPECT_FALSE(InitiationOfferDue(nullptr, "paid").value()) << "no book: nothing has a price";
}

TEST_F(InitiationOffersTest, TakingAnOfferNeedsPaymentRails) {
  EXPECT_FALSE(InitiationOffers::CheckDecision(InitiationChargeDecision::TakeAll, 5));
  EXPECT_TRUE(InitiationOffers::CheckDecision(InitiationChargeDecision::TakeAll, 0));
  EXPECT_TRUE(InitiationOffers::CheckDecision(InitiationChargeDecision::Waive, 5));
}

TEST_F(InitiationOffersTest, AnOfferBelowOurFloorIsRefusedElseBooked) {
  account_.floor = 10;
  EXPECT_FALSE(offers_.Take("caller", 5));
  EXPECT_EQ(offers_.OfferFrom("caller"), 0);
  EXPECT_TRUE(offers_.Take("caller", 10));
  EXPECT_EQ(offers_.OfferFrom("caller"), 10);
  EXPECT_EQ(offers_.OfferFrom(""), 0);
}

TEST_F(InitiationOffersTest, WithNoFloorOrOneThatCannotBeReadAnyOfferIsTakenAndNoneBooked) {
  EXPECT_TRUE(offers_.Take("caller", 3));
  account_.floor = 10;
  account_.unreadable = true;
  EXPECT_TRUE(offers_.Take("caller", 3));
  EXPECT_EQ(offers_.OfferFrom("caller"), 0);
}

TEST_F(InitiationOffersTest, OnlyAnOfferOfSomethingIsBooked) {
  offers_.NoteOffered("bob", {.amount_minor = 0, .floor_minor = 0});
  EXPECT_EQ(store_.Get("bob").state, InitiationBillingState::Closed);
  offers_.NoteOffered("bob", {.amount_minor = 7, .floor_minor = 6});
  EXPECT_EQ(store_.Get("bob").state, InitiationBillingState::Offered);
  EXPECT_EQ(store_.Get("bob").offer_minor, 7);
}

// A stranger's price is its card's, not the directory's entry (which relays no longer fill): a card that charges blocks
// the contact before anything goes; one that is free lets it.
TEST_F(InitiationOffersTest, TheStrangersCardSaysWhatIsDue) {
  int64_t card_floor = 6;
  store_.SetCardFloors([&card_floor](const std::string& peer) -> std::optional<InitiationCardFloor> {
    if (peer != "account:stranger") {
      return std::nullopt;
    }
    return InitiationCardFloor{.floor_minor = card_floor, .issued_at = 10};
  });
  ASSERT_TRUE(store_.SetFloor("account:stranger", 0)); // the directory hit says free
  EXPECT_FALSE(offers_.OfferTo("account:stranger")) << "its card charges";
  card_floor = 0;
  const auto free = offers_.OfferTo("account:stranger");
  ASSERT_TRUE(free && *free) << "its card is free";
  EXPECT_EQ(**free, InitiationOffer{});
}

} // namespace
} // namespace pp::pricing

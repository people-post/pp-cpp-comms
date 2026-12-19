// Our devices' features on our card (OwnDeviceFeatures): this device's bits are told to our card; a card that states
// them wrongly makes the main device issue again, and any other device tell the account once per card; the main
// device writes what a sibling tells it and issues again, and only then; a notice from another account, about another
// device than its sender, or from a device the card does not list changes nothing.
#include "account/hub/OwnDeviceFeatures.h"

#include "core/people/DeviceFeatures.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <string>
#include <vector>
#include "account/types/Names.h"

namespace pp::account {
namespace {

constexpr uint32_t kOurs = kDeviceFeatureFileRefV2 | kDeviceFeatureFileAsk;
const std::string kAccount = "account:us";
const std::string kMain = "12D3KooWmain";
const std::string kTablet = "12D3KooWtablet";

/** Our card listing `devices` (the first the main one), with `features` each when given. */
AccountCard CardOf(const std::vector<std::string>& devices, const std::vector<uint32_t>& features,
                   const int64_t issued_at) {
  AccountCard card;
  card.issued_at = issued_at;
  for (const std::string& peer_id : devices) {
    AccountCardDevice device;
    device.peer_id = peer_id;
    card.devices.push_back(device);
  }
  if (!features.empty()) {
    card.ext = WithDeviceFeatures(card.ext, features).value();
  }
  return card;
}

class OwnDeviceFeaturesTest : public ::testing::Test {
protected:
  void Use(const std::string& self) {
    self_ = self;
    features_.SetPorts({.self = [this]() { return self_; },
                        .account_id = []() { return kAccount; },
                        .newest_card = [this]() { return newest_; },
                        .tell_card =
                            [this](const std::string& peer_id, const uint32_t features) {
                              const bool changed = told_.count(peer_id) == 0 || told_[peer_id] != features;
                              told_[peer_id] = features;
                              return changed;
                            },
                        .reissue = [this]() { ++reissued_; },
                        .notify_own_devices = [this](const ThreadMessage& notice) -> Roe<void> {
                          notices_.push_back(notice);
                          return {};
                        }});
  }

  std::string self_;
  std::optional<AccountCard> newest_;
  std::map<std::string, uint32_t> told_;
  int reissued_ = 0;
  std::vector<ThreadMessage> notices_;
  OwnDeviceFeatures features_;
};

TEST_F(OwnDeviceFeaturesTest, ThisDevicesBitsAreToldToOurCard) {
  Use(kMain);
  features_.Set(kOurs);
  EXPECT_EQ(told_[kMain], kOurs);
  EXPECT_EQ(OwnDeviceFeatures::StatedOn(CardOf({kMain, kTablet}, {1, 3}, 1), kTablet), 3u);
  EXPECT_EQ(OwnDeviceFeatures::StatedOn(CardOf({kMain, kTablet}, {}, 1), kTablet), 0u) << "no entry";
  EXPECT_EQ(OwnDeviceFeatures::StatedOn(CardOf({kMain}, {1}, 1), kTablet), 0u) << "not listed";
}

TEST_F(OwnDeviceFeaturesTest, TheMainDeviceIssuesAgainWhenTheCardStatesItsBitsWrongly) {
  Use(kMain);
  features_.Check(CardOf({kMain, kTablet}, {}, 1));
  EXPECT_EQ(reissued_, 0) << "before Set, this device says nothing";
  features_.Set(kOurs);
  features_.Check(CardOf({kMain, kTablet}, {kOurs, 0}, 2));
  EXPECT_EQ(reissued_, 0) << "stated right";
  features_.Check(CardOf({kMain, kTablet}, {}, 3));
  EXPECT_EQ(reissued_, 1);
  features_.Check(CardOf({kMain, kTablet}, {}, 3));
  EXPECT_EQ(reissued_, 1) << "each card once";
  EXPECT_TRUE(notices_.empty()) << "the main device writes its own";
}

TEST_F(OwnDeviceFeaturesTest, AnotherDeviceTellsTheAccountOncePerCard) {
  Use(kTablet);
  features_.Set(kOurs);
  features_.Check(CardOf({kMain}, {}, 1));
  EXPECT_TRUE(notices_.empty()) << "not listed yet: it speaks once the card lists it";
  features_.Check(CardOf({kMain, kTablet}, {kOurs, 0}, 2));
  ASSERT_EQ(notices_.size(), 1u);
  auto notice = device_features::Parse(notices_.front());
  ASSERT_TRUE(notice && notice->has_value());
  EXPECT_EQ((*notice)->device, kTablet);
  EXPECT_EQ((*notice)->features, kOurs);
  features_.Check(CardOf({kMain, kTablet}, {kOurs, 0}, 2));
  EXPECT_EQ(notices_.size(), 1u) << "the same card: told already";
  features_.Check(CardOf({kMain, kTablet}, {kOurs, kOurs}, 3));
  EXPECT_EQ(notices_.size(), 1u) << "stated right";
  EXPECT_EQ(reissued_, 0);
}

TEST_F(OwnDeviceFeaturesTest, TheMainDeviceWritesWhatASiblingTellsAndIssuesAgain) {
  Use(kMain);
  features_.Set(kOurs);
  newest_ = CardOf({kMain, kTablet}, {kOurs, 0}, 1);
  const SystemControlContext tablet{.sender_identity = kAccount, .sender_device = kTablet};
  ASSERT_TRUE(features_.OnNotice({.device = kTablet, .features = kOurs}, tablet));
  EXPECT_EQ(told_[kTablet], kOurs);
  EXPECT_EQ(reissued_, 1);
  newest_ = CardOf({kMain, kTablet}, {kOurs, kOurs}, 2);
  ASSERT_TRUE(features_.OnNotice({.device = kTablet, .features = kOurs}, tablet));
  EXPECT_EQ(reissued_, 1) << "told before and stated: the notice again changes nothing";
}

TEST_F(OwnDeviceFeaturesTest, ANoticeSpeaksOnlyForItsSenderOnOurList) {
  Use(kMain);
  features_.Set(kOurs);
  newest_ = CardOf({kMain, kTablet}, {kOurs, 0}, 1);
  EXPECT_TRUE(features_.OnNotice({.device = kTablet, .features = kOurs},
                                 {.sender_identity = "account:them", .sender_device = kTablet}))
      << "another account's: ignored";
  EXPECT_FALSE(features_.OnNotice({.device = kTablet, .features = kOurs},
                                  {.sender_identity = kAccount, .sender_device = "12D3KooWlaptop"}))
      << "about another device than its sender";
  EXPECT_TRUE(features_.OnNotice({.device = "12D3KooWlaptop", .features = kOurs},
                                 {.sender_identity = kAccount, .sender_device = "12D3KooWlaptop"}))
      << "a device the card does not list: ignored";
  EXPECT_EQ(told_.count(kTablet), 0u);
  EXPECT_EQ(told_.count("12D3KooWlaptop"), 0u);
  EXPECT_EQ(reissued_, 0);
}

TEST_F(OwnDeviceFeaturesTest, AnotherDeviceKeepsWhatItIsToldButDoesNotIssue) {
  Use(kTablet);
  features_.Set(kOurs);
  newest_ = CardOf({kMain, kTablet, "12D3KooWlaptop"}, {}, 1);
  ASSERT_TRUE(features_.OnNotice({.device = "12D3KooWlaptop", .features = 1},
                                 {.sender_identity = kAccount, .sender_device = "12D3KooWlaptop"}));
  EXPECT_EQ(told_["12D3KooWlaptop"], 1u) << "kept: a card this device issues carries it";
  EXPECT_EQ(reissued_, 0) << "the main device issues";
}

} // namespace
} // namespace pp::account

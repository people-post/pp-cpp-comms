// A device's features told to the account's other devices (device_features): the notice reads back as built, a
// broken one is refused, another control type is not one; its family takes it off the lane up to a week (the registry
// keeps a week-lane family's week, and clamps any other to the lane's hour), and hands on the sender's account and
// device.
#include "delivery/DeviceFeaturesNotice.h"

#include "common/ValueJson.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include "delivery/types/Names.h"

namespace pp::delivery {
namespace {

ThreadMessage WithDetail(const std::string& control_type, const std::string& detail) {
  Object payload;
  payload.set("control_type", control_type);
  payload.set("detail", detail);
  ThreadMessage message;
  message.content_type = ChatContentType::System;
  message.payload_json = DumpJson(payload);
  return message;
}

TEST(DeviceFeaturesNoticeTest, ANoticeReadsBackAsBuilt) {
  auto built = device_features::Build("12D3KooWtablet", 0x80000003u);
  ASSERT_TRUE(built) << built.error().message;
  EXPECT_EQ(built->content_type, ChatContentType::System);
  auto parsed = device_features::Parse(*built);
  ASSERT_TRUE(parsed && parsed->has_value());
  EXPECT_EQ((*parsed)->device, "12D3KooWtablet");
  EXPECT_EQ((*parsed)->features, 0x80000003u) << "every bit, reserved ones too";
  EXPECT_FALSE(device_features::Build("", 1)) << "no device";
}

TEST(DeviceFeaturesNoticeTest, ABrokenNoticeIsRefusedAndAnotherTypeIsNone) {
  EXPECT_FALSE(device_features::Parse(WithDetail(kDeviceFeaturesControlType, "not json")));
  EXPECT_FALSE(device_features::Parse(WithDetail(kDeviceFeaturesControlType, R"({"features":1})"))) << "no device";
  EXPECT_FALSE(device_features::Parse(WithDetail(kDeviceFeaturesControlType, R"({"device":"d","features":-1})")));
  EXPECT_FALSE(
      device_features::Parse(WithDetail(kDeviceFeaturesControlType, R"({"device":"d","features":4294967296})")))
      << "past 32 bits";
  auto other = device_features::Parse(WithDetail("card_ask", R"({"device":"d","features":1})"));
  ASSERT_TRUE(other);
  EXPECT_FALSE(other->has_value());
  ThreadMessage text;
  text.content_type = ChatContentType::Text;
  auto plain = device_features::Parse(text);
  ASSERT_TRUE(plain);
  EXPECT_FALSE(plain->has_value());
}

TEST(DeviceFeaturesNoticeTest, ItsFamilyTakesItOffTheLaneUpToAWeek) {
  EXPECT_TRUE(KeptAWeek(kDeviceFeaturesControlType));
  EXPECT_TRUE(KeptAWeek(kFileAskControlType));
  EXPECT_TRUE(KeptAWeek(kFileOfferControlType));
  EXPECT_FALSE(KeptAWeek("card_ask"));
  EXPECT_TRUE(KeptAWeek("device_list")) << "a device list lives a week too (MessageKinds)";

  device_features::Notice heard;
  SystemControlContext from;
  SystemControlRegistry registry;
  registry.Bind(device_features::MakeFamily(
      [&](const device_features::Notice& notice, const SystemControlContext& context) -> Roe<void> {
        heard = notice;
        from = context;
        return {};
      }));
  SystemControlFamily other;
  other.name = "other";
  other.lane_max_age_ms = kWeekLaneMaxAgeMs; // not a week-lane family: clamped to the lane's hour
  registry.Bind(other);

  auto notice = device_features::Build("12D3KooWtablet", 1u);
  ASSERT_TRUE(notice);
  const auto family = registry.Find(*notice);
  ASSERT_TRUE(family);
  EXPECT_TRUE(family->week_lane);
  EXPECT_EQ(family->lane_max_age_ms, kWeekLaneMaxAgeMs);
  EXPECT_TRUE(registry.OnLane(*notice));
  for (const SystemControlFamily& bound : *registry.Snapshot()) {
    if (bound.name == "other") {
      EXPECT_EQ(bound.lane_max_age_ms, kControlLaneRelayTtlMs);
    }
  }

  ThreadMessage message = *notice;
  ASSERT_TRUE(
      family->apply(message, SystemControlContext{.sender_identity = "account:us", .sender_device = "12D3KooWtablet"}));
  EXPECT_EQ(heard.device, "12D3KooWtablet");
  EXPECT_EQ(from.sender_identity, "account:us");
  EXPECT_EQ(from.sender_device, "12D3KooWtablet");
}

} // namespace
} // namespace pp::delivery

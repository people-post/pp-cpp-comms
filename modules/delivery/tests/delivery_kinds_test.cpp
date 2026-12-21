// Delivery's kinds are declared (MessageKinds): its families own them; its local notes are this device's.
#include "delivery/DeliveryNotice.h"
#include "delivery/DeviceFeaturesNotice.h"
#include "delivery/RelayGrantNotice.h"

#include "delivery/types/MessageKinds.h"

#include <gtest/gtest.h>
#include "delivery/types/Names.h"

namespace pp::delivery {
namespace {

TEST(DeliveryKindsTest, ItsFamiliesOwnDeclaredKinds) {
  for (const SystemControlFamily& family :
       {relay_grant::MakeFamily([](const relay_grant::Notice&, const std::string&) { return Roe<void>(); }),
        device_features::MakeFamily(
            [](const device_features::Notice&, const SystemControlContext&) { return Roe<void>(); })}) {
    SCOPED_TRACE(family.name);
    ASSERT_FALSE(family.kinds.empty());
    for (const std::string& wire : family.kinds) {
      const MessageKind* kind = FindMessageKind(wire);
      ASSERT_NE(kind, nullptr) << wire << " not declared";
      EXPECT_EQ(kind->owner, family.name);
    }
  }
}

TEST(DeliveryKindsTest, ItsLocalNotesAreThisDevicesLines) {
  for (const char* type : {kSendFailureControlType, kStrangerHeldControlType}) {
    const MessageKind* kind = FindMessageKind(type);
    ASSERT_NE(kind, nullptr) << type;
    EXPECT_EQ(kind->category, MessageCategory::LocalLine);
    EXPECT_EQ(kind->local, LocalScope::Device);
  }
  ASSERT_NE(FindMessageKind("device_list"), nullptr);
  ASSERT_NE(FindMessageKind("psk_rotate"), nullptr);
}

} // namespace
} // namespace pp::delivery

// The contacts' addresses kept beside the dial book: the last list for a device, bounded in devices and in addresses,
// the one unused longest going first.
#include "net_binding/KeptAddresses.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>
#include "net_binding/types/Names.h"

namespace pp::net_binding {
namespace {

using Addrs = std::vector<std::string>;

TEST(KeptAddressesTest, TheLastListStandsAndAnEmptyOneChangesNothing) {
  KeptAddresses kept;
  EXPECT_FALSE(kept.Has("a"));
  EXPECT_TRUE(kept.ForDial("a").empty());
  kept.Keep("a", {"1", "2"});
  kept.Keep("a", {"3"});
  kept.Keep("a", {});
  kept.Keep("", {"4"});
  EXPECT_TRUE(kept.Has("a"));
  EXPECT_FALSE(kept.Has(""));
  EXPECT_EQ(kept.ForDial("a"), (Addrs{"3"}));
}

TEST(KeptAddressesTest, TheBestAddressesOfALongListAreKept) {
  Addrs many;
  for (size_t n = 0; n < KeptAddresses::kMaxAddresses + 5; ++n) {
    many.push_back(std::to_string(n));
  }
  KeptAddresses kept;
  kept.Keep("a", many);
  many.resize(KeptAddresses::kMaxAddresses);
  EXPECT_EQ(kept.ForDial("a"), many);
}

TEST(KeptAddressesTest, OfTooManyDevicesTheOneUnusedLongestGoes) {
  KeptAddresses kept;
  for (size_t n = 0; n < KeptAddresses::kMaxDevices; ++n) {
    kept.Keep(std::to_string(n), {"at"});
  }
  EXPECT_TRUE(kept.Has("0")) << "all of them fit";
  EXPECT_FALSE(kept.ForDial("0").empty()); // dialed
  kept.Keep("1", {"again"});               // noted again
  EXPECT_TRUE(kept.Has("2"));              // looked at: not a use
  kept.Keep("new", {"at"});
  EXPECT_FALSE(kept.Has("2"));
  for (const char* stays : {"0", "1", "3", "new"}) {
    EXPECT_TRUE(kept.Has(stays)) << stays;
  }
}

} // namespace
} // namespace pp::net_binding

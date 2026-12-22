#include "delivery/testing/FakeRelayWatch.h"

#include <gtest/gtest.h>

#include <string>
#include "delivery/types/Names.h"

// The relay watch's fake keeps the port's promises (IRelayWatch): an opening and each mail ask for a poll, a refusal
// is heard and holds no watch, nothing after a stop.

namespace pp::delivery {
namespace {

TEST(FakeRelayWatchTest, KeepsThePortsPromises) {
  int mails = 0;
  std::string refused;
  RelayWatchOptions options;
  options.relay_peer_id = "relay-1";
  options.on_mail = [&mails] { ++mails; };
  options.on_refused = [&refused](const RelayAnswer& answer) { refused = std::to_string(answer.status); };
  FakeRelayWatch watch(options);
  EXPECT_FALSE(watch.Watching());
  watch.Start();
  EXPECT_TRUE(watch.Watching());
  EXPECT_EQ(mails, 1) << "the opening asks for a poll";
  watch.Mail();
  EXPECT_EQ(mails, 2);
  watch.Refuse(RelayAnswer{.status = 403});
  EXPECT_FALSE(watch.Watching());
  EXPECT_EQ(refused, "403");
  watch.Start();
  watch.Stop();
  watch.Mail();
  EXPECT_EQ(mails, 3) << "the second opening only";
  EXPECT_EQ(watch.Starts(), 2);
}

} // namespace
} // namespace pp::delivery

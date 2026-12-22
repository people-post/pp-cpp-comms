#include "messaging/testing/FakeTransferWait.h"

#include <gtest/gtest.h>

// Whether automatic downloads wait (TransferWait): the binding answers from Amp's budget (net_binding's
// transfer_wait_test); tests set a bool.

namespace pp::messaging {
namespace {

TEST(TransferWaitTest, TheFakeIsABool) {
  FakeTransferWait wait;
  EXPECT_FALSE(wait.AutomaticDownloadsWait());
  wait.wait = true;
  EXPECT_TRUE(wait.AutomaticDownloadsWait());
}

} // namespace
} // namespace pp::messaging

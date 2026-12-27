// The lane of large transfers: its jobs run in order per direction; a stop drops what waits and what comes after, and
// is seen by the job under way; opened again it takes jobs, and runs none of before.
#include "content/LargeTransferLane.h"

#include <gtest/gtest.h>

#include <atomic>
#include <future>
#include <thread>
#include "content/types/Names.h"

namespace pp::content {
namespace {

using Direction = LargeTransferLane::Direction;

TEST(LargeTransferLaneTest, AStopIsSeenByTheJobUnderWayAndDropsTheRestUntilTheLaneOpensAgain) {
  LargeTransferLane lane;
  std::promise<void> running;
  std::atomic<bool> saw_stop{false};
  std::atomic<int> dropped{0};
  lane.Post(Direction::Upload, [&]() {
    running.set_value();
    while (!lane.Stopping()) {
      std::this_thread::yield();
    }
    saw_stop = true;
  });
  running.get_future().wait();
  lane.Post(Direction::Upload, [&dropped]() { ++dropped; }); // waits behind it
  lane.Shutdown();
  EXPECT_TRUE(saw_stop);
  lane.Post(Direction::Upload, [&dropped]() { ++dropped; });
  EXPECT_TRUE(lane.Stopping());

  lane.Reopen();
  EXPECT_FALSE(lane.Stopping());
  for (const Direction direction : {Direction::Upload, Direction::NodeUpload, Direction::Download}) {
    std::promise<void> ran;
    lane.Post(direction, [&ran]() { ran.set_value(); });
    ran.get_future().wait();
  }
  EXPECT_EQ(dropped, 0) << "nothing of before the stop runs";
}

} // namespace
} // namespace pp::content

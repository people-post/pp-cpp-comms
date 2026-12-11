#include "media/CameraModeChoice.h"

#include <gtest/gtest.h>

#include <vector>

namespace pp::media {
namespace {

using Modes = std::vector<CameraMode>;

// A 720p webcam asked for 1080p: SDL cannot stretch a Motion-JPEG frame, so the preview came back empty.
TEST(CameraModeChoiceTest, AskingForMoreThanTheCameraHasTakesItsLargestMode) {
  const Modes modes{{640, 360, 30, true}, {1280, 720, 30, true}, {960, 540, 30, true}};
  EXPECT_EQ(ChooseCameraMode(modes, 1920, 1080, 30), 1u);
}

TEST(CameraModeChoiceTest, TakesTheSmallestModeThatStillCoversTheWantedSize) {
  const Modes modes{{1920, 1080, 30, true}, {1280, 720, 30, true}, {640, 480, 30, true}};
  EXPECT_EQ(ChooseCameraMode(modes, 1280, 720, 30), 1u);
  EXPECT_EQ(ChooseCameraMode(modes, 640, 360, 30), 2u);
}

TEST(CameraModeChoiceTest, AModeBelowTheWantedRateLosesToOneThatReachesIt) {
  const Modes modes{{1280, 720, 10, false}, {640, 360, 30, true}};
  EXPECT_EQ(ChooseCameraMode(modes, 1280, 720, 30), 1u);
}

TEST(CameraModeChoiceTest, WhenNoModeReachesTheRateTheSizeStillDecides) {
  const Modes modes{{1280, 720, 5, false}, {640, 360, 5, false}};
  EXPECT_EQ(ChooseCameraMode(modes, 1280, 720, 30), 0u);
}

TEST(CameraModeChoiceTest, AtOneSizeUncompressedBeatsCompressed) {
  const Modes modes{{640, 360, 30, true}, {640, 360, 30, false}};
  EXPECT_EQ(ChooseCameraMode(modes, 640, 360, 30), 1u);
}

TEST(CameraModeChoiceTest, AtOneSizeAndFormatTheFasterModeWins) {
  const Modes modes{{640, 360, 15, false}, {640, 360, 30, false}};
  EXPECT_EQ(ChooseCameraMode(modes, 640, 360, 10), 1u);
}

TEST(CameraModeChoiceTest, UnknownRateCountsAsFastEnough) {
  const Modes modes{{1280, 720, 0, true}};
  EXPECT_EQ(ChooseCameraMode(modes, 1280, 720, 30), 0u);
}

TEST(CameraModeChoiceTest, NothingUsableChoosesNothing) {
  EXPECT_FALSE(ChooseCameraMode({}, 640, 360, 30).has_value());
  EXPECT_FALSE(ChooseCameraMode({{0, 0, 30, true}}, 640, 360, 30).has_value());
}

} // namespace
} // namespace pp::media

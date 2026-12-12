#include "live/ParticipantLiveness.h"

#include <gtest/gtest.h>

#include <map>
#include <string>

namespace pp::live {
namespace {

// The windows a session's clocks run on are the product's (ILivePolicy::Liveness): a window of 0 turns its check off,
// and the keepalive a session sends when it has sent nothing for a while follows the windows the others judge it by.

/** A session's watch over Bob and Carol, each heard last at the time given (0: never), stepped at `now`. */
struct Watch {
  explicit Watch(const LiveLivenessWindows& windows) : watch(windows) {}

  ParticipantLivenessStep At(const int64_t now, const int64_t bob_ms, const int64_t carol_ms) {
    ParticipantLivenessSample sample;
    sample.now_ms = now;
    sample.our_media_live = true;
    sample.peers.push_back({"bob", bob_ms, clocks["bob"]});
    sample.peers.push_back({"carol", carol_ms, clocks["carol"]});
    ParticipantLivenessStep step = watch.Step(sample);
    for (const auto& [who, clock] : step.clocks) {
      clocks[who] = clock;
    }
    return step;
  }

  ParticipantLivenessWatch watch;
  std::map<std::string, LiveParticipantClock> clocks;
};

TEST(LiveLivenessWindowsTest, WindowsOfZeroJudgeNobody) {
  Watch watch{LiveLivenessWindows{}};
  // Bob heard once, Carol never; minutes pass, with steps far apart (as a device asleep would make them).
  for (const int64_t now : {1'000, 2'000, 600'000, 600'001, 3'600'000}) {
    const ParticipantLivenessStep step = watch.At(now, 1'000, 0);
    EXPECT_TRUE(step.quiet.empty()) << now;
    EXPECT_TRUE(step.gone.empty()) << now;
    EXPECT_FALSE(step.away_too_long) << now << ": no gone window, nobody took us as gone";
    EXPECT_FALSE(step.cut_off) << now;
    EXPECT_FALSE(step.rejoin) << now;
    EXPECT_FALSE(step.disconnected) << now;
  }
}

TEST(LiveLivenessWindowsTest, OnlyTheWindowsSetJudge) {
  LiveLivenessWindows windows;
  windows.gone_ms = 30'000; // gone, never quiet; nothing for those never heard
  Watch watch{windows};
  EXPECT_TRUE(watch.At(1'000, 1'000, 0).gone.empty());
  const ParticipantLivenessStep later = watch.At(5'000, 1'000, 0);
  EXPECT_TRUE(later.quiet.empty()) << "no quiet window";
  const ParticipantLivenessStep step = watch.At(31'000, 1'000, 0);
  EXPECT_EQ(step.gone, std::vector<std::string>{"bob"});
  EXPECT_FALSE(step.away_too_long);
}

TEST(LiveLivenessWindowsTest, TheKeepaliveIsAThirdOfTheWindowTheOthersJudgeBy) {
  LiveLivenessWindows windows;
  EXPECT_EQ(LiveKeepaliveMs(windows), 0) << "nobody judges it: no keepalive";
  windows.gone_ms = 30'000;
  EXPECT_EQ(LiveKeepaliveMs(windows), 10'000);
  windows.quiet_ms = 3'000;
  EXPECT_EQ(LiveKeepaliveMs(windows), 1'000) << "the sooner judge";
}

} // namespace
} // namespace pp::live

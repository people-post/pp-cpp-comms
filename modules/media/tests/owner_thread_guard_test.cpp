// The audio owner's exit (AR015, ao6): no OS session call outside the owner's thread. Every test in this binary runs
// with the guard: a session change made off the owner's thread (counted by AudioOwner::NoteSessionChange) fails the
// test process, whichever test made it. Debug builds also assert at the change itself.

#include "media/AudioOwner.h"

#include <gtest/gtest.h>

namespace pp::media {
namespace {

class OffThreadSessionChanges final : public ::testing::Environment {
public:
  void TearDown() override {
    EXPECT_EQ(AudioOwner::OffThreadSessionChanges(), 0U)
        << "an audio session change ran off the audio owner's thread (see the AudioOwner warning in the log)";
  }
};

// Registered before main runs: every test of the binary is covered.
[[maybe_unused]] const auto* const kGuard = ::testing::AddGlobalTestEnvironment(new OffThreadSessionChanges());

TEST(AudioOwnerThreadGuardTest, AChangeOnTheOwnersThreadIsNotCounted) {
  const AudioOwner::Lane lane;
  lane.RunAndWait([] { AudioOwner::NoteSessionChange("test"); });
  EXPECT_EQ(AudioOwner::OffThreadSessionChanges(), 0U);
}

#ifdef NDEBUG
// Release only: a Debug build asserts at the change itself.
TEST(AudioOwnerThreadGuardTest, AChangeOffTheOwnersThreadIsCounted) {
  AudioOwner::NoteSessionChange("test, off the owner's thread");
  EXPECT_EQ(AudioOwner::OffThreadSessionChanges(), 1U);
  AudioOwner::ResetOffThreadSessionChangesForTest(); // the environment's check is for the other tests
}
#endif

} // namespace
} // namespace pp::media

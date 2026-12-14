#include "messaging/voice/VoiceSupport.h"

#include <gtest/gtest.h>

namespace pp::messaging {
namespace {

TEST(VoiceSupport, RecordingImpliesPlayback) {
  if (VoiceMessagesSupported()) {
    EXPECT_TRUE(VoicePlaybackSupported());
  }
}

#if defined(__linux__) && !defined(__ANDROID__)
TEST(VoiceSupport, LinuxPlaysButDoesNotRecord) {
  EXPECT_FALSE(VoiceMessagesSupported());
  EXPECT_TRUE(VoicePlaybackSupported());
}
#endif

} // namespace
} // namespace pp::messaging

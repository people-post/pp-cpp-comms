#include "media/AudioSession.h"
#include "media/MediaDeviceArbiter.h"
#include "media/testing/AudioCallRig.h"
#include "media/testing/Expectations.h"
#include "media/testing/FaultDeviceBackend.h"

#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <string>

namespace pp::media {
namespace {

// The invariants' gtest predicates (testing/Expectations.h): each passes on a good state and fails with what it read.

using namespace std::chrono_literals;
using media_testing::AudioCallRig;
using media_testing::CleanSlate;
using media_testing::FaultDeviceBackend;
using media_testing::FaultScript;
using media_testing::Hears;
using media_testing::NoHostageDevices;

std::string Message(const ::testing::AssertionResult& result) {
  return result.message();
}

TEST(ExpectationsTest, CleanSlateNamesWhatOutlivedTheCall) {
  EXPECT_TRUE(CleanSlate({}, 0ms));
  AudioSession::NotifyInterruptionBegan();
  AudioSession::VoipHold hold = AudioSession::VoipHold::Take("ringback");
  const ::testing::AssertionResult result = CleanSlate({}, 50ms);
  hold.Release();
  AudioSession::ClearInterruption();
  ASSERT_FALSE(result);
  EXPECT_NE(Message(result).find("interrupted=1"), std::string::npos) << Message(result);
  EXPECT_NE(Message(result).find("voip_held=1"), std::string::npos) << Message(result);
}

TEST(ExpectationsTest, NoHostageDevicesNamesTheHolder) {
  FaultScript script;
  MediaDeviceArbiter devices(std::make_unique<FaultDeviceBackend>(script));
  EXPECT_TRUE(NoHostageDevices(devices, 0ms));
  {
    AudioLeaseRequest request;
    request.kind = MediaDeviceKind::Mic;
    request.holder = "call:hostage";
    auto mic = devices.AcquireAudio(request);
    ASSERT_TRUE(mic) << mic.error().message;
    const ::testing::AssertionResult result = NoHostageDevices(devices, 50ms);
    ASSERT_FALSE(result);
    EXPECT_NE(Message(result).find("held by call:hostage"), std::string::npos) << Message(result);
  }
  EXPECT_TRUE(NoHostageDevices(devices)) << "the lease released";
}

TEST(ExpectationsTest, HearsWaitsForTheToneAndSaysWho) {
  AudioCallRig rig(2);
  EXPECT_FALSE(Hears(rig, 1, 0, 50ms)) << "nobody started";
  ASSERT_EQ(rig.StartAll(), "");
  EXPECT_TRUE(Hears(rig, 1, 0, 3s));
  EXPECT_TRUE(Hears(rig, 0, 1, 3s));
  ASSERT_TRUE(rig.Stop(0));
  ASSERT_TRUE(rig.Stop(1));
}

} // namespace
} // namespace pp::media

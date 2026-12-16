#include "media/AudioSession.h"
#include "media/MediaDeviceArbiter.h"
#include "media/testing/AudioIoRig.h"
#include "media/testing/CrossCallLedger.h"
#include "media/testing/EmulatedAndroidPhone.h"
#include "media/testing/EmulatedIosPhone.h"
#include "media/testing/Expectations.h"
#include "media/testing/FaultDeviceBackend.h"
#include "media/testing/PhoneCallRig.h"

#include <gtest/gtest.h>

#include <chrono>
#include <memory>

namespace pp::media {
namespace {

// audio-resilience B2: the cross-call state ledger reads every entry that can outlive a call, and I3 (clean slate)
// compares it with a fresh process's after a hang-up (CleanSlate); I4 (NoHostageDevices) beside it. The predicates
// themselves: expectations_test.cpp.

using namespace std::chrono_literals;
using media_testing::AndroidTaker;
using media_testing::AudioIoRig;
using media_testing::BothHear;
using media_testing::CleanSlate;
using media_testing::CrossCallLedger;
using media_testing::EmulatedAndroidPhone;
using media_testing::EmulatedIosPhone;
using media_testing::FaultDeviceBackend;
using media_testing::FaultScript;
using media_testing::IosTaker;
using media_testing::LedgerSources;
using media_testing::NoHostageDevices;
using media_testing::PhoneCallRig;
using media_testing::ReadCrossCallLedger;
using media_testing::WaitUntil;

constexpr auto kStart = 3s;

TEST(CrossCallLedgerTest, AFreshProcessReadsFresh) {
  FaultScript script;
  MediaDeviceArbiter devices(std::make_unique<FaultDeviceBackend>(script));
  EmulatedIosPhone phone(script);
  EXPECT_EQ(ReadCrossCallLedger({.devices = &devices, .ios = &phone}), CrossCallLedger{});
}

TEST(CrossCallLedgerTest, TheProcessWideEntriesShow) {
  FaultScript script;
  MediaDeviceArbiter devices(std::make_unique<FaultDeviceBackend>(script));
  const LedgerSources sources{.devices = &devices};

  AudioSession::NotifyInterruptionBegan();
  EXPECT_TRUE(ReadCrossCallLedger(sources).interrupted);
  AudioSession::ClearInterruption();

  {
    const AudioSession::VoipHold hold = AudioSession::VoipHold::Take("ringback");
    EXPECT_TRUE(ReadCrossCallLedger(sources).voip_held);
  }

  {
    AudioLeaseRequest request;
    request.kind = MediaDeviceKind::Mic;
    request.holder = "call:ledger";
    auto mic = devices.AcquireAudio(request);
    ASSERT_TRUE(mic) << mic.error().message;
    const CrossCallLedger ledger = ReadCrossCallLedger(sources);
    EXPECT_EQ(ledger.mic_holders, std::vector<std::string>{"call:ledger"});
    EXPECT_TRUE(ledger.mic_endpoint_open);
  }
  EXPECT_TRUE(devices.DrainAudio(2s));
  EXPECT_TRUE(CleanSlate(sources));
}

TEST(CrossCallLedgerTest, TheIosSessionsEntriesShow) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  const LedgerSources sources{.ios = &phone};

  AudioSession::SetSpeakerphoneOn(true);
  AudioSession::VoipHold hold = AudioSession::VoipHold::Take("call:ledger");
  CrossCallLedger ledger = ReadCrossCallLedger(sources);
  EXPECT_TRUE(ledger.ios.session_active);
  EXPECT_TRUE(ledger.ios.speakerphone);

  ASSERT_TRUE(phone.TakeBegins(IosTaker::Assistant)); // no "ended" follows: the retry chain brings the session back
  EXPECT_TRUE(phone.Settle());
  ledger = ReadCrossCallLedger(sources);
  EXPECT_TRUE(ledger.interrupted);
  EXPECT_TRUE(ledger.ios.retry_chain);

  phone.TakeEnds();
  AudioSession::ForgetSpeakerChoice();
  hold.Release();
  EXPECT_TRUE(CleanSlate(sources));
}

TEST(CrossCallLedgerTest, TheAndroidSessionsEntriesShow) {
  FaultScript script;
  EmulatedAndroidPhone phone(script);
  const LedgerSources sources{.android = &phone};

  AudioSession::VoipHold hold = AudioSession::VoipHold::Take("call:ledger");
  AudioSession::SetSpeakerphoneOn(true);
  phone.SetAppState(EmulatedAndroidPhone::AppState::Background);
  ASSERT_TRUE(phone.TakeBegins(AndroidTaker::OtherAppForGood));
  EXPECT_TRUE(phone.Settle());
  const CrossCallLedger ledger = ReadCrossCallLedger(sources);
  EXPECT_TRUE(ledger.android.session_active);
  EXPECT_TRUE(ledger.android.speakerphone);
  EXPECT_TRUE(ledger.android.focus_lost_for_good);
  EXPECT_TRUE(ledger.interrupted);

  AudioSession::ForgetSpeakerChoice();
  hold.Release();
  EXPECT_TRUE(CleanSlate(sources));
}

// I3 and I4 after a call on each emulated phone, and after one hung up while the OS had the audio.

TEST(CrossCallLedgerTest, AnIphoneCallLeavesAFreshLedger) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(BothHear(rig, kStart));
  ASSERT_TRUE(rig.Stop());
  EXPECT_TRUE(NoHostageDevices(rig.Devices()));
  EXPECT_TRUE(CleanSlate({.devices = &rig.Devices(), .engine = &rig.Phone(), .ios = &phone}));
}

TEST(CrossCallLedgerTest, AnIphoneCallHungUpUnderAPhoneCallLeavesAFreshLedger) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(BothHear(rig, kStart));
  ASSERT_TRUE(phone.TakeBegins(IosTaker::PhoneCall));
  EXPECT_TRUE(rig.WaitBothHear(2s, /*heard=*/false));
  ASSERT_TRUE(rig.Stop());
  EXPECT_TRUE(NoHostageDevices(rig.Devices()));
  phone.TakeEnds();
  EXPECT_TRUE(phone.Settle());
  EXPECT_TRUE(CleanSlate({.devices = &rig.Devices(), .engine = &rig.Phone(), .ios = &phone}));
}

TEST(CrossCallLedgerTest, AnAndroidCallOnTheSpeakerLeavesAFreshLedger) {
  FaultScript script;
  EmulatedAndroidPhone phone(script);
  AudioIoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.BothWork(); }));
  AudioSession::SetSpeakerphoneOn(true);
  rig.Stop();
  AudioSession::ForgetSpeakerChoice(); // as whoever ends the live session
  EXPECT_TRUE(NoHostageDevices(rig.Devices()));
  EXPECT_TRUE(CleanSlate({.devices = &rig.Devices(), .android = &phone}));
}

TEST(CrossCallLedgerTest, AnAndroidCallHungUpWithItsFocusLostForGoodLeavesAFreshLedger) {
  FaultScript script;
  EmulatedAndroidPhone phone(script);
  AudioIoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.BothWork(); }));
  phone.SetAppState(EmulatedAndroidPhone::AppState::Background);
  ASSERT_TRUE(phone.TakeBegins(AndroidTaker::OtherAppForGood));
  EXPECT_TRUE(phone.Settle());
  rig.Stop();
  AudioSession::ForgetSpeakerChoice();
  EXPECT_TRUE(NoHostageDevices(rig.Devices()));
  phone.SetAppState(EmulatedAndroidPhone::AppState::Foreground);
  EXPECT_TRUE(phone.Settle());
  EXPECT_TRUE(CleanSlate({.devices = &rig.Devices(), .android = &phone}));
}

} // namespace
} // namespace pp::media

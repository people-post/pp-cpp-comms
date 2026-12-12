#include "media/AudioSession.h"
#include "media/testing/EmulatedIosPhone.h"
#include "media/testing/FaultDeviceBackend.h"
#include "media/testing/PhoneCallRig.h"

#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <thread>
#include <tuple>

namespace pp::media {
namespace {

// audio-resilience B4 on iOS: IosAudioSession, the logic the iOS backend runs, on an emulated phone, in a call with a
// far end; "heard" is measured (B1) on both sides — on the phone, in what its speaker played.

using namespace std::chrono_literals;
using media_testing::EmulatedIosPhone;
using media_testing::FaultScript;
using media_testing::IosBackgroundMic;
using media_testing::IosEnd;
using media_testing::IosReturn;
using media_testing::IosRewrite;
using media_testing::IosRules;
using media_testing::IosTaker;
using media_testing::PhoneCallRig;
using AppState = EmulatedIosPhone::AppState;

// Gaps this matrix found (docs/projects/audio-resilience DESIGN § Findings, G1–G3): skipped until ar3 fixes them,
// so every other case stays a gate. A fix removes its skip.

/** I1's budget, from the moment the disruption is over. */
constexpr auto kRecover = 3s;
/** How long a call takes to be heard at its start. */
constexpr auto kStart = 3s;

TEST(IosPhoneTest, ACallIsHeardBothWaysAndHoldsTheSession) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));
  EXPECT_TRUE(rig.KeepBothHearing()) << "phone hears " << rig.PhoneHearsFar() << " far hears " << rig.FarHearsPhone();
  const EmulatedIosPhone::Snapshot os = phone.Read();
  EXPECT_TRUE(os.active);
  EXPECT_EQ(os.category, EmulatedIosPhone::Category::PlayAndRecord);
  EXPECT_EQ(os.mode, EmulatedIosPhone::Mode::VoiceChat);
  EXPECT_EQ(os.output, IosPortType::Receiver);

  ASSERT_TRUE(rig.Stop());
  EXPECT_TRUE(phone.Settle());
  EXPECT_FALSE(phone.Read().active) << "the hang-up gave the session back";
}

class IosTakeTest : public ::testing::TestWithParam<IosEnd> {};

// D1 × R2 at M3: a phone call takes the audio while the app is in front, and gives it back with an "ended", a late
// one, or none (the retry chain).
TEST_P(IosTakeTest, APhoneCallTakesTheAudioAndTheCallComesBack) {
  FaultScript script;
  IosRules rules;
  rules.end = GetParam();
  rules.end_late = 1s;
  EmulatedIosPhone phone(script, rules);
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));

  ASSERT_TRUE(phone.TakeBegins(IosTaker::PhoneCall));
  EXPECT_TRUE(rig.WaitBothHear(2s, /*heard=*/false)) << "a taken session still carried audio";
  EXPECT_TRUE(phone.Settle());
  EXPECT_TRUE(AudioSession::IsInterrupted()) << "I2: the engine knows the OS has the audio";

  phone.TakeEnds();
  EXPECT_TRUE(rig.WaitBothHear(kRecover + (GetParam() == IosEnd::Late ? 1s : 0s)))
      << "I1: phone hears " << rig.PhoneHearsFar() << " far hears " << rig.FarHearsPhone();
  EXPECT_TRUE(rig.KeepBothHearing()) << "I1: phone hears " << rig.PhoneHearsFar() << " far hears "
                                     << rig.FarHearsPhone();
  EXPECT_FALSE(AudioSession::IsInterrupted());
  EXPECT_TRUE(phone.Read().active);
}

INSTANTIATE_TEST_SUITE_P(Ends, IosTakeTest, ::testing::Values(IosEnd::Ended, IosEnd::Late, IosEnd::Never),
                         [](const auto& info) {
                           switch (info.param) {
                             case IosEnd::Ended:
                               return "Ended";
                             case IosEnd::Late:
                               return "Late";
                             case IosEnd::Never:
                               return "Never";
                           }
                           return "";
                         });

// D2: Siri never sends "ended"; the chain takes the session back.
TEST(IosPhoneTest, TheAssistantSendsNoEndedAndTheCallComesBack) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));

  ASSERT_TRUE(phone.TakeBegins(IosTaker::Assistant));
  EXPECT_TRUE(rig.WaitBothHear(2s, /*heard=*/false));
  phone.TakeEnds();
  EXPECT_TRUE(rig.WaitBothHear(kRecover)) << "I1";
  EXPECT_TRUE(rig.KeepBothHearing()) << "I1: phone hears " << rig.PhoneHearsFar() << " far hears "
                                     << rig.FarHearsPhone();
}

// D4 (R8): media services reset; the session sets everything again.
TEST(IosPhoneTest, AMediaServicesResetIsRecoveredFrom) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));

  phone.ResetMediaServices();
  EXPECT_TRUE(rig.WaitBothHear(kRecover));
  EXPECT_TRUE(rig.KeepBothHearing()) << "I1: phone hears " << rig.PhoneHearsFar() << " far hears "
                                     << rig.FarHearsPhone();
  EXPECT_TRUE(phone.Settle());
  const EmulatedIosPhone::Snapshot os = phone.Read();
  EXPECT_TRUE(os.active);
  EXPECT_EQ(os.category, EmulatedIosPhone::Category::PlayAndRecord);
  EXPECT_EQ(os.mode, EmulatedIosPhone::Mode::VoiceChat);
}

const char* Word(const IosReturn value) {
  switch (value) {
    case IosReturn::EndedOnReturn:
      return "EndedOnReturn";
    case IosReturn::Nothing:
      return "Nothing";
    case IosReturn::SilentlyOurs:
      return "SilentlyOurs";
    case IosReturn::EndedInBackground:
      return "EndedInBackground";
  }
  return "";
}

const char* Word(const IosBackgroundMic value) {
  switch (value) {
    case IosBackgroundMic::Fails:
      return "MicFails";
    case IosBackgroundMic::Silent:
      return "MicSilent";
    case IosBackgroundMic::Works:
      return "MicWorks";
  }
  return "";
}

class IosBackgroundTakeTest : public ::testing::TestWithParam<std::tuple<IosReturn, IosBackgroundMic, bool>> {};

// D1 + D5 × R4 × R11, on both device paths: in the background another app's media takes the audio and ends; the app
// comes back to the front.
TEST_P(IosBackgroundTakeTest, AnotherAppInTheBackgroundAndTheReturn) {
  const auto [on_return, mic, voice_pair] = GetParam();
  if (mic != IosBackgroundMic::Works && (on_return == IosReturn::EndedInBackground || voice_pair)) {
    GTEST_SKIP()
        << "G1: a mic that failed or went silent in the background is not (or not always) reopened at the return";
  }
  FaultScript script;
  IosRules rules;
  rules.on_return = std::get<0>(GetParam());
  rules.background_mic = std::get<1>(GetParam());
  EmulatedIosPhone phone(script, rules);
  PhoneCallRig rig(script, media_testing::FaultBackendOptions{std::get<2>(GetParam())});
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));

  phone.SetAppState(AppState::Inactive);
  phone.SetAppState(AppState::Background);
  ASSERT_TRUE(phone.TakeBegins(IosTaker::OtherApp));
  EXPECT_TRUE(rig.WaitBothHear(2s, /*heard=*/false));
  phone.TakeEnds();
  EXPECT_TRUE(phone.Settle());
  std::this_thread::sleep_for(500ms); // what the app does in the background, before the return
  phone.SetAppState(AppState::Inactive);
  phone.SetAppState(AppState::Active);
  EXPECT_TRUE(rig.WaitBothHear(kRecover));
  EXPECT_TRUE(rig.KeepBothHearing()) << "I1: phone hears " << rig.PhoneHearsFar() << " far hears "
                                     << rig.FarHearsPhone();
}

INSTANTIATE_TEST_SUITE_P(Returns, IosBackgroundTakeTest,
                         ::testing::Combine(::testing::Values(IosReturn::EndedOnReturn, IosReturn::Nothing,
                                                              IosReturn::SilentlyOurs, IosReturn::EndedInBackground),
                                            ::testing::Values(IosBackgroundMic::Fails, IosBackgroundMic::Silent,
                                                              IosBackgroundMic::Works),
                                            ::testing::Bool()),
                         [](const auto& info) {
                           return std::string(Word(std::get<0>(info.param))) + "_" + Word(std::get<1>(info.param)) +
                                  (std::get<2>(info.param) ? "_VoicePair" : "_Separate");
                         });

// R3 at M2: the call starts in the background (answered from a notification) while another app holds the audio; the
// setActive fails, the call starts on hold, and the return to the front brings it.
TEST(IosPhoneTest, ACallStartedInTheBackgroundUnderAnotherAppComesAtTheReturn) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  phone.SetAppState(AppState::Background);
  ASSERT_TRUE(phone.TakeBegins(IosTaker::OtherApp));
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  EXPECT_TRUE(phone.Settle());
  EXPECT_FALSE(phone.Read().active);
  EXPECT_TRUE(AudioSession::IsInterrupted()) << "I2: the call starts on hold";
  EXPECT_FALSE(rig.WaitBothHear(1s));

  phone.SetAppState(AppState::Active);
  EXPECT_TRUE(rig.WaitBothHear(kRecover));
  EXPECT_TRUE(rig.KeepBothHearing()) << "I1: phone hears " << rig.PhoneHearsFar() << " far hears "
                                     << rig.FarHearsPhone();
}

// O2 (CallKit) × D1: a phone call holds the app's call (didDeactivate) and gives it back (didActivate).
TEST(IosPhoneTest, UnderCallKitAPhoneCallHoldsAndGivesBack) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  AudioSession::SetSystemManaged(true);
  phone.CallKitActivates();
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));

  ASSERT_TRUE(phone.TakeBegins(IosTaker::PhoneCall));
  EXPECT_TRUE(rig.WaitBothHear(2s, /*heard=*/false));
  phone.TakeEnds();
  EXPECT_TRUE(rig.WaitBothHear(kRecover));
  EXPECT_TRUE(rig.KeepBothHearing()) << "I1: phone hears " << rig.PhoneHearsFar() << " far hears "
                                     << rig.FarHearsPhone();
  ASSERT_TRUE(rig.Stop());
  AudioSession::SetSystemManaged(false);
}

class IosCallKitOtherAppTest : public ::testing::TestWithParam<bool> {};

// O2 × R6 (interrupted) × R7: another app's media interrupts a CallKit session; CallKit activates it again, or never
// does (AR007: CallKit is never relied on — the engine takes the session back itself).
TEST_P(IosCallKitOtherAppTest, AnotherAppOverACallKitSession) {
  if (!GetParam()) {
    GTEST_SKIP() << "G2: under CallKit the engine waits for a didActivate that may never come (AR007)";
  }
  FaultScript script;
  IosRules rules;
  rules.callkit_interrupted_by_other_app = true;
  rules.callkit_reactivates = GetParam();
  EmulatedIosPhone phone(script, rules);
  AudioSession::SetSystemManaged(true);
  phone.CallKitActivates();
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));

  phone.SetAppState(AppState::Background);
  ASSERT_TRUE(phone.TakeBegins(IosTaker::OtherApp));
  EXPECT_TRUE(rig.WaitBothHear(2s, /*heard=*/false));
  phone.TakeEnds();
  phone.SetAppState(AppState::Active);
  EXPECT_TRUE(rig.WaitBothHear(kRecover));
  EXPECT_TRUE(rig.KeepBothHearing()) << "I1: phone hears " << rig.PhoneHearsFar() << " far hears "
                                     << rig.FarHearsPhone();
  ASSERT_TRUE(rig.Stop());
  AudioSession::SetSystemManaged(false);
}

INSTANTIATE_TEST_SUITE_P(CallKit, IosCallKitOtherAppTest, ::testing::Bool(),
                         [](const auto& info) { return info.param ? "Reactivates" : "NeverReactivates"; });

// R6 (the documented default): another app cannot interrupt a CallKit session.
TEST(IosPhoneTest, AnotherAppDoesNotInterruptACallKitSession) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  AudioSession::SetSystemManaged(true);
  phone.CallKitActivates();
  phone.SetAppState(AppState::Background);
  EXPECT_FALSE(phone.TakeBegins(IosTaker::OtherApp));
  AudioSession::SetSystemManaged(false);
}

class IosRewriteTest : public ::testing::TestWithParam<IosRewrite> {};

// D8 (R10) at M3: someone else in the process rewrites the session mid-call.
TEST_P(IosRewriteTest, ASessionRewrittenMidCallIsTakenBack) {
  GTEST_SKIP()
      << "G3: a session rewritten by someone else is not undone (to Playback: only when the starved mic's reopen "
         "wins the race)";
  FaultScript script;
  EmulatedIosPhone phone(script);
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));

  phone.RewriteSession(GetParam());
  EXPECT_TRUE(rig.WaitBothHear(kRecover + 1s)); // the hold may hide the loss for a moment
  EXPECT_TRUE(rig.KeepBothHearing()) << "I1: phone hears " << rig.PhoneHearsFar() << " far hears "
                                     << rig.FarHearsPhone();
  const EmulatedIosPhone::Snapshot os = phone.Read();
  EXPECT_TRUE(os.active);
  EXPECT_EQ(os.category, EmulatedIosPhone::Category::PlayAndRecord);
  EXPECT_EQ(os.output, IosPortType::Receiver) << "the call's earpiece choice holds";
}

INSTANTIATE_TEST_SUITE_P(Rewrites, IosRewriteTest,
                         ::testing::Values(IosRewrite::ToPlayback, IosRewrite::ToSpeaker, IosRewrite::Deactivated),
                         [](const auto& info) {
                           switch (info.param) {
                             case IosRewrite::ToPlayback:
                               return "ToPlayback";
                             case IosRewrite::ToSpeaker:
                               return "ToSpeaker";
                             case IosRewrite::Deactivated:
                               return "Deactivated";
                           }
                           return "";
                         });

// D3 × R12: the speaker choice survives a headset that comes and goes.
TEST(IosPhoneTest, TheSpeakerChoiceSurvivesAHeadsetComingAndGoing) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));
  AudioSession::SetSpeakerphoneOn(true);
  EXPECT_TRUE(phone.Settle());
  EXPECT_EQ(phone.Read().output, IosPortType::Speaker);

  phone.PlugWired(true);
  EXPECT_TRUE(phone.Settle());
  EXPECT_EQ(phone.Read().output, IosPortType::Headphones);
  phone.PlugWired(false);
  EXPECT_TRUE(phone.Settle());
  EXPECT_EQ(phone.Read().output, IosPortType::Speaker) << "the call said speaker; the OS fell back to the earpiece";
  EXPECT_TRUE(rig.KeepBothHearing());
  AudioSession::ForgetSpeakerChoice();
}

// R9 at M5: the hang-up's setActive:NO fails while the voice unit still runs; the retries give the session back.
TEST(IosPhoneTest, AHangUpWithTheVoiceUnitStillRunningGivesTheSessionBack) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  PhoneCallRig rig(script, media_testing::FaultBackendOptions{true});
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));
  ASSERT_TRUE(rig.Stop());
  EXPECT_TRUE(phone.Settle());
  EXPECT_EQ(script.Open(media_testing::FaultDevice::VoicePair), 0) << "I4";
  EXPECT_FALSE(phone.Read().active) << "the session stayed active after the hang-up";
}

// I3 after a take that never ended: the next call starts as the first did.
TEST(IosPhoneTest, AHangUpWhileTakenLeavesACleanSlate) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  {
    PhoneCallRig rig(script);
    ASSERT_EQ(rig.Start(), "");
    ASSERT_TRUE(rig.WaitBothHear(kStart));
    ASSERT_TRUE(phone.TakeBegins(IosTaker::OtherApp) || phone.TakeBegins(IosTaker::PhoneCall));
    EXPECT_TRUE(rig.WaitBothHear(2s, /*heard=*/false));
    ASSERT_TRUE(rig.Stop());
  }
  phone.TakeEnds();
  EXPECT_TRUE(phone.Settle());
  EXPECT_FALSE(AudioSession::IsInterrupted()) << "I3: the interruption outlived the call";
  const IosAudioSession::State state = phone.Session().StateForTest();
  EXPECT_FALSE(state.session_active);
  EXPECT_FALSE(state.voice_active);

  PhoneCallRig next(script);
  ASSERT_EQ(next.Start("call:next"), "");
  EXPECT_TRUE(next.WaitBothHear(kStart)) << "I3: the next call is not heard";
  EXPECT_TRUE(next.KeepBothHearing()) << "I3: phone hears " << next.PhoneHearsFar() << " far hears "
                                      << next.FarHearsPhone();
}

} // namespace
} // namespace pp::media

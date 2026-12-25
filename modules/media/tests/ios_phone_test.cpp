#include "media/AudioSession.h"
#include "media/CaptureStarvePolicy.h"
#include "media/testing/EmulatedIosPhone.h"
#include "media/testing/Expectations.h"
#include "media/testing/AudioIoRig.h"
#include "media/testing/FaultDeviceBackend.h"
#include "media/testing/PhoneCallRig.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <future>
#include <optional>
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
using media_testing::IosCallKitRoute;
using media_testing::IosEnd;
using media_testing::IosReports;
using media_testing::IosReturn;
using media_testing::IosRewrite;
using media_testing::IosRules;
using media_testing::IosTaker;
using media_testing::PhoneCallRig;
using AppState = EmulatedIosPhone::AppState;

// The gaps these cases found (projects/audio-resilience DESIGN § Findings, G1–G3) are fixed (ar3): every case is
// a gate.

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

// The incoming ring with no call: out loud over other apps' audio (ducked), and the session let go after it.
TEST(IosPhoneTest, TheRingIsOutLoudAndLetsTheSessionGo) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  AudioSession::ActivateForRing();
  const EmulatedIosPhone::Snapshot os = phone.Read();
  EXPECT_TRUE(os.active);
  EXPECT_EQ(os.category, EmulatedIosPhone::Category::Playback);
  EXPECT_EQ(os.mode, EmulatedIosPhone::Mode::Default);
  EXPECT_EQ(os.options, EmulatedIosPhone::kMixWithOthers | EmulatedIosPhone::kDuckOthers);
  AudioSession::ReleaseRing();
  EXPECT_TRUE(phone.Settle());
  EXPECT_FALSE(phone.Read().active);
  EXPECT_TRUE(media_testing::CleanSlate({.ios = &phone}));
}

// A second call rings during a call: the call's session plays it, unchanged, and the ring's end leaves it.
TEST(IosPhoneTest, ARingDuringACallLeavesTheCallsSession) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));
  const int set_active_calls = phone.Read().set_active_calls;
  AudioSession::ActivateForRing();
  AudioSession::ReleaseRing();
  EXPECT_TRUE(phone.Settle());
  const EmulatedIosPhone::Snapshot os = phone.Read();
  EXPECT_TRUE(os.active);
  EXPECT_EQ(os.category, EmulatedIosPhone::Category::PlayAndRecord);
  EXPECT_EQ(os.mode, EmulatedIosPhone::Mode::VoiceChat);
  EXPECT_EQ(os.set_active_calls, set_active_calls) << "the ring touched the call's session";
  EXPECT_TRUE(rig.KeepBothHearing()) << "phone hears " << rig.PhoneHearsFar() << " far hears " << rig.FarHearsPhone();
}

// The call is accepted while it rings: the call takes the session, and the ring's end does not take it away.
TEST(IosPhoneTest, AnAcceptWhileRingingKeepsTheCallsSession) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  AudioSession::ActivateForRing();
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  AudioSession::ReleaseRing(); // the ring stops after the accept
  EXPECT_TRUE(phone.Settle());
  ASSERT_TRUE(rig.WaitBothHear(kStart));
  EXPECT_TRUE(rig.KeepBothHearing()) << "phone hears " << rig.PhoneHearsFar() << " far hears " << rig.FarHearsPhone();
  const EmulatedIosPhone::Snapshot os = phone.Read();
  EXPECT_TRUE(os.active) << "the ring's end took the call's session";
  EXPECT_EQ(os.category, EmulatedIosPhone::Category::PlayAndRecord);
  ASSERT_TRUE(rig.Stop());
  EXPECT_TRUE(phone.Settle());
  EXPECT_TRUE(media_testing::CleanSlate({.ios = &phone}));
}

// The platform facts the call page and the capture thread read: a phone has a mic of its own, and a wanted mic with
// no device open is the call's fault there.
TEST(IosPhoneTest, APhonesMissingMicIsTheCallsFault) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  EXPECT_TRUE(AudioSession::MicNotOpenHintApplies());
  EXPECT_TRUE(AudioSession::HasOwnMic());
}

class IosQuietMicTest : public ::testing::TestWithParam<bool> {};

// A listener's mic in exact zeros past the silence window (CaptureStarvePolicy::kSilentAfterMs), after it gave a
// signal. Separate devices: a mic gone silent (G5), reopened. Voice processing gates its output (echo suppression while
// the far end talks): the unit is working, so no reopen, and the far end stays heard throughout (a reopen rebuilds the
// unit, a chop). A unit with no signal since its open is still reopened (R4: IosBackgroundTakeTest's MicSilent).
TEST_P(IosQuietMicTest, ExactZerosReopenOnlyAMicWithoutVoiceProcessing) {
  const bool voice_pair = GetParam();
  FaultScript script;
  EmulatedIosPhone phone(script);
  PhoneCallRig rig(script, media_testing::FaultBackendOptions{voice_pair});
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));
  // Past voice processing's warm-up after its open (CaptureStarvePolicy::kVoiceWarmupMs).
  std::this_thread::sleep_for(std::chrono::milliseconds(CaptureStarvePolicy::kVoiceWarmupMs));
  const media_testing::FaultDevice mic =
      voice_pair ? media_testing::FaultDevice::VoicePair : media_testing::FaultDevice::Mic;
  const uint64_t opens = script.Calls(mic, media_testing::FaultOp::Open);
  script.SetMicSignal([](int16_t* pcm, const int samples, int, uint64_t) { std::fill(pcm, pcm + samples, 0); });
  const auto quiet = std::chrono::milliseconds(CaptureStarvePolicy::kSilentAfterMs + 1500);
  if (voice_pair) {
    int missed = 0;
    for (const auto until = std::chrono::steady_clock::now() + quiet; std::chrono::steady_clock::now() < until;) {
      missed += rig.PhoneHearsFar() ? 0 : 1;
      std::this_thread::sleep_for(50ms);
    }
    EXPECT_EQ(missed, 0) << "the phone stopped hearing the far end";
    EXPECT_EQ(script.Calls(mic, media_testing::FaultOp::Open), opens) << "voice processing's zeros reopened it";
  } else {
    std::this_thread::sleep_for(quiet);
    EXPECT_GT(script.Calls(mic, media_testing::FaultOp::Open), opens) << "a mic gone silent was not reopened (G5)";
  }
  ASSERT_TRUE(rig.Stop());
}

INSTANTIATE_TEST_SUITE_P(Mics, IosQuietMicTest, ::testing::Bool(), [](const ::testing::TestParamInfo<bool>& info) {
  return info.param ? "VoicePair" : "Separate";
});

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
  EXPECT_TRUE(rig.Phone().HealthSnapshot().os_has_session) << "I2: the engine's health says the OS has the session";
  phone.TakeEnds();
  EXPECT_TRUE(rig.WaitBothHear(kRecover)) << "I1";
  EXPECT_FALSE(rig.Phone().HealthSnapshot().os_has_session);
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
  FaultScript script;
  IosRules rules;
  rules.on_return = on_return;
  rules.background_mic = mic;
  EmulatedIosPhone phone(script, rules);
  PhoneCallRig rig(script, media_testing::FaultBackendOptions{voice_pair});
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

// G6 asks the phone's permission, not the machine's: a call started in the background, its mic refused there, gets
// its mic at the return only once the phone has the permission to record.
TEST(IosPhoneTest, AMicRefusedInTheBackgroundWaitsForThePhonesPermission) {
  FaultScript script;
  IosRules rules;
  rules.background_mic = IosBackgroundMic::Fails;
  EmulatedIosPhone phone(script, rules);
  phone.SetAppState(AppState::Inactive);
  phone.SetAppState(AppState::Background);
  phone.SetRecordPermission(MicPermission::NotDetermined);
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(media_testing::WaitUntil(
      [&script] { return script.Calls(media_testing::FaultDevice::Mic, media_testing::FaultOp::Open) > 0; }, 2s));
  ASSERT_EQ(script.Open(media_testing::FaultDevice::Mic), 0) << "the mic opened in the background";
  phone.SetAppState(AppState::Inactive);
  phone.SetAppState(AppState::Active);
  EXPECT_FALSE(rig.WaitBothHear(4s)) << "reopened without the phone's permission";

  phone.SetRecordPermission(MicPermission::Granted);
  EXPECT_TRUE(rig.WaitBothHear(kRecover));
  EXPECT_TRUE(rig.KeepBothHearing()) << "I1: phone hears " << rig.PhoneHearsFar() << " far hears "
                                     << rig.FarHearsPhone();
}

// R3 at M2: the call starts in the background (answered from a notification) while another app holds the audio; the
// setActive fails, the call starts on hold, and the return to the front brings it.
TEST(IosPhoneTest, ACallStartedInTheBackgroundUnderAnotherAppComesAtTheReturn) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  phone.SetAppState(AppState::Background);
  ASSERT_TRUE(phone.TakeBegins(IosTaker::OtherApp));
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  // The call's start is asynchronous: its failed activation comes after the rig starts.
  EXPECT_TRUE(media_testing::WaitUntil([] { return AudioSession::IsInterrupted(); }, 2s))
      << "I2: the call starts on hold";
  EXPECT_TRUE(phone.Settle());
  EXPECT_FALSE(phone.Read().active);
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

// O2 × R6 at the call's start: CallKit activated the session for the call, and another app took it before the call's
// audio marked it in use. CallKit's activation is over (R7: no didActivate follows): the call does not take it as
// holding. It activates the session itself, starts interrupted while the other app has it, and is heard once the take
// ends. It used to start on the other app's session, its interruption lost: a dead mic for the whole call.
TEST(IosPhoneTest, AnotherAppTakingACallKitSessionBeforeTheCallsAudioIsNotLost) {
  FaultScript script;
  IosRules rules;
  rules.callkit_interrupted_by_other_app = true;
  rules.background_mic = IosBackgroundMic::Works;
  EmulatedIosPhone phone(script, rules);
  AudioSession::SetSystemManaged(true);
  phone.CallKitActivates();
  phone.SetAppState(AppState::Background);
  ASSERT_TRUE(phone.TakeBegins(IosTaker::OtherApp));
  ASSERT_TRUE(phone.Settle());

  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  phone.TakeEnds();
  phone.SetAppState(AppState::Active);
  EXPECT_TRUE(rig.WaitBothHear(kRecover + 2s))
      << "phone hears " << rig.PhoneHearsFar() << " far hears " << rig.FarHearsPhone();
  EXPECT_TRUE(rig.KeepBothHearing());
  ASSERT_TRUE(rig.Stop());
  phone.CallKitDeactivates();
  AudioSession::SetSystemManaged(false);
}

class IosCallKitOtherAppTest : public ::testing::TestWithParam<bool> {};

// O2 × R6 (interrupted) × R7: another app's media interrupts a CallKit session; CallKit activates it again, or never
// does (AR007: CallKit is never relied on — the engine takes the session back itself).
TEST_P(IosCallKitOtherAppTest, AnotherAppOverACallKitSession) {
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
  FaultScript script;
  EmulatedIosPhone phone(script);
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));

  phone.RewriteSession(GetParam());
  // The session is the call's again (a rewrite is seen at its notice, a deactivation by the starved mic), then the
  // call is heard: the meters still hear the moment before the rewrite, so hearing alone would pass too early.
  const auto the_calls = [&phone] {
    const EmulatedIosPhone::Snapshot os = phone.Read();
    return os.active && os.category == EmulatedIosPhone::Category::PlayAndRecord &&
           (os.options & EmulatedIosPhone::kDefaultToSpeaker) == 0 && os.output == IosPortType::Receiver;
  };
  // A rewrite is undone at its notice, before a starved mic's reopen (500 ms) would set the session again anyway.
  const bool rewrite = GetParam() != IosRewrite::Deactivated;
  EXPECT_TRUE(media_testing::WaitUntil(the_calls, rewrite ? std::chrono::milliseconds(400) : kRecover))
      << "the call's session, with its earpiece choice";
  // I1: hearing that holds begins within the budget (the meters lag a stopped mic: a short gap may show only now).
  const auto until = std::chrono::steady_clock::now() + kRecover;
  bool heard = false;
  while (!heard && std::chrono::steady_clock::now() < until) {
    heard = rig.WaitBothHear(kRecover) && rig.KeepBothHearing();
  }
  EXPECT_TRUE(heard) << "I1: phone hears " << rig.PhoneHearsFar() << " far hears " << rig.FarHearsPhone();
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
                             case IosRewrite::ToEarpiece:
                               return "ToEarpiece";
                           }
                           return "";
                         });

// A rewrite that moves a speaker call to the earpiece is taken back: the output the call chose is what is checked.
TEST(IosPhoneTest, ASpeakerCallRewrittenToTheEarpieceIsTakenBack) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));
  AudioSession::SetSpeakerphoneOn(true);
  ASSERT_TRUE(phone.Settle());
  ASSERT_EQ(phone.Read().output, IosPortType::Speaker);

  phone.RewriteSession(IosRewrite::ToEarpiece);
  EXPECT_TRUE(media_testing::WaitUntil([&phone] { return phone.Read().output == IosPortType::Speaker; },
                                       std::chrono::milliseconds(400)))
      << "the speaker the call chose";
  EXPECT_TRUE(rig.KeepBothHearing());
  AudioSession::ForgetSpeakerChoice();
}

class IosCallKitRouteTest : public ::testing::TestWithParam<IosCallKitRoute> {};

/**
 * R13: CallKit's activation came after the call had activated the session itself (its didActivate later than the
 * wait), and put the call on the earpiece although Speaker was chosen. The call is on Speaker again by the
 * reconciliation, and a tap takes at once, also when iOS still counts the earlier speaker override as set.
 */
void LateCallKitActivationOnASpeakerCall(const IosCallKitRoute route, const bool tap) {
  FaultScript script;
  IosRules rules;
  rules.callkit_route = route;
  IosAudioSession::Options options;
  options.system_activation_wait = std::chrono::milliseconds(200);
  EmulatedIosPhone phone(script, rules, options);
  AudioSession::SetSystemManaged(true);
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));
  AudioSession::SetSpeakerphoneOn(true);
  ASSERT_TRUE(phone.Settle());
  ASSERT_EQ(phone.Read().output, IosPortType::Speaker);

  phone.CallKitActivates();
  if (tap) {
    ASSERT_TRUE(phone.Settle());
    AudioSession::SetSpeakerphoneOn(true); // the button reads "not switched"; the person taps it
    EXPECT_TRUE(phone.Settle());
    EXPECT_EQ(phone.Read().output, IosPortType::Speaker) << "the Speaker tap did not take";
  } else {
    EXPECT_TRUE(media_testing::WaitUntil([&phone] { return phone.Read().output == IosPortType::Speaker; }, kRecover))
        << "the speaker the call chose";
  }
  ASSERT_TRUE(phone.Settle()); // the screen reads what the audio owner published after the route came back
  EXPECT_EQ(AudioSession::CurrentOutput(), AudioSession::AudioOutput::Speaker);
  EXPECT_TRUE(rig.KeepBothHearing());
  ASSERT_TRUE(rig.Stop());
  AudioSession::ForgetSpeakerChoice();
  AudioSession::SetSystemManaged(false);
  phone.CallKitDeactivates();
}

TEST_P(IosCallKitRouteTest, ALateCallKitActivationIsTakenBackToTheSpeaker) {
  LateCallKitActivationOnASpeakerCall(GetParam(), /*tap=*/false);
}

TEST_P(IosCallKitRouteTest, ASpeakerTapAfterALateCallKitActivationTakes) {
  LateCallKitActivationOnASpeakerCall(GetParam(), /*tap=*/true);
}

INSTANTIATE_TEST_SUITE_P(CallKit, IosCallKitRouteTest,
                         ::testing::Values(IosCallKitRoute::ToEarpiece, IosCallKitRoute::ToEarpieceOverrideKept),
                         [](const auto& info) {
                           return info.param == IosCallKitRoute::ToEarpiece ? "OverrideGone" : "OverrideKept";
                         });

/** How a first call began and ended, and how the next one begins, for the Speaker tap in the next. */
enum class FirstCall { App, CallKitReleasedOnTime, CallKitReleasedLate };
enum class NextCall { App, AppWithRingback, CallKit };

std::string TwoCallsName(const FirstCall first, const NextCall next) {
  constexpr std::array<const char*, 3> kFirst = {"App", "CallKitReleasedOnTime", "CallKitReleasedLate"};
  constexpr std::array<const char*, 3> kNext = {"App", "AppWithRingback", "CallKit"};
  return std::string(kFirst.at(static_cast<size_t>(first))) + "_Then" + kNext.at(static_cast<size_t>(next));
}

class IosSpeakerAfterACallTest : public ::testing::TestWithParam<std::tuple<FirstCall, NextCall>> {};

// A call on the speaker, then another call: nothing the first left (its speaker choice, CallKit's activation, its
// release) keeps the next one's Speaker tap from taking.
TEST_P(IosSpeakerAfterACallTest, TheNextCallsSpeakerTapTakes) {
  const auto [first, next] = GetParam();
  FaultScript script;
  EmulatedIosPhone phone(script);
  {
    const bool callkit = first != FirstCall::App;
    if (callkit) {
      AudioSession::SetSystemManaged(true);
      phone.CallKitActivates();
    }
    PhoneCallRig rig(script);
    ASSERT_EQ(rig.Start("call:first"), "");
    ASSERT_TRUE(rig.WaitBothHear(kStart));
    AudioSession::SetSpeakerphoneOn(true);
    ASSERT_TRUE(phone.Settle());
    ASSERT_EQ(phone.Read().output, IosPortType::Speaker);
    ASSERT_TRUE(rig.Stop());
    AudioSession::ForgetSpeakerChoice(); // no call on screen
    if (callkit) {
      AudioSession::SetSystemManaged(false); // the call left the system's screen
    }
    if (first == FirstCall::CallKitReleasedOnTime) {
      phone.CallKitDeactivates();
    }
    EXPECT_TRUE(phone.Settle());
  }
  std::optional<AudioSession::VoipHold> ringback;
  if (next == NextCall::CallKit) {
    AudioSession::SetSystemManaged(true);
  } else if (next == NextCall::AppWithRingback) {
    ringback.emplace(AudioSession::VoipHold::Take("ringback"));
  }
  if (first == FirstCall::CallKitReleasedLate) {
    phone.CallKitDeactivates();
  }
  if (next == NextCall::CallKit) {
    phone.CallKitActivates();
  }
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start("call:next"), "");
  ringback.reset();
  ASSERT_TRUE(rig.WaitBothHear(kStart));
  EXPECT_TRUE(phone.Settle());
  EXPECT_EQ(phone.Read().output, IosPortType::Receiver) << "the next call starts on the earpiece";

  AudioSession::SetSpeakerphoneOn(true);
  EXPECT_TRUE(phone.Settle());
  EXPECT_EQ(phone.Read().output, IosPortType::Speaker) << "the Speaker tap did not take";
  EXPECT_EQ(AudioSession::CurrentOutput(), AudioSession::AudioOutput::Speaker);
  ASSERT_TRUE(rig.Stop());
  AudioSession::ForgetSpeakerChoice();
  if (next == NextCall::CallKit) {
    AudioSession::SetSystemManaged(false);
    phone.CallKitDeactivates();
  }
}

INSTANTIATE_TEST_SUITE_P(
    TwoCalls, IosSpeakerAfterACallTest,
    ::testing::Combine(::testing::Values(FirstCall::App, FirstCall::CallKitReleasedOnTime,
                                         FirstCall::CallKitReleasedLate),
                       ::testing::Values(NextCall::App, NextCall::AppWithRingback, NextCall::CallKit)),
    [](const auto& info) { return TwoCallsName(std::get<0>(info.param), std::get<1>(info.param)); });

// AR014: a mode or a Bluetooth bit the OS reports its own way is not what the call needs of the session, so it is not
// repaired. It was, every 30 s at the backoff's cap: each repair set the category again under the running call (a
// glitch, and the bars went weak).
void ExpectNotFought(const IosReports reports) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));
  ASSERT_TRUE(phone.Settle());
  const int sets = phone.Read().set_category_calls;

  phone.SetReports(reports);
  std::this_thread::sleep_for(3500ms); // three reconcile ticks at least; a repair would come at the first
  EXPECT_EQ(phone.Read().set_category_calls, sets) << "the session was set again under the call";
  EXPECT_TRUE(rig.KeepBothHearing());
}

TEST(IosPhoneTest, AModeTheOsReportsItsOwnWayIsNotFought) {
  ExpectNotFought(IosReports{.mode_other = true});
}

TEST(IosPhoneTest, ABluetoothBitTheOsReportsItsOwnWayIsNotFought) {
  ExpectNotFought(IosReports{.options_cleared = EmulatedIosPhone::kAllowBluetoothHfp});
}

// AR014's limit: a mismatch three repairs did not change is the OS's own state, left alone (and still told); a
// rewrite after that is a change, repaired at once.
TEST(IosPhoneTest, AStateTheOsKeepsIsLeftAfterThreeRepairsAndARewriteIsStillTakenBack) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));
  ASSERT_TRUE(phone.Settle());
  const int sets = phone.Read().set_category_calls;

  // The earpiece call's session keeps reading "default to speaker", whatever a repair sets.
  phone.SetReports(IosReports{.options_added = EmulatedIosPhone::kDefaultToSpeaker});
  // Repairs at its first sighting, 1 s and 3 s later; left at the next (7 s), and nothing after.
  std::this_thread::sleep_for(10s);
  EXPECT_EQ(phone.Read().set_category_calls - sets, 3) << "three repairs, then left alone";
  EXPECT_TRUE(rig.KeepBothHearing());

  phone.RewriteSession(IosRewrite::ToPlayback);
  EXPECT_TRUE(media_testing::WaitUntil(
      [&phone] { return phone.Read().category == EmulatedIosPhone::Category::PlayAndRecord; }, kRecover))
      << "a rewrite after the limit is still taken back";
  const auto until = std::chrono::steady_clock::now() + kRecover;
  bool heard = false;
  while (!heard && std::chrono::steady_clock::now() < until) {
    heard = rig.WaitBothHear(kRecover) && rig.KeepBothHearing();
  }
  EXPECT_TRUE(heard) << "I1: phone hears " << rig.PhoneHearsFar() << " far hears " << rig.FarHearsPhone();
}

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

// A quick redial: the next call's ringback holds the session before the ended call's engine has retired. The engine
// lets go of its own hold only (VoipHold): the ringback keeps the session, and a Speaker tap during it takes. The
// engine's release used to end the session under the ringback (silent), and the tap was then only stored.
TEST(IosPhoneTest, AnEndedCallsLateReleaseLeavesTheRingbackTheSessionAndTheSpeakerTap) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));
  AudioSession::VoipHold ringback = AudioSession::VoipHold::Take("ringback");
  ASSERT_TRUE(rig.Stop());
  EXPECT_TRUE(phone.Settle());
  EXPECT_TRUE(phone.Read().active) << "the ended call's release ended the ringback's session";
  EXPECT_EQ(phone.Read().output, IosPortType::Receiver);
  EXPECT_EQ(AudioSession::CurrentOutput(), AudioSession::AudioOutput::Earpiece);

  AudioSession::SetSpeakerphoneOn(true);
  EXPECT_TRUE(phone.Settle());
  EXPECT_EQ(phone.Read().output, IosPortType::Speaker) << "a Speaker tap during the ringback did not take";
  EXPECT_TRUE(AudioSession::IsSpeakerphoneOn());
  EXPECT_EQ(AudioSession::CurrentOutput(), AudioSession::AudioOutput::Speaker) << "the choice, and the OS's output";

  AudioSession::ForgetSpeakerChoice();
  ringback.Release();
  EXPECT_TRUE(phone.Settle());
  EXPECT_FALSE(phone.Read().active);
  EXPECT_EQ(AudioSession::CurrentOutput(), AudioSession::AudioOutput::Unknown) << "nobody holds the live session";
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
  EXPECT_TRUE(media_testing::CleanSlate({.ios = &phone}));

  PhoneCallRig next(script);
  ASSERT_EQ(next.Start("call:next"), "");
  EXPECT_TRUE(next.WaitBothHear(kStart)) << "I3: the next call is not heard";
  EXPECT_TRUE(next.KeepBothHearing()) << "I3: phone hears " << next.PhoneHearsFar() << " far hears "
                                      << next.FarHearsPhone();
}

// The retired session's skipped Deactivate on iOS: the redial activates before the ended call's cleanup, which then
// skips its Deactivate (the one that clears the interruption flag). Siri sends no "ended": the retry chain, running
// while a call has the session, brings the redial back.
TEST(IosPhoneTest, ARedialBeforeTheEndedCallsCleanupIsNotLeftOnHold) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start("first"), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));
  ASSERT_TRUE(phone.TakeBegins(IosTaker::Assistant));
  ASSERT_TRUE(media_testing::WaitUntil([] { return AudioSession::IsInterrupted(); }, 2s));

  rig.Phone().Stop();                 // hang up: the cleanup runs on its own thread
  ASSERT_EQ(rig.Start("redial"), ""); // activates at once, before that cleanup's Deactivate
  phone.TakeEnds();
  EXPECT_TRUE(media_testing::WaitUntil([] { return !AudioSession::IsInterrupted(); }, kRecover))
      << "the redial left on hold";
  // I1: hearing that holds begins within the budget (the meters still show the first call's hearing for a moment).
  const auto until = std::chrono::steady_clock::now() + kRecover;
  bool heard = false;
  while (!heard && std::chrono::steady_clock::now() < until) {
    heard = rig.WaitBothHear(kRecover) && rig.KeepBothHearing();
  }
  EXPECT_TRUE(heard) << "I1: phone hears " << rig.PhoneHearsFar() << " far hears " << rig.FarHearsPhone();
  EXPECT_TRUE(phone.Read().active) << "the ended call's cleanup took the redial's session";
  ASSERT_TRUE(rig.Stop());
}

// The voice-processing open's generation bump: each voice-processing open activates the session again; an interruption
// whose "began" step is still queued must not be dropped as another session's by such a reopen within the call.
TEST(IosPhoneTest, AReopenDoesNotDropAnInterruptionStillQueued) {
  AudioSession::ClearInterruption();
  FaultScript script;
  EmulatedIosPhone phone(script);
  IosAudioSession& session = phone.Session();
  audio_owner::SessionShape live;
  live.active = true;
  live.category = audio_owner::SessionCategory::PlayAndRecord;
  live.mode = audio_owner::SessionMode::VoiceChat;
  {
    const AudioOwner::Lane call;
    call.RunAndWait([&session, live] {
      (void)session.SetSessionCategory(live); // the call
      (void)session.ActivateSession(live);
    });
  }
  std::promise<void> release;
  std::shared_future<void> released = release.get_future().share();
  const AudioOwner::Lane lane;                // the owner's thread, where the session's steps and its "began" step run
  lane.Post([released] { released.wait(); }); // busy for a moment
  // A voice-processing open, as the unit is built: queued before the "began" step, it runs between the notice (which
  // read the session's generation) and that step.
  lane.Post([&session, live] {
    (void)session.SetSessionCategory(live);
    (void)session.ActivateSession(live);
  });
  session.OnInterruptionBegan(std::nullopt); // its "began" step waits behind both
  release.set_value();
  EXPECT_TRUE(phone.Settle());
  EXPECT_TRUE(AudioSession::IsInterrupted()) << "the interruption was dropped as another session's";
  lane.RunAndWait([&session] { session.DeactivateSession(); });
  EXPECT_TRUE(phone.Settle());
}

} // namespace
} // namespace pp::media

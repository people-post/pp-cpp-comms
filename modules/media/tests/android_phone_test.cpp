#include "media/AudioSession.h"
#include "media/HearingMeter.h"
#include "media/testing/AudioIoRig.h"
#include "media/testing/EmulatedAndroidPhone.h"
#include "media/testing/FaultDeviceBackend.h"
#include "media/testing/PhoneCallRig.h"

#include <gtest/gtest.h>

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <tuple>

namespace pp::media {
namespace {

// audio-resilience B4 on Android: AndroidAudioSession, the logic the Android backend runs, on an emulated phone (the
// host and AudioManager, A1–A9), under AudioIo alone (AudioIoRig); a call with a far end checks the whole path once.
// Gaps this found (DESIGN § Findings, G4–G7) were skipped by name until ar3 fixed them; G10's cases are below.

using namespace std::chrono_literals;
using media_testing::AndroidBackgroundMic;
using media_testing::AndroidFocusAnswer;
using media_testing::AndroidGain;
using media_testing::AndroidRules;
using media_testing::AndroidTaker;
using media_testing::AudioIoRig;
using media_testing::EmulatedAndroidPhone;
using media_testing::FaultScript;
using media_testing::HoldsFor;
using media_testing::PhoneCallRig;
using media_testing::StreamDeath;
using media_testing::WaitUntil;
using Mode = EmulatedAndroidPhone::Mode;
using Output = EmulatedAndroidPhone::Output;
using AppState = EmulatedAndroidPhone::AppState;

/** I1's budget, from the moment the disruption is over. */
constexpr auto kRecover = 3s;

/**
 * After a disruption: the hearing check holds what it heard for HearingMeter::kHoldMs, so wait that out, then until
 * both directions work (within the rest of I1's budget), and keep working for longer than the hold.
 */
bool Recovers(AudioIoRig& rig) {
  std::this_thread::sleep_for(std::chrono::milliseconds(HearingMeter::kHoldMs + 100));
  return WaitUntil([&] { return rig.BothWork(); }, kRecover) && HoldsFor([&] { return rig.BothWork(); });
}

/** The rig's session, as the engine's: a speaker tap runs on the io thread around the mic (else at once). */
void TapSpeaker(AudioIoRig& rig, const bool on) {
  std::function<void()> apply = [on] { AudioSession::SetSpeakerphoneOn(on); };
  if (!rig.Io().RequestRouteChange(apply)) {
    apply();
  }
}

std::string Why(const AudioIoRig& rig, const FaultScript& script) {
  return "mic " + std::to_string(rig.Client().MicHz()) + " played " + std::to_string(script.Played().tone_hz) +
         " interrupted " + std::to_string(AudioSession::IsInterrupted());
}

TEST(AndroidPhoneTest, ACallTakesTheModeTheFocusAndTheEarpieceAndGivesThemBack) {
  FaultScript script;
  EmulatedAndroidPhone phone(script);
  {
    AudioIoRig rig(script);
    rig.Start();
    ASSERT_TRUE(WaitUntil([&] { return rig.BothWork(); })) << Why(rig, script);
    EXPECT_TRUE(HoldsFor([&] { return rig.BothWork(); }));
    const EmulatedAndroidPhone::Snapshot os = phone.Read();
    EXPECT_EQ(os.mode, Mode::InCommunication);
    EXPECT_TRUE(os.focus);
    EXPECT_EQ(os.output, Output::Earpiece);
    EXPECT_TRUE(os.communications_hints) << "the communications role and preset 7 for the mic";
    rig.Stop();
  }
  const EmulatedAndroidPhone::Snapshot os = phone.Read();
  EXPECT_EQ(os.mode, Mode::Normal);
  EXPECT_FALSE(os.focus);
  EXPECT_FALSE(os.speaker_asked);
}

TEST(AndroidPhoneTest, ATabletStartsOnTheSpeaker) {
  FaultScript script;
  AndroidRules rules;
  rules.earpiece = false;
  EmulatedAndroidPhone phone(script, rules);
  AudioIoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.BothWork(); })) << Why(rig, script);
  EXPECT_EQ(phone.Read().output, Output::Speaker);
  EXPECT_FALSE(phone.Read().communications_hints) << "media role on a speaker-only phone";
}

// A speaker-only device's host keeps the normal mode for the call (with the media role): the reconciliation reads it
// back and finds nothing to mend, nor anything to tell.
TEST(AndroidPhoneTest, ATabletsNormalModeIsTheCallsOwn) {
  FaultScript script;
  AndroidRules rules;
  rules.earpiece = false;
  EmulatedAndroidPhone phone(script, rules);
  AudioIoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.BothWork(); })) << Why(rig, script);
  ASSERT_EQ(phone.Read().mode, Mode::Normal);
  EXPECT_TRUE(phone.Settle());
  const int mode_sets = phone.Read().mode_sets;
  std::this_thread::sleep_for(2500ms); // past two reconcile ticks
  EXPECT_EQ(phone.Read().mode_sets, mode_sets) << "the call's own mode was set again";
  EXPECT_FALSE(AudioSession::ReadReconcileReport().has_value());
}

// The platform facts the call page and the capture thread read: a phone has a mic of its own, and a wanted mic with
// no device open is the call's fault there.
TEST(AndroidPhoneTest, APhonesMissingMicIsTheCallsFault) {
  FaultScript script;
  EmulatedAndroidPhone phone(script);
  EXPECT_TRUE(AudioSession::MicNotOpenHintApplies());
  EXPECT_TRUE(AudioSession::HasOwnMic());
}

// A1 and a phone call: the focus taken for a while; the gain brings the call back.
class AndroidTakeTest : public ::testing::TestWithParam<AndroidTaker> {};

TEST_P(AndroidTakeTest, AFocusTakenForAWhileComesBack) {
  FaultScript script;
  EmulatedAndroidPhone phone(script);
  AudioIoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.BothWork(); })) << Why(rig, script);

  ASSERT_TRUE(phone.TakeBegins(GetParam()));
  EXPECT_TRUE(phone.Settle());
  EXPECT_TRUE(AudioSession::IsInterrupted()) << "I2: the engine knows the OS has the audio";
  EXPECT_TRUE(WaitUntil([&] { return !rig.MicHeard(); })) << "the call sends silence while the OS has the audio";

  phone.TakeEnds();
  EXPECT_TRUE(Recovers(rig)) << "I1: " << Why(rig, script);
  EXPECT_FALSE(AudioSession::IsInterrupted());
  const EmulatedAndroidPhone::Snapshot os = phone.Read();
  EXPECT_EQ(os.mode, Mode::InCommunication) << "the call's mode put back";
  EXPECT_TRUE(os.focus);
}

INSTANTIATE_TEST_SUITE_P(Takers, AndroidTakeTest, ::testing::Values(AndroidTaker::OtherApp, AndroidTaker::PhoneCall),
                         [](const auto& info) {
                           return info.param == AndroidTaker::OtherApp ? std::string("OtherApp")
                                                                       : std::string("PhoneCall");
                         });

// A1 "never comes": a transient loss with no gain after it.
TEST(AndroidPhoneTest, ATransientLossWithNoGainComesBackWhenTheUserIsBack) {
  FaultScript script;
  AndroidRules rules;
  rules.gain = AndroidGain::Never;
  EmulatedAndroidPhone phone(script, rules);
  AudioIoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.BothWork(); })) << Why(rig, script);

  ASSERT_TRUE(phone.TakeBegins(AndroidTaker::OtherApp));
  EXPECT_TRUE(phone.Settle());
  EXPECT_TRUE(WaitUntil([&] { return !rig.MicHeard(); }));
  phone.TakeEnds();
  phone.SetAppState(AppState::Background);
  phone.SetAppState(AppState::Foreground);
  EXPECT_TRUE(Recovers(rig)) << "I1: " << Why(rig, script);
}

// A2: a loss for good; the user coming back to the app asks for the focus again.
TEST(AndroidPhoneTest, AFocusLostForGoodIsAskedForAgainWhenTheUserIsBack) {
  FaultScript script;
  EmulatedAndroidPhone phone(script);
  AudioIoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.BothWork(); })) << Why(rig, script);

  phone.SetAppState(AppState::Background);
  ASSERT_TRUE(phone.TakeBegins(AndroidTaker::OtherAppForGood));
  EXPECT_TRUE(phone.Settle());
  EXPECT_TRUE(AudioSession::IsInterrupted());
  EXPECT_TRUE(WaitUntil([&] { return !rig.MicHeard(); }));
  const int requests = phone.Read().focus_requests;

  phone.SetAppState(AppState::Foreground);
  EXPECT_TRUE(Recovers(rig)) << "I1: " << Why(rig, script);
  EXPECT_GT(phone.Read().focus_requests, requests);
  EXPECT_TRUE(phone.Read().focus);
}

// A3: the focus request granted later, or refused: the call's audio does not wait for it.
class AndroidFocusAnswerTest : public ::testing::TestWithParam<AndroidFocusAnswer> {};

TEST_P(AndroidFocusAnswerTest, TheCallsAudioDoesNotWaitForTheFocus) {
  FaultScript script;
  AndroidRules rules;
  rules.focus = GetParam();
  EmulatedAndroidPhone phone(script, rules);
  AudioIoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.BothWork(); })) << Why(rig, script);
  EXPECT_TRUE(HoldsFor([&] { return rig.BothWork(); }));
  EXPECT_FALSE(AudioSession::IsInterrupted());
  EXPECT_EQ(phone.Read().focus, GetParam() != AndroidFocusAnswer::Refused);
}

INSTANTIATE_TEST_SUITE_P(Answers, AndroidFocusAnswerTest,
                         ::testing::Values(AndroidFocusAnswer::Granted, AndroidFocusAnswer::Delayed,
                                           AndroidFocusAnswer::Refused),
                         [](const auto& info) {
                           switch (info.param) {
                             case AndroidFocusAnswer::Granted:
                               return "Granted";
                             case AndroidFocusAnswer::Delayed:
                               return "Delayed";
                             case AndroidFocusAnswer::Refused:
                               return "Refused";
                           }
                           return "";
                         });

const char* DeathWord(const std::optional<StreamDeath> death) {
  if (!death) {
    return "Survives";
  }
  switch (*death) {
    case StreamDeath::Nothing:
      return "GivesNothing";
    case StreamDeath::Error:
      return "Errors";
    case StreamDeath::Zeros:
      return "GivesZeros";
    case StreamDeath::NearSilence:
      return "GivesNearSilence";
  }
  return "";
}

// A4: a headset comes and goes mid-call; the recording stream open then survives, errors, gives nothing or zeros.
class AndroidRouteTest : public ::testing::TestWithParam<std::optional<StreamDeath>> {};

TEST_P(AndroidRouteTest, AHeadsetComingAndGoingKeepsTheMic) {
  FaultScript script;
  AndroidRules rules;
  rules.route_change_kills = GetParam();
  EmulatedAndroidPhone phone(script, rules);
  AudioIoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.BothWork(); })) << Why(rig, script);

  phone.PlugWired(true);
  EXPECT_EQ(phone.Read().output, Output::Wired);
  EXPECT_TRUE(Recovers(rig)) << "I1 (plugged): " << Why(rig, script);
  phone.PlugWired(false);
  EXPECT_TRUE(Recovers(rig)) << "I1 (unplugged): " << Why(rig, script);
}

INSTANTIATE_TEST_SUITE_P(Deaths, AndroidRouteTest,
                         ::testing::Values(std::nullopt, StreamDeath::Nothing, StreamDeath::Error, StreamDeath::Zeros),
                         [](const auto& info) { return std::string(DeathWord(info.param)); });

// A7 / A8: the speaker tapped on and off (and the same route pushed again): the mic closes before each route change
// and is reopened after, whatever the change does to an open stream.
TEST(AndroidPhoneTest, SpeakerTapsKeepTheMic) {
  FaultScript script;
  EmulatedAndroidPhone phone(script);
  AudioIoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.BothWork(); })) << Why(rig, script);

  for (const bool on : {true, true, false}) {
    TapSpeaker(rig, on);
    EXPECT_TRUE(WaitUntil([&] { return rig.Io().RouteChangeState() == IMediaView::AudioRouteChange::None; }));
    EXPECT_TRUE(Recovers(rig)) << "speaker " << on << ": " << Why(rig, script);
    EXPECT_EQ(phone.Read().output, on ? Output::Speaker : Output::Earpiece);
  }
}

// A6 (with A8): another app sets the mode to normal mid-call; the open stream gives zeros.
TEST(AndroidPhoneTest, AModeResetByAnotherAppIsRecoveredFrom) {
  FaultScript script;
  EmulatedAndroidPhone phone(script);
  AudioIoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.BothWork(); })) << Why(rig, script);

  phone.OtherSetsModeNormal();
  EXPECT_TRUE(Recovers(rig)) << "I1: " << Why(rig, script);
  EXPECT_EQ(phone.Read().mode, Mode::InCommunication) << "the call's mode put back";
}

// A6 with the mic surviving it: only the reconciliation's read-back sees the mode reset, and sets it again (G7).
TEST(AndroidPhoneTest, AModeResetThatLeavesTheMicWorkingIsSetAgain) {
  FaultScript script;
  AndroidRules rules;
  rules.mode_change_kills = std::nullopt;
  EmulatedAndroidPhone phone(script, rules);
  AudioIoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.BothWork(); })) << Why(rig, script);

  phone.OtherSetsModeNormal();
  EXPECT_TRUE(WaitUntil([&] { return phone.Read().mode == Mode::InCommunication; }, 3s)) << "the call's mode set again";
  EXPECT_TRUE(HoldsFor([&] { return rig.BothWork(); }));
}

// The route read-back: a speaker the call chose and the OS dropped (another app cleared the communication device) is
// pushed again by the reconciliation, around the devices (the mic closed first: the push kills an open stream).
TEST(AndroidPhoneTest, ASpeakerTheOsDroppedIsPushedAgain) {
  FaultScript script;
  EmulatedAndroidPhone phone(script);
  AudioIoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.BothWork(); })) << Why(rig, script);
  TapSpeaker(rig, true);
  ASSERT_TRUE(WaitUntil([&] { return phone.Read().output == Output::Speaker; }));

  phone.OtherClearsRoute();
  ASSERT_EQ(phone.Read().output, Output::Earpiece);
  EXPECT_TRUE(WaitUntil([&] { return phone.Read().output == Output::Speaker; }, 3s)) << "the call's speaker again";
  EXPECT_TRUE(Recovers(rig)) << "I1: " << Why(rig, script);
}

// A headset is the person's or the OS's choice: the reconciliation never pushes the speaker over it.
TEST(AndroidPhoneTest, AHeadsetIsNotFought) {
  FaultScript script;
  EmulatedAndroidPhone phone(script);
  AudioIoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.BothWork(); })) << Why(rig, script);
  TapSpeaker(rig, true);
  ASSERT_TRUE(WaitUntil([&] { return phone.Read().output == Output::Speaker; }));

  phone.ConnectBluetooth(true);
  phone.OtherClearsRoute(); // the headset takes the call
  ASSERT_EQ(phone.Read().output, Output::Bluetooth);
  EXPECT_TRUE(phone.Settle());
  const int pushes = phone.Read().route_pushes;
  std::this_thread::sleep_for(2500ms); // past two reconcile ticks
  EXPECT_EQ(phone.Read().route_pushes, pushes) << "a route push over the headset";
  EXPECT_EQ(phone.Read().output, Output::Bluetooth);
  // The call screen sees both: the Speaker choice, and the headset the OS plays it on (the reconciliation's read).
  EXPECT_TRUE(AudioSession::IsSpeakerphoneOn());
  EXPECT_EQ(AudioSession::CurrentOutput(), AudioSession::AudioOutput::Bluetooth);
}

// G10: a call that never got the focus (refused) is told of a phone call by the read-back of the mode alone, and
// comes back after it.
TEST(AndroidPhoneTest, APhoneCallIsToldToACallWithoutTheFocus) {
  FaultScript script;
  AndroidRules rules;
  rules.focus = AndroidFocusAnswer::Refused;
  EmulatedAndroidPhone phone(script, rules);
  AudioIoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.BothWork(); })) << Why(rig, script);
  ASSERT_FALSE(phone.Read().focus);

  ASSERT_TRUE(phone.TakeBegins(AndroidTaker::PhoneCall));
  EXPECT_TRUE(WaitUntil([] { return AudioSession::IsInterrupted(); }, 2s)) << "I2: on hold while the phone call is on";
  phone.TakeEnds();
  EXPECT_TRUE(Recovers(rig)) << "I1: " << Why(rig, script);
  EXPECT_FALSE(AudioSession::IsInterrupted());
  EXPECT_EQ(phone.Read().mode, Mode::InCommunication) << "the call's mode put back";
}

// A host that cannot read the phone's audio back: the call mends on the OS's notices alone, as before (a transient
// loss with no gain waits for the user to come back).
TEST(AndroidPhoneTest, WithoutTheReadBackTheUserComingBackStillMends) {
  FaultScript script;
  AndroidRules rules;
  rules.gain = AndroidGain::Never;
  rules.host_reads_audio_state = false;
  EmulatedAndroidPhone phone(script, rules);
  AudioIoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.BothWork(); })) << Why(rig, script);

  ASSERT_TRUE(phone.TakeBegins(AndroidTaker::OtherApp));
  EXPECT_TRUE(phone.Settle());
  phone.TakeEnds();
  std::this_thread::sleep_for(2s);
  EXPECT_TRUE(AudioSession::IsInterrupted()) << "nothing tells the call the take is over";
  phone.SetAppState(AppState::Background);
  phone.SetAppState(AppState::Foreground);
  EXPECT_TRUE(Recovers(rig)) << "I1: " << Why(rig, script);
}

// I2: a focus the phone does not give back, with nothing else playing, is told in the session's report once its
// repairs are spent (the call stays on hold, still asking); the report goes with the call's audio.
TEST(AndroidPhoneTest, AFocusNotGivenBackIsTold) {
  FaultScript script;
  AndroidRules rules;
  rules.gain = AndroidGain::Never;
  rules.refocus = AndroidFocusAnswer::Refused;
  EmulatedAndroidPhone phone(script, rules);
  AudioIoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.BothWork(); })) << Why(rig, script);

  ASSERT_TRUE(phone.TakeBegins(AndroidTaker::OtherApp));
  EXPECT_TRUE(phone.Settle());
  phone.TakeEnds();
  const auto told = [] {
    const std::optional<AudioSession::ReconcileReport> report = AudioSession::ReadReconcileReport();
    return report && report->device == "focus";
  };
  EXPECT_FALSE(told()) << "not before the repairs are spent";
  EXPECT_TRUE(WaitUntil(told, 6s)) << "three repairs (1 s, then 2 s apart) and still lost";
  EXPECT_TRUE(AudioSession::IsInterrupted()) << "the call stays on hold";
  rig.Stop();
  EXPECT_FALSE(AudioSession::ReadReconcileReport().has_value()) << "the call's audio ended";
}

// A9: the call goes to the background and back, with and without the microphone foreground service.
class AndroidBackgroundTest : public ::testing::TestWithParam<std::tuple<bool, AndroidBackgroundMic>> {};

TEST_P(AndroidBackgroundTest, TheMicInTheBackgroundAndAtTheReturn) {
  const auto [service, mic] = GetParam();
  FaultScript script;
  AndroidRules rules;
  rules.mic_foreground_service = service;
  rules.background_mic = mic;
  EmulatedAndroidPhone phone(script, rules);
  AudioIoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.BothWork(); })) << Why(rig, script);

  phone.SetAppState(AppState::Background);
  if (service) {
    EXPECT_TRUE(HoldsFor([&] { return rig.BothWork(); })) << "the service keeps the mic: " << Why(rig, script);
  } else {
    EXPECT_TRUE(WaitUntil([&] { return !rig.MicHeard(); })) << "no service: the mic gives nothing usable";
    EXPECT_TRUE(rig.SpeakerPlays()) << "playback goes on in the background";
  }
  phone.SetAppState(AppState::Foreground);
  EXPECT_TRUE(Recovers(rig)) << "I1: " << Why(rig, script);
}

INSTANTIATE_TEST_SUITE_P(Services, AndroidBackgroundTest,
                         ::testing::Combine(::testing::Bool(), ::testing::Values(AndroidBackgroundMic::Zeros,
                                                                                 AndroidBackgroundMic::Fails)),
                         [](const auto& info) {
                           return std::string(std::get<0>(info.param) ? "Service" : "NoService") +
                                  (std::get<1>(info.param) == AndroidBackgroundMic::Zeros ? "_Zeros" : "_Fails");
                         });

// The integration check: a whole call (engine, Opus, a far end) through a phone call taking the audio and giving it
// back.
TEST(AndroidPhoneTest, ACallSurvivesAPhoneCall) {
  FaultScript script;
  EmulatedAndroidPhone phone(script);
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(3s));

  ASSERT_TRUE(phone.TakeBegins(AndroidTaker::PhoneCall));
  EXPECT_TRUE(rig.WaitBothHear(2s, /*heard=*/false)) << "a taken session still carried audio";
  phone.TakeEnds();
  EXPECT_TRUE(rig.WaitBothHear(kRecover))
      << "I1: phone hears " << rig.PhoneHearsFar() << " far hears " << rig.FarHearsPhone();
  EXPECT_TRUE(rig.KeepBothHearing()) << "I1: phone hears " << rig.PhoneHearsFar() << " far hears "
                                     << rig.FarHearsPhone();
  ASSERT_TRUE(rig.Stop());
  EXPECT_TRUE(phone.Settle());
  EXPECT_EQ(phone.Read().mode, Mode::Normal) << "the hang-up gave the mode back";
}

// The retired session's skipped Deactivate: a redial that activates before the ended call's cleanup ran makes that
// cleanup skip its Deactivate (the session is the redial's now), and Deactivate is what clears the interruption flag.
// A take that ends with no gain after it leaves the flag set; the redial's reconciliation brings it back.
TEST(AndroidPhoneTest, ARedialBeforeTheEndedCallsCleanupIsNotLeftOnHold) {
  FaultScript script;
  AndroidRules rules;
  rules.gain = AndroidGain::Never;
  EmulatedAndroidPhone phone(script, rules);
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start("first"), "");
  ASSERT_TRUE(rig.WaitBothHear(3s));
  ASSERT_TRUE(phone.TakeBegins(AndroidTaker::OtherApp));
  ASSERT_TRUE(WaitUntil([] { return AudioSession::IsInterrupted(); }, 2s));

  rig.Phone().Stop();                 // hang up: the cleanup runs on its own thread
  ASSERT_EQ(rig.Start("redial"), ""); // activates at once, before that cleanup's Deactivate
  phone.TakeEnds();
  EXPECT_TRUE(WaitUntil([] { return !AudioSession::IsInterrupted(); }, kRecover)) << "the redial left on hold";
  // I1: hearing that holds begins within the budget (the meters still show the first call's hearing for a moment).
  const auto until = std::chrono::steady_clock::now() + kRecover;
  bool heard = false;
  while (!heard && std::chrono::steady_clock::now() < until) {
    heard = rig.WaitBothHear(kRecover) && rig.KeepBothHearing();
  }
  EXPECT_TRUE(heard) << "I1: phone hears " << rig.PhoneHearsFar() << " far hears " << rig.FarHearsPhone();
  EXPECT_EQ(phone.Read().mode, Mode::InCommunication) << "the ended call's cleanup took the redial's mode";
  ASSERT_TRUE(rig.Stop());
}

} // namespace
} // namespace pp::media

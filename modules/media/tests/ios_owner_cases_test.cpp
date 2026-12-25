#include "media/AudioOwner.h"
#include "media/AudioOwnerTarget.h"
#include "media/AudioSession.h"
#include "media/HearingMeter.h"
#include "media/MediaDeviceArbiter.h"
#include "media/SessionInactiveError.h"
#include "media/testing/EmulatedIosPhone.h"
#include "media/testing/FaultDeviceBackend.h"
#include "media/testing/PhoneCallRig.h"
#include "media/testing/StandstillWatch.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <functional>
#include <future>
#include <chrono>
#include <cstdio>
#include <optional>
#include <regex>
#include <string>
#include <thread>
#include <vector>

namespace pp::media {
namespace {

// audio-resilience ao2: the audio owner's named cases on the emulated iPhone (DESIGN § The audio owner, § Findings
// G15–G18): each plays its incident under the rules it was seen with (R14–R17) and checks what the owner is to
// change. A check of a finding the owner has not fixed yet is a known red (kKnownReds): it runs and is printed, not
// asserted, until the owner fixes the finding and its line goes (ao3 fixed G18's screen reads; ao4 G15–G18); every
// other check is a gate.

using namespace std::chrono_literals;
using media_testing::EmulatedIosPhone;
using media_testing::FaultAction;
using media_testing::FaultBackendOptions;
using media_testing::FaultDevice;
using media_testing::FaultOp;
using media_testing::FaultScript;
using media_testing::IosPriorityRefusal;
using media_testing::IosReleaseBusy;
using media_testing::IosRouteMic;
using media_testing::IosRules;
using media_testing::PhoneCallRig;
using media_testing::StandstillWatch;
using Clock = std::chrono::steady_clock;
using SystemCallKind = audio_owner::SystemCallKind;

constexpr auto kStart = 3s;
/** I1's budget, from the moment the disruption is over. */
constexpr auto kRecover = 3s;
/** What the owner is to give an answer in the app once nothing refuses it: heard both ways within this. */
constexpr auto kAnswerHeard = 1s;

/** A health report is read every 20 ms; one this long is seen. */
constexpr auto kReportSeenWithin = 500ms;

/** A check of a finding not fixed yet: the test (its name, a pattern) and the check's word. */
struct KnownRed {
  const char* test;
  const char* check;
  const char* finding;
};

const std::vector<KnownRed> kKnownReds = {};

std::string CurrentTest() {
  const ::testing::TestInfo* info = ::testing::UnitTest::GetInstance()->current_test_info();
  return std::string(info->test_suite_name()) + "." + info->name();
}

/** A check: a gate, or a known red printed. */
void Check(const char* check, const bool held, const std::string& detail = {}) {
  const std::string test = CurrentTest();
  for (const KnownRed& red : kKnownReds) {
    if (std::string(check) == red.check && std::regex_search(test, std::regex(red.test))) {
      std::printf("OWNER CASE known red %s %s (%s): %s%s%s\n", test.c_str(), check, red.finding, held ? "held" : "red",
                  detail.empty() ? "" : " | ", detail.c_str());
      return;
    }
  }
  std::printf("OWNER CASE %s %s: %s%s%s\n", test.c_str(), check, held ? "held" : "red", detail.empty() ? "" : " | ",
              detail.c_str());
  EXPECT_TRUE(held) << check << (detail.empty() ? "" : " | ") << detail;
}

int64_t MsSince(const Clock::time_point from) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - from).count();
}

/** Until `done`, at most `within`; how long it took, or -1. */
template <class Done>
int64_t TimeUntil(Done done, const std::chrono::milliseconds within) {
  const auto from = Clock::now();
  while (!done()) {
    if (Clock::now() - from >= within) {
      return -1;
    }
    std::this_thread::sleep_for(10ms);
  }
  return MsSince(from);
}

/** The ring lets go after the call's activation, as on the phone in G15 (86 ms after it). */
void ReleaseRingAfterTheCallsHold() {
  TimeUntil([] { return !AudioSession::VoipHolders().empty(); }, 1000ms);
  std::this_thread::sleep_for(86ms);
  AudioSession::ReleaseRing();
}

/** The user's speaker tap, as a product makes it: through the engine. */
void TapSpeaker(MediaEngine& engine, const bool on) {
  engine.RequestAudioRouteChange([on] { AudioSession::SetSpeakerphoneOn(on); });
}

// G15 and G16, the incident: the ring has the session; the push's system call is reported and ended (about 0.1 s);
// the answer in the app 1.2 s later; iOS refuses activations for 1.5 s after the system call's end (R14), so the
// call's activation and its voice-processing unit's start are refused, and the separate devices find no mic.
TEST(IosOwnerCasesTest, AnswerInTheAppWhileThePushsSystemCallEnds) {
  IosRules rules;
  rules.priority = IosPriorityRefusal::AfterEnd;
  rules.priority_after_end = 1500ms;
  FaultScript script;
  EmulatedIosPhone phone(script, rules);
  PhoneCallRig rig(script, FaultBackendOptions{/*voice_pair=*/true});
  AudioSession::ActivateForRing();
  phone.SystemCallReported(SystemCallKind::EndsAtOnce);
  std::this_thread::sleep_for(100ms);
  phone.SystemCallEnded();
  const auto ended = Clock::now();
  std::this_thread::sleep_for(1200ms);

  const auto stood_still = StandstillWatch::Get().Total();
  const auto answer = Clock::now();
  ASSERT_EQ(rig.Start(), "");
  ReleaseRingAfterTheCallsHold();
  const bool soon = rig.WaitBothHear(std::chrono::duration_cast<std::chrono::milliseconds>(kAnswerHeard));
  // The limit is the promise to the user, so it stays; a machine that stood still in it is named.
  Check("heard_soon", soon,
        "waited " + std::to_string(MsSince(answer)) + " ms after the answer; the machine stood still for " +
            std::to_string((StandstillWatch::Get().Total() - stood_still).count()) + " ms of it");
  // The call comes back once the refusal is over, whatever the owner does (a gate today).
  const auto cause_over =
      rules.priority_after_end - std::chrono::duration_cast<std::chrono::milliseconds>(answer - ended);
  ASSERT_TRUE(rig.WaitBothHear(std::max(cause_over, 0ms) + kRecover)) << "never heard after the refusal ended";
  EXPECT_TRUE(rig.KeepBothHearing());
  // The cause (the refusal) ended: the voice pair is back by the end of the call.
  std::this_thread::sleep_for(2s);
  Check("voice_pair_back", script.Open(FaultDevice::VoicePair) > 0,
        "voice pair open=" + std::to_string(script.Open(FaultDevice::VoicePair)) +
            " mic open=" + std::to_string(script.Open(FaultDevice::Mic)));
  ASSERT_TRUE(rig.Stop());
}

// G19's direct fact (R19 Reports, DESIGN § The session taken): a start refused on an inactive session ('!pla') is the
// session taken, said at once (I2) and repaired by the owner; once the session can start again the call is heard.
TEST(IosOwnerCasesTest, AStartRefusedOnAnInactiveSessionIsTheSessionTaken) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  PhoneCallRig rig(script, FaultBackendOptions{/*voice_pair=*/true});
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));
  // The devices' next starts are refused as on an inactive session; a speaker tap reopens them.
  static const std::string kError = std::string(kSessionInactiveError) + " ('!pla')";
  const uint64_t pair =
      script.Inject({FaultDevice::VoicePair, FaultOp::Open, FaultAction::Fail, 0, {}, kError.c_str()});
  const uint64_t mic = script.Inject({FaultDevice::Mic, FaultOp::Open, FaultAction::Fail, 0, {}, kError.c_str()});
  const uint64_t opens = script.Calls(FaultDevice::VoicePair, FaultOp::Open);
  const auto tapped = Clock::now();
  TapSpeaker(rig.Phone(), true);
  const int64_t told = TimeUntil([&] { return rig.Phone().HealthSnapshot().session_taken_ms > 0; }, 2000ms);
  Check("session_taken_told", told >= 0,
        "pair opens " + std::to_string(script.Calls(FaultDevice::VoicePair, FaultOp::Open) - opens) + ", " +
            std::to_string(MsSince(tapped)) + " ms after the tap");
  script.Remove(pair);
  script.Remove(mic);
  const auto healed = Clock::now();
  ASSERT_TRUE(rig.WaitBothHear(kRecover)) << "never heard again";
  EXPECT_TRUE(rig.KeepBothHearing());
  Check("session_taken_cleared",
        TimeUntil([&] { return rig.Phone().HealthSnapshot().session_taken_ms == 0; }, 1000ms) >= 0,
        std::to_string(MsSince(healed)) + " ms after the starts work again");
  ASSERT_TRUE(rig.Stop());
}

using Port = IosAudioSessionPort;

// The system call's session (DESIGN § The session taken: nothing else reshapes the session while comms audio is
// wanted): CallKit's answer action asks the owner to shape the session ahead of the system's activation, instead of
// setting a category of its own. The ask never waits (the owner is busy here); the session gets the call's settings and
// no activation; CallKit's activation then gives the call a session already shaped for it, which its claim keeps.
TEST(IosOwnerCasesTest, TheSystemCallsSessionIsShapedAheadOfItsActivation) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  AudioSession::SetSystemManaged(true);
  ASSERT_TRUE(phone.Settle());
  const EmulatedIosPhone::Snapshot before = phone.Read();
  std::promise<void> go;
  const std::shared_future<void> gate = go.get_future().share();
  AudioOwner::Lane lane;
  lane.Post([gate] { gate.wait(); });
  const auto asked = Clock::now();
  AudioOwner::Instance().PrepareSystemCallSession();
  EXPECT_LT(MsSince(asked), 2000) << "the ask waited for the owner"; // which is held until `go`
  EXPECT_EQ(phone.Read().set_category_calls, before.set_category_calls) << "shaped before the owner's turn";
  go.set_value();
  ASSERT_TRUE(phone.Settle());
  const EmulatedIosPhone::Snapshot shaped = phone.Read();
  EXPECT_GT(shaped.set_category_calls, before.set_category_calls);
  EXPECT_EQ(shaped.category, Port::Category::PlayAndRecord);
  EXPECT_EQ(shaped.mode, Port::Mode::VoiceChat);
  EXPECT_EQ(shaped.options, static_cast<uint32_t>(Port::kAllowBluetoothHfp | Port::kAllowBluetoothA2dp));
  EXPECT_FALSE(shaped.active);
  EXPECT_EQ(shaped.set_active_calls, before.set_active_calls) << "the owner activated: the system's to do";
  // Asked again (a second answer action), nothing more is set.
  AudioOwner::Instance().PrepareSystemCallSession();
  ASSERT_TRUE(phone.Settle());
  EXPECT_EQ(phone.Read().set_category_calls, shaped.set_category_calls);

  phone.CallKitActivates();
  PhoneCallRig rig(script, FaultBackendOptions{/*voice_pair=*/true});
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));
  // The call's claim applies its settings again, as each live claim does (D8): the same settings, no change.
  const EmulatedIosPhone::Snapshot in_call = phone.Read();
  EXPECT_EQ(in_call.category, shaped.category);
  EXPECT_EQ(in_call.mode, shaped.mode);
  EXPECT_EQ(in_call.options, shaped.options);
  EXPECT_TRUE(rig.KeepBothHearing());
  ASSERT_TRUE(rig.Stop());
  phone.CallKitDeactivates();
  AudioSession::SetSystemManaged(false);
}

// Call waiting: a second system call's answer while a call is live leaves the live session as it is, the speaker
// chosen included (the live call's own settings, not a copy's).
TEST(IosOwnerCasesTest, TheSystemCallsSessionLeavesALiveCallAlone) {
  FaultScript script;
  EmulatedIosPhone phone(script);
  PhoneCallRig rig(script, FaultBackendOptions{/*voice_pair=*/true});
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));
  TapSpeaker(rig.Phone(), true);
  ASSERT_TRUE(rig.WaitBothHear(kRecover));
  // The tap's steps are posted: the live state is the one with the speaker chosen, once the session has it.
  ASSERT_GE(TimeUntil(
                [&] {
                  const EmulatedIosPhone::Snapshot now = phone.Read();
                  return now.output == IosPortType::Speaker &&
                         (now.options & IosAudioSessionPort::kDefaultToSpeaker) != 0;
                },
                kRecover),
            0);
  ASSERT_TRUE(phone.Settle());
  const EmulatedIosPhone::Snapshot live = phone.Read();
  ASSERT_TRUE(live.active);
  AudioOwner::Instance().PrepareSystemCallSession();
  ASSERT_TRUE(phone.Settle());
  const EmulatedIosPhone::Snapshot after = phone.Read();
  EXPECT_EQ(after.set_category_calls, live.set_category_calls);
  EXPECT_EQ(after.set_active_calls, live.set_active_calls);
  EXPECT_EQ(after.options, live.options);
  EXPECT_TRUE(after.active);
  EXPECT_TRUE(rig.KeepBothHearing());
  ASSERT_TRUE(rig.Stop());
}

class IosVoicePairReturnTest : public ::testing::TestWithParam<std::chrono::milliseconds> {};

// G16 under R14's variants: a system call on the system's screen while the call is answered in the app (refused,
// AfterEnd by the parameter; 0: WhileUp), ended 1 s later. Once its refusal is over, the call is on the voice pair
// again.
TEST_P(IosVoicePairReturnTest, TheVoicePairComesBackWhenItsCauseEnds) {
  IosRules rules;
  rules.priority = GetParam().count() > 0 ? IosPriorityRefusal::AfterEnd : IosPriorityRefusal::WhileUp;
  rules.priority_after_end = GetParam();
  FaultScript script;
  EmulatedIosPhone phone(script, rules);
  PhoneCallRig rig(script, FaultBackendOptions{/*voice_pair=*/true});
  phone.SystemCallReported(SystemCallKind::ShownPending);
  ASSERT_EQ(rig.Start(), "");
  std::this_thread::sleep_for(1s);
  phone.SystemCallEnded();
  ASSERT_TRUE(rig.WaitBothHear(GetParam() + kRecover)) << "never heard after the refusal ended";
  std::this_thread::sleep_for(2s);
  Check("voice_pair_back", script.Open(FaultDevice::VoicePair) > 0,
        "voice pair open=" + std::to_string(script.Open(FaultDevice::VoicePair)));
  ASSERT_TRUE(rig.Stop());
}

INSTANTIATE_TEST_SUITE_P(R14, IosVoicePairReturnTest, ::testing::Values(0ms, 500ms, 1500ms, 3000ms),
                         [](const ::testing::TestParamInfo<std::chrono::milliseconds>& info) {
                           return info.param.count() == 0 ? std::string("WhileUp")
                                                          : "After" + std::to_string(info.param.count());
                         });

const char* RouteMicName(const IosRouteMic mic) {
  switch (mic) {
    case IosRouteMic::Works:
      return "Works";
    case IosRouteMic::Zeros:
      return "Zeros";
    case IosRouteMic::NearSilence:
      return "NearSilence";
    case IosRouteMic::NoFrames:
      return "NoFrames";
  }
  return "";
}

class IosSpeakerTapSeparateTest : public ::testing::TestWithParam<IosRouteMic> {};

/** What a mic did after a route change, by state: whether the route change silenced it (R15's variant applied), how
 *  long until it was opened again, whether the engine's health said so meanwhile, and whether the far end heard the
 *  phone again after the reopen. */
struct MicAfterRoute {
  bool silenced = false;
  /** From the silencing to the mic's reopen (-1: not within the budget). */
  int64_t reopened_ms = -1;
  bool reported = false;
  bool heard_after_reopen = false;
};

/** Watches the mic after a route change made at `from`: the silencing (a state of the emulated phone, not the far
 *  end's hearing, whose hold can bridge a short gap on one runner and not on a slower one), then its reopen and the far
 *  end's hearing after it, within the silence window (2 s) and a reopen. */
struct BeforeRoute {
  int silenced = 0;
  uint64_t mic_opens = 0;
};

BeforeRoute ReadBeforeRoute(const EmulatedIosPhone& phone, const FaultScript& script) {
  return BeforeRoute{phone.Read().route_mic_silenced, script.Calls(FaultDevice::Mic, FaultOp::Open)};
}

MicAfterRoute WatchMic(PhoneCallRig& rig, const EmulatedIosPhone& phone, const FaultScript& script,
                       const BeforeRoute& before) {
  MicAfterRoute out;
  if (TimeUntil([&] { return phone.Read().route_mic_silenced > before.silenced; }, 1000ms) < 0) {
    return out; // the route change found no separate mic open (the engine closed it first), or the variant works
  }
  out.silenced = true;
  const auto silenced = Clock::now();
  const auto budget = std::chrono::milliseconds(audio_owner::MicLevel::kSilentAfterMs) + kRecover;
  while (Clock::now() - silenced < budget) {
    const MediaEngineHealth health = rig.Phone().HealthSnapshot();
    out.reported = out.reported || health.capture_lost || !health.capture_available || health.mic_missing_ms > 0 ||
                   health.mic_silent_ms > 0;
    // The engine's own route change reopens the mic right after applying it (the tap), maybe before this saw it.
    if (script.Calls(FaultDevice::Mic, FaultOp::Open) > before.mic_opens) {
      out.reopened_ms = MsSince(silenced);
      break;
    }
    std::this_thread::sleep_for(20ms);
  }
  if (out.reopened_ms >= 0) {
    // Past the hearing check's hold, so what the far end hears is the reopened mic's.
    std::this_thread::sleep_for(std::chrono::milliseconds(HearingMeter::kHoldMs + 100));
    out.heard_after_reopen = rig.WaitFarHearsPhone(kRecover);
  }
  return out;
}

void CheckMic(const char* where, const MicAfterRoute& mic) {
  if (!mic.silenced) {
    std::printf("OWNER CASE %s %s: the mic was never silenced\n", CurrentTest().c_str(), where);
    return;
  }
  // Silence is reported once it lasts the silence window (DESIGN § Mic health is a level); a mic reopened sooner, or
  // just as the window closes (G5's rule for exact zeros reopens then), has nothing to report, or no time to be seen.
  if (mic.reopened_ms < 0 || mic.reopened_ms >= audio_owner::MicLevel::kSilentAfterMs + kReportSeenWithin.count()) {
    Check((std::string(where) + "_silence_reported").c_str(), mic.reported);
  } else {
    std::printf("OWNER CASE %s %s: reopened %lld ms after the silencing, within the silence window\n",
                CurrentTest().c_str(), where, static_cast<long long>(mic.reopened_ms));
  }
  Check((std::string(where) + "_repaired").c_str(), mic.reopened_ms >= 0 && mic.heard_after_reopen,
        "reopened " + std::to_string(mic.reopened_ms) + " ms after the silencing, heard after it " +
            (mic.heard_after_reopen ? "yes" : "no"));
}

// G17 under R15's variants, on separate devices (no voice-processing unit). The Speaker tap: the engine closes and
// reopens the mic around its own route change, so R15 does not reach it. A route change the engine does not make —
// here someone else moves the call to the earpiece and the reconciliation takes it back to the speaker, two category
// changes — leaves the mic as the variant says (G17: silent from 3 s after a tap, no reopen). A mic gone quiet is
// reported (the engine's health says so) and repaired (the far end hears the phone again) within the silence window
// and a reopen.
TEST_P(IosSpeakerTapSeparateTest, AMicSilencedByARouteChangeIsReportedAndRepaired) {
  IosRules rules;
  rules.route_mic = GetParam();
  FaultScript script;
  EmulatedIosPhone phone(script, rules);
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));
  const BeforeRoute before_tap = ReadBeforeRoute(phone, script);
  TapSpeaker(rig.Phone(), true);
  CheckMic("tap", WatchMic(rig, phone, script, before_tap));
  ASSERT_TRUE(rig.WaitBothHear(kRecover));
  EXPECT_EQ(phone.Read().output, IosPortType::Speaker);

  const BeforeRoute before_move = ReadBeforeRoute(phone, script);
  phone.RewriteSession(media_testing::IosRewrite::ToEarpiece);
  CheckMic("reconciled", WatchMic(rig, phone, script, before_move));
  EXPECT_EQ(phone.Read().output, IosPortType::Speaker) << "the reconciliation took the call back to the speaker";
  ASSERT_TRUE(rig.Stop());
}

INSTANTIATE_TEST_SUITE_P(R15, IosSpeakerTapSeparateTest,
                         ::testing::Values(IosRouteMic::Works, IosRouteMic::Zeros, IosRouteMic::NearSilence,
                                           IosRouteMic::NoFrames),
                         [](const ::testing::TestParamInfo<IosRouteMic>& info) { return RouteMicName(info.param); });

/** G18's variants: R16 (the reads wait for the release, or return) × R18 (an open during the release). */
struct SlowRelease {
  bool reads_wait = true;
  IosReleaseBusy busy = IosReleaseBusy::Neither;
};

class IosSlowReleaseTest : public ::testing::TestWithParam<SlowRelease> {};

// G18 under R16's and R18's variants: the hang-up's setActive:NO takes 1110 ms. Meanwhile the screen reads the session
// (the route for its log line, the output, the engine's health) as a product's UI does, each within I5's control
// budget (500 ms); and the end tone started right after the hang-up (a speaker lease and a playback activation, as a
// product plays it) is heard within a second.
TEST_P(IosSlowReleaseTest, ASlowReleaseBlocksNeitherTheScreenNorTheEndTone) {
  IosRules rules;
  rules.reads_wait_for_set_active = GetParam().reads_wait;
  rules.release_busy = GetParam().busy;
  rules.deactivate_delay = 1110ms;
  FaultScript script;
  EmulatedIosPhone phone(script, rules);
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));

  std::atomic<bool> reading{true};
  std::atomic<int64_t> slowest_read{0};
  std::thread screen([&] {
    while (reading.load()) {
      for (const auto& read : {std::function<void()>([] { (void)AudioSession::RouteStateForLog(); }),
                               std::function<void()>([] { (void)AudioSession::CurrentOutput(); }),
                               std::function<void()>([&] { (void)rig.Phone().HealthSnapshot(); })}) {
        const auto from = Clock::now();
        read();
        const int64_t took = MsSince(from);
        if (took > slowest_read.load()) {
          slowest_read.store(took);
        }
      }
      std::this_thread::sleep_for(20ms);
    }
  });
  // The hang-up: the product posts the end tone's claim (DESIGN § Closing: it keeps the session), and the engine stops
  // on a thread of its own, as a product retires it, while the screen goes on.
  AudioOwner::Claim end_tone =
      AudioOwner::Instance().Post(AudioOwner::ClaimKind::EndTone, "end_tone", AudioOwner::ClipUse::Play);
  std::thread hang_up([&] { rig.Phone().Stop(); });
  // The end tone plays once the call's devices closed.
  TimeUntil([&] { return script.Open(FaultDevice::VoicePair) == 0 && script.Open(FaultDevice::Speaker) == 0; }, 1000ms);

  // The end tone: its speaker, its activation, a second of its tone.
  const int tone_hz = kHearingToneHz[2];
  const auto tone_from = Clock::now();
  std::thread tone([&] {
    AudioLeaseRequest request;
    request.kind = MediaDeviceKind::Speaker;
    request.holder = "end_tone";
    auto lease = rig.Devices().AcquireAudio(request);
    AudioSession::ActivateForVoicePlayback();
    if (lease && *lease) {
      std::vector<int16_t> chunk(960);
      for (int i = 0; i < 50; ++i) {
        for (size_t s = 0; s < chunk.size(); ++s) {
          const double t = static_cast<double>((static_cast<size_t>(i) * chunk.size()) + s) / 48000.0;
          chunk[s] = static_cast<int16_t>(6000.0 * std::sin(2.0 * 3.14159265358979 * tone_hz * t));
        }
        (*lease)->Write(chunk.data(), static_cast<int>(chunk.size() * sizeof(int16_t)));
        std::this_thread::sleep_for(20ms);
      }
    }
    AudioSession::ReleaseVoice();
  });
  const int64_t heard_ms = TimeUntil([&] { return script.Played().tone_hz == tone_hz; }, 2000ms);
  tone.join();
  end_tone.Release(); // the session's release runs now, after the tone
  hang_up.join();
  ASSERT_TRUE(rig.Stop());
  EXPECT_TRUE(phone.Settle(3s));
  reading.store(false);
  screen.join();

  Check("screen_reads_return", slowest_read.load() <= 500,
        "slowest read " + std::to_string(slowest_read.load()) + " ms");
  Check("end_tone_heard", heard_ms >= 0 && heard_ms <= 1000,
        "heard " + std::to_string(heard_ms) + " ms after its start (" + std::to_string(MsSince(tone_from)) + ")");
}

INSTANTIATE_TEST_SUITE_P(R16, IosSlowReleaseTest,
                         ::testing::Values(SlowRelease{true, IosReleaseBusy::Neither},
                                           SlowRelease{false, IosReleaseBusy::Neither},
                                           SlowRelease{true, IosReleaseBusy::Refuses},
                                           SlowRelease{true, IosReleaseBusy::Delays}),
                         [](const ::testing::TestParamInfo<SlowRelease>& info) {
                           std::string name = info.param.reads_wait ? "ReadsWait" : "ReadsReturn";
                           if (info.param.busy == IosReleaseBusy::Refuses) {
                             name += "_OpensRefused";
                           } else if (info.param.busy == IosReleaseBusy::Delays) {
                             name += "_OpensDelayed";
                           }
                           return name;
                         });

class IosHeadsetGateTest : public ::testing::TestWithParam<bool> {};

// R17: a wired headset's mic gates itself to near-silence while its user is quiet. Never a repair: no reopen, and the
// phone keeps hearing the far end (no chop); once the user talks the far end hears them at once. The gate's silence is
// reported (DESIGN § Mic health is a level).
TEST_P(IosHeadsetGateTest, AHeadsetsGateIsNeverRepaired) {
  IosRules rules;
  rules.external_input_gates = GetParam();
  FaultScript script;
  EmulatedIosPhone phone(script, rules);
  phone.PlugWired(true);
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));
  const uint64_t opens = script.Calls(FaultDevice::Mic, FaultOp::Open);
  script.SetMicSignal(media_testing::RoomNoise()); // the user is quiet
  int missed = 0;
  bool reported = false;
  const auto quiet = std::chrono::milliseconds(audio_owner::MicLevel::kSilentAfterMs) + 2s;
  for (const auto until = Clock::now() + quiet; Clock::now() < until;) {
    missed += rig.PhoneHearsFar() ? 0 : 1;
    reported = reported || rig.Phone().HealthSnapshot().mic_silent_ms > 0;
    std::this_thread::sleep_for(50ms);
  }
  Check("no_chop", missed == 0, std::to_string(missed) + " samples without the far end");
  // Reported always (DESIGN § Mic health is a level): the gate's near-silence is, a quiet room's noise is not.
  Check("silence_reported_as_it_is", reported == GetParam(), std::string("reported ") + (reported ? "yes" : "no"));
  Check("no_reopen", script.Calls(FaultDevice::Mic, FaultOp::Open) == opens,
        std::to_string(script.Calls(FaultDevice::Mic, FaultOp::Open) - opens) + " reopens");
  script.SetMicSignal(media_testing::Tone(kHearingToneHz[0])); // the user talks
  Check("heard_when_talking", rig.WaitFarHearsPhone(1500ms));
  ASSERT_TRUE(rig.Stop());
}

INSTANTIATE_TEST_SUITE_P(R17, IosHeadsetGateTest, ::testing::Bool(), [](const ::testing::TestParamInfo<bool>& info) {
  return info.param ? "Gates" : "DoesNotGate";
});

class IosSecondPushTest : public ::testing::TestWithParam<bool> {};

// D9 at M3: a second push during a live call; the product reports a system call for it and ends it at once. Under R14's
// variant that leaves the active session alone the call goes on unheard of it; under the one that takes it, the call
// comes back after the refusal (1.5 s after the end).
TEST_P(IosSecondPushTest, ASecondPushDuringALiveCall) {
  IosRules rules;
  rules.system_call_disturbs_active = GetParam();
  rules.priority = IosPriorityRefusal::AfterEnd;
  rules.priority_after_end = 1500ms;
  FaultScript script;
  EmulatedIosPhone phone(script, rules);
  PhoneCallRig rig(script);
  ASSERT_EQ(rig.Start(), "");
  ASSERT_TRUE(rig.WaitBothHear(kStart));
  phone.SystemCallReported(SystemCallKind::EndsAtOnce);
  std::this_thread::sleep_for(100ms);
  phone.SystemCallEnded();
  if (!GetParam()) {
    Check("not_disturbed", rig.KeepBothHearing(3s));
  } else {
    std::this_thread::sleep_for(std::chrono::milliseconds(HearingMeter::kHoldMs + 100));
    Check("back_after_the_refusal", rig.WaitBothHear(rules.priority_after_end + kRecover) && rig.KeepBothHearing());
  }
  ASSERT_TRUE(rig.Stop());
}

INSTANTIATE_TEST_SUITE_P(R14, IosSecondPushTest, ::testing::Bool(), [](const ::testing::TestParamInfo<bool>& info) {
  return info.param ? "Disturbs" : "LeavesTheCall";
});

} // namespace
} // namespace pp::media

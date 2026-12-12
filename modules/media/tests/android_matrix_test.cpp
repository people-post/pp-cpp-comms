#include "media/AudioSession.h"
#include "media/MediaEngine.h"
#include "media/testing/CallMatrix.h"
#include "media/testing/EmulatedAndroidPhone.h"
#include "media/testing/FaultDeviceBackend.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdio>
#include <functional>
#include <optional>
#include <regex>
#include <ostream>
#include <set>
#include <string>
#include <vector>

namespace pp::media {
namespace {

// audio-resilience ar2 on Android: D1–D3, D5 and D8 (A6, the mode) × M2–M7 × O3, under every variant of the rules
// each disruption touches (DESIGN § The emulator's rules, A1–A9), against I1–I5 (CallMatrix). A3's focus answers
// touch every call's start: they run with the phone call's cases; the others take the common answer (granted). D7 (the
// mic permission revoked) kills the process on Android: the lab's. A known gap's invariant is expected red
// (kKnownReds): it runs and is logged, not asserted, until ar3 fixes it and removes its line.

using namespace std::chrono_literals;
using media_testing::AndroidBackgroundMic;
using media_testing::AndroidFocusAnswer;
using media_testing::AndroidGain;
using media_testing::AndroidRules;
using media_testing::AndroidTaker;
using media_testing::CaseOutcome;
using media_testing::DescribeOutcome;
using media_testing::Disruption;
using media_testing::EmulatedAndroidPhone;
using media_testing::FaultScript;
using media_testing::Moment;
using media_testing::MomentName;
using media_testing::StreamDeath;
using AppState = EmulatedAndroidPhone::AppState;

struct AndroidCase {
  std::string name;
  AndroidRules rules;
  Moment moment = Moment::InCall;
  std::function<Disruption(EmulatedAndroidPhone&)> make;
};

/** Its name in gtest's output and in ctest's (not the bytes). */
void PrintTo(const AndroidCase& c, std::ostream* os) {
  *os << c.name;
}

/** A known gap: cases whose name matches `pattern` have `invariant` red until ar3. */
struct KnownRed {
  const char* pattern;
  const char* invariant;
  const char* finding;
};

const std::vector<KnownRed> kKnownReds = {
    // G4: a transient loss with no gain after it keeps the call on hold for good.
    {"^OtherAppGainNever_", "I1", "G4"},
    // G5: a mic that gives exact zeros is never reopened (after a route or mode change, in the background).
    {"^([A-Za-z]+MicGivesZeros|BackgroundNoServiceMicZeros)_", "I1", "G5"},
    // G6: a mic whose reopen failed in the background is not tried again.
    {"^BackgroundNoServiceMicFails_", "I1", "G6"},
    // G10: a call without the focus (refused, delayed, asked during a phone call) is not told of a phone call's take,
    // and its mic is not reopened after one that began at its start or before it.
    {"^PhoneCallFocus(Delayed|Refused)_", "I2", "G10"},
    {"^PhoneCallFocus[A-Za-z]+_(Connecting|AtRedial)$", "I1", "G10"},
    {"^PhoneCallFocus[A-Za-z]+_(Connecting|AtRedial)$", "I2", "G10"}, // by timing, the take shows here instead
};

std::optional<std::string> KnownFinding(const std::string& name, const char* invariant) {
  for (const KnownRed& red : kKnownReds) {
    if (std::string(invariant) == red.invariant && std::regex_search(name, std::regex(red.pattern))) {
      return red.finding;
    }
  }
  return std::nullopt;
}

const char* DeathName(const std::optional<StreamDeath>& death) {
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
  }
  return "";
}

const char* FocusName(const AndroidFocusAnswer focus) {
  switch (focus) {
    case AndroidFocusAnswer::Granted:
      return "Granted";
    case AndroidFocusAnswer::Delayed:
      return "Delayed";
    case AndroidFocusAnswer::Refused:
      return "Refused";
  }
  return "";
}

/** The user's speaker tap, as a product makes it: through the engine (around the mic: SpeakerToggleNeedsDeviceReopen). */
void TapSpeaker(MediaEngine& engine, const bool on) {
  engine.RequestAudioRouteChange([on] { AudioSession::SetSpeakerphoneOn(on); });
}

struct AndroidDisruption {
  std::string name;
  AndroidRules rules;
  std::function<Disruption(EmulatedAndroidPhone&)> make;
};

Disruption Take(EmulatedAndroidPhone& phone, const std::string& name, const AndroidTaker taker) {
  return Disruption{name, [&phone, taker](MediaEngine&) { return phone.TakeBegins(taker); },
                    [&phone](MediaEngine&) { phone.TakeEnds(); }};
}

std::vector<AndroidDisruption> AndroidDisruptions() {
  std::vector<AndroidDisruption> out;
  const std::vector<std::optional<StreamDeath>> deaths = {std::nullopt, StreamDeath::Nothing, StreamDeath::Error,
                                                          StreamDeath::Zeros};
  // The control: nothing happens; every moment must hold (a red here is the runner's, not the platform's).
  out.push_back({"Nothing", {}, [](EmulatedAndroidPhone&) {
                   return Disruption{"Nothing", [](MediaEngine&) { return true; }, [](MediaEngine&) {},
                                     /*takes_audio=*/false};
                 }});
  // D1 × D2: a phone call (A3's answers at each start with it), another app for a while (A1: the gain comes or not),
  // another app for good (A2: asked again when the user is back).
  for (const AndroidFocusAnswer focus :
       {AndroidFocusAnswer::Granted, AndroidFocusAnswer::Delayed, AndroidFocusAnswer::Refused}) {
    AndroidRules rules;
    rules.focus = focus;
    const std::string name = std::string("PhoneCallFocus") + FocusName(focus);
    out.push_back(
        {name, rules, [name](EmulatedAndroidPhone& phone) { return Take(phone, name, AndroidTaker::PhoneCall); }});
  }
  for (const AndroidGain gain : {AndroidGain::Comes, AndroidGain::Never}) {
    AndroidRules rules;
    rules.gain = gain;
    const std::string name = std::string("OtherAppGain") + (gain == AndroidGain::Comes ? "Comes" : "Never");
    out.push_back(
        {name, rules, [name](EmulatedAndroidPhone& phone) { return Take(phone, name, AndroidTaker::OtherApp); }});
  }
  out.push_back({"OtherAppForGood", {}, [](EmulatedAndroidPhone& phone) {
                   return Disruption{"OtherAppForGood",
                                     [&phone](MediaEngine&) {
                                       phone.SetAppState(AppState::Background);
                                       return phone.TakeBegins(AndroidTaker::OtherAppForGood);
                                     },
                                     [&phone](MediaEngine&) {
                                       phone.TakeEnds();
                                       phone.SetAppState(AppState::Foreground);
                                     }};
                 }});
  // D3 (A4, A7): a headset comes and goes, the speaker tapped on and off; what each does to the open mic.
  for (const auto& death : deaths) {
    AndroidRules rules;
    rules.route_change_kills = death;
    const std::string wired = std::string("WiredMic") + DeathName(death);
    out.push_back({wired, rules, [wired](EmulatedAndroidPhone& phone) {
                     return Disruption{wired,
                                       [&phone](MediaEngine&) {
                                         phone.PlugWired(true);
                                         return true;
                                       },
                                       [&phone](MediaEngine&) { phone.PlugWired(false); }, /*takes_audio=*/false};
                   }});
    const std::string bluetooth = std::string("BluetoothMic") + DeathName(death);
    out.push_back({bluetooth, rules, [bluetooth](EmulatedAndroidPhone& phone) {
                     return Disruption{bluetooth,
                                       [&phone](MediaEngine&) {
                                         phone.ConnectBluetooth(true);
                                         return true;
                                       },
                                       [&phone](MediaEngine&) { phone.ConnectBluetooth(false); },
                                       /*takes_audio=*/false};
                   }});
    AndroidRules repush;
    repush.repush_kills = death;
    const std::string speaker = std::string("SpeakerRepush") + DeathName(death);
    out.push_back({speaker, repush, [speaker](EmulatedAndroidPhone&) {
                     return Disruption{speaker,
                                       [](MediaEngine& engine) {
                                         TapSpeaker(engine, true);
                                         return true;
                                       },
                                       [](MediaEngine& engine) { TapSpeaker(engine, false); }, /*takes_audio=*/false};
                   }});
  }
  // D8 (A6, A8): another app sets the mode to normal; what that does to the open mic.
  for (const auto& death : deaths) {
    AndroidRules rules;
    rules.mode_change_kills = death;
    const std::string name = std::string("ModeResetMic") + DeathName(death);
    out.push_back({name, rules, [name](EmulatedAndroidPhone& phone) {
                     return Disruption{name,
                                       [&phone](MediaEngine&) {
                                         phone.OtherSetsModeNormal();
                                         return true;
                                       },
                                       [](MediaEngine&) {}, /*takes_audio=*/false};
                   }});
  }
  // D5 (A9): the background, with and without the microphone foreground service.
  for (const bool service : {true, false}) {
    for (const AndroidBackgroundMic mic : {AndroidBackgroundMic::Zeros, AndroidBackgroundMic::Fails}) {
      AndroidRules rules;
      rules.mic_foreground_service = service;
      rules.background_mic = mic;
      const std::string name = std::string("Background") + (service ? "Service" : "NoService") +
                               (mic == AndroidBackgroundMic::Zeros ? "MicZeros" : "MicFails");
      out.push_back({name, rules, [name](EmulatedAndroidPhone& phone) {
                       return Disruption{name,
                                         [&phone](MediaEngine&) {
                                           phone.SetAppState(AppState::Background);
                                           return true;
                                         },
                                         [&phone](MediaEngine&) { phone.SetAppState(AppState::Foreground); },
                                         /*takes_audio=*/false};
                     }});
    }
  }
  return out;
}

std::vector<AndroidCase> AndroidCases() {
  std::vector<AndroidCase> cases;
  for (const AndroidDisruption& disruption : AndroidDisruptions()) {
    for (const Moment moment : {Moment::Connecting, Moment::InCall, Moment::DuringReopen, Moment::DuringHangUp,
                                Moment::BetweenCalls, Moment::AtRedial}) {
      cases.push_back({disruption.name + "_" + MomentName(moment), disruption.rules, moment, disruption.make});
    }
  }
  return cases;
}

class AndroidMatrixTest : public ::testing::TestWithParam<AndroidCase> {};

void Expect(const std::string& name, const char* invariant, const std::optional<bool>& held,
            const CaseOutcome& outcome) {
  if (!held) {
    return;
  }
  if (const auto finding = KnownFinding(name, invariant)) {
    std::printf("MATRIX known red %s %s (%s): %s\n", name.c_str(), invariant, finding->c_str(), *held ? "held" : "red");
    return;
  }
  EXPECT_TRUE(*held) << invariant << " | " << DescribeOutcome(outcome);
}

TEST_P(AndroidMatrixTest, Holds) {
  const AndroidCase& c = GetParam();
  FaultScript script;
  EmulatedAndroidPhone phone(script, c.rules);
  const Disruption disruption = c.make(phone);
  const CaseOutcome outcome = RunMatrixCase(script, {.android = &phone}, disruption, c.moment);
  std::printf("MATRIX %s %s\n", c.name.c_str(), DescribeOutcome(outcome).c_str());
  if (!outcome.applies) {
    GTEST_SKIP() << "the model refuses this disruption at this moment";
  }
  Expect(c.name, "I1", outcome.i1, outcome);
  Expect(c.name, "I2", outcome.i2, outcome);
  Expect(c.name, "I3", outcome.i3, outcome);
  Expect(c.name, "I4", outcome.i4, outcome);
  Expect(c.name, "I5", outcome.i5, outcome);
}

// The CI set (MatrixSet): the control at every moment; each disruption once in the call, each stream death by its
// representatives; each finding's red moments (G4, G5, G6, G10); a phone call between calls.
const std::set<std::string> kCi = {
    "Nothing_Connecting",
    "Nothing_InCall",
    "Nothing_DuringReopen",
    "Nothing_DuringHangUp",
    "Nothing_BetweenCalls",
    "Nothing_AtRedial",
    "PhoneCallFocusGranted_InCall",
    "PhoneCallFocusGranted_AtRedial",
    "PhoneCallFocusGranted_BetweenCalls",
    "PhoneCallFocusRefused_InCall",
    "PhoneCallFocusDelayed_Connecting",
    "OtherAppGainComes_InCall",
    "OtherAppGainNever_InCall",
    "OtherAppForGood_InCall",
    "WiredMicErrors_InCall",
    "WiredMicGivesZeros_InCall",
    "BluetoothMicGivesNothing_InCall",
    "SpeakerRepushErrors_InCall",
    "ModeResetMicSurvives_InCall",
    "ModeResetMicGivesZeros_InCall",
    "BackgroundServiceMicZeros_InCall",
    "BackgroundNoServiceMicZeros_InCall",
    "BackgroundNoServiceMicFails_Connecting",
};

TEST(AndroidMatrixTestSets, EveryCiCaseIsACase) {
  const std::vector<std::string> missing = media_testing::MissingNames(AndroidCases(), kCi);
  std::string names;
  for (const std::string& name : missing) {
    names += name + " ";
  }
  EXPECT_TRUE(missing.empty()) << "not cases: " << names;
}

INSTANTIATE_TEST_SUITE_P(Android, AndroidMatrixTest,
                         ::testing::ValuesIn(media_testing::MatrixSet(AndroidCases(), kCi, true)),
                         [](const ::testing::TestParamInfo<AndroidCase>& info) { return info.param.name; });
// The rest of the product: ctest label matrix-full (`ctest -L matrix-full`), not run by CI.
INSTANTIATE_TEST_SUITE_P(AndroidFull, AndroidMatrixTest,
                         ::testing::ValuesIn(media_testing::MatrixSet(AndroidCases(), kCi, false)),
                         [](const ::testing::TestParamInfo<AndroidCase>& info) { return info.param.name; });

} // namespace
} // namespace pp::media

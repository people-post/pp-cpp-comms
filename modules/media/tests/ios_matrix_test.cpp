#include "media/AudioSession.h"
#include "media/MediaEngine.h"
#include "media/testing/CallMatrix.h"
#include "media/testing/EmulatedIosPhone.h"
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
#include <thread>
#include <tuple>
#include <vector>

namespace pp::media {
namespace {

// audio-resilience ar2 on iOS: D1–D5 and D8 × M2–M7 × O1 / O2, under every variant of the rules each disruption
// touches (DESIGN § The emulator's rules), against I1–I5 (CallMatrix); D9 (ao2) × M1–M3 × O1 / O2 under R14's
// variants. D7 (the mic permission revoked) is a process death on iOS: the lab's. A known gap's invariant is expected
// red (kKnownReds): it runs and is logged, not asserted, until the fix of its finding removes its line.

using namespace std::chrono_literals;
using media_testing::CallOwner;
using media_testing::CaseOutcome;
using media_testing::DescribeOutcome;
using media_testing::Disruption;
using media_testing::EmulatedIosPhone;
using media_testing::FaultScript;
using media_testing::IosBackgroundMic;
using media_testing::IosEnd;
using media_testing::IosPriorityRefusal;
using media_testing::IosReturn;
using media_testing::IosRewrite;
using media_testing::IosRules;
using media_testing::IosTaker;
using media_testing::Moment;
using media_testing::MomentName;
using AppState = EmulatedIosPhone::AppState;

struct IosCase {
  std::string name;
  IosRules rules;
  bool callkit = false;
  Moment moment = Moment::InCall;
  std::function<Disruption(EmulatedIosPhone&)> make;
};

/** Its name in gtest's output and in ctest's (not the bytes). */
void PrintTo(const IosCase& c, std::ostream* os) {
  *os << c.name;
}

/** A known gap: cases whose name matches `pattern` have `invariant` red until ar3. */
struct KnownRed {
  const char* pattern;
  const char* invariant;
  const char* finding;
};

const std::vector<KnownRed> kKnownReds = {
    {"^SystemCall.*_WhileRing_Ringing$", "I1",
     "G15: under R14's variant the ring's mixable activation is never let go before the call's, so the call's is "
     "refused until the hang-up"},
};

std::optional<std::string> KnownFinding(const std::string& name, const char* invariant) {
  for (const KnownRed& red : kKnownReds) {
    if (std::string(invariant) == red.invariant && std::regex_search(name, std::regex(red.pattern))) {
      return red.finding;
    }
  }
  return std::nullopt;
}

const char* EndName(const IosEnd end) {
  switch (end) {
    case IosEnd::Ended:
      return "Ended";
    case IosEnd::Late:
      return "Late";
    case IosEnd::Never:
      return "Never";
  }
  return "";
}

const char* ReturnName(const IosReturn on_return) {
  switch (on_return) {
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

const char* MicName(const IosBackgroundMic mic) {
  switch (mic) {
    case IosBackgroundMic::Fails:
      return "MicFails";
    case IosBackgroundMic::Silent:
      return "MicSilent";
    case IosBackgroundMic::Works:
      return "MicWorks";
  }
  return "";
}

/** The disruptions, each with the variants of the rules it touches. */
struct IosDisruption {
  std::string name;
  IosRules rules;
  /** It can happen to a call CallKit owns (O2). */
  bool callkit_too = false;
  std::function<Disruption(EmulatedIosPhone&)> make;
};

/** The user's speaker tap, as a product makes it: through the engine (around the mic when the platform needs it). */
void TapSpeaker(MediaEngine& engine, const bool on) {
  engine.RequestAudioRouteChange([on] { AudioSession::SetSpeakerphoneOn(on); });
}

Disruption Take(EmulatedIosPhone& phone, const std::string& name, const IosTaker taker,
                const std::chrono::milliseconds end_delay = 0ms) {
  return Disruption{name, [&phone, taker](MediaEngine&) { return phone.TakeBegins(taker); },
                    [&phone](MediaEngine&) { phone.TakeEnds(); },
                    /*takes_audio=*/true, end_delay};
}

std::vector<IosDisruption> IosDisruptions() {
  std::vector<IosDisruption> out;
  // The control: nothing happens; every moment must hold (a red here is the runner's, not the platform's).
  out.push_back({"Nothing", {}, true, [](EmulatedIosPhone&) {
                   return Disruption{"Nothing", [](MediaEngine&) { return true; }, [](MediaEngine&) {},
                                     /*takes_audio=*/false};
                 }});
  // D1 × D2 (R2): a phone call or an alarm, its "ended" on time, late or never.
  for (const IosEnd end : {IosEnd::Ended, IosEnd::Late, IosEnd::Never}) {
    IosRules rules;
    rules.end = end;
    rules.end_late = 1s;
    const std::string suffix = EndName(end);
    out.push_back({"PhoneCall" + suffix, rules, true, [suffix, late = end == IosEnd::Late](EmulatedIosPhone& phone) {
                     return Take(phone, "PhoneCall" + suffix, IosTaker::PhoneCall, late ? 1s : 0ms);
                   }});
    out.push_back({"Alarm" + suffix, rules, false, [suffix, late = end == IosEnd::Late](EmulatedIosPhone& phone) {
                     return Take(phone, "Alarm" + suffix, IosTaker::Alarm, late ? 1s : 0ms);
                   }});
  }
  // D2: no "ended" at all — Siri, and iOS 17+'s route_disconnected.
  out.push_back(
      {"Assistant", {}, true, [](EmulatedIosPhone& phone) { return Take(phone, "Assistant", IosTaker::Assistant); }});
  out.push_back({"RouteDisconnected", {}, false, [](EmulatedIosPhone& phone) {
                   return Take(phone, "RouteDisconnected", IosTaker::RouteDisconnected);
                 }});
  // D1 × D5 (R3, R4, R11): another app's media from the background, and the return.
  for (const IosReturn on_return :
       {IosReturn::EndedOnReturn, IosReturn::Nothing, IosReturn::SilentlyOurs, IosReturn::EndedInBackground}) {
    for (const IosBackgroundMic mic : {IosBackgroundMic::Fails, IosBackgroundMic::Silent, IosBackgroundMic::Works}) {
      IosRules rules;
      rules.on_return = on_return;
      rules.background_mic = mic;
      const std::string name = std::string("OtherApp") + ReturnName(on_return) + MicName(mic);
      out.push_back({name, rules, mic == IosBackgroundMic::Works, [name](EmulatedIosPhone& phone) {
                       return Disruption{name,
                                         [&phone](MediaEngine&) {
                                           phone.SetAppState(AppState::Background);
                                           return phone.TakeBegins(IosTaker::OtherApp);
                                         },
                                         [&phone](MediaEngine&) {
                                           phone.TakeEnds();
                                           phone.SetAppState(AppState::Active);
                                         }};
                     }});
    }
  }
  // D3: devices come and go, the speaker toggled.
  out.push_back({"Wired", {}, false, [](EmulatedIosPhone& phone) {
                   return Disruption{"Wired",
                                     [&phone](MediaEngine&) {
                                       phone.PlugWired(true);
                                       return true;
                                     },
                                     [&phone](MediaEngine&) { phone.PlugWired(false); }, /*takes_audio=*/false};
                 }});
  out.push_back({"Bluetooth", {}, false, [](EmulatedIosPhone& phone) {
                   return Disruption{"Bluetooth",
                                     [&phone](MediaEngine&) {
                                       phone.ConnectBluetooth(true);
                                       return true;
                                     },
                                     [&phone](MediaEngine&) { phone.ConnectBluetooth(false); }, /*takes_audio=*/false};
                 }});
  out.push_back({"Speaker", {}, false, [](EmulatedIosPhone&) {
                   return Disruption{"Speaker",
                                     [](MediaEngine& engine) {
                                       TapSpeaker(engine, true);
                                       return true;
                                     },
                                     [](MediaEngine& engine) { TapSpeaker(engine, false); }, /*takes_audio=*/false};
                 }});
  // D4 (R8).
  out.push_back({"MediaReset", {}, false, [](EmulatedIosPhone& phone) {
                   return Disruption{"MediaReset",
                                     [&phone](MediaEngine&) {
                                       phone.ResetMediaServices();
                                       return true;
                                     },
                                     [](MediaEngine&) {},
                                     /*takes_audio=*/false};
                 }});
  // D5: inactive (Control Center, a banner), and the background (R4 for opens there).
  out.push_back({"Inactive", {}, false, [](EmulatedIosPhone& phone) {
                   return Disruption{"Inactive",
                                     [&phone](MediaEngine&) {
                                       phone.SetAppState(AppState::Inactive);
                                       return true;
                                     },
                                     [&phone](MediaEngine&) { phone.SetAppState(AppState::Active); },
                                     /*takes_audio=*/false};
                 }});
  for (const IosBackgroundMic mic : {IosBackgroundMic::Fails, IosBackgroundMic::Silent, IosBackgroundMic::Works}) {
    IosRules rules;
    rules.background_mic = mic;
    const std::string name = std::string("Background") + MicName(mic);
    out.push_back({name, rules, false, [name](EmulatedIosPhone& phone) {
                     return Disruption{name,
                                       [&phone](MediaEngine&) {
                                         phone.SetAppState(AppState::Background);
                                         return true;
                                       },
                                       [&phone](MediaEngine&) { phone.SetAppState(AppState::Active); },
                                       /*takes_audio=*/false};
                   }});
  }
  // D8 (R10): someone else in the process rewrites the session.
  for (const auto& [rewrite, label, takes] : {std::tuple{IosRewrite::ToPlayback, "RewriteToPlayback", true},
                                              std::tuple{IosRewrite::ToSpeaker, "RewriteToSpeaker", false},
                                              std::tuple{IosRewrite::Deactivated, "RewriteDeactivated", true}}) {
    out.push_back({label, {}, false, [rewrite, name = std::string(label), takes](EmulatedIosPhone& phone) {
                     return Disruption{name,
                                       [&phone, rewrite](MediaEngine&) {
                                         phone.RewriteSession(rewrite);
                                         return true;
                                       },
                                       [](MediaEngine&) {}, takes};
                   }});
  }
  return out;
}

/**
 * The product's notice to the audio owner of a system call (DESIGN § Facts: `AudioOwner::NoteSystemCall`). The owner
 * and its notice come with ao3–ao4; until then a told case runs as one never told, and both are kept so each goes green
 * on its own.
 */
void NoticeToOwner(const audio_owner::SystemCallKind /*kind*/, const bool /*ended*/) {}

/** D9's shapes: how the system call runs, and whether the product tells the owner. */
struct SystemCallShape {
  std::string name;
  /** Ends at once (about 0.1 s after it was reported, when the push rings in the app), or stays up until the
   *  disruption's end (shown on the system's screen, pending). */
  audio_owner::SystemCallKind kind;
  bool told;
};

/** R14's variant in a D9 case: how long a refusal lasts, and whether a live session is taken. */
struct PriorityVariant {
  std::string name;
  IosPriorityRefusal refusal = IosPriorityRefusal::WhileUp;
  std::chrono::milliseconds after_end{0};
  bool disturbs = false;
};

/** The call's audio is taken in this D9 case (I2 applies): a refusal reaches the answer, or a live session is taken. */
bool SystemCallTakesAudio(const SystemCallShape& shape, const PriorityVariant& variant, const Moment moment,
                          const bool callkit) {
  if (moment != Moment::Ringing) {
    return variant.disturbs;
  }
  if (callkit) {
    return false; // CallKit gives the session; nothing is activated by the app
  }
  if (shape.kind == audio_owner::SystemCallKind::ShownPending) {
    return true;
  }
  // It ended about 0.1 s after it began; the answer comes kRingBeforeAnswer after the start.
  const auto ended_to_answer = media_testing::kRingBeforeAnswer - 100ms;
  return variant.refusal == IosPriorityRefusal::WhileMixableActive ||
         (variant.refusal == IosPriorityRefusal::AfterEnd && variant.after_end > ended_to_answer);
}

/** D9: a system call that is not the call's own, at M1 (the answer in the app while the ring has the session), M2 and
 *  M3 (a second push during a live call), each shape × R14's variants, under O1 and O2. */
std::vector<IosCase> SystemCallCases() {
  std::vector<IosCase> cases;
  const std::vector<SystemCallShape> shapes{
      {"EndsAtOnceTold", audio_owner::SystemCallKind::EndsAtOnce, true},
      {"EndsAtOnceNeverTold", audio_owner::SystemCallKind::EndsAtOnce, false},
      {"ShownPendingTold", audio_owner::SystemCallKind::ShownPending, true},
      {"ShownPendingNeverTold", audio_owner::SystemCallKind::ShownPending, false},
  };
  std::vector<PriorityVariant> refusals{{"WhileUp"}};
  for (const auto after : {500ms, 1500ms, 3000ms}) {
    refusals.push_back({"After" + std::to_string(after.count()), IosPriorityRefusal::AfterEnd, after});
  }
  // At M1 the ring's mixable session is active; at M2–M3 a live session is either kept (whatever the refusal: nothing
  // activates) or taken, and then refused as each variant says when it comes back.
  std::vector<PriorityVariant> ringing = refusals;
  ringing.push_back({"WhileRing", IosPriorityRefusal::WhileMixableActive});
  std::vector<PriorityVariant> live{{"Kept"}};
  for (PriorityVariant variant : refusals) {
    variant.name = "Disturbs" + variant.name;
    variant.disturbs = true;
    live.push_back(variant);
  }
  for (const Moment moment : {Moment::Ringing, Moment::Connecting, Moment::InCall}) {
    for (const SystemCallShape& shape : shapes) {
      for (const PriorityVariant& variant : moment == Moment::Ringing ? ringing : live) {
        for (const bool callkit : {false, true}) {
          IosRules rules;
          rules.priority = variant.refusal;
          rules.priority_after_end = variant.after_end;
          rules.system_call_disturbs_active = variant.disturbs;
          const std::string name =
              "SystemCall" + shape.name + "_" + variant.name + "_" + MomentName(moment) + (callkit ? "_CallKit" : "");
          const bool takes = SystemCallTakesAudio(shape, variant, moment, callkit);
          const auto end_delay = variant.refusal == IosPriorityRefusal::AfterEnd ? variant.after_end : 0ms;
          cases.push_back({name, rules, callkit, moment, [name, shape, takes, end_delay](EmulatedIosPhone& phone) {
                             const bool at_once = shape.kind == audio_owner::SystemCallKind::EndsAtOnce;
                             return Disruption{name,
                                               [&phone, shape, at_once](MediaEngine&) {
                                                 phone.SystemCallReported(shape.kind);
                                                 if (shape.told) {
                                                   NoticeToOwner(shape.kind, /*ended=*/false);
                                                 }
                                                 if (at_once) {
                                                   std::this_thread::sleep_for(100ms);
                                                   phone.SystemCallEnded();
                                                   if (shape.told) {
                                                     NoticeToOwner(shape.kind, /*ended=*/true);
                                                   }
                                                 }
                                                 return true;
                                               },
                                               [&phone, shape, at_once](MediaEngine&) {
                                                 if (!at_once) {
                                                   phone.SystemCallEnded();
                                                   if (shape.told) {
                                                     NoticeToOwner(shape.kind, /*ended=*/true);
                                                   }
                                                 }
                                               },
                                               takes, end_delay};
                           }});
        }
      }
    }
  }
  return cases;
}

std::vector<IosCase> IosCases() {
  std::vector<IosCase> cases = SystemCallCases();
  for (const IosDisruption& disruption : IosDisruptions()) {
    for (const bool callkit : {false, true}) {
      if (callkit && !disruption.callkit_too) {
        continue;
      }
      for (const Moment moment : {Moment::Connecting, Moment::InCall, Moment::DuringReopen, Moment::DuringHangUp,
                                  Moment::BetweenCalls, Moment::AtRedial}) {
        IosRules rules = disruption.rules;
        if (callkit) {
          rules.callkit_interrupted_by_other_app = true; // R6's worst variant
        }
        cases.push_back({disruption.name + "_" + MomentName(moment) + (callkit ? "_CallKit" : ""), rules, callkit,
                         moment, disruption.make});
        if (callkit && disruption.name.starts_with("OtherApp")) {
          rules.callkit_reactivates = true; // R7
          cases.push_back({disruption.name + "_" + MomentName(moment) + "_CallKitReactivates", rules, callkit, moment,
                           disruption.make});
        }
      }
    }
  }
  return cases;
}

class IosMatrixTest : public ::testing::TestWithParam<IosCase> {};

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

TEST_P(IosMatrixTest, Holds) {
  const IosCase& c = GetParam();
  FaultScript script;
  EmulatedIosPhone phone(script, c.rules);
  const Disruption disruption = c.make(phone);
  CallOwner owner;
  if (c.callkit) {
    owner.before_start = [&phone] {
      AudioSession::SetSystemManaged(true);
      phone.CallKitActivates();
    };
    owner.after_stop = [&phone] {
      phone.CallKitDeactivates();
      AudioSession::SetSystemManaged(false);
    };
  }
  const CaseOutcome outcome = RunMatrixCase(script, {.ios = &phone}, disruption, c.moment, owner);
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

// The CI set (MatrixSet): the control at every moment; each disruption once in the call, the other-app take by its
// representatives; each finding's red moments (G1, G2); the CallKit paths; a take across the hang-up and between calls.
const std::set<std::string> kCi = {
    "Nothing_Connecting",
    "Nothing_InCall",
    "Nothing_DuringReopen",
    "Nothing_DuringHangUp",
    "Nothing_BetweenCalls",
    "Nothing_AtRedial",
    "Nothing_InCall_CallKit",
    "PhoneCallEnded_InCall",
    "PhoneCallLate_InCall",
    "PhoneCallNever_InCall",
    "PhoneCallEnded_InCall_CallKit",
    "PhoneCallEnded_DuringHangUp",
    "PhoneCallNever_BetweenCalls",
    "AlarmNever_InCall",
    "Assistant_InCall",
    "Assistant_InCall_CallKit",
    "RouteDisconnected_InCall",
    "OtherAppEndedOnReturnMicWorks_InCall",
    "OtherAppEndedInBackgroundMicFails_InCall",
    "OtherAppNothingMicWorks_InCall_CallKit",
    "OtherAppNothingMicWorks_InCall_CallKitReactivates",
    "Wired_InCall",
    "Bluetooth_InCall",
    "Speaker_InCall",
    "MediaReset_InCall",
    "Inactive_InCall",
    "BackgroundMicWorks_InCall",
    "BackgroundMicFails_Connecting",
    "BackgroundMicFails_DuringReopen",
    "BackgroundMicSilent_AtRedial",
    "RewriteToPlayback_Connecting",
    "RewriteDeactivated_InCall",
    "RewriteToSpeaker_InCall",
    // D9 (ao2): G15's shape and its variants at the answer, a second push during a live call, the CallKit path.
    "SystemCallEndsAtOnceNeverTold_After1500_Ringing",
    "SystemCallEndsAtOnceTold_After1500_Ringing",
    "SystemCallEndsAtOnceNeverTold_WhileRing_Ringing",
    "SystemCallShownPendingNeverTold_After3000_Ringing",
    "SystemCallEndsAtOnceNeverTold_After1500_Ringing_CallKit",
    "SystemCallShownPendingNeverTold_DisturbsAfter1500_Connecting",
    "SystemCallEndsAtOnceNeverTold_Kept_InCall",
    "SystemCallShownPendingNeverTold_DisturbsAfter1500_InCall",
    "SystemCallShownPendingTold_DisturbsWhileUp_InCall_CallKit",
};

TEST(IosMatrixTestSets, EveryCiCaseIsACase) {
  const std::vector<std::string> missing = media_testing::MissingNames(IosCases(), kCi);
  std::string names;
  for (const std::string& name : missing) {
    names += name + " ";
  }
  EXPECT_TRUE(missing.empty()) << "not cases: " << names;
}

INSTANTIATE_TEST_SUITE_P(Ios, IosMatrixTest, ::testing::ValuesIn(media_testing::MatrixSet(IosCases(), kCi, true)),
                         [](const ::testing::TestParamInfo<IosCase>& info) { return info.param.name; });
// The rest of the product: ctest label matrix-full (`ctest -L matrix-full`), not run by CI.
INSTANTIATE_TEST_SUITE_P(IosFull, IosMatrixTest, ::testing::ValuesIn(media_testing::MatrixSet(IosCases(), kCi, false)),
                         [](const ::testing::TestParamInfo<IosCase>& info) { return info.param.name; });

} // namespace
} // namespace pp::media

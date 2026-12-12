#include "media/AudioSession.h"
#include "media/MediaDeviceArbiter.h"
#include "media/MediaEngine.h"
#include "media/testing/CallMatrix.h"
#include "media/testing/FaultDeviceBackend.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <optional>
#include <memory>
#include <regex>
#include <ostream>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace pp::media {
namespace {

// audio-resilience ar2, D6: device faults × M3–M7 × {separate devices, voice pair}, on the fault backend (B3) and the
// platform the build has (no emulated phone: nothing else holds the session), against I3, I4 and I5. I1 and I2 are
// measured and logged: a device that fails for good is not the engine's to bring back, but one that recovers is (the
// fault removed at the disruption's end). A known gap's invariant is expected red (kKnownReds): it runs and is
// logged, not asserted, until ar3 fixes it and removes its line.

using namespace std::chrono_literals;
using media_testing::CaseOutcome;
using media_testing::DescribeOutcome;
using media_testing::Disruption;
using media_testing::Fault;
using media_testing::FaultAction;
using media_testing::FaultBackendOptions;
using media_testing::FaultDevice;
using media_testing::FaultOp;
using media_testing::FaultScript;
using media_testing::Moment;
using media_testing::MomentName;

struct FaultCase {
  std::string name;
  Fault fault;
  bool voice_pair = false;
  Moment moment = Moment::InCall;
};

/** Its name in gtest's output and in ctest's (not the bytes). */
void PrintTo(const FaultCase& c, std::ostream* os) {
  *os << c.name;
}

struct KnownRed {
  const char* pattern;
  const char* invariant;
  const char* finding;
};

const std::vector<KnownRed> kKnownReds = {};

std::optional<std::string> KnownFinding(const std::string& name, const char* invariant) {
  for (const KnownRed& red : kKnownReds) {
    if (std::string(invariant) == red.invariant && std::regex_search(name, std::regex(red.pattern))) {
      return red.finding;
    }
  }
  return std::nullopt;
}

const char* DeviceName(const FaultDevice device) {
  switch (device) {
    case FaultDevice::Mic:
      return "Mic";
    case FaultDevice::Speaker:
      return "Speaker";
    case FaultDevice::VoicePair:
      return "VoicePair";
  }
  return "";
}

const char* OpName(const FaultOp op) {
  switch (op) {
    case FaultOp::Open:
      return "Open";
    case FaultOp::Read:
      return "Read";
    case FaultOp::Write:
      return "Write";
    case FaultOp::Close:
      return "Close";
  }
  return "";
}

const char* ActionName(const FaultAction action) {
  switch (action) {
    case FaultAction::Fail:
      return "Fails";
    case FaultAction::Hang:
      return "Hangs";
    case FaultAction::Silence:
      return "Silent";
    case FaultAction::Slow:
      return "Slow";
  }
  return "";
}

std::vector<FaultCase> FaultCases() {
  std::vector<FaultCase> cases;
  for (const bool voice_pair : {false, true}) {
    for (const FaultDevice device : {FaultDevice::Mic, FaultDevice::Speaker, FaultDevice::VoicePair}) {
      if (device == FaultDevice::VoicePair && !voice_pair) {
        continue;
      }
      std::vector<FaultOp> ops = {FaultOp::Open, FaultOp::Close};
      // With a voice pair, the separate mic and speaker are only its fallback: their opens and closes matter (the
      // pair refused, the fallback's cleanup), their reads and writes never happen while the pair runs.
      const bool runs = !voice_pair || device == FaultDevice::VoicePair;
      if (runs && device != FaultDevice::Speaker) {
        ops.push_back(FaultOp::Read);
      }
      if (runs && device != FaultDevice::Mic) {
        ops.push_back(FaultOp::Write);
      }
      for (const FaultOp op : ops) {
        for (const FaultAction action :
             {FaultAction::Fail, FaultAction::Hang, FaultAction::Silence, FaultAction::Slow}) {
          if (op == FaultOp::Close && (action == FaultAction::Fail || action == FaultAction::Silence)) {
            continue; // a close neither fails nor gives anything
          }
          Fault fault{device, op, action};
          fault.delay = 300ms;
          for (const Moment moment :
               {Moment::InCall, Moment::DuringReopen, Moment::DuringHangUp, Moment::BetweenCalls, Moment::AtRedial}) {
            cases.push_back({std::string(DeviceName(device)) + OpName(op) + ActionName(action) + "_" +
                                 (voice_pair ? "VoicePair" : "Separate") + "_" + MomentName(moment),
                             fault, voice_pair, moment});
          }
        }
      }
    }
  }
  return cases;
}

/** A running call's audio stops while the fault lasts: a read or write that fails, hangs or gives nothing. An open's
 *  or a close's fault shows only when one happens (a reopen, the hang-up, the next call). */
bool TakesAudio(const Fault& fault) {
  return (fault.op == FaultOp::Read || fault.op == FaultOp::Write) && fault.action != FaultAction::Slow;
}

class DeviceFaultMatrixTest : public ::testing::TestWithParam<FaultCase> {};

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

TEST_P(DeviceFaultMatrixTest, Holds) {
  const FaultCase& c = GetParam();
  FaultScript script;
  uint64_t id = 0;
  const Disruption disruption{c.name,
                              [&](MediaEngine&) {
                                id = script.Inject(c.fault);
                                return true;
                              },
                              [&](MediaEngine&) { script.Remove(id); },
                              /*takes_audio=*/TakesAudio(c.fault)};
  const CaseOutcome outcome =
      RunMatrixCase(script, {}, disruption, c.moment, {}, FaultBackendOptions{.voice_pair = c.voice_pair});
  std::printf("MATRIX %s %s\n", c.name.c_str(), DescribeOutcome(outcome).c_str());
  Expect(c.name, "I3", outcome.i3, outcome);
  Expect(c.name, "I4", outcome.i4, outcome);
  Expect(c.name, "I5", outcome.i5, outcome);
}

// The CI set (MatrixSet): each operation's failure, hang and silence once on each path, where it bites (an open at a
// reopen or the redial, a read or write in the call, a close at the hang-up); a slow read; a read that hangs across the
// hang-up (I4); the voice pair's fallback (G9's hangs included).
const std::set<std::string> kCi = {
    "MicOpenFails_Separate_DuringReopen",
    "MicOpenHangs_Separate_DuringReopen",
    "MicOpenHangs_Separate_AtRedial",
    "MicReadFails_Separate_InCall",
    "MicReadHangs_Separate_InCall",
    "MicReadSilent_Separate_InCall",
    "MicReadSlow_Separate_InCall",
    "MicReadHangs_Separate_DuringHangUp",
    "MicCloseHangs_Separate_DuringHangUp",
    "SpeakerOpenFails_Separate_AtRedial",
    "SpeakerWriteFails_Separate_InCall",
    "SpeakerWriteHangs_Separate_InCall",
    "SpeakerCloseHangs_Separate_DuringHangUp",
    "VoicePairOpenFails_VoicePair_DuringReopen",
    "VoicePairOpenHangs_VoicePair_AtRedial",
    "VoicePairReadHangs_VoicePair_InCall",
    "VoicePairReadSilent_VoicePair_InCall",
    "VoicePairWriteFails_VoicePair_InCall",
    "VoicePairCloseHangs_VoicePair_DuringHangUp",
    "MicOpenFails_VoicePair_DuringReopen",
};

TEST(DeviceFaultMatrixTestSets, EveryCiCaseIsACase) {
  const std::vector<std::string> missing = media_testing::MissingNames(FaultCases(), kCi);
  std::string names;
  for (const std::string& name : missing) {
    names += name + " ";
  }
  EXPECT_TRUE(missing.empty()) << "not cases: " << names;
}

INSTANTIATE_TEST_SUITE_P(Faults, DeviceFaultMatrixTest,
                         ::testing::ValuesIn(media_testing::MatrixSet(FaultCases(), kCi, true)),
                         [](const ::testing::TestParamInfo<FaultCase>& info) { return info.param.name; });
// The rest of the product: ctest label matrix-full (`ctest -L matrix-full`), not run by CI.
INSTANTIATE_TEST_SUITE_P(FaultsFull, DeviceFaultMatrixTest,
                         ::testing::ValuesIn(media_testing::MatrixSet(FaultCases(), kCi, false)),
                         [](const ::testing::TestParamInfo<FaultCase>& info) { return info.param.name; });

bool WaitFor(const std::function<bool()>& done, const std::chrono::milliseconds budget = 3s) {
  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (!done() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(5ms);
  }
  return done();
}

bool Holds(const MediaDeviceArbiter& devices, const MediaDeviceKind kind, const std::string& holder) {
  const std::vector<std::string> holders = devices.Holders(kind);
  return std::find(holders.begin(), holders.end(), holder) != holders.end();
}

// iPhone, 2026-11-19 (G8): a call placed in the app lost its audio to a video played in another app; after a redial
// the other side still could not hear this phone while this phone heard them, until the app was force-quit. A call
// that has ended must not keep the mic: whatever holds its media threads (here a mic read that never returns, taken
// during an interruption), the next call gets it. Draft #9's case, on the fault backend.
TEST(DeviceFaultRedialTest, ARedialGetsTheMicWhileTheEndedCallsMicReadHangs) {
  AudioSession::ClearInterruption();
  FaultScript script;
  MediaDeviceArbiter devices(std::make_unique<media_testing::FaultDeviceBackend>(script));
  MediaEngine engine(devices);

  auto first = engine.StartDuplex("first-call", [](const MediaEngine::MediaPacket&) {});
  ASSERT_TRUE(first) << (first ? "" : first.error().message);
  ASSERT_TRUE(WaitFor([&] { return Holds(devices, MediaDeviceKind::Mic, "first-call"); }))
      << "the first call never took the mic";

  AudioSession::NotifyInterruptionBegan(); // another app's video takes the audio session
  const uint64_t hang = script.Inject(Fault{FaultDevice::Mic, FaultOp::Read, FaultAction::Hang});
  ASSERT_TRUE(WaitFor([&] { return script.Held(FaultDevice::Mic, FaultOp::Read) > 0; }))
      << "the capture thread never read the mic";

  engine.Stop();                           // hang up
  AudioSession::NotifyInterruptionEnded(); // the app is back in front: the session is resumed

  auto redial = engine.StartDuplex("redial", [](const MediaEngine::MediaPacket&) {});
  ASSERT_TRUE(redial) << (redial ? "" : redial.error().message);
  EXPECT_TRUE(WaitFor([&] { return Holds(devices, MediaDeviceKind::Speaker, "redial"); }))
      << "the redial has no speaker";
  // The ended call lets its devices go once its stop is stuck (1 s); the redial takes the mic past its handover wait
  // (1.5 s), at one of its device retries (every 100 ms).
  EXPECT_TRUE(WaitFor([&] { return Holds(devices, MediaDeviceKind::Mic, "redial"); }, 5s))
      << "G8: an ended call's audio thread that never returns keeps the mic from the next call";

  // The ended call's read returns at last: its late cleanup closes its own endpoints and takes nothing back.
  script.Remove(hang);
  EXPECT_TRUE(engine.WaitForRetiredSessions(5s)) << "the ended call never finished cleaning up";
  EXPECT_FALSE(Holds(devices, MediaDeviceKind::Mic, "first-call"));
  engine.Stop();
  EXPECT_TRUE(engine.WaitForRetiredSessions(5s)) << "a session never finished cleaning up";
  AudioSession::ClearInterruption();
}

// The dropped-tap finding: a speaker tap still queued when the call's media restarts (its io thread is inside a mic read
// that has not returned) runs in the restarted media; one queued in an ended call does not run in the next call.
TEST(DeviceFaultRouteTest, ASpeakerTapQueuedAtAMediaRestartRunsInTheRestartedMedia) {
  AudioSession::ClearInterruption();
  FaultScript script;
  MediaDeviceArbiter devices(std::make_unique<media_testing::FaultDeviceBackend>(script));
  MediaEngine engine(devices);
  std::atomic<int> taps{0};

  auto call = engine.StartDuplex("call", [](const MediaEngine::MediaPacket&) {});
  ASSERT_TRUE(call) << (call ? "" : call.error().message);
  ASSERT_TRUE(WaitFor([&] { return Holds(devices, MediaDeviceKind::Mic, "call"); })) << "the call never took the mic";
  const uint64_t hang = script.Inject(Fault{FaultDevice::Mic, FaultOp::Read, FaultAction::Hang});
  ASSERT_TRUE(WaitFor([&] { return script.Held(FaultDevice::Mic, FaultOp::Read) > 0; }))
      << "the capture thread never read the mic";

  engine.RequestAudioRouteChange([&taps] { ++taps; });
  EXPECT_EQ(engine.AudioRouteChangeState(), IMediaView::AudioRouteChange::Queued);
  engine.Stop(); // the call's media restarts
  auto restarted = engine.StartDuplex("call", [](const MediaEngine::MediaPacket&) {});
  ASSERT_TRUE(restarted) << (restarted ? "" : restarted.error().message);
  EXPECT_TRUE(WaitFor([&] { return taps.load() == 1; }, 5s)) << "the tap never reached the OS";

  // A tap queued in a call that ends is not the next call's (the restarted media's io thread is inside a read too).
  ASSERT_TRUE(WaitFor([&] { return script.Held(FaultDevice::Mic, FaultOp::Read) >= 2; }, 5s))
      << "the restarted media never read the mic";
  engine.RequestAudioRouteChange([&taps] { ++taps; });
  engine.Stop();
  auto next = engine.StartDuplex("next-call", [](const MediaEngine::MediaPacket&) {});
  ASSERT_TRUE(next) << (next ? "" : next.error().message);
  script.Remove(hang);
  std::this_thread::sleep_for(1s); // the next call's io thread steps every few ms
  EXPECT_EQ(taps.load(), 1) << "an ended call's tap ran in the next call";
  engine.Stop();
  EXPECT_TRUE(engine.WaitForRetiredSessions(5s)) << "a session never finished cleaning up";
}

} // namespace
} // namespace pp::media

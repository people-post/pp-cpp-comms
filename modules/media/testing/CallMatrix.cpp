#include "media/testing/CallMatrix.h"
#include "media/AudioSession.h"
#include "media/HearingMeter.h"
#include "media/MediaDeviceArbiter.h"
#include "media/MediaEngine.h"
#include "media/testing/PhoneCallRig.h"

#include <algorithm>
#include <future>
#include <optional>
#include <sstream>
#include <thread>

namespace pp::media::media_testing {
namespace {

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

/** M1: how long the ring waits for the call's hold, and then lets go (G15: 86 ms after the call's activation). */
constexpr milliseconds kRingReleaseWait{1000};
constexpr milliseconds kRingReleaseAfterCall{86};

int64_t MsSince(const Clock::time_point from) {
  return std::chrono::duration_cast<milliseconds>(Clock::now() - from).count();
}

/** Until `done`, at most `budget`; how long it took, or -1. */
int64_t TimeUntil(const std::function<bool()>& done, const milliseconds budget) {
  const auto from = Clock::now();
  for (;;) {
    if (done()) {
      return MsSince(from);
    }
    if (Clock::now() - from >= budget) {
      return -1;
    }
    std::this_thread::sleep_for(milliseconds(10));
  }
}

/** I2's read-out today: the OS has the session, or the engine says the mic is missing or gives nothing. */
bool EngineSaysSo(const MediaEngineHealth& health) {
  return AudioSession::IsInterrupted() || health.capture_lost || !health.capture_available ||
         health.mic_missing_ms > 0 || health.mic_silent_ms > 0 || health.session_taken_ms > 0;
}

/** The phone's engine decodes the far end's tone (PhoneCallRig::PhoneDecodesFar, from a health read). */
bool DecodesFar(const MediaEngineHealth& health, const int far_tone_hz) {
  for (const MediaStreamHealth& stream : health.streams) {
    if (stream.heard_tone_hz == far_tone_hz) {
      return true;
    }
  }
  return false;
}

std::string Hostages(const MediaDeviceArbiter& devices) {
  std::string out;
  for (const MediaDeviceKind kind : {MediaDeviceKind::Mic, MediaDeviceKind::Speaker}) {
    const MediaDeviceHealth health = devices.Health(kind);
    for (const std::string& holder : health.holders) {
      out += std::string(MediaDeviceKindName(kind)) + " held by " + holder + "; ";
    }
    if (!health.stuck.empty()) {
      out += std::string(MediaDeviceKindName(kind)) + " stuck: " + health.stuck + "; ";
    }
  }
  return out;
}

class CaseRun {
public:
  CaseRun(FaultScript& script, const LedgerSources& phone, const Disruption& disruption, const CallOwner& owner,
          const FaultBackendOptions backend, const MatrixBudgets& budgets)
      : rig_(script, backend), disruption_(disruption), owner_(owner), budgets_(budgets), ledger_(phone) {
    ledger_.devices = &rig_.Devices();
    ledger_.engine = &rig_.Phone();
  }

  CaseOutcome Run(const Moment moment) {
    switch (moment) {
      case Moment::Ringing: {
        // The ring holds the session; the answer in the app comes while it rings, and the ring stops after it.
        AudioSession::ActivateForRing();
        const auto began = Clock::now();
        if (!disruption_.begin(rig_.Phone())) {
          AudioSession::ReleaseRing();
          out_.applies = false;
          break;
        }
        std::this_thread::sleep_for(kRingBeforeAnswer);
        const bool started = Start("call:matrix");
        // G15's order: the call's activation, then the ring's release (86 ms later on the phone).
        TimeUntil([] { return !AudioSession::VoipHolders().empty(); }, kRingReleaseWait);
        std::this_thread::sleep_for(kRingReleaseAfterCall);
        AudioSession::ReleaseRing();
        if (started && FinishDisruption(began, /*heard_before=*/false)) {
          HangUpAndCheck();
        }
        break;
      }
      case Moment::Connecting:
        // Once the call holds the session, before it is heard: a start whose io thread had not yet claimed it made
        // the moment a race (Android's focus not yet asked, so a take was refused at random).
        if (!Start("call:matrix")) {
          break;
        }
        (void)TimeUntil([] { return !AudioSession::VoipHolders().empty(); }, kRingReleaseWait);
        if (Disrupt(/*heard_before=*/false)) {
          HangUpAndCheck();
        }
        break;
      case Moment::InCall:
        if (Start("call:matrix") && Heard() && Disrupt(/*heard_before=*/true)) {
          HangUpAndCheck();
        }
        break;
      case Moment::DuringReopen:
        if (Start("call:matrix") && Heard()) {
          rig_.Phone().RequestAudioDeviceReopen();
          if (Disrupt(/*heard_before=*/true)) {
            HangUpAndCheck();
          }
        }
        break;
      case Moment::DuringHangUp:
        if (Start("call:matrix") && Heard()) {
          // The disruption lands while the retired session cleans up.
          const auto from = Clock::now();
          rig_.Phone().Stop();
          out_.stop_call_ms = std::max(out_.stop_call_ms, MsSince(from));
          const bool began = disruption_.begin(rig_.Phone());
          WaitCleanup();
          if (!began) {
            out_.applies = false;
            break;
          }
          std::this_thread::sleep_for(milliseconds(300));
          disruption_.end(rig_.Phone());
          CheckAfterHangUp();
          NextCallHeard();
          StopCall();
        }
        break;
      case Moment::BetweenCalls:
        if (Start("call:first") && Heard()) {
          StopCall();
          if (!disruption_.begin(rig_.Phone())) {
            out_.applies = false;
            break;
          }
          std::this_thread::sleep_for(milliseconds(300));
          disruption_.end(rig_.Phone());
          NextCallHeard();
          HangUpAndCheck();
        }
        break;
      case Moment::AtRedial:
        if (Start("call:first") && Heard()) {
          StopCall();
          if (!disruption_.begin(rig_.Phone())) {
            out_.applies = false;
            break;
          }
          if (Start("call:redial") && FinishDisruption(Clock::now(), /*heard_before=*/false)) {
            HangUpAndCheck();
          }
        }
        break;
    }
    out_.i5 = !health_blocked_ && out_.start_call_ms <= budgets_.control.count() &&
              out_.stop_call_ms <= budgets_.control.count();
    if (out_.start_call_ms > budgets_.control.count() || out_.stop_call_ms > budgets_.control.count()) {
      Note("I5: start " + std::to_string(out_.start_call_ms) + " ms, stop " + std::to_string(out_.stop_call_ms) +
           " ms");
    }
    return out_;
  }

private:
  void Note(const std::string& text) { out_.detail += (out_.detail.empty() ? "" : "; ") + text; }

  std::string Heard2() {
    const std::optional<MediaEngineHealth> health = Health();
    return "phone hears far=" + std::to_string(rig_.PhoneHearsFar()) +
           " (decodes=" + (health ? std::to_string(DecodesFar(*health, rig_.Far().ToneHz())) : std::string("blocked")) +
           ") far hears phone=" + std::to_string(rig_.FarHearsPhone()) +
           " interrupted=" + std::to_string(AudioSession::IsInterrupted());
  }

  /**
   * The engine's health, read as a product's UI reads it: within the control budget (I5). When the read does not
   * return in time (a device call that never returns holds a lock it needs), I5 is red and nothing is returned; the
   * read finishes in the background once the disruption is over.
   */
  std::optional<MediaEngineHealth> Health() {
    if (health_read_.valid() && health_read_.wait_for(milliseconds(0)) != std::future_status::ready) {
      return std::nullopt; // the earlier read is still blocked
    }
    health_read_ = std::async(std::launch::async, [this] { return rig_.Phone().HealthSnapshot(); });
    if (health_read_.wait_for(budgets_.control) != std::future_status::ready) {
      if (!health_blocked_) {
        health_blocked_ = true;
        Note("I5: the engine's health read blocked for more than " + std::to_string(budgets_.control.count()) + " ms");
      }
      return std::nullopt;
    }
    return health_read_.get();
  }

  bool Start(const std::string& session_id) {
    if (owner_.before_start) {
      owner_.before_start();
    }
    const auto from = Clock::now();
    const std::string error = rig_.Start(session_id);
    out_.start_call_ms = std::max(out_.start_call_ms, MsSince(from));
    if (!error.empty()) {
      Note("start " + session_id + ": " + error);
      return false;
    }
    return true;
  }

  bool Heard() {
    out_.started = rig_.WaitBothHear(budgets_.start);
    if (!out_.started) {
      Note("not heard at the start: " + Heard2());
    }
    return out_.started;
  }

  void StopCall() {
    const auto from = Clock::now();
    rig_.Phone().Stop();
    out_.stop_call_ms = std::max(out_.stop_call_ms, MsSince(from));
    WaitCleanup();
  }

  void WaitCleanup() {
    if (!rig_.Stop(budgets_.clean_slate)) {
      Note("the hang-up's cleanup still runs after " + std::to_string(budgets_.clean_slate.count()) + " ms");
    }
    if (owner_.after_stop) {
      owner_.after_stop();
    }
    // The hearing checks hold their last reading (kHoldMs): the next call starts from silence, not from this one's.
    if (!rig_.WaitBothHear(milliseconds(HearingMeter::kHoldMs + 500), /*heard=*/false)) {
      Note("still heard after the hang-up: " + Heard2());
    }
  }

  /** The disruption starts, lasts, ends; I2 while it lasts, I1 after. False when the model refused it. */
  bool Disrupt(const bool heard_before) {
    const auto began = Clock::now();
    if (!disruption_.begin(rig_.Phone())) {
      out_.applies = false;
      StopCall();
      return false;
    }
    return FinishDisruption(began, heard_before);
  }

  bool FinishDisruption(const Clock::time_point began, const bool heard_before) {
    bool quiet = false;
    if (disruption_.takes_audio) {
      out_.honest_ms = TimeUntil(
          [&] {
            const std::optional<MediaEngineHealth> health = Health();
            return health && EngineSaysSo(*health);
          },
          budgets_.honest - std::chrono::duration_cast<milliseconds>(Clock::now() - began));
      // The take's silence, then its end: I1 is timed from a quiet call (the hearing check's hold is over).
      quiet = rig_.WaitBothHear(milliseconds(2000), /*heard=*/false);
      if (out_.honest_ms >= 0) {
        out_.i2 = true;
      } else if (!quiet && rig_.PhoneHearsFar() && rig_.FarHearsPhone()) {
        // Heard both ways past the hearing check's hold: the disruption did not take this call's audio (a CallKit
        // call starting wins over another app, a fault on a path the call does not use). Nothing to be honest about.
        Note("the audio was not taken");
      } else {
        out_.i2 = false;
        Note("I2: nothing says the audio cannot go");
      }
      if (!quiet && heard_before) {
        Note("still heard while taken: " + Heard2());
      }
    } else {
      std::this_thread::sleep_for(milliseconds(300));
    }
    disruption_.end(rig_.Phone());
    const auto ended = Clock::now();
    if (!quiet) {
      // A dead path shows only once the hearing check's hold is over.
      std::this_thread::sleep_for(milliseconds(HearingMeter::kHoldMs + 100));
    }
    const milliseconds budget = budgets_.recover + disruption_.end_delay;
    const int64_t waited = MsSince(ended);
    const int64_t more = TimeUntil([&] { return rig_.PhoneHearsFar() && rig_.FarHearsPhone(); },
                                   budget - milliseconds(std::min<int64_t>(waited, budget.count())));
    out_.recover_ms = more < 0 ? -1 : waited + more;
    out_.i1 = more >= 0 && rig_.KeepBothHearing();
    if (!*out_.i1) {
      Note("I1: " + Heard2());
    }
    return true;
  }

  /** M5–M6: the next call is heard both ways within a start's budget (I1 for the call after). */
  void NextCallHeard() {
    if (!Start("call:next")) {
      out_.i1 = false;
      return;
    }
    const auto from = Clock::now();
    out_.recover_ms = TimeUntil([&] { return rig_.PhoneHearsFar() && rig_.FarHearsPhone(); }, budgets_.start);
    out_.i1 = out_.recover_ms >= 0 && rig_.KeepBothHearing();
    if (!*out_.i1) {
      Note("I1 (the next call, " + std::to_string(MsSince(from)) + " ms): " + Heard2());
    }
  }

  void HangUpAndCheck() {
    StopCall();
    CheckAfterHangUp();
  }

  void CheckAfterHangUp() {
    out_.i4 = TimeUntil([&] { return Hostages(rig_.Devices()).empty(); }, budgets_.hostage) >= 0;
    if (!*out_.i4) {
      Note("I4: " + Hostages(rig_.Devices()));
    }
    const CrossCallLedger ledger = WaitForFreshLedger(ledger_, budgets_.clean_slate);
    out_.i3 = ledger == CrossCallLedger{};
    if (!*out_.i3) {
      std::string differences = LedgerDifferences(ledger);
      std::replace(differences.begin(), differences.end(), '\n', ' ');
      Note("I3: " + differences);
    }
  }

  PhoneCallRig rig_;
  /** A health read in flight (declared after the rig: destroyed, so joined, first). */
  std::future<MediaEngineHealth> health_read_;
  bool health_blocked_ = false;
  const Disruption& disruption_;
  const CallOwner& owner_;
  const MatrixBudgets& budgets_;
  LedgerSources ledger_;
  CaseOutcome out_;
};

const char* Mark(const std::optional<bool>& held) {
  return !held ? "-" : (*held ? "1" : "0");
}

} // namespace

const char* MomentName(const Moment moment) {
  switch (moment) {
    case Moment::Ringing:
      return "Ringing";
    case Moment::Connecting:
      return "Connecting";
    case Moment::InCall:
      return "InCall";
    case Moment::DuringReopen:
      return "DuringReopen";
    case Moment::DuringHangUp:
      return "DuringHangUp";
    case Moment::BetweenCalls:
      return "BetweenCalls";
    case Moment::AtRedial:
      return "AtRedial";
  }
  return "";
}

CaseOutcome RunMatrixCase(FaultScript& script, const LedgerSources& phone, const Disruption& disruption,
                          const Moment moment, const CallOwner& owner, const FaultBackendOptions backend,
                          const MatrixBudgets& budgets) {
  CaseRun run(script, phone, disruption, owner, backend, budgets);
  return run.Run(moment);
}

std::string DescribeOutcome(const CaseOutcome& outcome) {
  std::ostringstream out;
  if (!outcome.applies) {
    return "does not apply (the model refused the disruption here)";
  }
  out << "i1=" << Mark(outcome.i1) << " i2=" << Mark(outcome.i2) << " i3=" << Mark(outcome.i3)
      << " i4=" << Mark(outcome.i4) << " i5=" << Mark(outcome.i5) << " recover_ms=" << outcome.recover_ms
      << " honest_ms=" << outcome.honest_ms << " start_ms=" << outcome.start_call_ms
      << " stop_ms=" << outcome.stop_call_ms;
  if (!outcome.detail.empty()) {
    out << " | " << outcome.detail;
  }
  return out.str();
}

} // namespace pp::media::media_testing

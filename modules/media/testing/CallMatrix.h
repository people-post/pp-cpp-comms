#pragma once
// The matrix's runner (audio-resilience ar2): one disruption at one moment of a call, on the emulated phone in place
// (B4) with a far end (PhoneCallRig), measured against the invariants I1–I5. The runner measures; the tests decide
// what each case must hold (a known gap's invariant is expected red, DESIGN § Findings).
//
// One phone per process: the OS session is process-wide (AudioSession), so "two engines, one emulated phone each" is
// one phone and an Opus far end, which hears what the phone sends.

#include "media/testing/CrossCallLedger.h"
#include "media/testing/FaultDeviceBackend.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace pp::media {
class MediaEngine;
} // namespace pp::media

namespace pp::media::media_testing {

/**
 * M1–M7 (DESIGN § Moments). M1 here is the ring's session only (AudioSession::ActivateForRing, as the calls module's
 * ringtone takes it): the disruption begins while it rings, and the call is answered in the app kRingBeforeAnswer
 * later; the ring's own cases (its stream, D8) are the calls module's.
 */
enum class Moment { Ringing, Connecting, InCall, DuringReopen, DuringHangUp, BetweenCalls, AtRedial };

/** M1: from the disruption's start to the answer (G15: the answer came 1.2 s after a push's system call ended, which
 *  had ended about 0.1 s after it began). */
inline constexpr std::chrono::milliseconds kRingBeforeAnswer{1300};

const char* MomentName(Moment moment);

/** A disruption as a case plays it on the emulated phone. */
struct Disruption {
  std::string name;
  /** It starts; false when the model refuses it at this point (the case does not apply). Given the call's engine: a
   *  user's tap goes through it, as a product's does. */
  std::function<bool(MediaEngine&)> begin;
  /** It is over: the take ends, the user is back, the headset returns. */
  std::function<void(MediaEngine&)> end;
  /** It takes the call's audio while it lasts: I2 applies, and the call must go quiet first. */
  bool takes_audio = true;
  /** What I1 allows on top of its budget, counted from `end` (a late "ended" the model sends after it). */
  std::chrono::milliseconds end_delay{0};
};

/** Who owns the session (DESIGN § Who owns the session), as the product plays it around each call. */
struct CallOwner {
  /** Before each call's start (O2: CallKit owns the session and activates it). Empty: the product (O1, O3). */
  std::function<void()> before_start;
  /** After each call's hang-up (O2: CallKit deactivates it and gives the session back). */
  std::function<void()> after_stop;
};

/** The invariants' budgets (DESIGN § Invariants). */
struct MatrixBudgets {
  /** A call is heard both ways after its start. */
  std::chrono::milliseconds start{3000};
  /** I1: heard both ways again, from the disruption's end. */
  std::chrono::milliseconds recover{3000};
  /** I2: the engine says the audio cannot go, from the disruption's start. */
  std::chrono::milliseconds honest{2000};
  /** I3: the ledger fresh again, from the hang-up. */
  std::chrono::milliseconds clean_slate{3000};
  /** I4: no device held, from the hang-up. */
  std::chrono::milliseconds hostage{2000};
  /** I5: the engine's Start and Stop return. */
  std::chrono::milliseconds control{500};
};

/** One case's measurements; an invariant the moment does not ask is unset. */
struct CaseOutcome {
  /** The model refused the disruption here: nothing was measured. */
  bool applies = true;
  /** The call was heard both ways before the disruption (or at its first start). */
  bool started = false;
  std::optional<bool> i1;
  std::optional<bool> i2;
  std::optional<bool> i3;
  std::optional<bool> i4;
  std::optional<bool> i5;
  /** From the end to both directions heard again (-1: not within the budget). */
  int64_t recover_ms = -1;
  /** From the start to the engine saying so (-1: not within the budget). */
  int64_t honest_ms = -1;
  /** The slowest Start and Stop of the case. */
  int64_t start_call_ms = 0;
  int64_t stop_call_ms = 0;
  /** What was read when an invariant failed. */
  std::string detail;
};

/**
 * Runs `disruption` at `moment` on a call over `script`'s devices; `phone` is the emulated phone's ledger source
 * (its session's entries; the runner adds the call's arbiter and engine).
 */
CaseOutcome RunMatrixCase(FaultScript& script, const LedgerSources& phone, const Disruption& disruption, Moment moment,
                          const CallOwner& owner = {}, FaultBackendOptions backend = {},
                          const MatrixBudgets& budgets = {});

/** "i1=1 i2=- …" with the measured times, for a case's log line. */
std::string DescribeOutcome(const CaseOutcome& outcome);

/**
 * A matrix's two sets. CI runs the cases named in `ci` (a control at every moment, each finding's red moments, each
 * other variant once); the rest of the product, `!in_ci`, carries ctest's `matrix-full` label (DESIGN § The matrix).
 * Every name in `ci` must be a case: `MissingNames` lists those that are not.
 */
template <class Case>
std::vector<Case> MatrixSet(const std::vector<Case>& all, const std::set<std::string>& ci, const bool in_ci) {
  std::vector<Case> out;
  for (const Case& c : all) {
    if (ci.contains(c.name) == in_ci) {
      out.push_back(c);
    }
  }
  return out;
}

template <class Case>
std::vector<std::string> MissingNames(const std::vector<Case>& all, const std::set<std::string>& ci) {
  std::set<std::string> missing = ci;
  for (const Case& c : all) {
    missing.erase(c.name);
  }
  return {missing.begin(), missing.end()};
}

} // namespace pp::media::media_testing

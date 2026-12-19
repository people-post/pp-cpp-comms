#pragma once
// Seeded random sequences (audio-resilience B6): a call on an emulated iPhone (PhoneCallRig + EmulatedIosPhone) taken
// through a drawn list of steps from the three axes (the OS's disruptions, the app's lifecycle, the call's moments),
// under a drawn set of the emulator's rule variants, with I1–I5 checked after every step within its budget. A sequence
// is one line of text (FormatSequence) that replays it (ParseSequence); a failing one is minimised (MinimiseSequence:
// steps dropped while the same invariant still fails) and committed as a named case.
//
//   seed=17 rules=end:never,return:nothing,mic:works steps=call;app:background;take:other_app;take_ends;app:active

#include "media/testing/EmulatedIosPhone.h"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace pp::media::media_testing {

/** One step. Its `arg` is the taker, the app's state, on or off, the rewrite, or the system call's kind. */
enum class SequenceStepKind {
  /** The call starts (M2 → M3), or the redial after a hang-up (M7). */
  Call,
  /** The call ends (M5); its cleanup runs to its end (M6). */
  HangUp,
  /** The engine reopens its devices within the call (M4). */
  Reopen,
  /** The user's speaker tap (D3): `arg` 1 on, 0 off. */
  Speaker,
  /** D1: the IosTaker in `arg` takes the audio. */
  Take,
  /** D2: the take is over, its "ended" as the rules say (`arg` 1: no "ended" for this take, whatever the rules say). */
  TakeEnds,
  /** D5: the app's state (`arg`: EmulatedIosPhone::AppState). */
  App,
  /** D3: wired headphones (`arg` 1 in, 0 out). */
  Wired,
  /** D3: a Bluetooth headset (`arg` 1 connected, 0 gone). */
  Bluetooth,
  /** D4. */
  MediaReset,
  /** D8: the IosRewrite in `arg`. */
  Rewrite,
  /** D9: a system call not the call's own, shown and pending, reported; `arg` 1: the product tells the audio owner. */
  SystemCall,
  /** D9: it ends. */
  SystemCallEnds,
  /** Nothing happens for a while (the steady state between events). */
  Wait,
};

struct SequenceStep {
  SequenceStepKind kind = SequenceStepKind::Wait;
  int arg = 0;
  bool operator==(const SequenceStep&) const = default;
};

struct Sequence {
  /** The draw's seed (0 for a written sequence). */
  uint64_t seed = 0;
  IosRules rules;
  /** The backend has a voice-processing unit (Apple's VPIO), as an iPhone; else separate mic and speaker. */
  bool voice_pair = true;
  std::vector<SequenceStep> steps;
};

/** The draw's sizes. */
struct SequenceShape {
  int steps = 12;
};

/** A sequence drawn from `seed`: the rules' variants, then steps that make sense from where the call is (a take ends
 *  only while one is up; a hang-up only in a call). Weighted: takes and their ends (D1–D2), the app's state (D5) and
 *  the session's rewrites (D8) most. The same seed draws the same sequence. */
Sequence DrawSequence(uint64_t seed, const SequenceShape& shape = {});

/** One line: "seed=… rules=… steps=…" (rules: only those that differ from IosRules{}; "pair:separate" for separate
 *  devices). */
std::string FormatSequence(const Sequence& sequence);
std::optional<Sequence> ParseSequence(const std::string& text, std::string* error = nullptr);
/** The rules alone, as FormatSequence writes them ("end:never,mic:works"; "" for the defaults). */
std::string FormatIosRules(const IosRules& rules);
std::optional<IosRules> ParseIosRules(const std::string& text, std::string* error = nullptr);
std::string FormatStep(const SequenceStep& step);

/** I1–I5 after each step, within these budgets (CallMatrix's MatrixBudgets). */
struct SequenceBudgets {
  /** I1 at a call's start. */
  std::chrono::milliseconds start{3000};
  /** I1 after a step that disturbed a live call (plus the rules' own delays: a late "ended", a refusal after a
   *  system call). */
  std::chrono::milliseconds recover{3000};
  std::chrono::milliseconds honest{2000};
  std::chrono::milliseconds clean_slate{3000};
  std::chrono::milliseconds hostage{2000};
  std::chrono::milliseconds control{500};
};

/** The first invariant a run broke, at which step, and what the run saw. */
struct SequenceFailure {
  /** "I1".."I5", or "start" (a call's start returned an error). */
  std::string invariant;
  /** The step's index in the sequence's steps. */
  size_t step = 0;
  std::string detail;
};

struct SequenceOutcome {
  std::optional<SequenceFailure> failure;
  /** One line per step: the step, what was checked, how long it took. */
  std::vector<std::string> log;
  int64_t elapsed_ms = 0;
};

/** Runs `sequence` from a fresh call rig and phone, until its end or its first failure. A call still up at the end is
 *  hung up (and I3–I4 checked) as a last step. */
SequenceOutcome RunSequence(const Sequence& sequence, const SequenceBudgets& budgets = {});

/** Drops steps while a run still fails the same invariant (at most `runs` runs); returns the shortest found. */
Sequence MinimiseSequence(const Sequence& failing, const std::string& invariant, int runs = 40,
                          const SequenceBudgets& budgets = {});

} // namespace pp::media::media_testing

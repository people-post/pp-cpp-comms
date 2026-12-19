#include "media/testing/AudioSequence.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <ostream>
#include <string>
#include <vector>

namespace pp::media {
namespace {

// audio-resilience ar4 (B6): seeded random sequences on an emulated iPhone, I1–I5 after every step (AudioSequence.h).
// CI runs the named cases and a fixed few seeds; the ctest label ar4-random runs many more (`ctest -L ar4-random`; its
// count, first seed and length from PP_AR4_SEQUENCES, PP_AR4_SEED and PP_AR4_STEPS). A failing seed prints its
// sequence and its minimised form: the minimised line becomes a named case below, recorded red (kKnownReds) until its
// finding is fixed.

using media_testing::DrawSequence;
using media_testing::FormatSequence;
using media_testing::MinimiseSequence;
using media_testing::ParseSequence;
using media_testing::RunSequence;
using media_testing::Sequence;
using media_testing::SequenceOutcome;
using media_testing::SequenceShape;

struct NamedSequence {
  std::string name;
  std::string text;
};

void PrintTo(const NamedSequence& c, std::ostream* os) {
  *os << c.name;
}

/** A named case whose invariant is a known red: it runs and is logged, not asserted, until its finding is fixed. */
struct KnownRed {
  std::string name;
  std::string invariant;
  std::string finding;
};

const std::vector<KnownRed> kKnownReds = {};

std::optional<std::string> KnownFinding(const std::string& name, const std::string& invariant) {
  for (const KnownRed& red : kKnownReds) {
    if (red.name == name && red.invariant == invariant) {
      return red.finding;
    }
  }
  return std::nullopt;
}

void Print(const std::string& name, const Sequence& sequence, const SequenceOutcome& outcome) {
  std::printf("AR4 %s %s %lld ms: %s\n", name.c_str(), outcome.failure ? "red" : "held",
              static_cast<long long>(outcome.elapsed_ms), FormatSequence(sequence).c_str());
  for (const std::string& line : outcome.log) {
    std::printf("  %s\n", line.c_str());
  }
}

/** Runs one sequence; a red prints its minimised form (the named case to commit) and fails, unless known. */
void Check(const std::string& name, const Sequence& sequence, const bool minimise) {
  const SequenceOutcome outcome = RunSequence(sequence);
  Print(name, sequence, outcome);
  if (!outcome.failure) {
    return;
  }
  if (const auto finding = KnownFinding(name, outcome.failure->invariant)) {
    std::printf("AR4 known red %s %s (%s)\n", name.c_str(), outcome.failure->invariant.c_str(), finding->c_str());
    return;
  }
  std::string minimised = "(not minimised)";
  if (minimise) {
    minimised = FormatSequence(MinimiseSequence(sequence, outcome.failure->invariant));
    std::printf("AR4 minimised %s %s: %s\n", name.c_str(), outcome.failure->invariant.c_str(), minimised.c_str());
  }
  ADD_FAILURE() << name << " " << outcome.failure->invariant << " at step " << outcome.failure->step << ": "
                << outcome.failure->detail << "\n  replay: " << FormatSequence(sequence)
                << "\n  minimised: " << minimised;
}

// --- The text -----------------------------------------------------------------------------------------------------

TEST(AudioSequenceText, ADrawnSequenceReadsBackAsItself) {
  for (uint64_t seed = 1; seed <= 200; ++seed) {
    const Sequence drawn = DrawSequence(seed, SequenceShape{20});
    const std::string text = FormatSequence(drawn);
    std::string error;
    const std::optional<Sequence> read = ParseSequence(text, &error);
    ASSERT_TRUE(read) << error << " | " << text;
    EXPECT_EQ(FormatSequence(*read), text);
    EXPECT_EQ(read->steps, drawn.steps) << text;
  }
}

TEST(AudioSequenceText, TheSameSeedDrawsTheSameSequence) {
  EXPECT_EQ(FormatSequence(DrawSequence(7)), FormatSequence(DrawSequence(7)));
  EXPECT_NE(FormatSequence(DrawSequence(7)), FormatSequence(DrawSequence(8)));
}

TEST(AudioSequenceText, EverySequenceEndsWithARedialFromAQuietPhone) {
  for (uint64_t seed = 1; seed <= 200; ++seed) {
    const Sequence drawn = DrawSequence(seed);
    ASSERT_GE(drawn.steps.size(), 2u);
    EXPECT_EQ(media_testing::FormatStep(drawn.steps[drawn.steps.size() - 2]), "call") << FormatSequence(drawn);
    EXPECT_EQ(media_testing::FormatStep(drawn.steps.back()), "hangup") << FormatSequence(drawn);
  }
}

TEST(AudioSequenceText, ABadLineSaysWhy) {
  std::string error;
  EXPECT_FALSE(ParseSequence("seed=1 rules=end:sometimes steps=call", &error));
  EXPECT_NE(error.find("end:sometimes"), std::string::npos) << error;
  EXPECT_FALSE(ParseSequence("seed=1 rules= steps=call;dance", &error));
  EXPECT_NE(error.find("dance"), std::string::npos) << error;
}

// --- The runner catches and minimises ---------------------------------------------------------------------------------

// A budget nothing can meet (I5's control budget at 0 ms: no health read returns at once) makes every run red at its
// first step: the red names its invariant and step, and the minimiser keeps that invariant while it drops the rest.
TEST(AudioSequenceRunner, ARedIsMinimisedToTheStepThatBreaksIt) {
  media_testing::SequenceBudgets impossible;
  impossible.control = std::chrono::milliseconds(0);
  const std::optional<Sequence> sequence =
      ParseSequence("seed=0 rules= steps=wait;app:background;app:active;call;hangup;call;hangup");
  ASSERT_TRUE(sequence);
  const SequenceOutcome outcome = RunSequence(*sequence, impossible);
  ASSERT_TRUE(outcome.failure);
  EXPECT_EQ(outcome.failure->invariant, "I5");
  EXPECT_EQ(outcome.failure->step, 0u);
  const Sequence minimised = MinimiseSequence(*sequence, "I5", 10, impossible);
  EXPECT_LE(minimised.steps.size(), 1u) << FormatSequence(minimised);
}

// --- Named cases (DESIGN § B6: a failing seed, minimised, becomes one) ----------------------------------------------

const std::vector<NamedSequence> kNamed = {
    // 2026-11-19 (README § Why): in a call (M3) the app goes to the background, another app's video takes the audio,
    // it ends with no "ended" ever, the app comes back; the call must come back, and so must the redial (M7) — under
    // each R4 variant for the mic in the background.
    {"Nov19MicFails",
     "seed=0 rules=end:never,return:nothing "
     "steps=call;app:background;take:other_app;wait;wait;wait;take_ends;app:active;hangup;call;"
     "hangup"},
    {"Nov19MicSilent",
     "seed=0 rules=end:never,return:nothing,mic:silent "
     "steps=call;app:background;take:other_app;wait;wait;wait;take_ends;app:active;"
     "hangup;call;hangup"},
    {"Nov19MicWorks",
     "seed=0 rules=end:never,return:nothing,mic:works "
     "steps=call;app:background;take:other_app;wait;wait;wait;take_ends;app:active;"
     "hangup;call;hangup"},
    // The same, the app back while the video still plays: its activation takes the audio back (R1), and the video's
    // end sends nothing.
    {"Nov19BackFirst",
     "seed=0 rules=end:never,return:nothing,mic:works steps=call;app:background;take:other_app;wait;wait;"
     "app:active;wait;take_ends:no_ended;hangup;call;hangup"},
    // D8 × M3: someone else in the process rewrites the live call's session; the call comes back, and the redial.
    {"RewriteToPlaybackInCall", "seed=0 rules= steps=call;rewrite:playback;hangup;call;hangup"},
    {"RewriteToSpeakerInCall", "seed=0 rules= steps=call;rewrite:speaker;hangup;call;hangup"},
    {"RewriteDeactivatedInCall", "seed=0 rules= steps=call;rewrite:deactivated;hangup;call;hangup"},
    {"RewriteToEarpieceInCall", "seed=0 rules= steps=call;rewrite:earpiece;hangup;call;hangup"},
    // Seed 5020, minimised: the session deactivated while the app is inactive, on the speaker with a headset
    // connected; at the return nothing repairs it until the starvation reopen (about 1 s), inside I1's budget. Its
    // red was the runner's (a reading held from before), fixed; kept for the slow path it takes.
    {"Seed5020DeactivatedWhileInactive",
     "seed=5020 rules= steps=call;speaker:on;bt:on;app:inactive;rewrite:deactivated;app:active;hangup;call;hangup"},
    // Seed 7033, minimised (G19): with the app inactive, the route's resume reopens the voice unit; a deactivation by
    // someone else in the process inside the unit's warm-up left the call dead, and nothing said so (I2). Fixed: the
    // unit's callbacks stop, the session taken is told and repaired from the activation.
    {"Seed7033DeactivatedInTheWarmUp",
     "seed=7033 rules= steps=call;app:inactive;take:route_disconnected;wait;rewrite:deactivated;app:active;hangup;call;"
     "hangup"},
    // The same under R19's other variant: a start on the inactive session reports it ('!pla'), and that report is the
    // fact as well.
    {"Seed7033DeactivatedStartReports",
     "seed=7033 rules=start_inactive:reports steps=call;app:inactive;take:route_disconnected;wait;rewrite:deactivated;"
     "app:active;hangup;call;hangup"},
    // D8 × M3 under R19's report, the app in front.
    {"RewriteDeactivatedInCallStartReports",
     "seed=0 rules=start_inactive:reports steps=call;rewrite:deactivated;hangup;call;hangup"},
};

class AudioSequenceNamed : public ::testing::TestWithParam<NamedSequence> {};

TEST_P(AudioSequenceNamed, Holds) {
  std::string error;
  const std::optional<Sequence> sequence = ParseSequence(GetParam().text, &error);
  ASSERT_TRUE(sequence) << error;
  Check(GetParam().name, *sequence, /*minimise=*/false);
}

INSTANTIATE_TEST_SUITE_P(Ar4, AudioSequenceNamed, ::testing::ValuesIn(kNamed),
                         [](const ::testing::TestParamInfo<NamedSequence>& info) { return info.param.name; });

// --- Drawn ------------------------------------------------------------------------------------------------------------

/** CI's seeds: fixed, so a red is the change's, and replayable from the log. */
constexpr uint64_t kCiSeeds[] = {1, 2, 3, 4};

class AudioSequenceSeed : public ::testing::TestWithParam<uint64_t> {};

TEST_P(AudioSequenceSeed, Holds) {
  Check("seed" + std::to_string(GetParam()), DrawSequence(GetParam()), /*minimise=*/true);
}

INSTANTIATE_TEST_SUITE_P(Ar4, AudioSequenceSeed, ::testing::ValuesIn(kCiSeeds),
                         [](const ::testing::TestParamInfo<uint64_t>& info) {
                           return "Seed" + std::to_string(info.param);
                         });

uint64_t FromEnv(const char* name, const uint64_t fallback) {
  const char* value = std::getenv(name);
  return value && *value ? std::strtoull(value, nullptr, 10) : fallback;
}

// The ctest label ar4-random (the lab's nightly): PP_AR4_SEQUENCES sequences (default 25) from seed PP_AR4_SEED
// (default 1000) on, PP_AR4_STEPS steps each (default 24). Each red is minimised and printed ("AR4 minimised").
TEST(AudioSequenceRandom, Holds) {
  const uint64_t count = FromEnv("PP_AR4_SEQUENCES", 25);
  const uint64_t first = FromEnv("PP_AR4_SEED", 1000);
  const int steps = static_cast<int>(FromEnv("PP_AR4_STEPS", 24));
  for (uint64_t seed = first; seed < first + count; ++seed) {
    Check("seed" + std::to_string(seed), DrawSequence(seed, SequenceShape{steps}), /*minimise=*/true);
  }
}

// One line replayed (PP_AR4_REPLAY="seed=… rules=… steps=…"), minimised when PP_AR4_MINIMISE=1; skipped without it.
TEST(AudioSequenceRandom, Replay) {
  const char* text = std::getenv("PP_AR4_REPLAY");
  if (!text || !*text) {
    GTEST_SKIP() << "PP_AR4_REPLAY is not set";
  }
  std::string error;
  const std::optional<Sequence> sequence = ParseSequence(text, &error);
  ASSERT_TRUE(sequence) << error;
  Check("replay", *sequence, FromEnv("PP_AR4_MINIMISE", 0) != 0);
}

} // namespace
} // namespace pp::media

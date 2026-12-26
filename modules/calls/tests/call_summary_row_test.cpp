// The transcript's call row: who started it (side), voice or video (icon), duration or outcome.
#include "calls/CallSummaryRow.h"
#include "calls/CallTypes.h"

#include "core/types/Localized.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include "calls/types/Names.h"

namespace pp::calls {
namespace {

constexpr bool kOurs = true;
constexpr bool kTheirs = false;

CallSummaryRow Row(bool ours, CallMediaMode mode, CallOutcome outcome, std::optional<int64_t> duration_ms,
                   bool group = false, bool started = false) {
  CallSummaryDetail detail;
  detail.call_id = "call:row";
  detail.media_mode = mode;
  detail.outcome = outcome;
  detail.duration_ms = duration_ms;
  detail.group = group;
  detail.started = started;
  return CallSummaryRowOf(detail, ours);
}

TEST(CallSummaryRowTest, OurCompletedVoiceCallIsOursWithItsDuration) {
  const auto row = Row(kOurs, CallMediaMode::Voice, CallOutcome::Completed, 71'000);
  EXPECT_TRUE(row.ours);
  EXPECT_FALSE(row.video);
  EXPECT_TRUE(row.connected);
  EXPECT_EQ(row.outcome, CallSummaryRow::Outcome::Connected);
  EXPECT_EQ(row.duration, "1:11");
}

TEST(CallSummaryRowTest, TheirVideoCallSitsOnTheirSide) {
  const auto row = Row(kTheirs, CallMediaMode::Video, CallOutcome::Completed, 56'000);
  EXPECT_FALSE(row.ours);
  EXPECT_TRUE(row.video);
  EXPECT_TRUE(row.connected);
  EXPECT_EQ(row.duration, "0:56");
}

TEST(CallSummaryRowTest, OutcomesWithoutADurationAreNotConnected) {
  for (CallOutcome outcome :
       {CallOutcome::Missed, CallOutcome::Cancelled, CallOutcome::Declined, CallOutcome::Failed}) {
    const auto row = Row(kTheirs, CallMediaMode::Voice, outcome, std::nullopt);
    EXPECT_FALSE(row.connected);
    EXPECT_NE(row.outcome, CallSummaryRow::Outcome::Connected);
    EXPECT_TRUE(row.duration.empty());
  }
}

// Which word a side sees (the GUI says it): an unanswered call is "no answer" to its starter and "missed" to the
// other side; a decline is the peer's to its starter.
TEST(CallSummaryRowTest, EachSideSeesItsOwnOutcome) {
  using Outcome = CallSummaryRow::Outcome;
  EXPECT_EQ(Row(kOurs, CallMediaMode::Voice, CallOutcome::Missed, std::nullopt).outcome, Outcome::NoAnswer);
  EXPECT_EQ(Row(kTheirs, CallMediaMode::Voice, CallOutcome::Missed, std::nullopt).outcome, Outcome::Missed);
  EXPECT_EQ(Row(kOurs, CallMediaMode::Voice, CallOutcome::Declined, std::nullopt).outcome, Outcome::DeclinedByPeer);
  EXPECT_EQ(Row(kTheirs, CallMediaMode::Voice, CallOutcome::Declined, std::nullopt).outcome, Outcome::Declined);
  EXPECT_EQ(Row(kTheirs, CallMediaMode::Voice, CallOutcome::Cancelled, std::nullopt).outcome, Outcome::Missed);
}

// A call to the reader that never reached them is news (unread, notice), and its starter's send wakes them with it:
// one rule for both sides. A call they took or turned down is not, nor is a group call (each side keeps its own).
TEST(CallSummaryRowTest, AMissedCallIsNewsToTheCalleeAndWakesIt) {
  for (const CallOutcome outcome : {CallOutcome::Completed, CallOutcome::Missed, CallOutcome::Cancelled,
                                    CallOutcome::Declined, CallOutcome::Failed}) {
    const bool missed = outcome != CallOutcome::Completed && outcome != CallOutcome::Declined;
    CallSummaryDetail detail;
    detail.outcome = outcome;
    EXPECT_EQ(CallSummaryIsNewsToCallee(detail), missed) << static_cast<int>(outcome);
    detail.group = true;
    EXPECT_FALSE(CallSummaryIsNewsToCallee(detail)) << "a group call's summary is local";
  }
}

// A group call's line is this device's own: the side is whether we started the call, whoever is asked.
TEST(CallSummaryRowTest, AGroupsLineIsOnTheSideOfWhoStartedTheCall) {
  using Outcome = CallSummaryRow::Outcome;
  for (const bool ours : {kOurs, kTheirs}) {
    const auto started = Row(ours, CallMediaMode::Voice, CallOutcome::Missed, std::nullopt, true, true);
    EXPECT_TRUE(started.group);
    EXPECT_TRUE(started.ours);
    EXPECT_EQ(started.outcome, Outcome::NoAnswer);
    const auto asked = Row(ours, CallMediaMode::Voice, CallOutcome::Missed, std::nullopt, true, false);
    EXPECT_FALSE(asked.ours);
    EXPECT_EQ(asked.outcome, Outcome::Missed);
    EXPECT_EQ(Row(ours, CallMediaMode::Voice, CallOutcome::Declined, std::nullopt, true, true).outcome,
              Outcome::Declined)
        << "our own user's no, never a peer's";
  }
}

// The line in words, where nothing draws the row: a word of its own for each side, outcome and medium.
TEST(CallSummaryRowTest, TheLineSaysTheCallFromTheReadersSide) {
  CallSummaryDetail detail;
  detail.media_mode = CallMediaMode::Voice;
  detail.outcome = CallOutcome::Missed;
  EXPECT_EQ(CallSummaryLine(detail, kOurs), Localized("call.summary.no_answer_voice"));
  EXPECT_EQ(CallSummaryLine(detail, kTheirs), Localized("call.summary.missed_voice"));
  detail.media_mode = CallMediaMode::Video;
  detail.outcome = CallOutcome::Declined;
  EXPECT_EQ(CallSummaryLine(detail, kOurs), Localized("call.summary.declined_by_peer_video"));
  EXPECT_EQ(CallSummaryLine(detail, kTheirs), Localized("call.summary.declined_video"));
  SetTranslator([](std::string_view key, const TextArgs& args) {
    const auto duration = args.find("duration");
    return std::string(key) + (duration == args.end() ? "" : " " + duration->second);
  });
  detail.outcome = CallOutcome::Completed;
  detail.duration_ms = 3'661'000;
  EXPECT_EQ(CallSummaryLine(detail, kOurs), "call.summary.outgoing_video 1:01:01");
  detail.group = true;
  EXPECT_EQ(CallSummaryLine(detail, kTheirs), "call.summary.group_video 1:01:01");
  SetTranslator({});
}

} // namespace
} // namespace pp::calls

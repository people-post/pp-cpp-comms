#include "calls/CallSummaryRow.h"

#include "core/types/Localized.h"

#include <cstdio>
#include <map>
#include <string>
#include <utility>
#include "calls/types/Names.h"

namespace pp::calls {

namespace {

std::string FormatDurationMs(const int64_t duration_ms) {
  if (duration_ms < 0) {
    return {};
  }
  const int64_t total_sec = duration_ms / 1000;
  const int64_t hours = total_sec / 3600;
  const int64_t mins = (total_sec % 3600) / 60;
  const int64_t secs = total_sec % 60;
  char buf[32];
  if (hours > 0) {
    std::snprintf(buf, sizeof(buf), "%lld:%02lld:%02lld", static_cast<long long>(hours), static_cast<long long>(mins),
                  static_cast<long long>(secs));
  } else {
    std::snprintf(buf, sizeof(buf), "%lld:%02lld", static_cast<long long>(mins), static_cast<long long>(secs));
  }
  return buf;
}

} // namespace

std::string CallSummaryLine(const CallSummaryDetail& summary, const bool ours) {
  const std::string media = summary.media_mode == CallMediaMode::Video ? "_video" : "_voice";
  const std::string duration = summary.duration_ms ? FormatDurationMs(*summary.duration_ms) : std::string();
  auto line = [&](const std::string& key, std::map<std::string, std::string> args = {}) {
    return Localized("call.summary." + key + media, args);
  };

  if (summary.group) {
    // Written by this device, about its own user's part in the call.
    switch (summary.outcome) {
      case CallOutcome::Completed:
        return line("group", {{"duration", duration}});
      case CallOutcome::Missed:
      case CallOutcome::Cancelled:
        return line(summary.started ? (summary.outcome == CallOutcome::Missed ? "group_no_answer" : "group_cancelled")
                                    : "group_missed");
      case CallOutcome::Declined:
        return line("group_declined");
      case CallOutcome::Failed:
        return line("group_failed");
    }
    return line("group_failed");
  }
  switch (summary.outcome) {
    case CallOutcome::Completed:
      return line(ours ? "outgoing" : "incoming", {{"duration", duration}});
    case CallOutcome::Missed:
      return line(ours ? "no_answer" : "missed");
    case CallOutcome::Cancelled:
      return line(ours ? "cancelled" : "missed");
    case CallOutcome::Declined:
      return line(ours ? "declined_by_peer" : "declined");
    case CallOutcome::Failed:
      return line("failed");
  }
  return line("failed");
}

CallSummaryRow CallSummaryRowOf(const CallSummaryDetail& summary, const bool ours) {
  CallSummaryRow row;
  // A group summary is always written by this device (about its own part): the side is whether we
  // started the call. A 1:1 summary is the starter's message.
  row.ours = summary.group ? summary.started : ours;
  row.video = summary.media_mode == CallMediaMode::Video;
  row.connected = summary.outcome == CallOutcome::Completed && summary.duration_ms.has_value();
  row.group = summary.group;
  using Outcome = CallSummaryRow::Outcome;
  switch (summary.outcome) {
    case CallOutcome::Completed:
      row.outcome = summary.duration_ms ? Outcome::Connected : Outcome::Failed;
      row.duration = summary.duration_ms ? FormatDurationMs(*summary.duration_ms) : std::string();
      break;
    case CallOutcome::Missed:
      row.outcome = (summary.group ? summary.started : row.ours) ? Outcome::NoAnswer : Outcome::Missed;
      break;
    case CallOutcome::Cancelled:
      row.outcome = (summary.group ? summary.started : row.ours) ? Outcome::Cancelled : Outcome::Missed;
      break;
    case CallOutcome::Declined:
      row.outcome = !summary.group && row.ours ? Outcome::DeclinedByPeer : Outcome::Declined;
      break;
    case CallOutcome::Failed:
      row.outcome = Outcome::Failed;
      break;
  }
  return row;
}

bool CallSummaryIsNewsToCallee(const CallSummaryDetail& summary) {
  if (summary.group) {
    return false;
  }
  // Failed counts too: the caller tried and this side never knew. (A call that merged into another or was answered on
  // another device of ours writes no summary at all, PlanCallSummary, so a Failed one on the wire is a real failure.)
  return summary.outcome == CallOutcome::Missed || summary.outcome == CallOutcome::Cancelled ||
         summary.outcome == CallOutcome::Failed;
}

} // namespace pp::calls

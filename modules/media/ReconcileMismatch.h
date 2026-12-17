#pragma once
// One mismatch between what a call wants of a device and what the OS has (AR006, DESIGN § Device reconciliation):
// when it began, the repairs tried, the backoff before the next, whether it is to be told (I2), and its log line and
// metric. Pure apart from its log and metric lines: the caller observes, repairs and passes the time.

#include "common/ShareableLine.h"
#include "media/AudioSession.h"

#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include "media/types/Names.h"

namespace pp::media {

class ReconcileMismatch {
public:
  /** The first repair waits this long after the last; each next one twice as long, up to kMaxBackoffMs. */
  static constexpr int64_t kFirstBackoffMs = 1000;
  static constexpr int64_t kMaxBackoffMs = 30000;
  /** Told (I2) after this many repairs, or this long. */
  static constexpr int kReportAfterRepairs = 3;
  static constexpr int64_t kReportAfterMs = 10000;

  /**
   * `device`: a fixed word for the metric ("session", "focus", "mic", "route"); `wanted`: what the call wants.
   * `leave_after_unchanged` (0: never): after this many repairs in a row that each left the OS with the same
   * `observed`, the OS is taken to keep that state itself: it is left alone (still told, I2) until it changes
   * (another rewrite, repaired at once) or goes (AR014).
   */
  ReconcileMismatch(logging::ShareWord device, std::string wanted, int leave_after_unchanged = 0);

  /**
   * The mismatch is seen at `now_ms`: the OS has `observed`. True when a repair is due now (the first sighting, or
   * the backoff ran out): the caller runs `action` and the attempt is counted and logged
   * (`reconcile <device> wanted=… observed=… action=… attempt=n`).
   */
  bool Seen(int64_t now_ms, const std::string& observed, const char* action);
  /** Not seen any more: mended (logged and counted once, when it was seen). */
  void Gone(int64_t now_ms);
  /** An OS notice, or a change of what is wanted: the next sighting repairs at once. */
  void ResetBackoff();
  /** The call ended: a mismatch still there is counted as given up. */
  void End(int64_t now_ms);

  bool Active() const { return since_ms_ >= 0; }
  /** Left alone: repairs changed nothing `leave_after_unchanged` times in a row. */
  bool Left() const { return left_; }
  /** Seen for kReportAfterMs, or repaired kReportAfterRepairs times and still there: to be told (I2). */
  bool Reported(int64_t now_ms) const;
  /** The oldest of `mismatches` that is to be told at `now_ms`, as the session's report; none when none is. */
  static std::optional<AudioSession::ReconcileReport> OldestReported(
      int64_t now_ms, std::initializer_list<const ReconcileMismatch*> mismatches);

  /** When it began (-1: not seen). */
  int64_t SinceMs() const { return since_ms_; }
  int Attempts() const { return attempts_; }
  const std::string& Observed() const { return observed_; }

private:
  void Finish(int64_t now_ms, logging::ShareWord outcome);

  logging::ShareWord device_;
  std::string wanted_;
  int leave_after_unchanged_ = 0;
  std::string observed_;
  /** What the OS had when the last repair ran, and how many repairs in a row found it unchanged since the one before. */
  std::string repaired_observed_;
  int unchanged_ = 0;
  bool left_ = false;
  int64_t since_ms_ = -1;
  int64_t next_repair_ms_ = 0;
  int64_t backoff_ms_ = kFirstBackoffMs;
  int attempts_ = 0;
};

} // namespace pp::media

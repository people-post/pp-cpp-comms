#include "media/ReconcileMismatch.h"
#include "common/Metrics.h"
#include "common/Logger.h"
#include "common/LogText.h"

#include <algorithm>
#include <utility>
#include "media/types/Names.h"

namespace pp::media {

namespace {

logging::Logger& ReconcileLog() {
  static logging::Logger log = logging::getLogger("AudioReconcile");
  return log;
}

} // namespace

ReconcileMismatch::ReconcileMismatch(const logging::ShareWord device, std::string wanted,
                                     const int leave_after_unchanged)
    : device_(device), wanted_(std::move(wanted)), leave_after_unchanged_(leave_after_unchanged) {}

bool ReconcileMismatch::Seen(const int64_t now_ms, const std::string& observed, const char* action) {
  if (since_ms_ < 0) {
    since_ms_ = now_ms;
    next_repair_ms_ = now_ms;
    backoff_ms_ = kFirstBackoffMs;
    attempts_ = 0;
  }
  observed_ = observed;
  if (left_) {
    if (observed == repaired_observed_) {
      return false;
    }
    // Something else changed it since: a rewrite, repaired at once.
    left_ = false;
    unchanged_ = 0;
    next_repair_ms_ = now_ms;
    backoff_ms_ = kFirstBackoffMs;
  }
  if (now_ms < next_repair_ms_) {
    return false;
  }
  if (attempts_ > 0 && observed == repaired_observed_) {
    ++unchanged_;
  } else {
    unchanged_ = 0;
  }
  if (leave_after_unchanged_ > 0 && unchanged_ >= leave_after_unchanged_) {
    left_ = true;
    ReconcileLog().info << "reconcile " << pp::logging::LogId(device_.view())
                        << " left as the OS keeps it: wanted=" << wanted_ << " observed=" << observed << " after "
                        << attempts_ << " repairs that changed nothing";
    return false;
  }
  repaired_observed_ = observed;
  ++attempts_;
  next_repair_ms_ = now_ms + backoff_ms_;
  backoff_ms_ = std::min(backoff_ms_ * 2, kMaxBackoffMs);
  ReconcileLog().info << "reconcile " << pp::logging::LogId(device_.view()) << " wanted=" << wanted_
                      << " observed=" << observed << " action=" << action << " attempt=" << attempts_;
  return true;
}

void ReconcileMismatch::Gone(const int64_t now_ms) {
  if (since_ms_ < 0) {
    return;
  }
  ReconcileLog().info << "reconcile " << pp::logging::LogId(device_.view()) << " mended after " << (now_ms - since_ms_)
                      << "ms attempts=" << attempts_;
  Finish(now_ms, "mended");
}

void ReconcileMismatch::ResetBackoff() {
  next_repair_ms_ = 0;
  backoff_ms_ = kFirstBackoffMs;
}

void ReconcileMismatch::End(const int64_t now_ms) {
  if (since_ms_ < 0) {
    return;
  }
  ReconcileLog().warning << "reconcile " << pp::logging::LogId(device_.view()) << " still " << observed_
                         << " at the call's end after " << (now_ms - since_ms_) << "ms attempts=" << attempts_;
  Finish(now_ms, "gave_up");
}

bool ReconcileMismatch::Reported(const int64_t now_ms) const {
  return since_ms_ >= 0 && (attempts_ >= kReportAfterRepairs || now_ms - since_ms_ >= kReportAfterMs);
}

std::optional<AudioSession::ReconcileReport> ReconcileMismatch::OldestReported(
    const int64_t now_ms, const std::initializer_list<const ReconcileMismatch*> mismatches) {
  const ReconcileMismatch* oldest = nullptr;
  for (const ReconcileMismatch* mismatch : mismatches) {
    if (mismatch->Reported(now_ms) && (oldest == nullptr || mismatch->since_ms_ < oldest->since_ms_)) {
      oldest = mismatch;
    }
  }
  if (oldest == nullptr) {
    return std::nullopt;
  }
  return AudioSession::ReconcileReport{std::string(oldest->device_.view()), oldest->observed_, oldest->since_ms_};
}

void ReconcileMismatch::Finish(const int64_t now_ms, const logging::ShareWord outcome) {
  logging::MetricsLine("device.reconcile")
      .Add("device", device_)
      .Add("outcome", outcome)
      .Add("ms", now_ms - since_ms_)
      .Add("attempts", attempts_)
      .Emit();
  since_ms_ = -1;
  attempts_ = 0;
  observed_.clear();
  repaired_observed_.clear();
  unchanged_ = 0;
  left_ = false;
  ResetBackoff();
}

} // namespace pp::media

#include "media/ReconcileMismatch.h"
#include "core/base/Metrics.h"
#include "common/Logger.h"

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

ReconcileMismatch::ReconcileMismatch(const ShareWord device, std::string wanted)
    : device_(device), wanted_(std::move(wanted)) {}

bool ReconcileMismatch::Seen(const int64_t now_ms, const std::string& observed, const char* action) {
  if (since_ms_ < 0) {
    since_ms_ = now_ms;
    next_repair_ms_ = now_ms;
    backoff_ms_ = kFirstBackoffMs;
    attempts_ = 0;
  }
  observed_ = observed;
  if (now_ms < next_repair_ms_) {
    return false;
  }
  ++attempts_;
  next_repair_ms_ = now_ms + backoff_ms_;
  backoff_ms_ = std::min(backoff_ms_ * 2, kMaxBackoffMs);
  ReconcileLog().info << "reconcile " << device_.view() << " wanted=" << wanted_ << " observed=" << observed
                      << " action=" << action << " attempt=" << attempts_;
  return true;
}

void ReconcileMismatch::Gone(const int64_t now_ms) {
  if (since_ms_ < 0) {
    return;
  }
  ReconcileLog().info << "reconcile " << device_.view() << " mended after " << (now_ms - since_ms_)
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
  ReconcileLog().warning << "reconcile " << device_.view() << " still " << observed_ << " at the call's end after "
                         << (now_ms - since_ms_) << "ms attempts=" << attempts_;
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

void ReconcileMismatch::Finish(const int64_t now_ms, const ShareWord outcome) {
  MetricsLine("device.reconcile")
      .Add("device", device_)
      .Add("outcome", outcome)
      .Add("ms", now_ms - since_ms_)
      .Add("attempts", attempts_)
      .Emit();
  since_ms_ = -1;
  attempts_ = 0;
  observed_.clear();
  ResetBackoff();
}

} // namespace pp::media

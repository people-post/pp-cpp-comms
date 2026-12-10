#include "live/hub/LiveRelayPath.h"

#include <algorithm>
#include <utility>
#include "live/types/Names.h"

namespace pp::live {

// --- The migrate flight -----------------------------------------------------------------------------------------------

uint64_t LiveRelayPath::ClaimFlight() {
  const uint64_t gen = generation_.fetch_add(1, std::memory_order_acq_rel) + 1;
  flight_gen_ = gen;
  in_flight_ = true;
  return gen;
}

uint64_t LiveRelayPath::JoinFlight() {
  flight_gen_ = Generation();
  in_flight_ = true;
  return flight_gen_;
}

bool LiveRelayPath::EndFlight(const uint64_t gen) {
  if (!IsGenerationCurrent(gen)) {
    return false;
  }
  ReleaseFlight();
  return true;
}

bool LiveRelayPath::EndOwnedFlight(const uint64_t gen) {
  if (!OwnsFlight(gen)) {
    return false;
  }
  ReleaseFlight();
  return true;
}

void LiveRelayPath::LeaveRelay() {
  attached_relay_.clear();
  attaching_relay_.clear();
}

LiveRelayPath::DialStart LiveRelayPath::BeginDial(const std::string& relay) {
  if (!dialing_relay_.empty()) {
    return dialing_relay_ == relay ? DialStart::SameRelay : DialStart::OtherRelay;
  }
  dialing_relay_ = relay;
  log().info << "dial relay=" << relay << " session=" << session_;
  return DialStart::Started;
}

void LiveRelayPath::EndDial(const std::string& relay) {
  if (!dialing_relay_.empty() && dialing_relay_ == relay) {
    dialing_relay_.clear();
  }
}

bool LiveRelayPath::HoldNext(NextTake take) {
  if (next_) {
    if (take.version < next_->version) {
      return false; // the group has moved on since that word
    }
    if (take.version == next_->version && take.kind == NextTake::Kind::Attach && next_->kind == NextTake::Kind::Move) {
      return false; // a notice does not replace the product's own move
    }
  }
  next_ = std::move(take);
  return true;
}

std::optional<LiveRelayPath::NextTake> LiveRelayPath::TakeNext() {
  return std::exchange(next_, std::nullopt);
}

void LiveRelayPath::ClearNext(const std::optional<NextTake::Kind> only) {
  if (next_ && (!only || next_->kind == *only)) {
    next_.reset();
  }
}

// --- The attach wait --------------------------------------------------------------------------------------------------

void LiveRelayPath::BeginAttachWait() {
  attach_waiting_ = true;
  attach_deadline_ms_ = clock_.NowMs() + policy_.AttachWait(session_).count();
  ArmAttachWaitTimer();
}

void LiveRelayPath::ClearAttachWait() {
  CancelAttachWaitTimer();
  attach_waiting_ = false;
  attach_deadline_ms_ = 0;
}

void LiveRelayPath::CancelAttachWaitTimer() {
  ++attach_armed_; // a deadline already queued is stale
  outbox_.Cancel(attach_timer_);
}

void LiveRelayPath::ArmAttachWaitTimer() {
  CancelAttachWaitTimer();
  if (attach_deadline_ms_ <= 0) {
    return;
  }
  const int64_t delay = std::max<int64_t>(0, attach_deadline_ms_ - clock_.NowMs());
  attach_timer_ =
      outbox_.After(std::chrono::milliseconds(delay), live_relay_path_event::AttachWaitDue{++attach_armed_});
}

bool LiveRelayPath::OnAttachWaitDue(const live_relay_path_event::AttachWaitDue& due) {
  if (due.armed != attach_armed_) {
    return false;
  }
  attach_timer_ = 0;
  return true;
}

// --- The seat's recovery ----------------------------------------------------------------------------------------------

bool LiveRelayPath::QuickAttemptsSpent() const {
  return attempts_ >= SeatRecovery().quick_attempts;
}

int LiveRelayPath::BeginAttempt() {
  ++attempts_;
  attempt_in_flight_ = true;
  return attempts_;
}

LiveRetryAfterFailure LiveRelayPath::AttemptFailed(const int attempt) {
  const LiveRecovery recovery = SeatRecovery();
  if (attempts_ >= recovery.quick_attempts) {
    return LiveRetryAfterFailure::SteadyPace;
  }
  (void)outbox_.After(recovery.BackoffAfter(attempt), live_relay_path_event::RetryDue{.steady = false});
  return LiveRetryAfterFailure::Backoff;
}

std::chrono::milliseconds LiveRelayPath::SteadyRetry() const {
  return SeatRecovery().steady_retry;
}

void LiveRelayPath::ScheduleSteadyRetry() {
  steady_pending_ = outbox_.After(SteadyRetry(), live_relay_path_event::RetryDue{.steady = true}) != 0;
}

bool LiveRelayPath::OnRetryDue(const live_relay_path_event::RetryDue& due) {
  if (due.steady) {
    steady_pending_ = false;
  }
  return due.steady;
}

bool LiveRelayPath::RestartRecovery() {
  const bool stopped = QuickAttemptsSpent() && !attempt_in_flight_;
  attempts_ = 0;
  return stopped;
}

void LiveRelayPath::ResetRecovery() {
  attempts_ = 0;
  attempt_in_flight_ = false;
}

// --- The seat's announce ----------------------------------------------------------------------------------------------

void LiveRelayPath::Announce(const LiveSeatNotice& notice) {
  signals_.Send(session_, {}, notice);
  (void)outbox_.After(kLiveSeatAnnounceRepeat, live_relay_path_event::AnnounceDue{notice});
}

void LiveRelayPath::OnAnnounceDue(const live_relay_path_event::AnnounceDue& due, const bool seated,
                                  const uint32_t local_stream) {
  // The session may have moved since (another relay, a later joiner's re-pick, V050): never announce the old seat.
  if (!seated || attached_relay_ != due.notice.relay_peer_id || local_stream != due.notice.stream_id) {
    return;
  }
  signals_.Send(session_, {}, due.notice);
}

} // namespace pp::live

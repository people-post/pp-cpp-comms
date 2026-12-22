#include "live/LiveMediaClaim.h"
#include "live/types/Names.h"
#include "common/LogText.h"

namespace pp::live {
LiveMediaClaim::LiveMediaClaim() {
  redirectLogger("CallMediaSeat");
}

void LiveMediaClaim::SetTeardownHooks(TopologyStoppedFn topology_stopped, StopEngineFn stop_engine) {
  std::lock_guard lock(mu_);
  topology_stopped_ = std::move(topology_stopped);
  stop_engine_ = std::move(stop_engine);
}

LiveMediaClaim::Token LiveMediaClaim::Acquire(const std::string& session_id) {
  if (session_id.empty()) {
    return {};
  }
  std::string release_other;
  {
    std::lock_guard lock(mu_);
    if (bound_session_id_ == session_id) {
      Token out;
      out.epoch = epoch_;
      out.session_id = bound_session_id_;
      return out;
    }
    if (!bound_session_id_.empty()) {
      release_other = bound_session_id_;
      bound_session_id_.clear();
    }
  }
  // Prior bind: force teardown before bumping epoch (awaited/ordered). Do not use the
  // epoch-guarded async path — that would race NoteStart on the new call.
  if (!release_other.empty()) {
    log().info << "Acquire releasing prior call_id=" << pp::logging::LogId(release_other)
               << " for=" << pp::logging::LogId(session_id);
    InvokeTeardown(release_other, /*epoch_at_post=*/0, /*force=*/true);
  }

  Token out;
  {
    std::lock_guard lock(mu_);
    ++epoch_;
    bound_session_id_ = session_id;
    out.epoch = epoch_;
    out.session_id = session_id;
    log().info << "Acquire call_id=" << pp::logging::LogId(session_id) << " epoch=" << epoch_;
  }
  return out;
}

void LiveMediaClaim::Release(const std::string& session_id) {
  uint64_t epoch_at_post = 0;
  std::string target = session_id;
  {
    std::lock_guard lock(mu_);
    if (target.empty()) {
      target = bound_session_id_;
    }
    epoch_at_post = epoch_;
    if (target.empty() || bound_session_id_ == target) {
      bound_session_id_.clear();
    }
    // Epoch stays put — NoteStart/Acquire bump to invalidate in-flight Stop.
    log().info << "Release call_id=" << pp::logging::LogId(target) << " epoch=" << epoch_at_post
               << " bound_now=" << pp::logging::LogId(bound_session_id_);
    // A stale Leave/Ended for an *older* call (relay inbox replays them on every poll) must not stop the engine that a
    // live, different call is holding.
    if (!bound_session_id_.empty() && bound_session_id_ != target) {
      log().info << "Release ignored: seat held by another call bound=" << pp::logging::LogId(bound_session_id_)
                 << " release=" << pp::logging::LogId(target);
      return;
    }
  }
  InvokeTeardown(target, epoch_at_post, /*force=*/false);
}

void LiveMediaClaim::Release(const Token& token) {
  if (token.session_id.empty()) {
    return;
  }
  {
    std::lock_guard lock(mu_);
    if (token.epoch != epoch_) {
      log().info << "Release skip stale token call_id=" << pp::logging::LogId(token.session_id)
                 << " token_epoch=" << token.epoch << " seat_epoch=" << epoch_;
      return;
    }
  }
  Release(token.session_id);
}

void LiveMediaClaim::NoteStart(const std::string& session_id) {
  if (session_id.empty()) {
    return;
  }
  std::lock_guard lock(mu_);
  ++epoch_;
  if (bound_session_id_ != session_id) {
    bound_session_id_ = session_id;
    log().info << "NoteStart bind call_id=" << pp::logging::LogId(session_id) << " epoch=" << epoch_;
    return;
  }
  log().info << "NoteStart call_id=" << pp::logging::LogId(session_id) << " epoch=" << epoch_;
}

bool LiveMediaClaim::IsBound(const std::string& session_id) const {
  std::lock_guard lock(mu_);
  return !session_id.empty() && bound_session_id_ == session_id;
}

bool LiveMediaClaim::MatchesToken(const Token& token) const {
  std::lock_guard lock(mu_);
  return !token.session_id.empty() && token.session_id == bound_session_id_ && token.epoch == epoch_;
}

bool LiveMediaClaim::AllowsPathOp(const Token& token) const {
  std::lock_guard lock(mu_);
  return !token.session_id.empty() && token.session_id == bound_session_id_;
}

std::string LiveMediaClaim::BoundSessionId() const {
  std::lock_guard lock(mu_);
  return bound_session_id_;
}

uint64_t LiveMediaClaim::Epoch() const {
  std::lock_guard lock(mu_);
  return epoch_;
}

LiveMediaClaim::Token LiveMediaClaim::CurrentToken() const {
  std::lock_guard lock(mu_);
  Token t;
  t.epoch = epoch_;
  t.session_id = bound_session_id_;
  return t;
}

void LiveMediaClaim::InvokeTeardown(const std::string& session_id, uint64_t epoch_at_post, bool force) {
  TopologyStoppedFn topo;
  StopEngineFn stop;
  {
    std::lock_guard lock(mu_);
    topo = topology_stopped_;
    stop = stop_engine_;
  }
  if (topo) {
    topo(session_id);
  }
  if (!stop) {
    return;
  }
  // Passive: the seat's callers run on the calls owner, so the stop runs here, before any start
  // that follows it in the same step.
  stop(session_id, epoch_at_post, force);
}

} // namespace pp::live

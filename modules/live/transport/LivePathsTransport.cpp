#include "live/transport/LivePathsTransport.h"

#include "live/types/LiveProtocol.h"
#include "mesh/l4/shared/ProductChannelPolicies.h"

#include <chrono>
#include <future>
#include <thread>
#include "live/types/Names.h"

namespace pp::live {
namespace {

using Clock = std::chrono::steady_clock;

} // namespace

mesh::LivePathProtocol LivePathsTransport::Protocol() {
  return mesh::LivePathProtocol{
      .protocol_id = kLivePairProtocolId,
      .policies = {pp::amp::CallMediaControlChannelPolicy(), pp::amp::CallMediaChannelPolicy()}};
}

LivePathsTransport::LivePathsTransport(std::shared_ptr<mesh::LivePaths> paths, pp::amp::AmpGuest lane,
                                       const pp::adp::Clock& timer_clock)
    : legs_(std::move(paths), lane, timer_clock) {}

LivePathsTransport::~LivePathsTransport() {
  alive_->store(false, std::memory_order_release);
  Stop();
}

void LivePathsTransport::Start() {
  if (started_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  legs_.Start();
}

void LivePathsTransport::Stop() {
  if (!started_.exchange(false, std::memory_order_acq_rel)) {
    return;
  }
  legs_.Stop();
  std::lock_guard lock(mu_);
  active_leg_ = {};
  active_params_ = {};
}

void LivePathsTransport::SetInboundHandler(LiveInboundHandler handler) {
  legs_.SetInboundHandler(
      [this, alive = alive_, handler = std::move(handler)](LivePairConnectParams params, LiveInboundAnswer answer) {
        {
          std::lock_guard lock(mu_);
          active_params_ = params;
        }
        if (!handler) {
          answer(std::move(params), {}); // no key: NACK
          return;
        }
        handler(std::move(params),
                [this, alive, answer = std::move(answer)](LivePairConnectParams answered, LivePairCallbacks cbs) {
                  if (alive->load(std::memory_order_acquire)) {
                    std::lock_guard lock(mu_);
                    active_params_ = answered; // leg id is assigned after the answer; refresh via PrimaryLinkId()
                  }
                  answer(std::move(answered), std::move(cbs));
                });
      });
}

void LivePathsTransport::ClearInboundHandler() {
  legs_.ClearInboundHandler();
}

LiveLinkId LivePathsTransport::ActiveLinkId() const {
  std::lock_guard lock(mu_);
  if (active_leg_ && legs_.IsLinkActive(active_leg_)) {
    return active_leg_;
  }
  return legs_.PrimaryLinkId();
}

bool LivePathsTransport::IsActive() const {
  return legs_.IsActive();
}

LivePairConnectParams LivePathsTransport::ActiveParams() const {
  {
    std::lock_guard lock(mu_);
    if (!active_params_.session_id.empty()) {
      return active_params_;
    }
  }
  return legs_.ActiveParams();
}

LivePairSessionPhase LivePathsTransport::Phase() const {
  return legs_.Phase();
}

void LivePathsTransport::MigrateTo(const LiveLinkKind kind, std::function<void(Roe<void>)> done) {
  const LiveLinkId leg = ActiveLinkId();
  if (!leg) {
    if (done) {
      done(Error("call-media migrate: no active leg"));
    }
    return;
  }
  legs_.MigrateLinkToKind(leg, kind, std::move(done));
}

void LivePathsTransport::SetAutoMigrateToDirect(const bool allow) {
  legs_.SetAutoMigrateToDirect(allow);
}

LiveLinkKind LivePathsTransport::StandbyLinkKind() const {
  const LiveLinkId leg = ActiveLinkId();
  return leg ? legs_.PathState(leg).standby_kind : LiveLinkKind::Unknown;
}

void LivePathsTransport::AddStandby(const LiveLinkKind kind, std::function<void(Roe<void>)> done) {
  const LiveLinkId leg = ActiveLinkId();
  if (!leg) {
    if (done) {
      done(Error("call-media standby: no active leg"));
    }
    return;
  }
  legs_.AddStandbyLinkOfKind(leg, kind, std::move(done));
}

std::string LivePathsTransport::ActiveRemotePeerId() const {
  return legs_.ActiveRemotePeerId();
}

LiveLinkCounters LivePathsTransport::ActiveLinkCounters() const {
  return legs_.ActiveLinkCounters();
}

LiveLinkKind LivePathsTransport::ActiveLinkKind() const {
  return legs_.ActiveLinkKind();
}

void LivePathsTransport::Detach(const std::string& session_id) {
  legs_.DetachSession(session_id);
  ForgetSession(session_id);
}

void LivePathsTransport::DetachUnlessActive(const std::string& session_id) {
  // The leg's phase is read under the lock a peer's hello is admitted under (LivePairLegs).
  legs_.DetachSessionUnlessActive(session_id);
}

void LivePathsTransport::DetachAll() {
  legs_.DetachAll();
  std::lock_guard lock(mu_);
  active_leg_ = {};
}

void LivePathsTransport::HangUp(const std::string& session_id) {
  legs_.HangUpSession(session_id);
  ForgetSession(session_id);
}

void LivePathsTransport::ForgetSession(const std::string& session_id) {
  if (session_id.empty()) {
    return;
  }
  std::lock_guard lock(mu_);
  if (active_params_.session_id == session_id) { // else the transport has moved on: that call's leg stays
    active_leg_ = {};
  }
}

void LivePathsTransport::ConnectAsync(const LivePairConnectParams& params, LivePairCallbacks callbacks,
                                      std::function<void(LiveTransportRoe)> on_done, int timeout_ms) {
  if (!started_.load(std::memory_order_acquire)) {
    if (on_done) {
      on_done(LiveTransportFailure::Of(LiveTransportErr::NotStarted, "amp call-media transport not started"));
    }
    return;
  }
  // Only a finished leg short-circuits. A same-call bundle still in hello / AwaitingMedia is joined
  // by StartLink (AdoptOutboundIntoExisting) and completes when it reaches MediaReady or fails —
  // reporting ok here made glare/loss half-handshakes look connected: InCall with no media, no
  // retry (hard-lab CGNAT stack, delay 80 ms + 1 % loss, 2026-09-24).
  if (Phase() == LivePairSessionPhase::MediaReady) {
    if (on_done) {
      on_done({});
    }
    return;
  }

  {
    std::lock_guard lock(mu_);
    active_params_ = params;
  }

  const LiveLinkId leg_id = legs_.StartLink(
      params, std::move(callbacks),
      [this, on_done = std::move(on_done)](LiveTransportRoe result) mutable {
        if (result) {
          std::lock_guard lock(mu_);
          active_leg_ = legs_.PrimaryLinkId();
        }
        if (on_done) {
          on_done(std::move(result));
        }
      },
      timeout_ms);
  {
    std::lock_guard lock(mu_);
    active_leg_ = leg_id;
  }
}

LiveTransportRoe LivePathsTransport::Connect(const LivePairConnectParams& params, LivePairCallbacks callbacks,
                                             int timeout_ms) {
  auto result_promise = std::make_shared<std::promise<LiveTransportRoe>>();
  auto result_future = result_promise->get_future();
  auto settled = std::make_shared<std::atomic<bool>>(false);

  auto finish = [settled, result_promise](LiveTransportRoe value) {
    if (settled->exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    try {
      result_promise->set_value(std::move(value));
    } catch (const std::future_error&) {
    }
  };

  ConnectAsync(
      params, std::move(callbacks), [finish](LiveTransportRoe result) { finish(std::move(result)); }, timeout_ms);

  // The mesh's driver thread drives Amp meanwhile (a hand-driven harness uses ConnectAsync).
  const auto deadline = Clock::now() + std::chrono::milliseconds(std::max(timeout_ms, 1));
  while (Clock::now() < deadline) {
    if (result_future.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready) {
      break;
    }
    if (IsActive()) {
      finish(LiveTransportRoe());
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  if (result_future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
    if (!IsActive()) {
      Detach(params.session_id);
    }
    finish(LiveTransportFailure::Of(LiveTransportErr::Timeout, "amp call-media connect timed out"));
  }
  return result_future.get();
}

Roe<void> LivePathsTransport::SendAudio(const std::vector<uint8_t>& opus_payload, const uint32_t seq,
                                        const uint8_t mark) {
  const LiveLinkId id = ActiveLinkId();
  if (!id) {
    return Error("amp call-media: no active leg");
  }
  return legs_.SendAudio(id, opus_payload, seq, mark);
}

Roe<void> LivePathsTransport::SendMedia(const uint8_t channel, const std::vector<uint8_t>& payload, const uint32_t seq,
                                        const uint8_t mark, const uint64_t instance, const uint32_t capture_ts) {
  const LiveLinkId id = ActiveLinkId();
  if (!id) {
    return Error("amp call-media: no active leg");
  }
  return legs_.SendMedia(id, channel, payload, seq, mark, instance, capture_ts);
}

Roe<void> LivePathsTransport::SendData(const uint8_t channel, const uint16_t lifetime_ms,
                                       const std::vector<uint8_t>& message) {
  const LiveLinkId id = ActiveLinkId();
  if (!id) {
    return Error("amp call-media: no active leg");
  }
  return legs_.SendData(id, channel, lifetime_ms, message);
}

Roe<void> LivePathsTransport::SendNote(const std::string& session_id, const std::vector<uint8_t>& note) {
  return legs_.SendNote(session_id, note);
}

Roe<void> LivePathsTransport::AskData(const uint8_t channel, const std::vector<uint32_t>& seqs) {
  const LiveLinkId id = ActiveLinkId();
  if (!id) {
    return Error("amp call-media: no active leg");
  }
  return legs_.AskData(id, channel, seqs);
}

void LivePathsTransport::StepData() {
  if (const LiveLinkId id = ActiveLinkId()) {
    legs_.StepData(id);
  }
}

std::optional<int64_t> LivePathsTransport::DataDueInMs() const {
  const LiveLinkId id = ActiveLinkId();
  return id ? legs_.DataDueInMs(id) : std::nullopt;
}

} // namespace pp::live

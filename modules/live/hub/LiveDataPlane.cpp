#include "live/hub/LiveDataPlane.h"

#include <utility>
#include "live/types/Names.h"

namespace pp::live {

void LiveDataPlane::SetHandlers(OnMessage on_message, OnLost on_lost) {
  std::lock_guard lock(mu_);
  on_message_ = std::move(on_message);
  on_lost_ = std::move(on_lost);
}

void LiveDataPlane::Enable(const uint8_t channel) {
  std::lock_guard lock(mu_);
  channels_.insert(static_cast<uint8_t>(channel & 0x0F));
}

std::vector<uint8_t> LiveDataPlane::Channels() const {
  std::lock_guard lock(mu_);
  return {channels_.begin(), channels_.end()};
}

bool LiveDataPlane::Any() const {
  std::lock_guard lock(mu_);
  return !channels_.empty();
}

bool LiveDataPlane::OnFrame(const LiveDataVia via, const uint32_t stream_id, const uint8_t channel,
                            const uint64_t instance, const uint32_t seq, const std::span<const uint8_t> plain,
                            const int64_t now_ms) {
  auto payload = DecodeLiveDataPayload(plain);
  if (!payload) {
    return false;
  }
  OnMessage on_message;
  {
    std::lock_guard lock(mu_);
    if (!channels_.contains(channel)) {
      return false; // a channel this application does not use
    }
    via_[stream_id] = via;
    on_message = on_message_;
  }
  if (!receiver_.OnFrame(stream_id, channel, instance, seq, payload->lifetime_ms, now_ms)) {
    return false;
  }
  if (on_message) {
    on_message(LiveDataMessage{stream_id, channel, seq, std::move(payload->message)});
  }
  return true;
}

LiveDataPlane::Asks LiveDataPlane::Tick(const int64_t now_ms) {
  LiveDataReceiver::Step step = receiver_.Tick(now_ms);
  Asks asks;
  OnLost on_lost;
  {
    std::lock_guard lock(mu_);
    for (auto& ask : step.ask) {
      const auto it = via_.find(ask.stream_id);
      ((it != via_.end() && it->second == LiveDataVia::Pair) ? asks.pair : asks.relay).push_back(std::move(ask));
    }
    on_lost = on_lost_;
  }
  if (on_lost) {
    for (const auto& loss : step.lost) {
      on_lost(loss);
    }
  }
  return asks;
}

std::optional<int64_t> LiveDataPlane::NextDueMs() const {
  return receiver_.NextDueMs();
}

void LiveDataPlane::Forget(const uint32_t stream_id) {
  receiver_.Forget(stream_id);
  std::lock_guard lock(mu_);
  via_.erase(stream_id);
}

} // namespace pp::live

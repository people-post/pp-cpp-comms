#include "media/testing/AudioCallRig.h"

#include "media/HearingMeter.h"

#include <algorithm>
#include <utility>

namespace pp::media::media_testing {

namespace {

/** Stream ids the relay gives the participants (1 is never a publisher: the engine drops it). */
constexpr uint32_t kFirstStreamId = 100;
/** The relay keeps at most this many packets waiting (a participant gone deaf must not grow it without bound). */
constexpr size_t kMaxQueued = 4096;

} // namespace

AudioCallRig::AudioCallRig(const size_t count, const FaultBackendOptions options) : options_(options) {
  for (size_t i = 0; i < count && i < kHearingToneHz.size(); ++i) {
    auto p = std::make_unique<Participant>();
    p->tone_hz = kHearingToneHz[i];
    p->stream_id = kFirstStreamId + static_cast<uint32_t>(i);
    p->script.SetMicSignal(Tone(p->tone_hz));
    p->devices = std::make_unique<MediaDeviceArbiter>(std::make_unique<FaultDeviceBackend>(p->script, options_));
    p->engine = std::make_unique<MediaEngine>(*p->devices);
    p->engine->SetHearingCheck(true);
    participants_.push_back(std::move(p));
  }
  relay_ = std::thread([this] { Deliver(); });
}

AudioCallRig::~AudioCallRig() {
  for (auto& p : participants_) {
    p->script.Heal(); // nothing stays held while the engines stop
  }
  {
    std::lock_guard lock(mu_);
    stopping_ = true;
  }
  cv_.notify_all();
  relay_.join();
  for (auto& p : participants_) {
    p->engine->Stop();
    (void)p->engine->WaitForRetiredSessions(std::chrono::seconds(5));
  }
}

std::string AudioCallRig::Start(const size_t index) {
  auto started = participants_[index]->engine->StartDuplex("call:" + std::to_string(index),
                                                           [this, index](const MediaPacket& packet) {
                                                             std::lock_guard lock(mu_);
                                                             if (queue_.size() < kMaxQueued) {
                                                               queue_.push_back(Delivery{index, packet});
                                                             }
                                                             cv_.notify_one();
                                                           });
  return started ? std::string() : started.error().message;
}

std::string AudioCallRig::StartAll() {
  for (size_t i = 0; i < participants_.size(); ++i) {
    std::string error = Start(i);
    if (!error.empty()) {
      return error;
    }
  }
  return {};
}

bool AudioCallRig::Stop(const size_t index, const std::chrono::milliseconds budget) {
  participants_[index]->engine->Stop();
  return participants_[index]->engine->WaitForRetiredSessions(budget);
}

bool AudioCallRig::Hears(const size_t listener, const size_t speaker) const {
  const Participant& from = *participants_[speaker];
  const MediaEngineHealth health = participants_[listener]->engine->HealthSnapshot();
  for (const MediaStreamHealth& stream : health.streams) {
    if (stream.stream_id == from.stream_id) {
      return stream.heard_tone_hz == from.tone_hz;
    }
  }
  return false;
}

bool AudioCallRig::WaitHears(const size_t listener, const size_t speaker, const std::chrono::milliseconds within,
                             const bool heard) const {
  const auto deadline = std::chrono::steady_clock::now() + within;
  for (;;) {
    if (Hears(listener, speaker) == heard) {
      return true;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
}

bool AudioCallRig::WaitAllHearEachOther(const std::chrono::milliseconds within) const {
  const auto deadline = std::chrono::steady_clock::now() + within;
  for (size_t listener = 0; listener < participants_.size(); ++listener) {
    for (size_t speaker = 0; speaker < participants_.size(); ++speaker) {
      if (listener == speaker) {
        continue;
      }
      const auto left =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
      if (!WaitHears(listener, speaker, std::max(left, std::chrono::milliseconds(0)))) {
        return false;
      }
    }
  }
  return true;
}

void AudioCallRig::Deliver() {
  for (;;) {
    Delivery next;
    {
      std::unique_lock lock(mu_);
      cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
      if (stopping_) {
        return;
      }
      next = std::move(queue_.front());
      queue_.pop_front();
    }
    next.packet.stream_id = participants_[next.from]->stream_id;
    for (size_t to = 0; to < participants_.size(); ++to) {
      if (to != next.from) {
        participants_[to]->engine->OnInboundPacket(next.packet);
      }
    }
  }
}

} // namespace pp::media::media_testing

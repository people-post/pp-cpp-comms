#include "media/testing/PhoneCallRig.h"
#include "common/Utilities.h"
#include "mesh/types/MediaChannel.h"

#include <opus.h>

#include <cmath>
#include <numbers>
#include <vector>

namespace pp::media::media_testing {

namespace {

constexpr int kRate = 48000;
/** The engine's packet length (MediaEngine.cpp kPacketMs). */
constexpr int kPacketMs = 40;
constexpr int kPacketSamples = kRate * kPacketMs / 1000;

template <typename Pred>
bool WaitFor(const std::chrono::milliseconds within, Pred pred) {
  const auto deadline = std::chrono::steady_clock::now() + within;
  for (;;) {
    if (pred()) {
      return true;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
}

} // namespace

FarEnd::FarEnd(const int tone_hz, std::function<void(const MediaPacket&)> send)
    : tone_hz_(tone_hz), send_(std::move(send)) {
  int err = 0;
  encoder_ = opus_encoder_create(kRate, 1, OPUS_APPLICATION_VOIP, &err);
  decoder_ = opus_decoder_create(kRate, 1, &err);
}

FarEnd::~FarEnd() {
  Stop();
  opus_encoder_destroy(encoder_);
  opus_decoder_destroy(decoder_);
}

void FarEnd::Start() {
  if (running_.exchange(true)) {
    return;
  }
  {
    std::lock_guard lock(rx_mu_);
    meter_ = HearingMeter();
    last_fed_ms_ = 0;
  }
  sender_ = std::thread([this] { SendLoop(); });
}

void FarEnd::Stop() {
  running_.store(false);
  if (sender_.joinable()) {
    sender_.join();
  }
}

void FarEnd::SendLoop() {
  const MicSignal tone = Tone(tone_hz_);
  std::vector<int16_t> pcm(kPacketSamples);
  std::vector<uint8_t> out(1500);
  const auto started = std::chrono::steady_clock::now();
  uint64_t first = 0;
  uint32_t seq = 0;
  auto next = started;
  while (running_.load()) {
    tone(pcm.data(), kPacketSamples, kRate, first);
    const int n = opus_encode(encoder_, pcm.data(), kPacketSamples, out.data(), static_cast<int>(out.size()));
    if (n > 0) {
      MediaPacket packet;
      packet.stream_id = 0; // the phone's side of the relay sets it
      packet.channel_id = mesh::kMediaChannelAudio;
      packet.seq = ++seq;
      packet.instance = 0x5eed;
      packet.capture_ts = static_cast<uint32_t>(first * 1000 / kRate);
      packet.payload.assign(out.begin(), out.begin() + n);
      send_(packet);
    }
    first += kPacketSamples;
    next += std::chrono::milliseconds(kPacketMs);
    std::this_thread::sleep_until(next);
  }
}

void FarEnd::Receive(const MediaPacket& packet) {
  if (packet.channel_id != mesh::kMediaChannelAudio || packet.payload.empty()) {
    return;
  }
  std::vector<int16_t> pcm(static_cast<size_t>(kRate) * 120 / 1000);
  std::lock_guard lock(rx_mu_);
  const int n = opus_decode(decoder_, packet.payload.data(), static_cast<int>(packet.payload.size()), pcm.data(),
                            static_cast<int>(pcm.size()), 0);
  if (n > 0) {
    last_fed_ms_ = util::MonotonicNowMs();
    meter_.Feed(pcm.data(), static_cast<size_t>(n), last_fed_ms_);
  }
}

HearingMeter::Reading FarEnd::Heard() const {
  std::lock_guard lock(rx_mu_);
  HearingMeter::Reading reading = meter_.Read();
  // Nothing received for a while reads as not heard (the meter only moves when fed).
  if (util::MonotonicNowMs() - last_fed_ms_ > HearingMeter::kHoldMs) {
    reading.tone_hz = 0;
  }
  return reading;
}

PhoneCallRig::PhoneCallRig(FaultScript& script, const FaultBackendOptions options) : script_(script) {
  script_.SetMicSignal(Tone(kHearingToneHz[0]));
  devices_ = std::make_unique<MediaDeviceArbiter>(std::make_unique<FaultDeviceBackend>(script_, options));
  engine_ = std::make_unique<MediaEngine>(*devices_);
  engine_->SetHearingCheck(true);
  far_ = std::make_unique<FarEnd>(kHearingToneHz[1], [this](const MediaPacket& packet) {
    MediaPacket in = packet;
    in.stream_id = kFarStreamId;
    engine_->OnInboundPacket(in);
  });
}

PhoneCallRig::~PhoneCallRig() {
  script_.Heal();
  far_->Stop();
  engine_->Stop();
  (void)engine_->WaitForRetiredSessions(std::chrono::seconds(5));
}

std::string PhoneCallRig::Start(const std::string& session_id) {
  script_.ResetPlayed(); // each call is heard from its own audio, not from the hearing check's last reading
  auto started = engine_->StartDuplex(session_id, [this](const MediaPacket& packet) { far_->Receive(packet); });
  if (!started) {
    return started.error().message;
  }
  far_->Start();
  return {};
}

bool PhoneCallRig::Stop(const std::chrono::milliseconds budget) {
  far_->Stop();
  engine_->Stop();
  return engine_->WaitForRetiredSessions(budget);
}

bool PhoneCallRig::PhoneHearsFar() const {
  return script_.Played().tone_hz == far_->ToneHz(); // what its speaker played, not only what it decoded
}

bool PhoneCallRig::PhoneDecodesFar() const {
  const MediaEngineHealth health = engine_->HealthSnapshot();
  for (const MediaStreamHealth& stream : health.streams) {
    if (stream.stream_id == kFarStreamId) {
      return stream.heard_tone_hz == far_->ToneHz();
    }
  }
  return false;
}

bool PhoneCallRig::FarHearsPhone() const {
  return far_->Heard().tone_hz == kHearingToneHz[0];
}

bool PhoneCallRig::WaitBothHear(const std::chrono::milliseconds within, const bool heard) const {
  return WaitFor(within, [&] { return PhoneHearsFar() == heard && FarHearsPhone() == heard; });
}

bool PhoneCallRig::KeepBothHearing(const std::chrono::milliseconds span) const {
  const auto until = std::chrono::steady_clock::now() + span;
  while (std::chrono::steady_clock::now() < until) {
    if (!PhoneHearsFar() || !FarHearsPhone()) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return true;
}

bool PhoneCallRig::WaitPhoneHearsFar(const std::chrono::milliseconds within, const bool heard) const {
  return WaitFor(within, [&] { return PhoneHearsFar() == heard; });
}

bool PhoneCallRig::WaitFarHearsPhone(const std::chrono::milliseconds within, const bool heard) const {
  return WaitFor(within, [&] { return FarHearsPhone() == heard; });
}

} // namespace pp::media::media_testing

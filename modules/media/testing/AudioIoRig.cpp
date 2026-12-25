#include "media/testing/AudioIoRig.h"

#include "common/Utilities.h"
#include "media/testing/StandstillWatch.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <memory>
#include <numbers>
#include <thread>

namespace pp::media::media_testing {

bool WaitUntil(const std::function<bool()>& done, const std::chrono::milliseconds budget) {
  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (!done() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return done();
}

bool HoldsFor(const std::function<bool()>& ok, const std::chrono::milliseconds span) {
  using Clock = StandstillWatch::Clock;
  constexpr auto kBack = std::chrono::seconds(3); // for `ok` after a standstill
  const StandstillWatch& watch = StandstillWatch::Get();
  const auto give_up = Clock::now() + 4 * span + std::chrono::seconds(10);
  Clock::duration held{};
  auto since = Clock::now() - kBack; // a standstill just before the span has left the meters unfed too
  int standstills = 0;
  while (held < span) {
    const auto from = Clock::now();
    const bool now_ok = ok();
    if (now_ok) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (watch.StoodStillSince(since)) {
      // The meters say what they last heard until they are fed again: read them once they were.
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      ++standstills;
      if (from > give_up) {
        std::cout << "[ STANDSTILL ] the machine did not hold still long enough to judge " << span.count() << " ms ("
                  << standstills << " standstills)" << std::endl;
        return false;
      }
      if (!WaitUntil(ok, kBack)) {
        std::cout << "[ STANDSTILL ] the sound did not come back after the machine stood still" << std::endl;
        return false;
      }
      since = Clock::now();
      continue;
    }
    if (!now_ok) {
      return false;
    }
    held += Clock::now() - from;
  }
  if (standstills > 0) {
    std::cout << "[ STANDSTILL ] " << standstills << " left out of a check; the other " << span.count()
              << " ms were judged" << std::endl;
  }
  return true;
}

bool ToneClient::OnCaptured(const CapturedAudio& audio) {
  const int64_t now = util::MonotonicNowMs();
  const auto taken = std::chrono::steady_clock::now();
  std::lock_guard lock(mu_);
  ++packets_[static_cast<size_t>(audio.kind)];
  if (audio.os_has_session) {
    ++os_packets_;
  }
  last_voice_ = audio.voice;
  if (audio.os_has_session) {
    // As the call: while the OS holds the session it sends silence, whatever the mic gives.
    silence_.assign(static_cast<size_t>(audio_io::kPacketSamples), 0);
    meter_.Feed(silence_.data(), silence_.size(), now);
  } else {
    meter_.Feed(audio.pcm, static_cast<size_t>(audio_io::kPacketSamples), now);
  }
  fed_ms_ = now;
  if (gap_from_) {
    const int64_t gap = std::chrono::duration_cast<std::chrono::milliseconds>(taken - *gap_from_).count();
    max_gap_ms_ = std::max(max_gap_ms_, gap);
    min_gap_ms_ = min_gap_ms_ < 0 ? gap : std::min(min_gap_ms_, gap);
  }
  gap_from_ = taken;
  return send_.load();
}

int64_t ToneClient::MaxGapMs() const {
  std::lock_guard lock(mu_);
  return max_gap_ms_;
}

int64_t ToneClient::MinGapMs() const {
  std::lock_guard lock(mu_);
  return min_gap_ms_;
}

void ToneClient::ResetGap() {
  std::lock_guard lock(mu_);
  gap_from_.reset();
  max_gap_ms_ = 0;
  min_gap_ms_ = -1;
}

int ToneClient::MixPlayout(const int slots, const bool has_output, const bool voice_out, int16_t* frames) {
  (void)has_output;
  (void)voice_out;
  constexpr double kStep = 2.0 * std::numbers::pi * kAudioIoPlayHz / audio_io::kSampleRate;
  for (int i = 0; i < slots * audio_io::kFrameSamples; ++i) {
    frames[i] = static_cast<int16_t>(0.2 * 32767.0 * std::sin(kStep * static_cast<double>(phase_++)));
  }
  mixes_.fetch_add(1);
  return slots;
}

int ToneClient::MicHz() const {
  std::lock_guard lock(mu_);
  return util::MonotonicNowMs() - fed_ms_ > HearingMeter::kHoldMs ? 0 : meter_.Read().tone_hz;
}

uint64_t ToneClient::Packets(const CapturedAudio::Kind kind) const {
  std::lock_guard lock(mu_);
  return packets_[static_cast<size_t>(kind)];
}

uint64_t ToneClient::OsPackets() const {
  std::lock_guard lock(mu_);
  return os_packets_;
}

bool ToneClient::LastVoice() const {
  std::lock_guard lock(mu_);
  return last_voice_;
}

AudioIoRig::AudioIoRig(FaultScript& script, const FaultBackendOptions options, const int closes_before_route)
    : script_(script),
      devices_(std::make_unique<FaultDeviceBackend>(script, options)),
      closes_before_route_(closes_before_route),
      io_(AudioIo::Options{&devices_, nullptr, &closes_before_route_}, client_) {
  (void)StandstillWatch::Get();
  script_.SetMicSignal(Tone(kAudioIoMicHz));
  // As the engine: an OS interruption's end reopens (and tries the voice pair again).
  handler_ = AudioSession::AddInterruptionEndedHandler([this] {
    if (io_.Running()) {
      io_.RequestReopen(/*retry_voice=*/true);
    }
  });
}

AudioIoRig::~AudioIoRig() {
  AudioSession::RemoveInterruptionEndedHandler(handler_);
  Stop();
}

void AudioIoRig::Start(const AudioIo::Spec spec) {
  io_.Start(spec, "call:io");
  started_ = true;
}

void AudioIoRig::Stop() {
  if (!started_) {
    return;
  }
  started_ = false;
  io_.SignalStop();
  io_.JoinIo("test stop");
  io_.JoinPlayout("test stop");
  io_.Release();
  io_.DrainBeforeRouteReset();
  io_.ReleaseSession();
}

} // namespace pp::media::media_testing

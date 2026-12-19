#include "media/testing/FaultDeviceBackend.h"
#include "common/Utilities.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <atomic>
#include <condition_variable>
#include <map>
#include <optional>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace pp::media::media_testing {

namespace {

constexpr size_t kDevices = 3;
constexpr size_t kOps = 4;

size_t Index(const FaultDevice device) {
  return static_cast<size_t>(device);
}

size_t Index(const FaultOp op) {
  return static_cast<size_t>(op);
}

/** What an operation does once its fault, if any, has held or slowed it. */
enum class Outcome { Normal, Fail, Silence };

/** Near-silence above zero: ±1, a peak of −90.3 dBFS (below the mic-health floor, never exact zeros). */
void FillNearSilence(int16_t* pcm, const ptrdiff_t samples) {
  for (ptrdiff_t i = 0; i < samples; ++i) {
    pcm[i] = (i % 2) == 0 ? int16_t{1} : int16_t{-1};
  }
}

} // namespace

MicSignal RoomNoise() {
  return [](int16_t* pcm, const int samples, int /*rate*/, const uint64_t first) {
    for (int i = 0; i < samples; ++i) {
      uint64_t x = first + static_cast<uint64_t>(i);
      x = (x ^ (x >> 31)) * 0x7fb5d329728ea185ULL;
      x = (x ^ (x >> 27)) * 0x81dadef4bc2dd44dULL;
      x ^= x >> 33;
      const int v = static_cast<int>(x % 401) - 200; // ±200 of 32767: a quiet room
      pcm[i] = static_cast<int16_t>(v == 0 ? 1 : v);
    }
  };
}

MicSignal Tone(const int hz, const double amplitude) {
  const MicSignal room = RoomNoise();
  return [room, hz, amplitude](int16_t* pcm, const int samples, const int rate, const uint64_t first) {
    room(pcm, samples, rate, first);
    const double step = 2.0 * std::numbers::pi * static_cast<double>(hz) / static_cast<double>(rate);
    for (int i = 0; i < samples; ++i) {
      const double phase =
          std::fmod(step * static_cast<double>(first + static_cast<uint64_t>(i)), 2.0 * std::numbers::pi);
      const double v = (amplitude * 32767.0 * std::sin(phase)) + static_cast<double>(pcm[i]);
      pcm[i] = static_cast<int16_t>(std::clamp(v, -32768.0, 32767.0));
    }
  };
}

struct FaultScript::State {
  struct Active {
    Fault fault;
    uint64_t seen = 0;
  };

  mutable std::mutex mu;
  std::condition_variable cv;
  std::map<uint64_t, Active> faults;
  uint64_t next_id = 1;
  std::array<std::array<uint64_t, kOps>, kDevices> calls{};
  std::array<std::array<int, kOps>, kDevices> held{};
  std::array<int, kDevices> open{};
  std::shared_ptr<const MicSignal> signal = std::make_shared<const MicSignal>(RoomNoise());
  /** SetInputGate. */
  std::atomic<bool> input_gate{false};
  /** Per UnitDirection: bumped by StopUnits (endpoints opened before it are dead), and stopped right now.
   * Epochs start at 1; epoch 0 marks an endpoint opened while its units were stopped (dead for its life). */
  std::array<uint64_t, 2> unit_epoch{1, 1};
  std::array<bool, 2> unit_stopped{};
  /** Per UnitDirection: how the endpoints of each epoch that ended died (StopUnits: Nothing; KillOpen: its `how`). */
  std::array<std::map<uint64_t, StreamDeath>, 2> deaths;
  std::atomic<uint64_t> played{0};
  std::atomic<uint64_t> nonzero_played{0};
  /** The hearing check on what the speakers played (48 kHz only; the first channel). */
  mutable std::mutex heard_mu;
  HearingMeter heard;
  int64_t heard_fed_ms = 0;

  void FeedPlayed(const int16_t* pcm, const int frames, const int channels) {
    std::vector<int16_t> mono(static_cast<size_t>(frames));
    for (int f = 0; f < frames; ++f) {
      mono[static_cast<size_t>(f)] = pcm[static_cast<ptrdiff_t>(f) * channels];
    }
    std::lock_guard lock(heard_mu);
    heard_fed_ms = util::MonotonicNowMs();
    heard.Feed(mono.data(), mono.size(), heard_fed_ms);
  }

  /** Counts the call, then lets its fault act: holds it (Hang), slows it (Slow), or says how it ends (a Fail's own
   *  error in `error`, when it has one). */
  Outcome Apply(const FaultDevice device, const FaultOp op, const char** error = nullptr) {
    std::unique_lock lock(mu);
    ++calls[Index(device)][Index(op)];
    uint64_t chosen = 0;
    for (auto& [id, active] : faults) {
      if (active.fault.device != device || active.fault.op != op) {
        continue;
      }
      if (active.seen < active.fault.skip) {
        ++active.seen;
        continue;
      }
      if (chosen == 0) {
        chosen = id;
      }
    }
    if (chosen == 0) {
      return Outcome::Normal;
    }
    const Fault fault = faults.at(chosen).fault;
    switch (fault.action) {
      case FaultAction::Fail:
        if (error) {
          *error = fault.error;
        }
        return Outcome::Fail;
      case FaultAction::Silence:
        return Outcome::Silence;
      case FaultAction::Hang:
        ++held[Index(device)][Index(op)];
        cv.wait(lock, [&] { return faults.count(chosen) == 0; });
        --held[Index(device)][Index(op)];
        return Outcome::Normal;
      case FaultAction::Slow:
        lock.unlock();
        std::this_thread::sleep_for(fault.delay);
        return Outcome::Normal;
    }
    return Outcome::Normal;
  }

  void Opened(const FaultDevice device) {
    std::lock_guard lock(mu);
    ++open[Index(device)];
  }

  void Closed(const FaultDevice device) {
    std::lock_guard lock(mu);
    --open[Index(device)];
  }

  /** The epoch an endpoint of `direction` opened now belongs to: 0 while the units are stopped. */
  uint64_t UnitEpoch(const UnitDirection direction) const {
    std::lock_guard lock(mu);
    const auto d = static_cast<size_t>(direction);
    return unit_stopped[d] ? 0 : unit_epoch[d];
  }

  /** How an endpoint of `direction` opened in `epoch` is dead, if it is. */
  std::optional<StreamDeath> UnitDeath(const UnitDirection direction, const uint64_t epoch) const {
    std::lock_guard lock(mu);
    const auto d = static_cast<size_t>(direction);
    if (epoch == 0 || unit_stopped[d]) {
      return StreamDeath::Nothing;
    }
    if (epoch < unit_epoch[d]) {
      const auto it = deaths[d].find(epoch);
      return it == deaths[d].end() ? StreamDeath::Nothing : it->second;
    }
    return std::nullopt;
  }

  /** Under mu: the endpoints open now in `d` die as `how`. */
  void EndEpochLocked(const size_t d, const StreamDeath how) {
    deaths[d].emplace(unit_epoch[d], how);
    ++unit_epoch[d];
  }

  std::shared_ptr<const MicSignal> Signal() const {
    std::lock_guard lock(mu);
    return signal;
  }
};

namespace {

using State = FaultScript::State;
using Clock = std::chrono::steady_clock;

/** Frames owed since `since` at `rate`, less those already given. */
uint64_t FramesOwed(const Clock::time_point since, const int rate, const uint64_t given) {
  const auto us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - since).count();
  const auto due = static_cast<uint64_t>(us) * static_cast<uint64_t>(rate) / 1'000'000ULL;
  return due > given ? due - given : 0;
}

/** A mic, separate or the pair's half: gives signal at its rate from its open on. */
class Mic {
public:
  Mic(std::shared_ptr<State> state, const FaultDevice device, const AudioDeviceFormat& format, const bool silent)
      : state_(std::move(state)),
        device_(device),
        rate_(std::max(1, format.freq)),
        channels_(std::max(1, format.channels)),
        silent_(silent),
        epoch_(state_->UnitEpoch(UnitDirection::Capture)),
        opened_(Clock::now()) {}

  int Read(void* dst, const int bytes) {
    const Outcome outcome = state_->Apply(device_, FaultOp::Read);
    if (outcome == Outcome::Fail) {
      return -1;
    }
    const std::optional<StreamDeath> death = state_->UnitDeath(UnitDirection::Capture, epoch_);
    if (death == StreamDeath::Error) {
      return -1;
    }
    if (death == StreamDeath::Nothing) {
      return 0; // a stopped unit captures nothing
    }
    const int frame_bytes = channels_ * static_cast<int>(sizeof(int16_t));
    const uint64_t room = bytes > 0 ? static_cast<uint64_t>(bytes / frame_bytes) : 0;
    const int frames = static_cast<int>(std::min(room, FramesOwed(opened_, rate_, given_)));
    if (frames <= 0) {
      return 0;
    }
    auto* pcm = static_cast<int16_t*>(dst);
    if (outcome == Outcome::Silence || silent_ || death == StreamDeath::Zeros) {
      std::fill(pcm, pcm + static_cast<ptrdiff_t>(frames) * channels_, int16_t{0});
    } else if (death == StreamDeath::NearSilence) {
      FillNearSilence(pcm, static_cast<ptrdiff_t>(frames) * channels_);
    } else {
      mono_.resize(static_cast<size_t>(frames));
      (*state_->Signal())(mono_.data(), frames, rate_, given_);
      if (state_->input_gate.load()) {
        const bool quiet = std::all_of(mono_.begin(), mono_.end(), [](const int16_t v) {
          return v > -FaultScript::kGateBelow && v < FaultScript::kGateBelow;
        });
        if (quiet) {
          FillNearSilence(mono_.data(), static_cast<ptrdiff_t>(frames));
        }
      }
      for (int f = 0; f < frames; ++f) {
        for (int c = 0; c < channels_; ++c) {
          pcm[(f * channels_) + c] = mono_[static_cast<size_t>(f)];
        }
      }
    }
    given_ += static_cast<uint64_t>(frames);
    return frames * frame_bytes;
  }

private:
  std::shared_ptr<State> state_;
  FaultDevice device_;
  int rate_;
  int channels_;
  bool silent_;
  uint64_t epoch_;
  Clock::time_point opened_;
  uint64_t given_ = 0;
  std::vector<int16_t> mono_;
};

/** A speaker, separate or the pair's half: takes PCM and drains it at its rate. */
class Speaker {
public:
  Speaker(std::shared_ptr<State> state, const FaultDevice device, const AudioDeviceFormat& format, const bool silent)
      : state_(std::move(state)),
        device_(device),
        silent_(silent),
        epoch_(state_->UnitEpoch(UnitDirection::Playback)),
        rate_(format.freq),
        channels_(std::max(1, format.channels)),
        bytes_per_second_(static_cast<int64_t>(std::max(1, format.freq)) * std::max(1, format.channels) *
                          static_cast<int64_t>(sizeof(int16_t))) {}

  bool Write(const void* src, const int bytes) {
    const Outcome outcome = state_->Apply(device_, FaultOp::Write);
    if (outcome == Outcome::Fail) {
      return false;
    }
    if (bytes <= 0) {
      return true;
    }
    if (const std::optional<StreamDeath> death = state_->UnitDeath(UnitDirection::Playback, epoch_)) {
      return *death != StreamDeath::Error; // a stopped unit takes the write and plays nothing
    }
    if (outcome == Outcome::Normal && !silent_) {
      const auto* pcm = static_cast<const int16_t*>(src);
      const int samples = bytes / static_cast<int>(sizeof(int16_t));
      const auto nonzero = std::count_if(pcm, pcm + samples, [](const int16_t s) { return s != 0; });
      state_->played.fetch_add(static_cast<uint64_t>(samples), std::memory_order_relaxed);
      state_->nonzero_played.fetch_add(static_cast<uint64_t>(nonzero), std::memory_order_relaxed);
      if (rate_ == 48000) {
        state_->FeedPlayed(pcm, samples / channels_, channels_);
      }
    }
    std::lock_guard lock(mu_);
    DrainLocked();
    queued_ += bytes;
    return true;
  }

  int Queued() const {
    std::lock_guard lock(mu_);
    DrainLocked();
    return static_cast<int>(queued_);
  }

  void Clear() {
    std::lock_guard lock(mu_);
    queued_ = 0;
    drained_at_ = Clock::now();
  }

private:
  void DrainLocked() const {
    const auto now = Clock::now();
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(now - drained_at_).count();
    const int64_t gone = us * bytes_per_second_ / 1'000'000;
    if (gone > 0) {
      queued_ = std::max<int64_t>(0, queued_ - gone);
      drained_at_ = now;
    }
  }

  std::shared_ptr<State> state_;
  FaultDevice device_;
  bool silent_;
  uint64_t epoch_;
  int rate_;
  int channels_;
  int64_t bytes_per_second_;
  mutable std::mutex mu_;
  mutable int64_t queued_ = 0;
  mutable Clock::time_point drained_at_ = Clock::now();
};

/** Counts the open and applies Close's fault at destruction. */
class Lifetime {
public:
  Lifetime(std::shared_ptr<State> state, const FaultDevice device) : state_(std::move(state)), device_(device) {
    state_->Opened(device_);
  }
  ~Lifetime() {
    (void)state_->Apply(device_, FaultOp::Close);
    state_->Closed(device_);
  }
  Lifetime(const Lifetime&) = delete;
  Lifetime& operator=(const Lifetime&) = delete;

private:
  std::shared_ptr<State> state_;
  FaultDevice device_;
};

class MicEndpoint final : public IAudioEndpoint {
public:
  MicEndpoint(const std::shared_ptr<State>& state, const AudioDeviceFormat& format, const bool silent)
      : lifetime_(state, FaultDevice::Mic), mic_(state, FaultDevice::Mic, format, silent) {}
  int Read(void* dst, const int bytes) override { return mic_.Read(dst, bytes); }
  bool Write(const void*, int) override { return false; }
  int Queued() const override { return 0; }
  void Clear() override {}

private:
  Lifetime lifetime_;
  Mic mic_;
};

class SpeakerEndpoint final : public IAudioEndpoint {
public:
  SpeakerEndpoint(const std::shared_ptr<State>& state, const AudioDeviceFormat& format, const bool silent)
      : lifetime_(state, FaultDevice::Speaker), speaker_(state, FaultDevice::Speaker, format, silent) {}
  int Read(void*, int) override { return 0; }
  bool Write(const void* src, const int bytes) override { return speaker_.Write(src, bytes); }
  int Queued() const override { return speaker_.Queued(); }
  void Clear() override { speaker_.Clear(); }

private:
  Lifetime lifetime_;
  Speaker speaker_;
};

/**
 * One voice-processing unit; closes with its last half. Its callbacks run while either of its directions runs: from
 * its start on (a healthy unit calls back during its warm-up too), until the OS stops its units (StopUnits) or its
 * stream dies as a disconnected one. A stream that gives zeros or near-silence still calls back.
 */
class VoicePairUnit final : public IVoiceProcessing {
public:
  VoicePairUnit(const std::shared_ptr<State>& state, const AudioDeviceFormat& format)
      : lifetime_(state, FaultDevice::VoicePair),
        state_(state),
        capture_epoch_(state->UnitEpoch(UnitDirection::Capture)),
        playback_epoch_(state->UnitEpoch(UnitDirection::Playback)),
        render_chunk_bytes_(static_cast<size_t>(std::max(1, format.freq) / 100) *
                            static_cast<size_t>(std::max(1, format.channels)) * sizeof(int16_t)) {}
  size_t RenderChunkBytes() const override { return render_chunk_bytes_; } // 10 ms, as VPIO's usual slice
  uint64_t PlayoutUnderruns() const override { return 0; }
  std::string TakeDiag() override { return {}; }
  bool TakeDeviceChanged() override { return false; }
  /** Read as the callbacks would have run: now while it runs, else when it was last seen running. */
  int64_t LastCallbackMs() const override {
    const auto runs = [&](const UnitDirection direction, const uint64_t epoch) {
      const std::optional<StreamDeath> death = state_->UnitDeath(direction, epoch);
      return !death || *death == StreamDeath::Zeros || *death == StreamDeath::NearSilence;
    };
    if (runs(UnitDirection::Capture, capture_epoch_) || runs(UnitDirection::Playback, playback_epoch_)) {
      last_callback_ms_.store(util::MonotonicNowMs(), std::memory_order_relaxed);
    }
    return last_callback_ms_.load(std::memory_order_relaxed);
  }

private:
  Lifetime lifetime_;
  std::shared_ptr<State> state_;
  uint64_t capture_epoch_;
  uint64_t playback_epoch_;
  size_t render_chunk_bytes_;
  mutable std::atomic<int64_t> last_callback_ms_{0};
};

class VoicePairMic final : public IAudioEndpoint {
public:
  VoicePairMic(std::shared_ptr<VoicePairUnit> unit, const std::shared_ptr<State>& state,
               const AudioDeviceFormat& format, const bool silent)
      : unit_(std::move(unit)), mic_(state, FaultDevice::VoicePair, format, silent) {}
  int Read(void* dst, const int bytes) override { return mic_.Read(dst, bytes); }
  bool Write(const void*, int) override { return false; }
  int Queued() const override { return 0; }
  void Clear() override {}
  IVoiceProcessing* VoiceProcessing() override { return unit_.get(); }

private:
  std::shared_ptr<VoicePairUnit> unit_;
  Mic mic_;
};

class VoicePairSpeaker final : public IAudioEndpoint {
public:
  VoicePairSpeaker(std::shared_ptr<VoicePairUnit> unit, const std::shared_ptr<State>& state,
                   const AudioDeviceFormat& format, const bool silent)
      : unit_(std::move(unit)), speaker_(state, FaultDevice::VoicePair, format, silent) {}
  int Read(void*, int) override { return 0; }
  bool Write(const void* src, const int bytes) override { return speaker_.Write(src, bytes); }
  int Queued() const override { return speaker_.Queued(); }
  void Clear() override { speaker_.Clear(); }
  IVoiceProcessing* VoiceProcessing() override { return unit_.get(); }

private:
  std::shared_ptr<VoicePairUnit> unit_;
  Speaker speaker_;
};

void SetError(std::string* error, const char* text) {
  if (error) {
    *error = text;
  }
}

} // namespace

FaultScript::FaultScript() : state_(std::make_shared<State>()) {}

FaultScript::~FaultScript() {
  Heal(); // nothing stays held by a script the test has finished with
}

uint64_t FaultScript::Inject(const Fault& fault) {
  const bool nonsense =
      fault.op == FaultOp::Close && (fault.action == FaultAction::Fail || fault.action == FaultAction::Silence);
  if (nonsense) {
    return 0;
  }
  std::lock_guard lock(state_->mu);
  const uint64_t id = state_->next_id++;
  state_->faults.emplace(id, State::Active{fault, 0});
  return id;
}

void FaultScript::Remove(const uint64_t id) {
  {
    std::lock_guard lock(state_->mu);
    state_->faults.erase(id);
  }
  state_->cv.notify_all();
}

void FaultScript::Heal() {
  {
    std::lock_guard lock(state_->mu);
    state_->faults.clear();
  }
  state_->cv.notify_all();
}

void FaultScript::StopUnits(const UnitDirection direction) {
  std::lock_guard lock(state_->mu);
  const auto d = static_cast<size_t>(direction);
  state_->EndEpochLocked(d, StreamDeath::Nothing);
  state_->unit_stopped[d] = true;
}

void FaultScript::KillOpen(const UnitDirection direction, const StreamDeath how) {
  std::lock_guard lock(state_->mu);
  state_->EndEpochLocked(static_cast<size_t>(direction), how);
}

void FaultScript::StartUnits(const UnitDirection direction) {
  std::lock_guard lock(state_->mu);
  state_->unit_stopped[static_cast<size_t>(direction)] = false;
}

HearingMeter::Reading FaultScript::Played() const {
  std::lock_guard lock(state_->heard_mu);
  HearingMeter::Reading reading = state_->heard.Read();
  if (util::MonotonicNowMs() - state_->heard_fed_ms > HearingMeter::kHoldMs) {
    reading.tone_hz = 0; // nothing played for a while: nothing heard
  }
  return reading;
}

void FaultScript::ResetPlayed() {
  std::lock_guard lock(state_->heard_mu);
  state_->heard = HearingMeter();
  state_->heard_fed_ms = 0;
}

bool FaultScript::UnitsStopped(const UnitDirection direction) const {
  std::lock_guard lock(state_->mu);
  return state_->unit_stopped[static_cast<size_t>(direction)];
}

void FaultScript::SetMicSignal(MicSignal signal) {
  auto next = std::make_shared<const MicSignal>(std::move(signal));
  std::lock_guard lock(state_->mu);
  state_->signal = std::move(next);
}

void FaultScript::SetInputGate(const bool on) {
  state_->input_gate.store(on);
}

uint64_t FaultScript::Calls(const FaultDevice device, const FaultOp op) const {
  std::lock_guard lock(state_->mu);
  return state_->calls[Index(device)][Index(op)];
}

int FaultScript::Held(const FaultDevice device, const FaultOp op) const {
  std::lock_guard lock(state_->mu);
  return state_->held[Index(device)][Index(op)];
}

int FaultScript::Open(const FaultDevice device) const {
  std::lock_guard lock(state_->mu);
  return state_->open[Index(device)];
}

uint64_t FaultScript::SamplesPlayed() const {
  return state_->played.load(std::memory_order_relaxed);
}

uint64_t FaultScript::NonZeroSamplesPlayed() const {
  return state_->nonzero_played.load(std::memory_order_relaxed);
}

FaultDeviceBackend::FaultDeviceBackend(const FaultScript& script, const FaultBackendOptions options)
    : state_(script.state_), options_(options) {}

std::unique_ptr<IAudioEndpoint> FaultDeviceBackend::OpenAudio(const MediaDeviceKind kind,
                                                              const AudioDeviceFormat& format,
                                                              const std::function<bool()>& /*still_wanted*/,
                                                              std::string* error) {
  if (kind != MediaDeviceKind::Mic && kind != MediaDeviceKind::Speaker) {
    SetError(error, "not an audio device");
    return nullptr;
  }
  const FaultDevice device = kind == MediaDeviceKind::Mic ? FaultDevice::Mic : FaultDevice::Speaker;
  const char* reported = nullptr;
  const Outcome outcome = state_->Apply(device, FaultOp::Open, &reported);
  if (outcome == Outcome::Fail) {
    SetError(error, reported ? reported : "fault: open refused");
    return nullptr;
  }
  const bool silent = outcome == Outcome::Silence;
  if (device == FaultDevice::Mic) {
    return std::make_unique<MicEndpoint>(state_, format, silent);
  }
  return std::make_unique<SpeakerEndpoint>(state_, format, silent);
}

VoiceDuplexEndpoints FaultDeviceBackend::OpenVoiceDuplex(const AudioDeviceFormat& format, std::string* error) {
  if (!options_.voice_pair) {
    SetError(error, "unsupported");
    return {};
  }
  const char* reported = nullptr;
  const Outcome outcome = state_->Apply(FaultDevice::VoicePair, FaultOp::Open, &reported);
  if (outcome == Outcome::Fail) {
    SetError(error, reported ? reported : "fault: voice pair refused");
    return {};
  }
  const bool silent = outcome == Outcome::Silence;
  auto unit = std::make_shared<VoicePairUnit>(state_, format);
  VoiceDuplexEndpoints pair;
  pair.mic = std::make_unique<VoicePairMic>(unit, state_, format, silent);
  pair.speaker = std::make_unique<VoicePairSpeaker>(unit, state_, format, /*silent=*/false); // the mic half only
  return pair;
}

} // namespace pp::media::media_testing

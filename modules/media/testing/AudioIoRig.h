#pragma once
// AudioIo alone on the fault backend (audio-resilience AR011): a client stands in for the call — it hears what the mic
// gives it and mixes a tone for the speaker — and the rig drives AudioIo as the engine does (start, an interruption's
// end, stop). The emulated phones (B4) move the devices under it; the call rigs check the two halves together.

#include "media/AudioIo.h"
#include "media/AudioSession.h"
#include "media/HearingMeter.h"
#include "media/MediaDeviceArbiter.h"
#include "media/testing/FaultDeviceBackend.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <vector>

namespace pp::media::media_testing {

/** The mic's tone (the fault backend's mic) and the one the client plays. */
inline constexpr int kAudioIoMicHz = kHearingToneHz[0];
inline constexpr int kAudioIoPlayHz = kHearingToneHz[1];

/** Until `done`, at most `budget` (checked every 5 ms). */
bool WaitUntil(const std::function<bool()>& done, std::chrono::milliseconds budget = std::chrono::seconds(3));
/**
 * `ok` for all of `span` (checked every 20 ms). The rigs run in real time, so a machine that stands still is silence to
 * their meters. The time it did (StandstillWatch) does not count, `ok` has 3 s to come back after it, and the span goes
 * on from there; a standstill in the 3 s before the span is treated the same.
 * So the whole span is judged, or the check fails: it gives up once 4 spans and 10 s have passed. It prints a line for
 * what it left out.
 */
bool HoldsFor(const std::function<bool()>& ok, std::chrono::milliseconds span = std::chrono::milliseconds(1500));

/** The call's side: hears what it would send (every packet; silence while the OS holds the session) and plays
 *  kAudioIoPlayHz. Thread-safe. */
class ToneClient final : public AudioIoClient {
public:
  bool OnCaptured(const CapturedAudio& audio) override;
  void OnCaptureQuiet() override { quiet_.fetch_add(1); }
  void OnCaptureOpened() override { opened_.fetch_add(1); }
  int MixPlayout(int slots, bool has_output, bool voice_out, int16_t* frames) override;

  /** The tone the mic gives now (0: none, or no capture for longer than the meter's hold). */
  int MicHz() const;
  uint64_t Packets(CapturedAudio::Kind kind) const;
  /** Packets handed over while the OS held the session. */
  uint64_t OsPackets() const;
  bool LastVoice() const;
  uint64_t Quiet() const { return quiet_.load(); }
  uint64_t Opened() const { return opened_.load(); }
  uint64_t Mixes() const { return mixes_.load(); }
  /** Whether a silence packet counts as sent (then AudioIo paces it). */
  void SetSends(bool sends) { send_.store(sends); }
  /**
   * The longest time between two captured packets since ResetGap (0: fewer than two since). By steady_clock: Windows'
   * MonotonicNowMs moves in steps of about 16 ms, so it reads 31 for a true 40.
   */
  int64_t MaxGapMs() const;
  /** The shortest such time (-1: fewer than two since): a loaded machine only makes one longer. */
  int64_t MinGapMs() const;
  void ResetGap();

private:
  mutable std::mutex mu_;
  HearingMeter meter_;
  std::vector<int16_t> silence_;
  int64_t fed_ms_ = 0;
  std::optional<std::chrono::steady_clock::time_point> gap_from_; // the last packet since ResetGap
  int64_t max_gap_ms_ = 0;
  int64_t min_gap_ms_ = -1;
  std::array<uint64_t, 3> packets_{};
  uint64_t os_packets_ = 0;
  bool last_voice_ = false;
  std::atomic<bool> send_{true};
  std::atomic<uint64_t> quiet_{0};
  std::atomic<uint64_t> opened_{0};
  std::atomic<uint64_t> mixes_{0};
  uint64_t phase_ = 0; // playout thread only
};

class AudioIoRig {
public:
  /** `closes_before_route`: -1 the platform decides whether a route change closes the mic first; 0 / 1 forced. */
  explicit AudioIoRig(FaultScript& script, FaultBackendOptions options = {}, int closes_before_route = -1);
  ~AudioIoRig();
  AudioIoRig(const AudioIoRig&) = delete;
  AudioIoRig& operator=(const AudioIoRig&) = delete;

  void Start(AudioIo::Spec spec = {});
  /** As a session's end: stop, join, release the devices, then the OS session. */
  void Stop();

  AudioIo& Io() { return io_; }
  const MediaDeviceArbiter& Devices() const { return devices_; }
  ToneClient& Client() { return client_; }
  const ToneClient& Client() const { return client_; }
  /** The client gets the mic's tone. */
  bool MicHeard() const { return client_.MicHz() == kAudioIoMicHz; }
  /** The speaker plays the client's tone. */
  bool SpeakerPlays() const { return script_.Played().tone_hz == kAudioIoPlayHz; }
  bool BothWork() const { return MicHeard() && SpeakerPlays(); }

private:
  FaultScript& script_;
  MediaDeviceArbiter devices_;
  std::atomic<int> closes_before_route_;
  ToneClient client_;
  AudioIo io_;
  AudioSession::InterruptionHandlerId handler_ = 0;
  bool started_ = false;
};

} // namespace pp::media::media_testing

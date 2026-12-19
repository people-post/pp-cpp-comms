#pragma once
// The fault-injecting device backend (audio-resilience B3): audio devices that work like real ones — a mic that gives
// signal at its sample rate, a speaker that drains what it is given — until a test injects a fault: an operation that
// fails, hangs until let go, gives silence, or is slow. The engine, the arbiter and their tests run on it unchanged;
// the matrix (D6 × the moments) is built from it. Headless; nothing here touches an OS device.

#include "media/HearingMeter.h"
#include "media/MediaDeviceArbiter.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace pp::media::media_testing {

/** Which way an OS audio unit carries sound. */
enum class UnitDirection { Capture, Playback };

/** How an open stream dies when the OS takes it away (KillOpen); it stays so until reopened. */
enum class StreamDeath {
  /** A mic gives nothing; a speaker takes writes and plays nothing. */
  Nothing,
  /** A read returns -1; a write returns false (a disconnected stream). */
  Error,
  /** A mic gives exact zeros at its pace (a silenced recording); a speaker plays nothing. */
  Zeros,
  /** A mic gives near-silence above zero at its pace (±1: a peak of −90.3 dBFS, below the mic-health floor); a speaker
   *  plays nothing. */
  NearSilence,
};

/** The device path a fault applies to. VoicePair is the voice-processing unit's two halves (OpenVoiceDuplex). */
enum class FaultDevice { Mic, Speaker, VoicePair };

/** The operation a fault applies to. Close is the endpoint's destruction (the voice pair's: its last half's). */
enum class FaultOp { Open, Read, Write, Close };

/**
 * What the operation does while the fault is in place.
 * - Fail: an open is refused (null, with an error); a read returns -1; a write returns false. Not for Close.
 * - Hang: the call blocks until the fault is removed (Remove, Heal). A device that never answers.
 * - Silence: a read gives exact zeros, at the device's pace (the device works, the signal is gone); a write is taken
 *   and nothing plays. On Open: the endpoint opened gives silence for its whole life (the voice pair's mic half: a
 *   phone that lets the unit start and records nothing). Not for Close.
 * - Slow: the call takes `delay`, then proceeds as without the fault.
 */
enum class FaultAction { Fail, Hang, Silence, Slow };

struct Fault {
  FaultDevice device = FaultDevice::Mic;
  FaultOp op = FaultOp::Read;
  FaultAction action = FaultAction::Fail;
  /** Matching calls let through before the fault takes effect (0: from the next call). */
  uint64_t skip = 0;
  /** Slow's delay. */
  std::chrono::milliseconds delay{0};
  /** Fail on Open: the error the open reports (none: the backend's own words). */
  const char* error = nullptr;
};

/** What the mic hears: fill `samples` mono samples at `rate` Hz, starting at sample `first` since the open. */
using MicSignal = std::function<void(int16_t* pcm, int samples, int rate, uint64_t first)>;

/** A quiet room: low noise, never exact zeros (a deterministic pattern, so runs repeat). */
MicSignal RoomNoise();
/** A participant's test tone (one of kHearingToneHz, HearingMeter.h) at `amplitude` of full scale, over a quiet room. */
MicSignal Tone(int hz, double amplitude = 0.2);

/** The script the backend's endpoints follow, shared with the test. Thread-safe: endpoints run on media threads. */
class FaultScript {
public:
  FaultScript();
  ~FaultScript();
  FaultScript(const FaultScript&) = delete;
  FaultScript& operator=(const FaultScript&) = delete;

  /** Puts `fault` in place from now; returns its id. A fault that makes no sense (Fail or Silence on Close) is
   *  refused: returns 0. */
  uint64_t Inject(const Fault& fault);
  /** Takes the fault away; calls it holds return. */
  void Remove(uint64_t id);
  /** Takes every fault away; every held call returns. */
  void Heal();

  /**
   * The OS stopped its audio units for `direction` (an interruption, the session taken away, the category without
   * input): every endpoint of that direction open now is dead for good — a mic gives nothing, a speaker plays nothing
   * — and only a reopen brings sound back; endpoints opened while stopped are dead too. StartUnits lets new opens work
   * again (the old ones stay dead). Emulated phones drive this.
   */
  void StopUnits(UnitDirection direction);
  void StartUnits(UnitDirection direction);
  bool UnitsStopped(UnitDirection direction) const;
  /**
   * The endpoints of `direction` open now die as `how` (a route change, a mode change, a re-pushed route); a reopen
   * brings sound back, and later opens work. A stream already dead keeps its first death.
   */
  void KillOpen(UnitDirection direction, StreamDeath how);

  /** What every mic (separate or the pair's half) hears from its next read. Default RoomNoise(). */
  void SetMicSignal(MicSignal signal);
  /**
   * An external input's own gate (R17): while on, a read whose peak is below kGateBelow (a quiet room, a person not
   * talking) gives near-silence (±1) instead; a louder signal (a person talking) passes. Off by default.
   */
  void SetInputGate(bool on);
  static constexpr int16_t kGateBelow = 328; // −40 dBFS

  /** Calls of `op` on `device` so far (each counted when it starts). */
  uint64_t Calls(FaultDevice device, FaultOp op) const;
  /** Calls of `op` on `device` held by a Hang right now. */
  int Held(FaultDevice device, FaultOp op) const;
  /** Endpoints of `device` open right now (opened and not yet destroyed; the pair counts once). */
  int Open(FaultDevice device) const;
  /** Samples the speakers (separate and the pair's half) took to play, and how many of them were not zero. */
  uint64_t SamplesPlayed() const;
  uint64_t NonZeroSamplesPlayed() const;
  /** The hearing check on what the speakers played (48 kHz): what the phone's user hears. */
  HearingMeter::Reading Played() const;
  /** The hearing check on what is played starts again: nothing heard until a new window shows a tone (a call's start:
   *  the meter's last reading is the call before's until its first window ends). */
  void ResetPlayed();

  struct State;

private:
  std::shared_ptr<State> state_;
  friend class FaultDeviceBackend;
};

/** The options of a backend that are fixed for its life. */
struct FaultBackendOptions {
  /** The backend has a voice-processing unit (Apple's VPIO). Without it OpenVoiceDuplex answers "unsupported", as
   *  off Apple, and the engine takes separate devices. */
  bool voice_pair = false;
};

/** An IMediaDeviceBackend on a FaultScript. No camera. */
class FaultDeviceBackend final : public IMediaDeviceBackend {
public:
  FaultDeviceBackend(const FaultScript& script, FaultBackendOptions options = {});

  std::unique_ptr<IAudioEndpoint> OpenAudio(MediaDeviceKind kind, const AudioDeviceFormat& format,
                                            const std::function<bool()>& still_wanted, std::string* error) override;
  VoiceDuplexEndpoints OpenVoiceDuplex(const AudioDeviceFormat& format, std::string* error) override;

private:
  std::shared_ptr<FaultScript::State> state_;
  FaultBackendOptions options_;
};

} // namespace pp::media::media_testing

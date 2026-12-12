#pragma once
// A call between one emulated phone and a far end, for the platform matrix (audio-resilience ar2). AudioSession is
// process-global, so only the phone is an engine: its devices are the test's FaultDeviceBackend (moved by an emulated
// phone, EmulatedIosPhone), and the far end is plain Opus at the engine's packet size — it sends its tone and runs the
// hearing check on what reaches it, without touching the session.

#include "media/HearingMeter.h"
#include "media/MediaDeviceArbiter.h"
#include "media/MediaEngine.h"
#include "media/testing/FaultDeviceBackend.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

struct OpusDecoder;
struct OpusEncoder;

namespace pp::media::media_testing {

/** The far end: sends `tone_hz` every packet while sending, and hears what it receives. Thread-safe. */
class FarEnd {
public:
  FarEnd(int tone_hz, std::function<void(const MediaPacket&)> send);
  ~FarEnd();
  FarEnd(const FarEnd&) = delete;
  FarEnd& operator=(const FarEnd&) = delete;

  /** Sends, and hears afresh (the reading of an earlier call is gone). */
  void Start();
  void Stop();
  /** A packet from the phone (any thread). */
  void Receive(const MediaPacket& packet);
  /** What the far end hears now. */
  HearingMeter::Reading Heard() const;
  int ToneHz() const { return tone_hz_; }

private:
  void SendLoop();

  const int tone_hz_;
  std::function<void(const MediaPacket&)> send_;
  OpusEncoder* encoder_ = nullptr;
  mutable std::mutex rx_mu_;
  OpusDecoder* decoder_ = nullptr;
  HearingMeter meter_;
  int64_t last_fed_ms_ = 0;
  std::atomic<bool> running_{false};
  std::thread sender_;
};

class PhoneCallRig {
public:
  /** The phone's tone and the far end's (kHearingToneHz[0] and [1]). */
  explicit PhoneCallRig(FaultScript& script, FaultBackendOptions options = {});
  ~PhoneCallRig();
  PhoneCallRig(const PhoneCallRig&) = delete;
  PhoneCallRig& operator=(const PhoneCallRig&) = delete;

  MediaEngine& Phone() { return *engine_; }
  MediaDeviceArbiter& Devices() { return *devices_; }
  FarEnd& Far() { return *far_; }

  /** The phone's duplex session starts (`session_id`), and the far end sends; returns the start's error, or empty. */
  std::string Start(const std::string& session_id = "call:phone");
  /** The phone hangs up and waits, at most `budget`, for its cleanup; the far end stops. */
  bool Stop(std::chrono::milliseconds budget = std::chrono::seconds(5));

  /** The phone's user hears the far end: its speaker played the far end's tone (FaultScript::Played). */
  bool PhoneHearsFar() const;
  /** The phone's engine decodes the far end's tone (its hearing check), played or not. */
  bool PhoneDecodesFar() const;
  bool FarHearsPhone() const;
  /** Until the phone hears the far end and the far end the phone (`heard`), or neither (`!heard`), at most `within`. */
  bool WaitBothHear(std::chrono::milliseconds within, bool heard = true) const;
  /** Both keep hearing each other for all of `span` (longer than the hearing check's hold: a dead path shows). */
  bool KeepBothHearing(std::chrono::milliseconds span = std::chrono::milliseconds(1500)) const;
  bool WaitPhoneHearsFar(std::chrono::milliseconds within, bool heard = true) const;
  bool WaitFarHearsPhone(std::chrono::milliseconds within, bool heard = true) const;

private:
  FaultScript& script_;
  std::unique_ptr<MediaDeviceArbiter> devices_;
  std::unique_ptr<MediaEngine> engine_;
  std::unique_ptr<FarEnd> far_;
  /** The phone's stream id at the far end and the far end's at the phone. */
  static constexpr uint32_t kFarStreamId = 101;
};

} // namespace pp::media::media_testing

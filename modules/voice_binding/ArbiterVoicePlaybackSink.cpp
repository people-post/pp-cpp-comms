#include "voice_binding/VoiceDevices.h"

#include "messaging/voice/OggOpus.h"
#include "voice_binding/VoiceAudioSession.h"

#include <utility>
#include "voice_binding/types/Names.h"

namespace pp::voice_binding {
namespace {

class ArbiterVoicePlaybackSink final : public IVoicePlaybackSink {
public:
  explicit ArbiterVoicePlaybackSink(MediaDeviceArbiter& devices) : devices_(devices) {}
  ~ArbiterVoicePlaybackSink() override { Close(); }

  Roe<void> Open(const std::function<bool()>& still_wanted) override {
    // Not during a call: its holder (the call id, or "ringtone" / "ringback") has the speaker, and a recording
    // has the microphone. Shared speakers would mix, which is what a call must not get.
    if (const std::string by = Blocker(); !by.empty()) {
      return Error(kOpenBusy, "in use by " + by);
    }
    AudioLeaseRequest request;
    request.kind = MediaDeviceKind::Speaker;
    request.holder = kVoicePlayerHolder;
    request.format = AudioDeviceFormat{kOggOpusRate, 1};
    request.still_wanted = still_wanted;
    auto lease = devices_.AcquireAudio(request);
    if (!lease) {
      return Error(kOpenBusy, lease.error().message);
    }
    if (!(*lease)->HasDevice()) {
      return Error(kOpenNoDevice, (*lease)->OpenError());
    }
    lease_ = std::move(*lease);
    VoiceAudioSession::ActivateForPlayback(); // after the open: SDL sets the session itself when it opens a device
    return {};
  }

  int Queued() const override { return lease_ ? lease_->Queued() : 0; }
  bool Write(const void* src, const int bytes) override { return lease_ && lease_->Write(src, bytes); }
  void Clear() override {
    if (lease_) {
      lease_->Clear();
    }
  }
  std::string InterruptedBy() override { return Blocker(); }

  void Close() override {
    if (!lease_) {
      return;
    }
    lease_->Clear();
    lease_.reset();
    // Not while anything else holds the devices: a call owns the audio session then, and a recording that has
    // just started on the microphone must not lose its session to our release.
    if (!OtherHolds(devices_)) {
      VoiceAudioSession::Release();
    }
  }

private:
  static bool OtherHolds(MediaDeviceArbiter& devices) {
    for (const MediaDeviceKind kind : {MediaDeviceKind::Mic, MediaDeviceKind::Speaker}) {
      for (const auto& holder : devices.Holders(kind)) {
        if (holder != kVoicePlayerHolder) {
          return true;
        }
      }
    }
    return false;
  }

  std::string Blocker() const {
    for (const auto& holder : devices_.Holders(MediaDeviceKind::Speaker)) {
      if (holder != kVoicePlayerHolder) {
        return holder;
      }
    }
    for (const auto& holder : devices_.Holders(MediaDeviceKind::Mic)) {
      if (holder != kVoicePlayerHolder) {
        return holder;
      }
    }
    return {};
  }

  MediaDeviceArbiter& devices_;
  std::unique_ptr<AudioDeviceLease> lease_;
};

} // namespace

std::unique_ptr<IVoicePlaybackSink> CreateArbiterVoicePlaybackSink(MediaDeviceArbiter& devices) {
  return std::make_unique<ArbiterVoicePlaybackSink>(devices);
}

} // namespace pp::voice_binding

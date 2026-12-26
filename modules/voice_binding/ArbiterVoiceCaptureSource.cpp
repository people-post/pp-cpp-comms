#include "voice_binding/VoiceDevices.h"

#include "messaging/voice/OggOpus.h"
#include "voice_binding/VoiceAudioSession.h"

#include <utility>
#include "voice_binding/types/Names.h"

namespace pp::voice_binding {
namespace {

/** The microphone lease; refused (busy) when a call holds the microphone. */
class ArbiterVoiceCaptureSource final : public IVoiceCaptureSource {
public:
  explicit ArbiterVoiceCaptureSource(MediaDeviceArbiter& devices) : devices_(devices) {}
  ~ArbiterVoiceCaptureSource() override { Close(); }

  Roe<void> Open(const std::function<bool()>& still_wanted) override {
    AudioLeaseRequest request;
    request.kind = MediaDeviceKind::Mic;
    request.holder = kVoiceRecorderHolder;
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
    VoiceAudioSession::ActivateForRecording(); // after the open: SDL sets the session itself when it opens a device
    return {};
  }

  int Read(void* dst, const int bytes) override { return lease_ ? lease_->Read(dst, bytes) : -1; }

  std::string InterruptedBy() override {
    // A ringing call takes the speaker (ringtone) before it can take the microphone: stop now so the
    // call can start. The recorder holds only the microphone, so any speaker holder is someone else.
    const auto holders = devices_.Holders(MediaDeviceKind::Speaker);
    for (const auto& holder : holders) {
      if (holder != kVoicePlayerHolder) {
        return holder;
      }
    }
    return {};
  }

  void Close() override {
    if (!lease_) {
      return;
    }
    lease_.reset();
    // Back to the playback setup and handed back to the system, unless a call (or its ringtone) has taken the
    // devices meanwhile: the audio session is then theirs and is not touched.
    if (!OtherHolds()) {
      VoiceAudioSession::RestoreForPlayback();
      VoiceAudioSession::Release();
    }
  }

private:
  /** Anything but us holds a microphone or speaker: a call, its ringtone, or a clip that has just begun playing. */
  bool OtherHolds() const {
    for (const MediaDeviceKind kind : {MediaDeviceKind::Mic, MediaDeviceKind::Speaker}) {
      for (const auto& holder : devices_.Holders(kind)) {
        if (holder != kVoiceRecorderHolder) {
          return true;
        }
      }
    }
    return false;
  }

  MediaDeviceArbiter& devices_;
  std::unique_ptr<AudioDeviceLease> lease_;
};

} // namespace

std::unique_ptr<IVoiceCaptureSource> CreateArbiterVoiceCaptureSource(MediaDeviceArbiter& devices) {
  return std::make_unique<ArbiterVoiceCaptureSource>(devices);
}

} // namespace pp::voice_binding

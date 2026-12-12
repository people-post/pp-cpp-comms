#if defined(__ANDROID__)

#include "media/AudioSessionPlatform.h"

#include "media/AndroidAudioSession.h"
#include "media/MediaHost.h"
#include "media/MicEndpoints.h"

#include <SDL3/SDL.h>
#include "media/types/Names.h"

// The Android backend: AndroidAudioSession's logic on the app's host ports and SDL's hints. Everything that decides
// lives in AndroidAudioSession.cpp.

namespace pp::media {
namespace {

class HostAudioSessionPort final : public AndroidAudioSessionPort {
public:
  MediaHost Host() override { return CurrentMediaHost(); }

  void SetCaptureHints(const bool communications) override {
    if (communications) {
      SDL_SetHint(SDL_HINT_AUDIO_DEVICE_STREAM_ROLE, "Communications");
      SDL_SetHint(SDL_HINT_ANDROID_AAUDIO_INPUT_PRESET, "7");
    } else {
      SDL_SetHint(SDL_HINT_AUDIO_DEVICE_STREAM_ROLE, "");
      SDL_SetHint(SDL_HINT_ANDROID_AAUDIO_INPUT_PRESET, "");
    }
  }

  bool AnyMicEndpointOpen() override { return pp::media::AnyMicEndpointOpen(); }
  MicPermission RecordPermission() override { return MicPermissionState(); }
};

} // namespace

AudioSessionPlatform& NativeAudioSessionPlatform() {
  static HostAudioSessionPort* port = new HostAudioSessionPort(); // lives for the process, as the session
  static AndroidAudioSession* session = new AndroidAudioSession(*port);
  return *session;
}

} // namespace pp::media

#endif // defined(__ANDROID__)

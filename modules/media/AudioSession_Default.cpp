#include "media/AudioSessionPlatform.h"

#include "media/types/Names.h"

namespace pp::media {

// A machine with no phone audio session to manage (desktop): every entry point keeps AudioSessionPlatform's default.
AudioSessionPlatform& NativeAudioSessionPlatform() {
  static AudioSessionPlatform desktop;
  return desktop;
}

} // namespace pp::media

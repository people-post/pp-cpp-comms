#include "media/SdlAudioReset.h"
#include "media/types/Names.h"

namespace pp::media {

bool SdlAudioResetSupported() {
  return false;
}

AudioResetResult ResetSdlAudioOnMainThread(std::chrono::milliseconds /*budget*/, std::function<bool()> /*safe_now*/,
                                           std::string* error) {
  if (error) {
    *error = "unsupported";
  }
  return AudioResetResult::Unsupported;
}

} // namespace pp::media

// Desktop Windows / Linux: no tag reader; a sound file's card shows its name and a music-note placeholder.
#include "messaging/voice/AudioFileTags.h"
#include "messaging/types/Names.h"

namespace pp::messaging {

std::optional<AudioFileTags> ReadAudioFileTags(const std::string& /*path*/) {
  return std::nullopt;
}

} // namespace pp::messaging

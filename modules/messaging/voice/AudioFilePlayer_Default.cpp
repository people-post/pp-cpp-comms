// Desktop Windows / Linux: no player of our own for sound files; they open in the system's app.
#include "messaging/voice/AudioFilePlayer.h"
#include "messaging/types/Names.h"

namespace pp::messaging {

std::unique_ptr<IAudioFilePlayer> CreateSystemAudioFilePlayer() {
  return nullptr;
}

} // namespace pp::messaging

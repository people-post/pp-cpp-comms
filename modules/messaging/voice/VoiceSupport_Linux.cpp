#include "messaging/voice/VoiceSupport.h"
#include "messaging/types/Names.h"

namespace pp::messaging {

bool VoiceMessagesSupported() {
  return true; // recorder captures through SDL audio via the arbiter, like calls
}

bool VoicePlaybackSupported() {
  return true; // VoicePlayer plays through SDL audio
}

} // namespace pp::messaging

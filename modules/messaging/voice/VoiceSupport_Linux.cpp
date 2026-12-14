#include "messaging/voice/VoiceSupport.h"
#include "messaging/types/Names.h"

namespace pp::messaging {

bool VoiceMessagesSupported() {
  return false; // no microphone button
}

bool VoicePlaybackSupported() {
  return true; // VoicePlayer plays through SDL audio; only the recorder is unsupported
}

} // namespace pp::messaging

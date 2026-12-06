#include "messaging/voice/VoiceSupport.h"
#include "messaging/types/Names.h"

namespace pp::messaging {

bool VoiceMessagesSupported() {
  return false; // no microphone button, no player: a voice message is a file row
}

} // namespace pp::messaging

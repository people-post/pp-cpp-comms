#include "messaging/voice/VoiceSupport.h"
#include "messaging/types/Names.h"

namespace pp::messaging {

bool VoiceMessagesSupported() {
  return true;
}

bool VoicePlaybackSupported() {
  return true;
}

} // namespace pp::messaging

#include "lib/media/MediaDeviceArbiter.h"
#include "messaging/voice/MediaNames.h"
#include "messaging/voice/VoicePlayer.h"
#include "messaging/voice/VoiceRecorder.h"
#include "messaging/voice/VoiceSupport.h"
#include "messaging/types/Names.h"

namespace pp::messaging {

std::string VoiceDeviceBlockedBy(MediaDeviceArbiter& devices) {
  for (const MediaDeviceKind kind : {MediaDeviceKind::Mic, MediaDeviceKind::Speaker}) {
    for (const auto& holder : devices.Holders(kind)) {
      if (holder != kVoiceRecorderHolder && holder != kVoicePlayerHolder) {
        return holder;
      }
    }
  }
  return {};
}

} // namespace pp::messaging

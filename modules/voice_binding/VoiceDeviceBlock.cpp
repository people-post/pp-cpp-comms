#include "voice_binding/VoiceDevices.h"

#include "voice_binding/types/Names.h"

namespace pp::voice_binding {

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

} // namespace pp::voice_binding

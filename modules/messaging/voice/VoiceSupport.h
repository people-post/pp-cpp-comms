#pragma once

#include <string>
#include "messaging/types/Names.h"

namespace pbr {
class MediaDeviceArbiter; // media, still the app's namespace until it moves (CR030)
} // namespace pbr

namespace pp::messaging {
using ::pbr::MediaDeviceArbiter;
} // namespace pp::messaging

namespace pp::messaging {

/**
 * Whether this build records and plays voice messages. False on Linux: there is no microphone button and a
 * received voice message is a plain file row. True on iOS, Android, macOS and Windows.
 */
bool VoiceMessagesSupported();

/** Who has the microphone or speaker that a voice message would need (a call, a ringtone), or empty. */
std::string VoiceDeviceBlockedBy(MediaDeviceArbiter& devices);

} // namespace pp::messaging

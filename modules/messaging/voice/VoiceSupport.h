#pragma once

#include <string>
#include "messaging/types/Names.h"

namespace pp::media {
class MediaDeviceArbiter;
} // namespace pp::media

namespace pp::messaging {

/**
 * Whether this build records voice messages: true on iOS, Android, macOS, Windows and Linux.
 */
bool VoiceMessagesSupported();

/** Whether this build plays received voice messages: true wherever VoiceMessagesSupported() is. */
bool VoicePlaybackSupported();

/** Who has the microphone or speaker that a voice message would need (a call, a ringtone), or empty. */
std::string VoiceDeviceBlockedBy(MediaDeviceArbiter& devices);

} // namespace pp::messaging

#pragma once

#include "messaging/types/Names.h"

namespace pp::messaging {

/**
 * Whether this build records voice messages: true on iOS, Android, macOS, Windows and Linux.
 */
bool VoiceMessagesSupported();

/** Whether this build plays received voice messages: true wherever VoiceMessagesSupported() is. */
bool VoicePlaybackSupported();

} // namespace pp::messaging

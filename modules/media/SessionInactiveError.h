#pragma once

#include <string_view>
#include "media/types/Names.h"

namespace pp::media {

/**
 * A device start the OS refused because the audio session is not active (iOS: AVAudioSession's '!pla' and '!rec' from
 * the voice unit's start): the words an open's error carries when it says so. The capture thread takes it as the fact
 * "the session's devices do not run" (AudioOwner::NoteDevicesRunning), as it does a voice unit that stopped calling back.
 */
inline constexpr std::string_view kSessionInactiveError = "the audio session is not active";

inline bool IsSessionInactiveError(const std::string_view error) {
  return error.find(kSessionInactiveError) != std::string_view::npos;
}

} // namespace pp::media

#pragma once

#include <SDL3/SDL.h>
#include "media/types/Names.h"

namespace pp::media {

/**
 * The platform's SDL audio hints, before SDL's audio starts and before each device opens (CMake source-selects
 * SdlAudioBootstrap_*.cpp):
 * - Linux: a stable driver when none is set (ALSA). pipewire-pulse + libpulse can abort in pa_make_fd_cloexec on open
 *   (dogfood: RefreshPendingRing → CallRingtone → SDL_OpenAudioDeviceStream); ALSA usually reaches the same PipeWire
 *   graph through the ALSA plugin.
 * - iOS: none here. While the audio owner holds a claim, SDL leaves the AVAudioSession's category, options,
 *   activation and sample rate alone (HoldSdlSessionHint, SdlSessionHint.h); without it SDL rewrites the session at
 *   every open and deactivates it when its last device closes.
 * - Elsewhere: none.
 */
void ApplySdlAudioHints();

inline bool EnsureSdlAudioSubsystem() {
  ApplySdlAudioHints();
  if (SDL_WasInit(SDL_INIT_AUDIO)) {
    return true;
  }
  return SDL_InitSubSystem(SDL_INIT_AUDIO);
}

} // namespace pp::media

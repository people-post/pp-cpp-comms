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
 * - iOS: AudioSession manages the AVAudioSession (IosAudioSession), so SDL leaves its category, options, activation
 *   and sample rate alone (pp-cpp-sdl's PP_SDL_AUDIO_SESSION_MANAGED_BY_APP, set by name: an SDL without it ignores
 *   it). Otherwise SDL rewrites the session at every open and deactivates it when its last device closes, under a
 *   call.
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

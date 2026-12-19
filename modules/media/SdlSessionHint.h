#pragma once

#include "media/types/Names.h"

namespace pp::media {

/**
 * SDL's hands off the OS audio session (iOS: pp-cpp-sdl's PP_SDL_AUDIO_SESSION_MANAGED_BY_APP; an SDL without it
 * ignores it): held by the audio owner whenever it holds any claim (a call, a ringback, the ring, a clip, the end tone),
 * so no SDL stream opened or closed meanwhile rewrites or deactivates the session (AR015: only the owner calls it).
 * Let go when the owner holds none: a product's own sounds through SDL then keep SDL's handling. Elsewhere it changes
 * nothing. Called on the owner's thread (CMake source-selects the SdlAudioBootstrap_*.cpp that sets it).
 */
void HoldSdlSessionHint(bool held);

/** Whether the owner holds it now (any platform; tests read it). */
bool SdlSessionHintHeld();

} // namespace pp::media

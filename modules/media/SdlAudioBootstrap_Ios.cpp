#include "media/SdlAudioBootstrap.h"

#include <SDL3/SDL.h>
#include "media/types/Names.h"

namespace pp::media {

void ApplySdlAudioHints() {
  // By name: pp-cpp-sdl v1.1.0 declares it (PP_SDL_HINT_AUDIO_SESSION_MANAGED_BY_APP); an older SDL ignores it.
  SDL_SetHint("PP_SDL_AUDIO_SESSION_MANAGED_BY_APP", "1");
}

} // namespace pp::media

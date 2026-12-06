#include "media/SdlAudioBootstrap.h"

#include <SDL3/SDL.h>
#include "media/types/Names.h"

namespace pp::media {

void PreferLinuxAlsaAudioDriverIfUnset() {
  const char* driver = SDL_GetHint(SDL_HINT_AUDIO_DRIVER);
  if (!driver || !driver[0]) {
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "alsa");
  }
}

} // namespace pp::media

#include "media/SdlAudioBootstrap.h"
#include "media/SdlSessionHint.h"

#include <atomic>

#include <SDL3/SDL.h>
#include "media/types/Names.h"

namespace pp::media {

void ApplySdlAudioHints() {
  const char* driver = SDL_GetHint(SDL_HINT_AUDIO_DRIVER);
  if (!driver || !driver[0]) {
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "alsa");
  }
}

namespace {
std::atomic<bool> g_session_hint_held{false};
} // namespace

bool SdlSessionHintHeld() {
  return g_session_hint_held.load(std::memory_order_acquire);
}

void HoldSdlSessionHint(const bool held) {
  g_session_hint_held.store(held, std::memory_order_release);
}

} // namespace pp::media

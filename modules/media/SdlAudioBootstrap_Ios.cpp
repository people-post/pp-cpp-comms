#include "media/SdlAudioBootstrap.h"
#include "media/SdlSessionHint.h"

#include <atomic>

#include <SDL3/SDL.h>
#include "media/types/Names.h"

namespace pp::media {

void ApplySdlAudioHints() {
  // The session's hint is the audio owner's (HoldSdlSessionHint): held while it holds a claim, not set here.
}

namespace {
std::atomic<bool> g_session_hint_held{false};
} // namespace

bool SdlSessionHintHeld() {
  return g_session_hint_held.load(std::memory_order_acquire);
}

void HoldSdlSessionHint(const bool held) {
  // By name: pp-cpp-sdl v1.1.0 declares it (PP_SDL_HINT_AUDIO_SESSION_MANAGED_BY_APP); an older SDL ignores it.
  SDL_SetHint("PP_SDL_AUDIO_SESSION_MANAGED_BY_APP", held ? "1" : "0");
  g_session_hint_held.store(held, std::memory_order_release);
}

} // namespace pp::media

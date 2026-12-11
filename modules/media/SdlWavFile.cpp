#include "media/WavFile.h"

#include <SDL3/SDL.h>

#include "media/types/Names.h"

namespace pp::media {

Roe<WavPcm> LoadWavAsMonoS16(const std::string& path) {
  SDL_AudioSpec spec{};
  Uint8* buf = nullptr;
  Uint32 len = 0;
  if (!SDL_LoadWAV(path.c_str(), &spec, &buf, &len) || !buf || len == 0) {
    if (buf) {
      SDL_free(buf);
    }
    return Error(std::string("SDL_LoadWAV: ") + SDL_GetError());
  }
  WavPcm wav;
  wav.freq = spec.freq > 0 ? spec.freq : 24000;
  wav.channels = spec.channels > 0 ? static_cast<int>(spec.channels) : 1;

  if (spec.format == SDL_AUDIO_S16 && spec.channels == 1) {
    wav.pcm.assign(buf, buf + len);
    SDL_free(buf);
    return wav;
  }

  SDL_AudioSpec dst = spec;
  dst.format = SDL_AUDIO_S16;
  dst.channels = 1;
  Uint8* converted = nullptr;
  int converted_len = 0;
  const bool ok = SDL_ConvertAudioSamples(&spec, buf, static_cast<int>(len), &dst, &converted, &converted_len);
  SDL_free(buf);
  if (!ok || !converted || converted_len <= 0) {
    std::string error = std::string("convert failed: ") + SDL_GetError();
    if (converted) {
      SDL_free(converted);
    }
    return Error(std::move(error));
  }
  wav.pcm.assign(converted, converted + converted_len);
  SDL_free(converted);
  wav.freq = dst.freq > 0 ? dst.freq : wav.freq;
  wav.channels = 1;
  return wav;
}

} // namespace pp::media

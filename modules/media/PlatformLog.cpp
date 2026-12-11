#include "media/PlatformLog.h"

#include <SDL3/SDL.h>

#include <cstdarg>

namespace pp::media {

void PlatformLog(const char* fmt, ...) {
  va_list args;
  va_start(args, fmt);
  SDL_LogMessageV(SDL_LOG_CATEGORY_APPLICATION, SDL_LOG_PRIORITY_INFO, fmt, args);
  va_end(args);
}

} // namespace pp::media

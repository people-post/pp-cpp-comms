#pragma once

#include "media/types/Names.h"

namespace pp::media {

#if defined(__GNUC__) || defined(__clang__)
#define PP_MEDIA_PRINTF_FORMAT(fmt, args) __attribute__((format(printf, fmt, args)))
#else
#define PP_MEDIA_PRINTF_FORMAT(fmt, args)
#endif

/**
 * A line in the platform's own log (the console; logcat on Android; the system log on Apple), printf-style: where the
 * device layer's lines go, which the app's log file does not take (pp-specs cpp-source-layout CS022: SDL stays inside
 * media's device backend). Any thread.
 */
void PlatformLog(const char* fmt, ...) PP_MEDIA_PRINTF_FORMAT(1, 2);

} // namespace pp::media

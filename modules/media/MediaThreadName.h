#pragma once

#include "media/types/Names.h"

namespace pp::media {

/** Names the calling thread (Apple: shows in ReadThreadCpu samples and debuggers; elsewhere: no-op). */
void SetMediaThreadName(const char* name);

} // namespace pp::media

#pragma once

#include "common/Error.h"

#include <string>
#include <vector>
#include "media/types/Names.h"

namespace pp::media {

/** A sound file's samples as 16-bit signed mono PCM (native byte order), at its own rate. */
struct WavPcm {
  std::vector<unsigned char> pcm;
  int freq = 0;
  int channels = 1;
};

/** The WAV file at `path`, converted to 16-bit mono when it is not (a call's ring sound). Any thread. */
Roe<WavPcm> LoadWavAsMonoS16(const std::string& path);

} // namespace pp::media

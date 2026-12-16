#pragma once

#include <cstdint>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {

/**
 * Synthesizes one 5.0 s cycle of the caller ringback tone (CN "嘟——嘟——"):
 * 1.0 s of 450 Hz sine at peak -6 dBFS (0.5 * INT16_MAX) with 10 ms
 * raised-cosine fade-in/out on the burst, followed by 4.0 s of silence. -6 dBFS: the voice path's make-up (+6 dB on
 * the voice-processing path, MediaEngine) over the old -12 dBFS, as the ringback plays under the same VoIP session the
 * OS turns down — at -12 dBFS it was barely heard.
 * Mono, 16-bit signed PCM at `sample_rate`.
 */
std::vector<int16_t> MakeRingbackCycle(int sample_rate);

} // namespace pp::calls

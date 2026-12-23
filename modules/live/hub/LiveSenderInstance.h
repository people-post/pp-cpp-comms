#pragma once

#include <cstdint>
#include "live/types/Names.h"

namespace pp::live {

/**
 * A fresh sender instance for a stream whose numbering starts again: random and nonzero, the value a live path's
 * frames carry (calls-through-live CT005: the frame stays behind live; its users ask live for the instance).
 */
uint64_t NewLiveSenderInstance();

} // namespace pp::live

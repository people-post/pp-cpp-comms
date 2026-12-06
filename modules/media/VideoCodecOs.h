#pragma once

#include "media/types/IVideoCodec.h"

#include <memory>
#include "media/types/Names.h"

namespace pp::media {

/** OS-selected HW codec entry (CMake source-selects one VideoCodec_*.cpp). */
std::unique_ptr<IVideoCodec> CreateOsVideoCodec();

} // namespace pp::media

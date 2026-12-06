#pragma once

#include "media/types/IVideoCodec.h"

#include <memory>
#include <string>
#include "media/types/Names.h"

namespace pp::media {

std::unique_ptr<IVideoCodec> MakeUnavailableVideoCodec(std::string reason);

} // namespace pp::media

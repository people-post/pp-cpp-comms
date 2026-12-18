#pragma once

#include <cstddef>

namespace pp::media {

/** Concurrent remote video decoders for this platform's media session. */
std::size_t MaxRemoteVideoDecoders();

} // namespace pp::media

#pragma once

#include <cstddef>

namespace pp::media {

/**
 * How many remote video decoders this device can run at once: a capability, not a product's choice (which streams,
 * and how many under this, are the app's: MediaEngine::SetWantedRemoteVideo). Native macOS, Windows and Linux: 8 (a
 * Mac kept 8 VideoToolbox decoders alive together, each decoding 640x360 H264). iOS and Android, an iOS app on a Mac
 * included: 4.
 */
std::size_t RemoteVideoCeiling();

} // namespace pp::media

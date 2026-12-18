#include "media/RemoteVideoLimit.h"

namespace pp::media {

std::size_t MaxRemoteVideoDecoders() {
  return 8;
}

} // namespace pp::media

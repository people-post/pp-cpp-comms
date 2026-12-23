#include "live/hub/LiveSenderInstance.h"

#include "mesh/l4/shared/MediaFrame.h"

namespace pp::live {

uint64_t NewLiveSenderInstance() {
  return mesh::NewMediaSenderInstance();
}

} // namespace pp::live

#include "media/CameraCandidates.h"
#include "media/types/Names.h"

namespace pp::media {

bool IsBorrowedCameraName(const char* /*name*/) {
  return false;
}

} // namespace pp::media

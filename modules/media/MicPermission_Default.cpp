#include "media/MicPermission.h"
#include "media/types/Names.h"

namespace pp::media {

MicPermission MicPermissionState() {
  return MicPermission::Granted;
}

void RequestMicPermission(std::function<void(bool granted)> done) {
  if (done) {
    done(true);
  }
}

} // namespace pp::media

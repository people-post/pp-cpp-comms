#include "media/CameraPermission.h"
#include "media/types/Names.h"

namespace pp::media {

CameraPermission CameraPermissionState() {
  return CameraPermission::Granted;
}

void RequestCameraPermission(std::function<void(bool granted)> done) {
  if (done) {
    done(true);
  }
}

} // namespace pp::media

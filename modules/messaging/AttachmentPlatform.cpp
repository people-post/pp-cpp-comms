#include "messaging/AttachmentPlatform.h"

#include <mutex>
#include <utility>
#include "messaging/types/Names.h"

namespace pp::messaging {

namespace {

std::mutex& PlatformMutex() {
  static std::mutex mutex;
  return mutex;
}

AttachmentPlatform& Installed() {
  static AttachmentPlatform platform;
  return platform;
}

} // namespace

void SetAttachmentPlatform(AttachmentPlatform platform) {
  std::lock_guard lock(PlatformMutex());
  Installed() = std::move(platform);
}

AttachmentPlatform CurrentAttachmentPlatform() {
  std::lock_guard lock(PlatformMutex());
  return Installed();
}

} // namespace pp::messaging

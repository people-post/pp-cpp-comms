#include "messaging/ReadableFiles.h"

#include "common/Logger.h"
#include "common/RemoveFiles.h"

namespace pp::messaging {

size_t RemoveReadableFiles(const std::vector<std::filesystem::path>& paths) {
  const size_t stay = pp::RemoveFiles(paths);
  if (stay > 0) {
    logging::getLogger("AttachmentCache").warning
        << stay << " file(s) could not be removed now; a view is tried again at the next lock or start";
  }
  return stay;
}

} // namespace pp::messaging

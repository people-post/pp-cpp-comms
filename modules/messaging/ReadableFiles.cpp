#include "messaging/ReadableFiles.h"

#include "common/Logger.h"

#include <chrono>
#include <system_error>
#include <thread>

namespace pp::messaging {
namespace {

/** Tries again this many times, waiting 2, 4 … 64 ms (about 0.13 s in all). */
constexpr int kRetries = 6;

/** One try at `path` and all in it; how many files stay. A folder that cannot be read counts as one. */
size_t RemoveOnce(const std::filesystem::path& path) {
  std::error_code ec;
  const std::filesystem::file_status status = std::filesystem::symlink_status(path, ec);
  if (status.type() == std::filesystem::file_type::not_found) {
    return 0;
  }
  if (status.type() != std::filesystem::file_type::directory) {
    std::filesystem::remove(path, ec);
    return ec ? 1 : 0;
  }
  std::vector<std::filesystem::path> inside; // listed first: the folder is not changed while it is read
  for (std::filesystem::directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec)) {
    inside.push_back(it->path());
  }
  size_t stay = ec ? 1 : 0;
  for (const std::filesystem::path& entry : inside) {
    stay += RemoveOnce(entry);
  }
  if (stay == 0) {
    std::filesystem::remove(path, ec); // an empty folder that stays holds nothing to read
    if (ec == std::errc::directory_not_empty) {
      return 1; // a file came in meanwhile: looked at again
    }
  }
  return stay;
}

} // namespace

size_t RemoveReadableFiles(const std::vector<std::filesystem::path>& paths,
                           const std::function<void(std::chrono::milliseconds)>& wait) {
  std::vector<std::filesystem::path> left = paths;
  size_t stay = 0;
  for (int attempt = 0;; ++attempt) {
    stay = 0;
    std::erase_if(left, [&stay](const std::filesystem::path& path) {
      const size_t here = path.empty() ? 0 : RemoveOnce(path);
      stay += here;
      return here == 0;
    });
    if (left.empty()) {
      return 0;
    }
    if (attempt >= kRetries) {
      break;
    }
    const std::chrono::milliseconds pause(2 << attempt);
    if (wait) {
      wait(pause);
    } else {
      std::this_thread::sleep_for(pause);
    }
  }
  logging::getLogger("AttachmentCache").warning
      << stay << " file(s) could not be removed now; a view is tried again at the next lock or start";
  return stay;
}

} // namespace pp::messaging

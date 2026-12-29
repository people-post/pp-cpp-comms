// A voice message's file from whoever sent it: its kind by its first bytes (SniffAudioContainer), and its Ogg Opus stream
// (ParseOggOpus). A page with a wrong checksum is refused before anything in it is read, so the input is read as it is
// and again with every page's checksum made right. A stream that is read is written and read again as the same.

#include "messaging/voice/AudioContainerSniff.h"
#include "messaging/voice/OggOpus.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace pp::messaging;

namespace {

constexpr size_t kPageHeader = 27;
constexpr size_t kChecksumAt = 22;

/** `file` with the checksum of each whole page from its start made right. */
std::vector<uint8_t> WithChecksums(std::vector<uint8_t> file) {
  size_t at = 0;
  while (file.size() - at >= kPageHeader && std::memcmp(file.data() + at, "OggS", 4) == 0) {
    const size_t segments = file[at + 26];
    if (file.size() - at < kPageHeader + segments) {
      break;
    }
    size_t page = kPageHeader + segments;
    for (size_t i = 0; i < segments; ++i) {
      page += file[at + kPageHeader + i];
    }
    if (file.size() - at < page) {
      break;
    }
    std::memset(file.data() + at + kChecksumAt, 0, 4);
    const uint32_t crc = OggCrc32(file.data() + at, page);
    for (size_t i = 0; i < 4; ++i) {
      file[at + kChecksumAt + i] = static_cast<uint8_t>(crc >> (8 * i));
    }
    at += page;
  }
  return file;
}

void CheckFile(const std::vector<uint8_t>& file) {
  (void)SniffAudioContainer(file.data(), file.size());
  const auto read = ParseOggOpus(file.data(), file.size());
  if (!read) {
    return;
  }
  const OggOpusLimits limits;
  if (read->packets.empty() || read->packets.size() > limits.max_packets || read->valid_samples == 0 ||
      read->valid_samples > limits.max_samples) {
    std::abort();
  }
  const std::vector<uint8_t> written = BuildOggOpus(
      read->packets, read->valid_samples, {.pre_skip = read->pre_skip, .input_rate = read->input_rate, .serial = 1});
  const auto again = ParseOggOpus(written.data(), written.size());
  // Its length only as the packets and the writer's 20 ms agree: another packet length is read, never written.
  if (!again || again->packets != read->packets || again->pre_skip != read->pre_skip ||
      again->input_rate != read->input_rate || again->valid_samples > read->valid_samples) {
    std::abort();
  }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const std::vector<uint8_t> file(data, data + size);
  CheckFile(file);
  CheckFile(WithChecksums(file));
  return 0;
}

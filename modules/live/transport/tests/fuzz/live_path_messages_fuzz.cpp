// What the peer sends on the live paths' control lane (LivePaths' OnControlFrame): DecodeLivePathMessage — heartbeats,
// migrate and its ack, path add, release, bye — through common::TryParseObject.

#include "live/transport/LivePathMessages.h"

#include <cstddef>
#include <cstdint>
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  (void)pp::live::DecodeLivePathMessage(std::string(reinterpret_cast<const char*>(data), size));
  return 0;
}

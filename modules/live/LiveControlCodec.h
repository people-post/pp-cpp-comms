#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include "live/types/Names.h"

namespace pp::live {

/**
 * The 1:1 call-media session's messages on its control channel (JSON, v1), both directions: the hello that opens a
 * call's leg, its answer, and the bye of a call its sender ended. LivePairLegs sends and reads them. The channel also
 * carries the path messages (`migrate`, `path_add`, `migrate_ack`, `path_release`, `path_release_ack`, `hb`), which
 * are the mesh's live paths' (mesh/live/LivePathMessages.h): they never reach the call, and decode here as Unknown.
 */
enum class LiveControlType {
  Unknown,
  Hello,
  HelloAck,
  /** The sender ended the call on purpose (K014): the stream's close that follows is no lost path. */
  Bye,
};

struct LiveControl {
  LiveControlType type = LiveControlType::Unknown;
  std::string session_id;
  /** Hello: 1 when absent. */
  uint32_t media_epoch = 0;
  /** Hello: the sender is the call's offerer. */
  bool sender_offerer = false;
  /** HelloAck. */
  bool ok = false;
  std::string error;
};

/** None when `json` is not a JSON object; a `type` that is no session message decodes as Unknown. */
std::optional<LiveControl> DecodeLiveControl(const std::string& json);

std::string EncodeLiveHello(const std::string& session_id, uint32_t media_epoch, bool offerer);
std::string EncodeLiveHelloAck(bool ok, const char* error = nullptr);
/** The live paths send it (LivePathSet::Close(say_bye)); here for the pins. */
const std::string& EncodeLiveBye();

} // namespace pp::live

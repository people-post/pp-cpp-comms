#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

/**
 * The 1:1 call-media session's messages on its control channel (JSON, v1), both directions: the hello that opens a
 * call's leg, its answer, and the bye of a call its sender ended. LivePairLegs sends and reads them. The channel also
 * carries the path messages (`migrate`, `path_add`, `migrate_ack`, `path_release`, `path_release_ack`, `hb`), which
 * are the mesh's live paths' (live/transport/LivePathMessages.h): they never reach the call, and decode here as Unknown.
 */
enum class LiveControlType {
  Unknown,
  Hello,
  HelloAck,
  /** The sender ended the call on purpose (K014): the stream's close that follows is no lost path. */
  Bye,
  /**
   * The data track (traffic-classes TC009): send these frames of the receiver's data channel again. A peer before it
   * reads it as Unknown and ignores it.
   */
  Repair,
  /**
   * A note from the call's other end, sealed under the call's key (`sealed`: base64 of a media frame sealed under the
   * leg's frame context + `|note`): what only the call's people may read and that needs no data track (V070: the
   * accept's body). A peer before it reads it as Unknown and ignores it.
   */
  Note,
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
  /** Repair: the data channel (0–15) and its seqs (at most kLiveRepairMaxSeqs, nonzero). */
  uint8_t data_channel = 0;
  std::vector<uint32_t> seqs;
  /** Note: the sealed frame, base64. */
  std::string sealed;
};

/** A repair names at most this many seqs (the media relay's `repair` op takes as many). */
inline constexpr size_t kLiveRepairMaxSeqs = 64;

/** None when `json` is not a JSON object; a `type` that is no session message decodes as Unknown. */
std::optional<LiveControl> DecodeLiveControl(const std::string& json);

std::string EncodeLiveHello(const std::string& session_id, uint32_t media_epoch, bool offerer);
std::string EncodeLiveHelloAck(bool ok, const char* error = nullptr);
/** The live paths send it (LivePathSet::Close(say_bye)); here for the pins. */
const std::string& EncodeLiveBye();
/** `{"v":1,"type":"repair","channel":…,"seqs":[…]}` (the first kLiveRepairMaxSeqs of `seqs`). */
std::string EncodeLiveRepair(uint8_t data_channel, const std::vector<uint32_t>& seqs);
/** `{"v":1,"type":"note","sealed":"<base64>"}`. */
std::string EncodeLiveNote(const std::string& sealed_b64);
/** A note's plaintext is at most this long (it rides one control message). */
inline constexpr size_t kLiveNoteMaxBytes = 2048;

} // namespace pp::live

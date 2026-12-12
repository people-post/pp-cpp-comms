#pragma once

#include "live/hub/LiveDataPlane.h"
#include "live/hub/LiveSendPort.h"
#include "live/LiveKeyRing.h"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_set>
#include "live/types/Names.h"

namespace pp::live {

/**
 * What a path's data threads may read (live-sessions DESIGN § Threads rule 2): the owner builds it, publishes it whole
 * (`std::shared_ptr<const LivePathView>`) and swaps it on every change; a data thread loads it once per frame and never
 * holds owner state. Immutable once published.
 */
struct LivePathView {
  /** The session's key ring (one per session, rule 3), once a seat is live; null before (frames are dropped). */
  std::shared_ptr<LiveKeyRing> keys;
  /** The others' streams the session takes; a frame of any other is dropped. */
  std::unordered_set<uint32_t> wanted;
  /** Streams heard for live's signals alone (a joiner not admitted): their channel-15 data frames, nothing else. */
  std::unordered_set<uint32_t> signals_only;
  /** This device's publisher stream (0: none). */
  uint32_t local_stream_id = 0;
  /** The product's AEAD context for the frames (e.g. calls' "call-media-sfu|<call id>"): live never spells it. */
  std::string frame_context;
  /** Where sealed frames go (null: no transport now; a closed port takes nothing). */
  std::shared_ptr<LiveSendPort> send;
  /** The session's data track (null: none): data frames go there, never to the engine. */
  std::shared_ptr<LiveDataPlane> data;
};

} // namespace pp::live

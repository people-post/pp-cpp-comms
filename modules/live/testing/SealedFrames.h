#pragma once

#include "live/testing/SimEngine.h"
#include "live/testing/SimPair.h"
#include "live/testing/SimRelay.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include "live/types/Names.h"

// A session's member as the relay sees one, for the tests that play the others of a group: its frames sealed and opened
// as a member's device does (the media frame stays behind live, calls-through-live CT005), and its seat on a simulated
// relay. `context` is the product's seal context for the session.

namespace pp::live::live_testing {

/**
 * An audio frame of `stream`, sealed under `key` for `epoch`: one Opus TOC byte, so there is no audio in it (a silent
 * sender's, as far as the engine's track is concerned).
 */
mesh::MediaDataFrame SilentAudioFrame(const ByteVector& key, const std::string& context, uint32_t epoch,
                                      uint32_t stream, uint32_t seq);

/** The payload of a frame a relay brought; an error: another key, epoch or context sealed it. */
Roe<std::vector<uint8_t>> OpenFrame(const ByteVector& key, const std::string& context, uint32_t epoch,
                                    const mesh::MediaDataFrame& frame);

/** Seal a simulated sender's packet as `stream`'s and send it to the relay `client` is seated on. */
void SendSealed(SimRelayClient& client, const ByteVector& key, const std::string& context, uint32_t epoch,
                uint32_t stream, const SimPacket& packet);

/**
 * Seat a scripted member on a relay: `client` attaches to `hop_peer_id` in `session`, reads its frames and subscribes to
 * the audio of `streams`. `done` hears whether all of it held.
 */
void SeatMemberOn(SimRelayClient& client, SimDial& dial, const std::string& hop_peer_id,
                  const std::string& hop_multiaddr, const std::string& session, std::vector<uint32_t> streams,
                  std::function<void(bool seated)> done);

} // namespace pp::live::live_testing

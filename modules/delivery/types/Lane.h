#pragma once

#include <cstdint>

namespace pp::delivery {

/**
 * Which lane a port's traffic takes, in records' words (pp-specs traffic-classes TC001: the products name their
 * channels' classes). Each port states its lane next to its declaration; the network binding maps every lane to its
 * transport's class, with no default, so a lane without one fails the build.
 */
enum class Lane : uint8_t {
  /** A chat's envelope, its receipts, the account-card exchange. */
  Messages,
  /** A relay node's own service: its questions, quotes, the mail watch. */
  RelayService,
  /** A file someone is waiting for: a chat's file, a relay store's stream. */
  WantedFile,
  /** History asked from a peer: what waits while a call is on. */
  Catchup,
};

/** pp-cpp-core's ports, which do not name a lane themselves: a relay's questions (`IRelayTransport`). */
inline constexpr Lane kRelayTransportLane = Lane::RelayService;
/** A relay store's byte stream (`IStoreChannelOpener`). */
inline constexpr Lane kStoreChannelLane = Lane::WantedFile;

} // namespace pp::delivery

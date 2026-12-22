#pragma once

#include <cstdint>
#include <string>

namespace pp::delivery {

/** What the chat shows of a peer's direct link, in records' words (the network binding maps its own phases). */
enum class PeerLinkPhase : uint8_t {
  /** Not reachable directly now: no address we may dial, or the network is down. */
  Unavailable,
  /** Not linked, but it may be reached (an address we may dial, or a past dial waiting to try again). */
  Idle,
  /** Being reached now: a dial or a handshake under way. */
  Reaching,
  /** A link is up. */
  Linked,
};

/** A peer's direct link: its phase, and the device it is to (empty: none named yet). */
struct PeerLink {
  PeerLinkPhase phase = PeerLinkPhase::Unavailable;
  std::string device;
};

/** What happened in a direct chat, as far as reaching its peer goes. */
enum class DirectChatEvent : uint8_t {
  /** A direct chat is opened, or about to be used: worth reaching its peer ahead. */
  Opened,
  /** A message went or came over a direct link: a link kept warm stays so; on its own it reaches nobody. */
  Exchanged,
};

} // namespace pp::delivery

#pragma once

#include "delivery/types/PeerLink.h"

#include <string>
#include "messaging/types/Names.h"

namespace pp::messaging {

// What a direct chat's header shows of its link to the peer.

/** Product-facing path for chat header chrome (not dial/punch mechanics). */
enum class ThreadPeerPathKind {
  None = 0,
  Direct,     // live ADP PeerLink
  ViaHop,     // live circuit/media carrier PeerLink
  ViaRelay,   // the HTTP message relay only (no live mesh link)
  Connecting, // dial / handshake / punch — short-lived
  Degraded,   // not trying now after a failed reach; a retry may help
  Failed,     // offline / can't connect
  Ready,      // idle, not yet dialing
};

/** Aggregated peer-link UX for a direct chat thread. */
struct ThreadPeerLinkView {
  ThreadPeerPathKind path_kind = ThreadPeerPathKind::None;
  /**
   * Deprecated: always empty. The network's own failure text stays in the network's log; a chat's view carries no
   * reason (records-off-network R4). Goes in a later release.
   */
  std::string detail;
  /** A retry may help (not trying now after a failed reach): the facade's NoteRetryAsked asks to try now. */
  bool show_retry = false;
  /** Messages can go via a relay (the peer has an Account ID, its inbox, and a relay is configured). */
  bool relay_available = false;
};

/** A direct chat's view of `link` (the reach's, for the chat's peer), where a relay can carry messages or not. */
ThreadPeerLinkView PeerLinkViewOf(const PeerLink& link, bool relay_available);

} // namespace pp::messaging

#pragma once

#include "mesh/host/MeshPorts.h"

#include <string>
#include "messaging/types/Names.h"

namespace pp::messaging {

// What a direct chat's header shows of its link to the peer (capability-repos CR030).

/** Product-facing path for chat header chrome (not dial/punch mechanics). */
enum class ThreadPeerPathKind {
  None = 0,
  Direct,     // live ADP PeerLink
  ViaHop,     // live circuit/media carrier PeerLink
  ViaRelay,   // Brief/HTTP message relay only (no live mesh link)
  Connecting, // dial / handshake / punch — short-lived
  Degraded,   // backoff / retry soon
  Failed,     // offline / can't connect
  Ready,      // idle, not yet dialing
};

/** Aggregated peer-link UX for a direct chat thread. */
struct ThreadPeerLinkView {
  mesh::MeshPeerLinkPhase phase = mesh::MeshPeerLinkPhase::Unavailable;
  ThreadPeerPathKind path_kind = ThreadPeerPathKind::None;
  /** The transport's own failure text, for the log (the GUI words the state — PeerLinkText). */
  std::string detail;
  /** A retry may help (backing off after a failed dial). */
  bool show_retry = false;
  int backoff_seconds = 0;
  bool has_direct_endpoint = false;
  /** Messages can go via the Brief relay (the peer has an Account ID, its inbox, and a relay is configured). */
  bool relay_available = false;
  bool carrier_backed = false;
};

} // namespace pp::messaging

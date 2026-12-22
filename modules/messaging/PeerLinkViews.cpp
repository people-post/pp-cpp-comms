#include "messaging/PeerLinkViews.h"

namespace pp::messaging {

ThreadPeerLinkView PeerLinkViewOf(const PeerLink& link, const bool relay_available) {
  ThreadPeerLinkView view;
  view.relay_available = relay_available;
  switch (link.phase) {
    case PeerLinkPhase::Linked:
      view.path_kind = link.carried ? ThreadPeerPathKind::ViaHop : ThreadPeerPathKind::Direct;
      break;
    case PeerLinkPhase::Reaching:
      view.path_kind = ThreadPeerPathKind::Connecting; // never a settled badge
      break;
    case PeerLinkPhase::Waiting:
      view.path_kind = ThreadPeerPathKind::Degraded;
      view.show_retry = true; // the facade's NoteRetryAsked asks the reach to try now
      break;
    case PeerLinkPhase::Idle:
      view.path_kind = ThreadPeerPathKind::Ready;
      break;
    case PeerLinkPhase::Unavailable:
      view.path_kind = relay_available ? ThreadPeerPathKind::ViaRelay : ThreadPeerPathKind::Failed;
      break;
  }
  return view;
}

} // namespace pp::messaging

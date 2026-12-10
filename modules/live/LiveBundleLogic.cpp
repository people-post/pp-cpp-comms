#include "live/LiveBundleLogic.h"
#include "live/types/Names.h"

namespace pp::live {

LiveInboundHelloDecision DecideLiveInboundHello(const LiveInboundHelloContext& ctx) {
  if (ctx.from_another_peer) {
    return LiveInboundHelloDecision::RejectPeer;
  }
  if (ctx.other_bundle_busy) {
    return LiveInboundHelloDecision::RejectBusy;
  }
  switch (ctx.phase) {
    case LiveBundlePhase::MediaReady:
    case LiveBundlePhase::AwaitingMedia:
    case LiveBundlePhase::InboundHello:
    case LiveBundlePhase::Closing:
      return LiveInboundHelloDecision::RejectBusy;
    case LiveBundlePhase::OutboundHello:
      // Simultaneous open: exactly one side must win. local_wins_glare is role-aware and
      // antisymmetric (LocalWinsPairGlareForRoles). The old rule let an answerer always yield
      // and an offerer with the lower PeerId yield too — both yielded, both bundles closed.
      if (ctx.local_wins_glare) {
        return LiveInboundHelloDecision::RejectGlare;
      }
      // Loser (or outbound not bound yet): accept inbound and drop any provisional outbound.
      return LiveInboundHelloDecision::AcceptAndYield;
    case LiveBundlePhase::Idle:
      return LiveInboundHelloDecision::Accept;
  }
  return LiveInboundHelloDecision::RejectBusy;
}

LiveHelloAckDecision DecideLiveHelloAck(const LiveHelloAckContext& ctx) {
  if (!ctx.from_outbound_control) {
    return LiveHelloAckDecision::IgnoreStale;
  }
  if (ctx.phase == LiveBundlePhase::InboundHello || ctx.phase == LiveBundlePhase::Idle ||
      ctx.phase == LiveBundlePhase::Closing || ctx.phase == LiveBundlePhase::MediaReady) {
    return LiveHelloAckDecision::IgnoreStale;
  }
  if (ctx.phase != LiveBundlePhase::OutboundHello && ctx.phase != LiveBundlePhase::AwaitingMedia) {
    return LiveHelloAckDecision::IgnoreStale;
  }
  if (ctx.ack_ok) {
    return LiveHelloAckDecision::ProceedToMedia;
  }
  // Dual-dial: peer may RejectGlare our outbound even when identities were briefly unknown.
  // Yield so inbound adopt can proceed instead of failing the leg. A refusal for glare means the peer's own hello is
  // on its way: wait for it, whatever our role — it may come after the refusal (Amp keeps no order across a link's
  // channels), and failing here ended the call before the peer's hello could take it.
  if (ctx.phase == LiveBundlePhase::OutboundHello && (ctx.offerer || ctx.refused_for_glare)) {
    return LiveHelloAckDecision::YieldOutbound;
  }
  return LiveHelloAckDecision::Fail;
}

LivePairSessionPhase LiveBundlePhaseToSessionPhase(const LiveBundlePhase phase) {
  switch (phase) {
    case LiveBundlePhase::Idle:
      return LivePairSessionPhase::Idle;
    case LiveBundlePhase::OutboundHello:
      return LivePairSessionPhase::HelloOutbound;
    case LiveBundlePhase::InboundHello:
      return LivePairSessionPhase::HelloInbound;
    case LiveBundlePhase::AwaitingMedia:
      return LivePairSessionPhase::Adopting;
    case LiveBundlePhase::MediaReady:
      return LivePairSessionPhase::MediaReady;
    case LiveBundlePhase::Closing:
      return LivePairSessionPhase::Detaching;
  }
  return LivePairSessionPhase::Idle;
}

LiveLinkPhase LiveBundlePhaseToLinkPhase(const LiveBundlePhase phase) {
  switch (phase) {
    case LiveBundlePhase::Idle:
    case LiveBundlePhase::Closing:
      return LiveLinkPhase::Closed;
    case LiveBundlePhase::OutboundHello:
    case LiveBundlePhase::InboundHello:
      return LiveLinkPhase::ControlHello;
    case LiveBundlePhase::AwaitingMedia:
      return LiveLinkPhase::AwaitingMedia;
    case LiveBundlePhase::MediaReady:
      return LiveLinkPhase::MediaReady;
  }
  return LiveLinkPhase::Closed;
}

bool LiveBundlePhaseIsActive(const LiveBundlePhase phase) {
  return phase != LiveBundlePhase::Idle && phase != LiveBundlePhase::Closing;
}

} // namespace pp::live

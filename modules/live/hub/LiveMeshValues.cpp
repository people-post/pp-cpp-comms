#include "live/hub/LiveMeshValues.h"

#include <utility>

namespace pp::live {

LiveRelayQuote LiveRelayQuoteOf(const mesh::MediaRelayQuote& quote) {
  LiveRelayQuote out;
  out.ok = quote.ok;
  out.error = quote.error;
  out.quote_id = quote.quote_id;
  out.a_up_bps = quote.a_up_bps;
  out.a_down_bps = quote.a_down_bps;
  out.b_up_bps = quote.b_up_bps;
  out.b_down_bps = quote.b_down_bps;
  out.pricing_mode = quote.pricing_mode;
  out.rate = quote.rate;
  out.ceiling_bytes = quote.ceiling_bytes;
  out.ceiling_amount = quote.ceiling_amount;
  out.video_levels = quote.video_levels;
  out.data = quote.data;
  out.publishers = quote.publishers;
  return out;
}

std::function<Roe<void>(const mesh::MediaRelayQuote&)> MeshQuoteGate(LiveQuoteGate gate) {
  if (!gate) {
    return {};
  }
  return [gate = std::move(gate)](const mesh::MediaRelayQuote& quote) { return gate(LiveRelayQuoteOf(quote)); };
}

LivePunchSignal LivePunchSignalOf(const mesh::PunchSignal& signal) {
  return LivePunchSignal{signal.epoch_id, signal.window_ms, signal.addrs, signal.peer_id};
}

mesh::PunchSignal MeshPunchSignal(const LivePunchSignal& signal) {
  mesh::PunchSignal out;
  out.epoch_id = signal.epoch_id;
  out.window_ms = signal.window_ms;
  out.addrs = signal.addrs;
  out.peer_id = signal.peer_id;
  return out;
}

LiveNetworkChange LiveNetworkChangeOf(const MobilityAttachment& attachment,
                                      const mesh::LocalNetworkChange* mesh_change) {
  LiveNetworkChange change;
  change.attachment = attachment;
  if (mesh_change) {
    change.changed = mesh_change->attachment_changed;
    change.moved = mesh::DecideLocalNetworkReaction(*mesh_change).probe_links;
  }
  return change;
}

} // namespace pp::live

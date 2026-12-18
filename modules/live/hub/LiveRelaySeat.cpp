#include "live/hub/LiveRelaySeat.h"

#include "live/transport/LiveRelayAttach.h"
#include "mesh/types/MediaChannel.h"

#include <utility>
#include "live/types/Names.h"

namespace pp::live {

void LiveRelaySeat::SetOutbox(OwnerOutbox<LiveRelaySeatEvent> outbox) {
  outbox_ = std::move(outbox);
  if (loss_observer_ != 0) {
    UnwatchLoss(); // its observer holds the outbox it was given: watch again with this one
    WatchLoss();
  }
}

mesh::MediaRelayAttachRequest LiveRelaySeat::Request(const LiveRole role, const std::string& session_id,
                                                     const int participants, const int64_t up_bps,
                                                     const int64_t down_bps, const std::string& relay_peer_id,
                                                     const std::string& relay_multiaddr) {
  return ToMediaRelayAttachRequest(MakeLiveRelaySeatRequest(role, session_id, participants, up_bps, down_bps),
                                   relay_peer_id, relay_multiaddr);
}

void LiveRelaySeat::Attach(const mesh::MediaRelayAttachRequest& request, mesh::MediaRelayAttachHooks hooks,
                           AttachDone done) {
  const uint64_t id = ++next_attach_;
  attaches_.emplace(id, std::move(done));
  if (mesh::IMediaRelayClient* relay = Relay(); relay && request.quote.publishers) {
    ListenForPublishers(*relay); // before the attach: the relay sends the whole set right after its reply
  }
  // Edge: the relay answers on its I/O thread — it only reports.
  mesh::AttachToMediaRelayAsync(ports_(), request, std::move(hooks),
                                [outbox = outbox_, id](mesh::MediaRelayRoe<mesh::MediaRelayAttached> attached) {
                                  live_seat_event::Attached answer;
                                  answer.id = id;
                                  answer.ok = static_cast<bool>(attached);
                                  if (attached) {
                                    answer.a_up_bps = attached->a_up_bps;
                                  } else {
                                    answer.error = attached.error().message;
                                  }
                                  outbox.Emit(LiveRelaySeatEvent{std::move(answer)});
                                });
}

mesh::MediaRelayRoe<mesh::MediaRelayAttachResult> LiveRelaySeat::AttachLocal(
    const std::string& session_id, std::function<void(mesh::MediaDataFrame)> on_frame, const bool publishers) {
  mesh::IMediaRelayClient* relay = Relay();
  if (!relay) {
    return mesh::MediaRelayFailure::Of(mesh::MediaRelayErr::NotStarted, "no relay client");
  }
  if (publishers) {
    ListenForPublishers(*relay); // before the attach: the relay tells a local participant the whole set once seated
  }
  return relay->AttachAsLocalHop(session_id, std::move(on_frame));
}

void LiveRelaySeat::ListenForPublishers(mesh::IMediaRelayClient& relay) {
  // Edge: on the mesh's I/O, it only reports.
  relay.SetPublisherHandler([outbox = outbox_](const uint32_t stream_id, const bool joined) {
    outbox.Emit(LiveRelaySeatEvent{live_seat_event::Publisher{stream_id, joined}});
  });
}

void LiveRelaySeat::OnAttached(const live_seat_event::Attached& answer) {
  auto it = attaches_.find(answer.id);
  if (it == attaches_.end()) {
    return;
  }
  AttachDone done = std::move(it->second);
  attaches_.erase(it);
  done(answer);
}

void LiveRelaySeat::StartReading() {
  Relay()->StartClientFrameReader();
}

void LiveRelaySeat::Subscribe(const uint32_t stream_id, const uint16_t video_channel,
                              const std::vector<uint8_t>& data_channels, const bool video) {
  mesh::IMediaRelayClient* relay = Relay();
  (void)relay->Subscribe(stream_id, mesh::kMediaChannelAudio);
  if (video) {
    (void)relay->Subscribe(stream_id, video_channel);
  }
  for (const uint8_t channel : data_channels) {
    (void)relay->Subscribe(stream_id, mesh::DataChannel(channel));
  }
}

void LiveRelaySeat::Detach() {
  mesh::IMediaRelayClient* relay = Relay();
  relay->SetPublisherHandler({});
  relay->Detach();
}

void LiveRelaySeat::Unsubscribe(const uint32_t stream_id, const uint16_t video_channel,
                                const std::vector<uint8_t>& data_channels) {
  mesh::IMediaRelayClient* relay = Relay();
  if (!relay) {
    return;
  }
  (void)relay->Unsubscribe(stream_id, mesh::kMediaChannelAudio);
  (void)relay->Unsubscribe(stream_id, video_channel);
  for (const uint8_t channel : data_channels) {
    (void)relay->Unsubscribe(stream_id, mesh::DataChannel(channel));
  }
}

void LiveRelaySeat::SubscribeVideo(const uint32_t stream_id, const uint16_t video_channel) {
  if (mesh::IMediaRelayClient* relay = Relay()) {
    (void)relay->Subscribe(stream_id, video_channel);
  }
}

void LiveRelaySeat::UnsubscribeVideo(const uint32_t stream_id, const uint16_t video_channel) {
  if (mesh::IMediaRelayClient* relay = Relay()) {
    (void)relay->Unsubscribe(stream_id, video_channel);
  }
}

void LiveRelaySeat::SubscribeData(const uint32_t stream_id, const uint8_t channel) {
  if (mesh::IMediaRelayClient* relay = Relay()) {
    (void)relay->Subscribe(stream_id, mesh::DataChannel(channel));
  }
}

void LiveRelaySeat::UnsubscribeData(const uint32_t stream_id, const uint8_t channel) {
  if (mesh::IMediaRelayClient* relay = Relay()) {
    (void)relay->Unsubscribe(stream_id, mesh::DataChannel(channel));
  }
}

void LiveRelaySeat::WatchLoss() {
  mesh::IMediaRelayClient* relay = Relay();
  if (!relay) {
    return;
  }
  loss_observer_ =
      relay->AddClientTransportLostObserver([outbox = outbox_, watch = ++watch_](mesh::MediaRelayClientLoss loss) {
        // Only a dead transport is a lost seat: the owner's own moves and leaves replace / detach the session too.
        if (loss != mesh::MediaRelayClientLoss::TransportLost) {
          return;
        }
        outbox.Emit(LiveRelaySeatEvent{live_seat_event::TransportLost{watch}}); // edge: the relay's thread reports
      });
}

void LiveRelaySeat::UnwatchLoss() {
  if (mesh::IMediaRelayClient* relay = Relay(); relay && loss_observer_ != 0) {
    relay->RemoveClientTransportLostObserver(loss_observer_);
  }
  loss_observer_ = 0;
  ++watch_; // a loss the old relay reported is stale
}

} // namespace pp::live

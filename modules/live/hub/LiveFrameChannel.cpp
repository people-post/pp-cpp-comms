#include "live/hub/LiveFrameChannel.h"
#include "live/types/LiveClock.h"

#include "live/LiveSignalCodec.h"
#include "mesh/l4/shared/MediaFrame.h"
#include "mesh/types/MediaChannel.h"

#include <sodium.h>

#include <utility>
#include "live/types/Names.h"
#include "common/LogText.h"

namespace pp::live {

namespace {
/** A sender instance for the data track: random and nonzero, drawn where its counters start. */
uint64_t NewDataInstance() {
  uint64_t instance = 0;
  while (instance == 0) {
    randombytes_buf(&instance, sizeof(instance));
  }
  return instance;
}
} // namespace

LiveFrameChannel::LiveFrameChannel(std::string session_id, std::string frame_context,
                                   std::shared_ptr<LiveEngineHandle> engine, std::shared_ptr<LiveSendPort> send,
                                   const LiveClock& clock)
    : session_id_(std::move(session_id)),
      frame_context_(std::move(frame_context)),
      engine_(std::move(engine)),
      clock_(clock),
      send_(std::move(send)),
      data_instance_(NewDataInstance()) {
  redirectLogger("LiveFrameChannel");
  std::lock_guard lock(owner_mu_);
  PublishLocked();
}

std::shared_ptr<const LivePathView> LiveFrameChannel::View() const {
  std::lock_guard lock(view_mu_);
  return view_;
}

void LiveFrameChannel::PublishLocked() {
  auto view = std::make_shared<LivePathView>();
  view->keys = keys_;
  view->wanted = wanted_;
  view->signals_only = signals_only_;
  view->local_stream_id = local_stream_id_.load();
  view->frame_context = frame_context_;
  view->send = send_;
  view->data = data_;
  std::shared_ptr<const LivePathView> published = std::move(view);
  std::lock_guard lock(view_mu_);
  view_.swap(published); // the one replaced goes once the last frame reading it is done
}

void LiveFrameChannel::SetSendPort(std::shared_ptr<LiveSendPort> port) {
  std::lock_guard lock(owner_mu_);
  send_ = std::move(port);
  WatchRepairsLocked();
  PublishLocked();
}

void LiveFrameChannel::SetDataPlane(std::shared_ptr<LiveDataPlane> data) {
  std::lock_guard lock(owner_mu_);
  data_ = std::move(data);
  WatchRepairsLocked();
  PublishLocked();
}

void LiveFrameChannel::WatchRepairsLocked() {
  if (!send_ || !data_) {
    return;
  }
  send_->WatchRepairs([weak = weak_from_this()](const uint16_t channel_id, std::vector<uint32_t> seqs) {
    if (auto self = weak.lock()) {
      self->ResendData(channel_id, seqs);
    }
  });
}

Roe<void> LiveFrameChannel::SendData(const uint8_t channel, const uint16_t lifetime_ms,
                                     const std::span<const uint8_t> message) {
  if (message.size() > kLiveDataMaxMessageBytes || lifetime_ms < kLiveDataMinLifetimeMs ||
      lifetime_ms > kLiveDataMaxLifetimeMs || channel > mesh::kMaxDataChannel) {
    return Error("live data: a message over 4 KiB, a lifetime out of 1-60000 ms, or no such channel");
  }
  const std::shared_ptr<const LivePathView> view = View();
  if (!view->send || !view->send->IsOpen() || !view->keys || view->local_stream_id == 0) {
    return Error("live data: no seat to send on");
  }
  const int64_t now = clock_.NowMs();
  const LiveKeyRing::Key key = view->keys->Current(now);
  if (key.key.empty()) {
    return Error("live data: no key");
  }
  mesh::MediaDataFrame frame;
  frame.stream_id = view->local_stream_id;
  frame.channel_id = mesh::DataChannel(channel);
  frame.channel_type = mesh::MediaChannelTypeFor(frame.channel_id);
  frame.instance = data_instance_;
  frame.capture_ts = static_cast<uint32_t>(now);
  {
    // One message at a time: its seq, its seal and its place in the sender's kept frames go together.
    std::lock_guard lock(data_send_mu_);
    frame.seq = data_sender_.NextSeq(channel);
    if (!data_guard_.Admit(frame.instance, key.epoch, static_cast<uint8_t>(frame.channel_id), frame.seq)) {
      return Error("live data: a seq that did not move forward");
    }
    if (auto sealed = mesh::SealMediaFrame(key.key, view->frame_context, key.epoch, frame,
                                           EncodeLiveDataPayload(lifetime_ms, message));
        !sealed) {
      return sealed.error();
    }
    data_sender_.Keep(channel, frame.seq, lifetime_ms, mesh::EncodeMediaDataFrame(frame), now);
  }
  if (!view->send->Send(frame)) {
    return Error("live data: the relay did not take the frame"); // kept: a repair may still send it
  }
  return {};
}

void LiveFrameChannel::ResendData(const uint16_t channel_id, const std::vector<uint32_t>& seqs) {
  if (!mesh::IsDataChannel(channel_id)) {
    return;
  }
  const std::shared_ptr<const LivePathView> view = View();
  if (!view->send) {
    return;
  }
  for (const auto& bytes : data_sender_.Resend(mesh::DataChannelNumberOf(channel_id), seqs, clock_.NowMs())) {
    if (auto frame = mesh::DecodeMediaDataFrame(bytes)) {
      (void)view->send->Send(*frame); // as it was sealed: byte for byte
    }
  }
}

std::optional<int64_t> LiveFrameChannel::DataDueInMs() const {
  const auto due = data_sender_.NextDueMs();
  return due ? std::optional<int64_t>(std::max<int64_t>(0, *due - clock_.NowMs())) : std::nullopt;
}

void LiveFrameChannel::StepData(const std::vector<LiveDataAsk>& asks) {
  const int64_t now_ms = clock_.NowMs();
  const std::shared_ptr<const LivePathView> view = View();
  if (!view->send) {
    return;
  }
  for (const auto& ask : asks) {
    (void)view->send->Ask(ask.stream_id, mesh::DataChannel(ask.channel), ask.seqs);
  }
  for (const auto& bytes : data_sender_.TailResends(now_ms)) {
    if (auto frame = mesh::DecodeMediaDataFrame(bytes)) {
      (void)view->send->Send(*frame);
    }
  }
}

void LiveFrameChannel::MakeLive(std::shared_ptr<LiveKeyRing> keys) {
  std::lock_guard lock(owner_mu_);
  keys_ = std::move(keys);
  PublishLocked();
}

bool LiveFrameChannel::HasLiveKeys() const {
  std::lock_guard lock(owner_mu_);
  return keys_ != nullptr;
}

void LiveFrameChannel::InstallKey(const uint32_t epoch, const ByteVector& key, const std::vector<uint32_t>& hold_for) {
  std::shared_ptr<LiveKeyRing> live;
  {
    std::lock_guard lock(owner_mu_);
    live = keys_;
  }
  if (live) {
    live->Install(epoch, key, clock_.NowMs(), hold_for);
  }
}

std::function<void(mesh::MediaDataFrame)> LiveFrameChannel::MakeFrameSink(std::shared_ptr<LiveKeyRing> keys,
                                                                          std::shared_ptr<std::atomic<bool>> ready) {
  return [self = shared_from_this(), ready = std::move(ready), keys = std::move(keys)](mesh::MediaDataFrame frame) {
    if (!ready->load(std::memory_order_acquire)) {
      return;
    }
    MediaPacket pkt;
    pkt.stream_id = frame.stream_id;
    pkt.channel_id = frame.channel_id;
    pkt.seq = frame.seq;
    pkt.mark = frame.mark;
    pkt.instance = frame.instance;
    pkt.capture_ts = frame.capture_ts;
    const int64_t now = self->clock_.NowMs();
    // The newest epoch first; the previous one while the others switch to it. No key: nothing opens it (never taken in
    // clear).
    const std::vector<LiveKeyRing::Key> open_with = keys->ForOpen(now);
    Roe<std::vector<uint8_t>> plain = Error("no key opened the frame");
    for (const LiveKeyRing::Key& key : open_with) {
      plain = mesh::OpenMediaFrame(key.key, self->frame_context_, key.epoch, frame);
      if (plain) {
        keys->NoteOpened(frame.stream_id, key.id, now); // its sender holds this key (a rotation's hold, V068)
        break;
      }
    }
    if (!plain) {
      // The others seal with a key this device lacks (V067: the key moved on without us, or is still on its way).
      self->last_unopened_ms_.store(now, std::memory_order_relaxed);
      if (self->View()->wanted.contains(frame.stream_id)) {
        std::lock_guard lock(self->fresh_mu_);
        self->last_unopened_by_stream_[frame.stream_id] = now;
      }
      self->unopened_frames_.fetch_add(1, std::memory_order_relaxed);
      static std::atomic<int> decrypt_fail_log{0};
      const int n = decrypt_fail_log.fetch_add(1, std::memory_order_relaxed);
      if (n < 8 || (n % 100) == 0) {
        self->log().warning << "frame did not open stream=" << frame.stream_id << " ch=" << frame.channel_id
                            << " bytes=" << frame.payload.size() << " n=" << n << " err=" << plain.error().message
                            << " session=" << pp::logging::LogId(self->session_id_);
      }
      return;
    }
    if (mesh::IsDataChannel(frame.channel_id)) {
      // The data track's (TC009): to the session's plane, never the engine. A participant's fresh data frame says it is
      // alive as its audio would (V067; a data-only session has no audio); one heard for its signals alone is no one's.
      const std::shared_ptr<const LivePathView> view = self->View();
      (void)self->AdmitFrame(frame);
      const bool heard =
          view->wanted.contains(frame.stream_id) || (view->signals_only.contains(frame.stream_id) &&
                                                     mesh::DataChannelNumberOf(frame.channel_id) == kLiveSignalChannel);
      if (view->data && heard) {
        (void)view->data->OnFrame(LiveDataVia::Relay, frame.stream_id, mesh::DataChannelNumberOf(frame.channel_id),
                                  frame.instance, frame.seq, *plain, now);
      }
      return;
    }
    if (!self->AdmitFrame(frame)) {
      return;
    }
    pkt.payload = std::move(*plain);
    (void)self->engine_->Deliver(pkt);
  };
}

MediaPacketSendFn LiveFrameChannel::MakeSendFn() {
  return [self = shared_from_this(), pub = LocalStreamId(),
          guard = std::make_shared<mesh::MediaFrameSendGuard>()](const MediaPacket& pkt) {
    const std::shared_ptr<const LivePathView> view = self->View(); // once per frame
    if (!view->send || !view->send->IsOpen()) {
      self->engine_->NoteOutboundDrop(); // no transport now (the relay deps changed): a counted drop
      return;
    }
    mesh::MediaDataFrame frame;
    frame.stream_id = pub;
    frame.channel_id = pkt.channel_id;
    frame.channel_type = mesh::MediaChannelTypeFor(pkt.channel_id);
    frame.seq = pkt.seq;
    frame.mark = pkt.mark;
    frame.instance = pkt.instance;
    frame.capture_ts = pkt.capture_ts;
    if (!view->keys) {
      self->engine_->NoteOutboundDrop();
      return;
    }
    const LiveKeyRing::Key key = view->keys->Current(self->clock_.NowMs()); // V003 / V068: the newest the others hold
    // No key: dropped (never sent in clear). Never the same (channel, seq) twice under one instance and epoch: it would
    // repeat a nonce (A029 H2).
    if (key.key.empty() || !guard->Admit(pkt.instance, key.epoch, static_cast<uint8_t>(pkt.channel_id), pkt.seq) ||
        !mesh::SealMediaFrame(key.key, view->frame_context, key.epoch, frame, pkt.payload)) {
      self->engine_->NoteOutboundDrop();
      return;
    }
    if (!view->send->Send(frame)) {
      self->engine_->NoteOutboundDrop(); // refused, or the port closed since this frame loaded the view
    }
  };
}

void LiveFrameChannel::SetLocalStreamId(const uint32_t id) {
  std::lock_guard lock(owner_mu_);
  local_stream_id_.store(id);
  PublishLocked();
}

void LiveFrameChannel::AddRemoteStream(const uint32_t id) {
  std::lock_guard lock(owner_mu_);
  wanted_.insert(id);
  PublishLocked();
}

void LiveFrameChannel::HearSignalsOf(const uint32_t id) {
  std::lock_guard lock(owner_mu_);
  signals_only_.insert(id);
  PublishLocked();
}

void LiveFrameChannel::StopHearingSignalsOf(const uint32_t id) {
  std::lock_guard lock(owner_mu_);
  signals_only_.erase(id);
  PublishLocked();
}

void LiveFrameChannel::DropRemoteStream(const uint32_t id) {
  {
    std::lock_guard lock(owner_mu_);
    wanted_.erase(id);
    video_refresh_sent_.erase(id);
    PublishLocked();
  }
  // After the view without it: a frame admitted under the lock below sees that view, so nothing of `id` comes back.
  if (const auto data = View()->data) {
    data->Forget(id);
  }
  std::lock_guard lock(fresh_mu_);
  freshness_.Forget(id);
  last_fresh_ms_.erase(id);
  last_unopened_by_stream_.erase(id);
}

int64_t LiveFrameChannel::LastUnopenedFrameMsOf(const uint32_t id) const {
  std::lock_guard lock(fresh_mu_);
  const auto it = last_unopened_by_stream_.find(id);
  return it != last_unopened_by_stream_.end() ? it->second : 0;
}

int64_t LiveFrameChannel::LastFreshFrameMs(const uint32_t id) const {
  std::lock_guard lock(fresh_mu_);
  const auto it = last_fresh_ms_.find(id);
  return it != last_fresh_ms_.end() ? it->second : 0;
}

bool LiveFrameChannel::AdmitFrame(const mesh::MediaDataFrame& frame) {
  std::lock_guard lock(fresh_mu_);
  if (!View()->wanted.contains(frame.stream_id)) {
    return false; // its publisher left (or we never asked for it): nothing of it reaches the engine
  }
  // Only a frame sealed under the session's key says its sender is alive, and only a newer one: the relay could repeat.
  if (freshness_.Advances(frame.stream_id, frame.channel_id, frame.instance, frame.seq)) {
    last_fresh_ms_[frame.stream_id] = clock_.NowMs();
  }
  return true;
}

std::vector<uint32_t> LiveFrameChannel::RemoteStreams() const {
  std::lock_guard lock(owner_mu_);
  return {wanted_.begin(), wanted_.end()};
}

size_t LiveFrameChannel::RemoteStreamCount() const {
  std::lock_guard lock(owner_mu_);
  return wanted_.size();
}

bool LiveFrameChannel::FirstVideoRefresh(const uint32_t stream_id) {
  std::lock_guard lock(owner_mu_);
  return video_refresh_sent_.insert(stream_id).second;
}

void LiveFrameChannel::ResetStreams() {
  {
    std::lock_guard lock(owner_mu_);
    local_stream_id_.store(0);
    wanted_.clear();
    PublishLocked();
  }
  std::lock_guard lock(fresh_mu_);
  freshness_.Clear();
  last_fresh_ms_.clear();
  last_unopened_by_stream_.clear();
  last_unopened_ms_.store(0, std::memory_order_relaxed);
  unopened_frames_.store(0, std::memory_order_relaxed);
}

} // namespace pp::live

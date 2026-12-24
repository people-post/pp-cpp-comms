#include "live/hub/LiveRelayPath.h"
#include "live/types/LiveClock.h"

#include "live/hub/LiveLivenessStep.h"

#include "live/types/MediaRelayStream.h"

#include <algorithm>
#include <chrono>
#include <string>
#include <type_traits>
#include <utility>
#include "live/types/Names.h"
#include "common/LogText.h"

namespace pp::live {

LiveRelayPath::LiveRelayPath(LiveSessionId session, LiveFrameChannel& channel, LiveRelaySeat& seat,
                             LiveEngineHandle& engine, std::shared_ptr<LiveKeyRing> keys,
                             ILiveParticipantsOwner& participants, ParticipantLivenessWatch& liveness,
                             ILiveSignals& signals, const ILivePolicy& policy, const LiveClock& clock)
    : session_(std::move(session)),
      channel_(channel),
      seat_(seat),
      engine_(engine),
      keys_(std::move(keys)),
      people_(participants),
      participants_(participants.Participants()),
      liveness_(liveness),
      signals_(signals),
      policy_(policy),
      clock_(clock) {
  redirectLogger("LiveRelayPath");
}

// --- The streams it carries -------------------------------------------------------------------------------------------

void LiveRelayPath::SyncSubscriptions(const bool seated) {
  if (!seat_.HasRelay() || !seated || !engine_.Runs()) {
    return;
  }
  // The streams announced (they cover a roster still filling in), then each participant's; subscribed after (the
  // relay's I/O takes the relay's own lock).
  std::vector<uint32_t> to_subscribe = channel_.RemoteStreams();
  int subscribed = 0;
  const auto self = ports_.self ? ports_.self() : std::nullopt;
  for (const LiveParticipant* participant : participants_.InSession()) {
    if (self && participant->Id() == *self) {
      continue; // never this device, should the product count it in
    }
    const uint32_t stream = participant->StreamId();
    channel_.AddRemoteStream(stream);
    to_subscribe.push_back(stream);
    ++subscribed;
    log().info << "subscribe participant=" << pp::logging::LogId(participant->Id()) << " stream=" << stream
               << " session=" << pp::logging::LogId(session_);
  }
  const size_t announced = channel_.RemoteStreamCount();
  for (const uint32_t stream : to_subscribe) {
    Subscribe(stream);
  }
  log().info << "subscriptions synced session=" << pp::logging::LogId(session_) << " participants=" << subscribed
             << " announced=" << announced;
}

void LiveRelayPath::OnSignal(const LiveSignal& signal, const bool seated) {
  const auto* notice = std::get_if<LiveSeatNotice>(&signal);
  if (!notice || notice->stream_id == 0) {
    return;
  }
  const uint32_t local_stream = channel_.LocalStreamId();
  if (local_stream != 0 && notice->stream_id == local_stream) {
    return; // our own announce
  }
  channel_.AddRemoteStream(notice->stream_id);
  if (seated && engine_.Runs()) {
    log().info << "subscribe announced stream=" << notice->stream_id << " session=" << pp::logging::LogId(session_);
    Subscribe(notice->stream_id);
  }
}

void LiveRelayPath::Subscribe(const uint32_t stream_id) {
  if (!seat_.HasRelay() || stream_id == 0) {
    return;
  }
  const uint32_t local_stream = channel_.LocalStreamId();
  if (local_stream != 0 && stream_id == local_stream) {
    return;
  }
  const auto data = channel_.View()->data;
  const bool video = VideoWanted(stream_id);
  seat_.Subscribe(stream_id, ports_.video_channel, data ? data->Channels() : std::vector<uint8_t>{}, video);
  subscribed_.insert(stream_id);
  if (video) {
    video_subscribed_.insert(stream_id);
    AskKeyframeOnFirstSubscribe(stream_id);
  } else {
    video_subscribed_.erase(stream_id);
  }
}

void LiveRelayPath::AskKeyframeOnFirstSubscribe(const uint32_t stream_id) {
  if (stream_id == 0 || !channel_.FirstVideoRefresh(stream_id)) {
    return;
  }
  AskKeyframe(stream_id);
}

void LiveRelayPath::AskKeyframe(const uint32_t stream_id) {
  if (stream_id == 0 || !engine_.Runs()) {
    return;
  }
  if (const LiveParticipant* publisher = participants_.FindByStream(stream_id)) {
    signals_.Send(session_, {publisher->Id()}, LiveKeyframeWanted{stream_id}); // V034: its publisher sends a keyframe
  }
}

void LiveRelayPath::SetWantedVideo(std::optional<std::vector<uint32_t>> streams) {
  if (streams) {
    wanted_video_.emplace(streams->begin(), streams->end());
  } else {
    wanted_video_.reset();
  }
  if (!seat_.HasRelay()) {
    return; // nothing subscribed: the next subscriptions follow the list
  }
  for (const uint32_t stream : subscribed_) {
    const bool want = VideoWanted(stream);
    if (want && !video_subscribed_.contains(stream)) {
      seat_.SubscribeVideo(stream, ports_.video_channel);
      video_subscribed_.insert(stream);
      AskKeyframe(stream); // its decoder starts on a key frame, not the next delta
      log().info << "video subscribed stream=" << stream << " session=" << pp::logging::LogId(session_);
    } else if (!want && video_subscribed_.contains(stream)) {
      seat_.UnsubscribeVideo(stream, ports_.video_channel);
      video_subscribed_.erase(stream);
      log().info << "video unsubscribed stream=" << stream << " session=" << pp::logging::LogId(session_);
    }
  }
}

bool LiveRelayPath::DropParticipant(const LiveParticipantId& who) {
  const LiveParticipant* participant = participants_.Find(who);
  // A participant the session never admitted (a product's word about someone it never counted in) has a stream too.
  const uint32_t stream = participant ? participant->StreamId() : PublisherStreamIdForIdentity(who);
  if (stream == channel_.LocalStreamId()) {
    return false; // never our own publisher
  }
  // The relay keeps forwarding what it has for the stream (a leaver sends nothing more): what comes is dropped here.
  channel_.DropRemoteStream(stream);
  engine_.ReleaseRemoteStream(stream);
  people_.OnStreamDropped(who);
  log().info << "stream dropped participant=" << pp::logging::LogId(who) << " stream=" << stream
             << " session=" << pp::logging::LogId(session_);
  return true;
}

// --- The keys ---------------------------------------------------------------------------------------------------------

void LiveRelayPath::TakeKey(const uint32_t epoch, const ByteVector& key) const {
  keys_->Install(epoch, key, clock_.NowMs());
}

bool LiveRelayPath::InstallKey(const uint32_t epoch, const ByteVector& key, const bool minted_here) {
  if (!channel_.HasLiveKeys()) {
    return false;
  }
  std::vector<uint32_t> hold_for;
  const auto self = ports_.self ? ports_.self() : std::nullopt;
  if (minted_here && self) {
    for (const LiveParticipant* participant : participants_.InSession()) {
      if (participant->Id() != *self) {
        hold_for.push_back(participant->StreamId());
      }
    }
  }
  channel_.InstallKey(epoch, key, hold_for);
  log().info << "media key now epoch=" << epoch << " waiting_for=" << hold_for.size()
             << " session=" << pp::logging::LogId(session_);
  return true;
}

// --- Adaptation -------------------------------------------------------------------------------------------------------

void LiveRelayPath::RefreshAdaptation(const bool camera_wanted, const bool video_allowed) {
  LiveAdaptationInput in;
  in.camera_user_wants = camera_wanted && video_allowed;
  in.muted = engine_.IsMuted();
  in.per_user_up_bps = quoted_up_bps_;
  in.allow_video_hi = false;
  // The uplink's own reading (the transport's congestion controller on the link to the hop), not the jitter buffer of
  // what comes in: one controller per bitrate (pp-specs traffic-classes TC006). On this device's own hop there is no
  // link to read: no pressure from it.
  double pressure = 0.0;
  if (mesh::IMediaRelayClient* relay = seat_.Relay()) {
    pressure = relay->PathPressure();
    if (const auto budget = relay->SendBudget()) {
      pressure = std::max(pressure, LiveAdaptation::PressureFromPath(budget->queue_delay_ms, budget->loss_permille));
      in.per_user_up_bps = LiveAdaptation::UpBpsWithin(quoted_up_bps_, budget->bytes_per_s);
    }
  }
  in.path_pressure = pressure;
  engine_.NoteUplinkBudget(in.per_user_up_bps);
  const LiveAdaptationDecision decision = adaptation_steadier_.Step(LiveAdaptation::Evaluate(in), clock_.NowMs());
  // Logged when it changes, with what it was judged on: a session whose video stopped says why.
  const std::string logged =
      std::string("video=") + (decision.video_fits ? "on" : "off") + " reason=" + decision.reason;
  if (logged != adaptation_logged_) {
    adaptation_logged_ = logged;
    log().info << "adaptation " << logged << " camera=" << camera_wanted << " video_allowed=" << video_allowed
               << " muted=" << in.muted << " pressure=" << pressure << " up_bps=" << in.per_user_up_bps
               << " session=" << pp::logging::LogId(session_);
  }
  engine_.ApplyTargets(LiveAdaptation::ToMediaTargets(decision));
}

// --- The participants' liveness ---------------------------------------------------------------------------------------

void LiveRelayPath::StartLivenessWatch() {
  if (liveness_watching_) {
    return;
  }
  liveness_watching_ = true;
  ScheduleLivenessStep();
}

void LiveRelayPath::StopLivenessWatch() {
  liveness_watching_ = false;
  ++liveness_armed_;
  outbox_.Cancel(liveness_timer_);
  liveness_timer_ = 0;
  liveness_.Reset();
  people_.OnClocksReset();
}

void LiveRelayPath::ScheduleLivenessStep() {
  liveness_timer_ = outbox_.After(std::chrono::milliseconds(liveness_.Windows().step_ms),
                                  live_relay_path_event::LivenessDue{liveness_armed_});
}

ParticipantLivenessSample LiveRelayPath::LivenessSample(const bool our_media_live) const {
  LiveLivenessInput in;
  in.now_ms = clock_.NowMs();
  in.self = ports_.self ? ports_.self() : std::nullopt;
  in.people_known = !ports_.people_known || ports_.people_known();
  in.our_media_live = our_media_live;
  in.frame_ms = [this](const uint32_t stream) { return channel_.LastFreshFrameMs(stream); };
  in.unopened_ms = [this](const uint32_t stream) { return channel_.LastUnopenedFrameMsOf(stream); };
  in.last_unopened_ms = channel_.LastUnopenedFrameMs();
  return SampleParticipants(participants_, in);
}

bool LiveRelayPath::OnLivenessDue(const live_relay_path_event::LivenessDue& due, const bool our_media_live) {
  if (!liveness_watching_ || due.armed != liveness_armed_) {
    return false;
  }
  liveness_timer_ = 0;
  const ParticipantLivenessSample sample = LivenessSample(our_media_live);
  const ParticipantLivenessStep step = liveness_.Step(sample);
  people_.OnLivenessStepped(step); // the session writes the clocks back and forgets who left
  ScheduleLivenessStep();
  (void)ReportLivenessStep(step, sample, liveness_.Windows(), session_, events_);
  ReportUnclaimedStreamsHeard();
  return true;
}

void LiveRelayPath::ReportUnclaimedStreamsHeard() {
  const std::vector<uint32_t> announced = channel_.RemoteStreams();
  const auto unclaimed = [this](const uint32_t stream) { return participants_.FindByStream(stream) == nullptr; };
  std::erase_if(heard_unclaimed_, [&](const uint32_t stream) {
    return !unclaimed(stream) || std::find(announced.begin(), announced.end(), stream) == announced.end();
  });
  for (const uint32_t stream : announced) {
    if (unclaimed(stream) && channel_.LastFreshFrameMs(stream) > 0 && heard_unclaimed_.insert(stream).second) {
      log().info << "heard a stream no participant publishes on stream=" << stream
                 << " session=" << pp::logging::LogId(session_);
      events_.Emit(live_event::Heard{stream});
    }
  }
}

} // namespace pp::live

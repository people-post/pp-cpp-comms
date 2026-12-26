#include "live/hub/LiveLivenessStep.h"

#include <string>
#include "live/types/Names.h"
#include "common/LogText.h"

namespace pp::live {
namespace {

logging::Logger& LivenessLog() {
  static logging::Logger logger = logging::getLogger("LiveLiveness");
  return logger;
}

} // namespace

ParticipantLivenessSample SampleParticipants(const LiveParticipants& people, const LiveLivenessInput& in) {
  ParticipantLivenessSample sample;
  sample.now_ms = in.now_ms;
  // This device unknown, or the product cannot vouch for its people now: the clocks pause, nobody is taken as left
  // and nobody stays quiet (the participants are still in the sample: their quiet ends).
  sample.peers_known = (in.self.has_value() || in.only.has_value()) && in.people_known;
  for (const LiveParticipant* participant : people.InSession()) {
    if (in.only ? participant->Id() == *in.only : (!in.self || participant->Id() != *in.self)) {
      sample.peers.push_back({participant->Id(), in.frame_ms ? in.frame_ms(participant->StreamId()) : 0,
                              participant->Clock(), in.unopened_ms ? in.unopened_ms(participant->StreamId()) : 0});
    }
  }
  for (const LiveParticipant* participant : people.Departed()) {
    if (in.only && participant->Id() != *in.only) {
      continue;
    }
    sample.departed.push_back({participant->Id(), 0, participant->Clock()});
  }
  if (!sample.peers_known) {
    return sample;
  }
  sample.our_media_live = in.our_media_live;
  sample.last_unopened_ms = in.last_unopened_ms;
  return sample;
}

bool ReportLivenessStep(const ParticipantLivenessStep& step, const ParticipantLivenessSample& sample,
                        const LiveLivenessWindows& windows, const LiveSessionId& session,
                        const OwnerOutbox<LiveEvent>& events, const bool pair) {
  auto& log = LivenessLog();
  const int64_t gone_s = windows.gone_ms / 1000;
  for (const std::string& who : step.left) {
    events.Emit(live_event::Left{who, LiveLeftWhy::Departed}); // out some other way: their stream goes
  }
  if (pair) {
    // A 1:1 session: who is quiet is all the step says (its peer's tile); the link's own window ends the session.
    if (step.quiet_changed) {
      LivenessLog().info << "the peer reconnecting=" << (step.quiet.empty() ? "no" : "yes")
                         << " session=" << pp::logging::LogId(session);
      events.Emit(live_event::Quiet{step.quiet});
    }
    return false;
  }
  if (step.away_too_long) {
    // Asleep (or frozen) longer than the others wait: they took us as gone and moved the key on without us.
    log.warning << "this device sent nothing for " << gone_s << " s (asleep): the others took it as gone — giving up "
                << "session=" << pp::logging::LogId(session);
    events.Emit(live_event::GaveUp{LiveErrorCode::AwayTooLong});
    return true;
  }
  if (step.cut_off_changed) {
    if (step.cut_off) {
      log.warning << "the session went quiet for this device (everyone at once, or frames no key opens) session="
                  << pp::logging::LogId(session);
    } else {
      log.info << "the session is heard again session=" << pp::logging::LogId(session);
    }
    events.Emit(live_event::CutOff{step.cut_off, sample.our_media_live});
  }
  if (step.behind_changed) {
    log.info << (step.behind ? "as many others send what no key here opens as send what one does"
                             : "the others' frames open again")
             << " session=" << pp::logging::LogId(session);
    events.Emit(live_event::Behind{step.behind});
  }
  if (step.rejoin) {
    log.warning << "cut off long enough that the others took this device as gone session="
                << pp::logging::LogId(session);
    events.Emit(live_event::TakenAsGone{});
  }
  if (step.disconnected) {
    log.warning << "shut out of the session and not let back in — giving up session=" << pp::logging::LogId(session);
    events.Emit(live_event::GaveUp{LiveErrorCode::ShutOut});
    return true;
  }
  if (step.quiet_changed) {
    std::string who;
    for (const std::string& identity : step.quiet) {
      who += (who.empty() ? "" : ",") + pp::logging::LogId(identity);
    }
    log.info << "participants reconnecting=[" << who << "] session=" << pp::logging::LogId(session);
    events.Emit(live_event::Quiet{step.quiet});
  }
  for (const std::string& who : step.gone) {
    log.warning << "nothing from " << pp::logging::LogId(who) << " for " << gone_s
                << " s: taking them as gone session=" << pp::logging::LogId(session);
    events.Emit(live_event::Left{who, LiveLeftWhy::Gone});
  }
  return false;
}

} // namespace pp::live

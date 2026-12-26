#include "live/ParticipantLiveness.h"

#include <algorithm>
#include <limits>
#include "live/types/Names.h"

namespace pp::live {

bool PublisherFrameFreshness::Advances(const uint32_t stream_id, const uint16_t channel_id, const uint64_t instance,
                                       const uint32_t seq) {
  ++calls_;
  const Key key{stream_id, channel_id, instance};
  auto it = highest_.find(key);
  if (it == highest_.end()) {
    Evict(stream_id, channel_id);
    highest_.emplace(key, Seen{seq, calls_});
    return true;
  }
  // Serial-number order: a seq at or behind the newest seen is a repeat or a late frame.
  if (static_cast<int32_t>(seq - it->second.seq) <= 0) {
    return false;
  }
  it->second = Seen{seq, calls_};
  return true;
}

void PublisherFrameFreshness::Evict(const uint32_t stream_id, const uint16_t channel_id) {
  const auto first = highest_.lower_bound(Key{stream_id, channel_id, uint64_t{0}});
  const auto last = highest_.upper_bound(Key{stream_id, channel_id, std::numeric_limits<uint64_t>::max()});
  if (static_cast<size_t>(std::distance(first, last)) < kInstancesKept) {
    return;
  }
  const auto stalest =
      std::min_element(first, last, [](const auto& a, const auto& b) { return a.second.touched < b.second.touched; });
  highest_.erase(stalest);
}

void PublisherFrameFreshness::Forget(const uint32_t stream_id) {
  highest_.erase(
      highest_.lower_bound(Key{stream_id, uint16_t{0}, uint64_t{0}}),
      highest_.upper_bound(Key{stream_id, std::numeric_limits<uint16_t>::max(), std::numeric_limits<uint64_t>::max()}));
}

bool ParticipantLivenessWatch::MayBeQuietTogether(const ParticipantLivenessSample& sample) const {
  if (together_given_up_) {
    return false;
  }
  int64_t earliest = 0;
  int64_t latest = 0;
  size_t heard = 0;
  for (const ParticipantLivenessSample::Peer& peer : sample.peers) {
    if (peer.last_frame_ms <= 0 || peer.clock.Gone()) {
      continue;
    }
    earliest = heard == 0 ? peer.last_frame_ms : std::min(earliest, peer.last_frame_ms);
    latest = std::max(latest, peer.last_frame_ms);
    ++heard;
  }
  return windows_.quiet_together_ms > 0 && heard >= 2 && latest - earliest <= windows_.quiet_together_ms;
}

ParticipantLivenessStep ParticipantLivenessWatch::Step(const ParticipantLivenessSample& sample) {
  const int64_t now = sample.now_ms;
  const int64_t gap = last_step_ms_ > 0 ? now - last_step_ms_ : 0;
  last_step_ms_ = now;
  ParticipantLivenessStep step;
  if (sample.peers_known) {
    TakeLeft(sample.departed, step);
  }
  if (live_since_ms_ > 0 && windows_.gone_ms > 0 && gap >= windows_.gone_ms) {
    // We sent nothing for as long as the others wait: they have taken us as gone (and the key moved on).
    Pause(now, sample.our_media_live, sample, step);
    step.away_too_long = true;
  } else if (!sample.our_media_live || !sample.peers_known ||
             (windows_.slept_gap_ms > 0 && gap > windows_.slept_gap_ms) || gap < 0) {
    Pause(now, sample.our_media_live && sample.peers_known, sample, step);
  } else {
    StepLive(sample, step);
  }
  step.behind = outvoted_since_ms_ > 0 && !step.cut_off && windows_.shut_out_ms > 0 &&
                now - outvoted_since_ms_ >= windows_.shut_out_ms;
  step.behind_changed = step.behind != behind_;
  behind_ = step.behind;
  return step;
}

void ParticipantLivenessWatch::TakeLeft(const std::vector<ParticipantLivenessSample::Peer>& departed,
                                        ParticipantLivenessStep& step) {
  for (const ParticipantLivenessSample::Peer& peer : departed) {
    if (!peer.clock.watched) {
      continue;
    }
    step.left.push_back(peer.identity);
    step.clocks.emplace_back(peer.identity, LiveParticipantClock{});
  }
}

void ParticipantLivenessWatch::StepLive(const ParticipantLivenessSample& sample, ParticipantLivenessStep& step) {
  const int64_t now = sample.now_ms;
  if (live_since_ms_ == 0) {
    live_since_ms_ = now;
  }
  if (StepCutOff(sample, step)) {
    SetQuiet({}, sample, step); // it is us: nobody is dimmed, nobody's clock decides
    return;
  }
  StepOutvoted(sample, step);
  // Dimmed only once it cannot be us: while the others' last frames are within a moment of each other, the next steps
  // may still find everyone quiet together (StepCutOff).
  const bool may_be_us = MayBeQuietTogether(sample);
  std::vector<std::string> quiet;
  for (const ParticipantLivenessSample::Peer& peer : sample.peers) {
    LiveParticipantClock clock = peer.clock;
    if (!clock.watched) {
      clock.watched = true;
      clock.first_seen_ms = now;
      step.clocks.emplace_back(peer.identity, clock);
    }
    const int64_t first = clock.first_seen_ms;
    if (clock.Gone()) {
      if (peer.last_frame_ms <= clock.gone_at_ms) {
        // Said once; quiet on screen until a frame of theirs comes or their leave lands (Forget).
        quiet.push_back(peer.identity);
        continue;
      }
      // A device that kept them (MC004: not the key's coordinator) hears them again: their clock runs from that frame.
      clock.state = LiveParticipantState::Heard;
      clock.gone_at_ms = 0;
      step.clocks.emplace_back(peer.identity, clock);
    }
    const bool heard = peer.last_frame_ms > 0;
    // Never across a pause of ours: the clock counts from our side going live at the earliest.
    const int64_t silent_ms = now - std::max(heard ? peer.last_frame_ms : first, live_since_ms_);
    const int64_t gone_after = heard ? windows_.gone_ms : windows_.never_heard_gone_ms;
    if (gone_after > 0 && silent_ms >= gone_after) {
      step.gone.push_back(peer.identity);
      clock.state = LiveParticipantState::Gone;
      clock.gone_at_ms = now;
      step.clocks.emplace_back(peer.identity, clock);
      quiet.push_back(peer.identity);
    } else if (heard && windows_.quiet_ms > 0 && silent_ms >= windows_.quiet_ms && !may_be_us) {
      quiet.push_back(peer.identity);
    }
  }
  SetQuiet(std::move(quiet), sample, step);
}

void ParticipantLivenessWatch::StepOutvoted(const ParticipantLivenessSample& sample, ParticipantLivenessStep& step) {
  constexpr int64_t kAsksForgottenAfterWaits = 4;
  const int64_t now = sample.now_ms;
  int cannot = 0;
  int can = 0;
  for (const ParticipantLivenessSample::Peer& peer : sample.peers) {
    // One frame of theirs that opened says whose they are, whatever else comes in their name.
    if (peer.last_frame_ms > 0 && now - peer.last_frame_ms < windows_.quiet_ms) {
      ++can;
    } else if (peer.last_unopened_ms > 0 && now - peer.last_unopened_ms < windows_.quiet_ms) {
      ++cannot;
    }
  }
  if (windows_.shut_out_ms <= 0 || cannot == 0 || can == 0 || cannot < can) {
    outvoted_since_ms_ = 0; // (none opens at all: StepCutOff's)
    return;
  }
  outvoted_since_ms_ = outvoted_since_ms_ > 0 ? outvoted_since_ms_ : now;
  if (outvoted_asked_ms_ > 0 && now - outvoted_asked_ms_ >= kAsksForgottenAfterWaits * windows_.rejoin_wait_ms) {
    outvoted_asks_ = 0;
  }
  if (now - outvoted_since_ms_ < windows_.shut_out_ms || outvoted_asks_ >= windows_.rejoin_asks_max ||
      (outvoted_asked_ms_ > 0 && now - outvoted_asked_ms_ < windows_.rejoin_wait_ms)) {
    return;
  }
  outvoted_asked_ms_ = now;
  ++outvoted_asks_;
  step.rejoin = true;
}

bool ParticipantLivenessWatch::StepCutOff(const ParticipantLivenessSample& sample, ParticipantLivenessStep& step) {
  const int64_t now = sample.now_ms;
  int64_t latest = 0; // the last frame that opened, from anyone
  for (const ParticipantLivenessSample::Peer& peer : sample.peers) {
    latest = std::max(latest, peer.last_frame_ms);
  }
  const int64_t opened_since = std::max(latest, live_since_ms_);
  if (windows_.quiet_ms <= 0 || now - opened_since < windows_.quiet_ms) {
    ClearCutOff(); // frames open (we are in the call), or no quiet window to judge it by
    return SetCutOff(false, step);
  }
  // Frames that come and do not open: the others are there, sealing with a key we lack.
  const bool unopened = sample.last_unopened_ms > 0 && sample.last_unopened_ms >= live_since_ms_ &&
                        now - sample.last_unopened_ms < windows_.quiet_ms;
  shut_out_since_ms_ = unopened ? (shut_out_since_ms_ > 0 ? shut_out_since_ms_ : now) : 0;
  const bool shut_out = shut_out_since_ms_ > 0;
  // Two or more stopping at once: our network, far likelier than theirs going in the same moment.
  const bool together = MayBeQuietTogether(sample);
  if (!shut_out && !together) {
    return SetCutOff(false, step);
  }
  if (rejoin_asked_ms_ > 0) {
    return SetCutOff(StepRejoinWait(now, shut_out, step), step);
  }
  // The others take us as gone at their own window (as we would them), and then the key moves on without us.
  if ((shut_out && windows_.shut_out_ms > 0 && now - shut_out_since_ms_ >= windows_.shut_out_ms) ||
      (together && windows_.gone_ms > 0 && now - opened_since >= windows_.gone_ms)) {
    AskRejoin(now, step);
  }
  return SetCutOff(true, step);
}

bool ParticipantLivenessWatch::StepRejoinWait(const int64_t now_ms, const bool shut_out,
                                              ParticipantLivenessStep& step) {
  if (now_ms - rejoin_asked_ms_ < windows_.rejoin_wait_ms) {
    return true;
  }
  if (!shut_out) {
    // Nothing came back at all: they may really have gone together. Each is judged on their own now (V053).
    together_given_up_ = true;
    rejoin_asked_ms_ = 0;
    return false;
  }
  if (rejoin_asks_ < windows_.rejoin_asks_max) {
    AskRejoin(now_ms, step); // the others are there (their frames come): ask again
  } else if (!disconnected_said_) {
    disconnected_said_ = true;
    step.disconnected = true;
  }
  return true;
}

void ParticipantLivenessWatch::AskRejoin(const int64_t now_ms, ParticipantLivenessStep& step) {
  step.rejoin = true;
  rejoin_asked_ms_ = now_ms;
  ++rejoin_asks_;
}

void ParticipantLivenessWatch::ClearCutOff() {
  shut_out_since_ms_ = 0;
  rejoin_asked_ms_ = 0;
  rejoin_asks_ = 0;
  together_given_up_ = false;
  disconnected_said_ = false;
}

bool ParticipantLivenessWatch::SetCutOff(const bool cut_off, ParticipantLivenessStep& step) {
  step.cut_off = cut_off;
  step.cut_off_changed = cut_off != cut_off_;
  cut_off_ = cut_off;
  return cut_off;
}

void ParticipantLivenessWatch::Pause(const int64_t now_ms, const bool live, const ParticipantLivenessSample& sample,
                                     ParticipantLivenessStep& step) {
  live_since_ms_ = live ? now_ms : 0;
  shut_out_since_ms_ = 0;
  outvoted_since_ms_ = 0;
  SetCutOff(false, step); // our side's own recovery says so meanwhile
  SetQuiet({}, sample, step);
}

void ParticipantLivenessWatch::SetQuiet(std::vector<std::string> quiet, const ParticipantLivenessSample& sample,
                                        ParticipantLivenessStep& step) {
  std::sort(quiet.begin(), quiet.end());
  // The list the clocks held before this step (who was quiet, the departed among them).
  std::vector<std::string> before;
  for (const auto* peers : {&sample.peers, &sample.departed}) {
    for (const ParticipantLivenessSample::Peer& peer : *peers) {
      if (peer.clock.Quiet()) {
        before.push_back(peer.identity);
      }
    }
  }
  std::sort(before.begin(), before.end());
  step.quiet_changed = quiet != before;
  // Each clock the step changed so far is the latest word on it; a quiet flag that moved joins it.
  for (const ParticipantLivenessSample::Peer& peer : sample.peers) {
    LiveParticipantClock clock = peer.clock;
    for (auto it = step.clocks.rbegin(); it != step.clocks.rend(); ++it) {
      if (it->first == peer.identity) {
        clock = it->second;
        break;
      }
    }
    const bool now_quiet = std::binary_search(quiet.begin(), quiet.end(), peer.identity);
    // Gone stays (its leave is the clock's next word); else quiet, or heard once a frame came, or still admitted.
    LiveParticipantState next = clock.state;
    if (clock.state != LiveParticipantState::Gone) {
      next = now_quiet                ? LiveParticipantState::Quiet
             : peer.last_frame_ms > 0 ? LiveParticipantState::Heard
                                      : LiveParticipantState::Admitted;
    }
    if (next != clock.state) {
      clock.state = next;
      step.clocks.emplace_back(peer.identity, clock);
    }
  }
  step.quiet = std::move(quiet);
}

const char* LiveParticipantStateName(const LiveParticipantState state) {
  switch (state) {
    case LiveParticipantState::Admitted:
      return "Admitted";
    case LiveParticipantState::Heard:
      return "Heard";
    case LiveParticipantState::Quiet:
      return "Quiet";
    case LiveParticipantState::Gone:
      return "Gone";
    case LiveParticipantState::Left:
      return "Left";
  }
  return "?";
}

void ParticipantLivenessWatch::Reset() {
  live_since_ms_ = 0;
  last_step_ms_ = 0;
  cut_off_ = false;
  behind_ = false;
  outvoted_since_ms_ = 0;
  ClearCutOff();
}

} // namespace pp::live

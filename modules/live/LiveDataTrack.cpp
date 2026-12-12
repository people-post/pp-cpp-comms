#include "live/LiveDataTrack.h"

#include <algorithm>
#include "live/types/Names.h"

namespace pp::live {

namespace {
/** An ask names at most this many seqs (the relay's `repair` op takes 64). */
constexpr size_t kMaxSeqsPerAsk = 64;
} // namespace

std::vector<uint8_t> EncodeLiveDataPayload(const uint16_t lifetime_ms, const std::span<const uint8_t> message) {
  std::vector<uint8_t> out(2 + message.size());
  out[0] = static_cast<uint8_t>(lifetime_ms >> 8);
  out[1] = static_cast<uint8_t>(lifetime_ms & 0xFF);
  std::copy(message.begin(), message.end(), out.begin() + 2);
  return out;
}

std::optional<LiveDataPayload> DecodeLiveDataPayload(const std::span<const uint8_t> plain) {
  if (plain.size() < 2 || plain.size() - 2 > kLiveDataMaxMessageBytes) {
    return std::nullopt;
  }
  LiveDataPayload out;
  out.lifetime_ms = static_cast<uint16_t>((uint16_t{plain[0]} << 8) | plain[1]);
  if (out.lifetime_ms < kLiveDataMinLifetimeMs || out.lifetime_ms > kLiveDataMaxLifetimeMs) {
    return std::nullopt;
  }
  out.message.assign(plain.begin() + 2, plain.end());
  return out;
}

// --- LiveDataSender ------------------------------------------------------------------------------

uint32_t LiveDataSender::NextSeq(const uint8_t channel) {
  std::lock_guard lock(mu_);
  return channels_[channel].next_seq++;
}

void LiveDataSender::Keep(const uint8_t channel, const uint32_t seq, const uint16_t lifetime_ms,
                          std::vector<uint8_t> frame, const int64_t now_ms) {
  std::lock_guard lock(mu_);
  Channel& ch = channels_[channel];
  if (seq >= ch.last_seq) {
    ch.last_seq = seq;
    ch.last_ms = now_ms;
    ch.tail_sent = false;
  }
  kept_bytes_ += frame.size();
  kept_.push_back(Kept{channel, seq, now_ms, now_ms + lifetime_ms, std::move(frame)});
  EvictLocked(now_ms);
}

std::vector<std::vector<uint8_t>> LiveDataSender::Resend(const uint8_t channel, const std::vector<uint32_t>& seqs,
                                                         const int64_t now_ms) {
  std::lock_guard lock(mu_);
  EvictLocked(now_ms);
  std::vector<std::vector<uint8_t>> out;
  for (const uint32_t seq : seqs) {
    const auto it =
        std::find_if(kept_.begin(), kept_.end(), [&](const Kept& k) { return k.channel == channel && k.seq == seq; });
    if (it != kept_.end()) {
      out.push_back(it->frame);
    }
  }
  return out;
}

std::vector<std::vector<uint8_t>> LiveDataSender::TailResends(const int64_t now_ms) {
  std::lock_guard lock(mu_);
  EvictLocked(now_ms);
  std::vector<std::vector<uint8_t>> out;
  for (auto& [channel, ch] : channels_) {
    if (ch.tail_sent || now_ms - ch.last_ms < timing_.tail_resend_ms) {
      continue;
    }
    ch.tail_sent = true; // once: a lost resend is the receiver's to notice from the next message, or lost
    const auto it = std::find_if(kept_.begin(), kept_.end(),
                                 [&](const Kept& k) { return k.channel == channel && k.seq == ch.last_seq; });
    if (it != kept_.end()) {
      out.push_back(it->frame);
    }
  }
  return out;
}

std::optional<int64_t> LiveDataSender::NextDueMs() const {
  std::lock_guard lock(mu_);
  std::optional<int64_t> due;
  for (const auto& [channel, ch] : channels_) {
    if (!ch.tail_sent && (!due || ch.last_ms + timing_.tail_resend_ms < *due)) {
      due = ch.last_ms + timing_.tail_resend_ms;
    }
  }
  return due;
}

size_t LiveDataSender::KeptBytes() const {
  std::lock_guard lock(mu_);
  return kept_bytes_;
}

void LiveDataSender::EvictLocked(const int64_t now_ms) {
  // Past their lifetime, or over the budget (the oldest first).
  size_t drop = 0;
  size_t bytes = kept_bytes_;
  while (drop < kept_.size() && (kept_[drop].expires_ms <= now_ms || bytes > timing_.send_budget_bytes)) {
    bytes -= kept_[drop].frame.size();
    ++drop;
  }
  // A later frame may outlive an earlier one (another channel's lifetime): those past theirs go too.
  kept_.erase(kept_.begin(), kept_.begin() + static_cast<std::ptrdiff_t>(drop));
  kept_bytes_ = bytes;
  const auto expired =
      std::remove_if(kept_.begin(), kept_.end(), [&](const Kept& k) { return k.expires_ms <= now_ms; });
  for (auto it = expired; it != kept_.end(); ++it) {
    kept_bytes_ -= it->frame.size();
  }
  kept_.erase(expired, kept_.end());
}

// --- LiveDataReceiver ----------------------------------------------------------------------------

bool LiveDataReceiver::OnFrame(const uint32_t stream_id, const uint8_t channel, const uint64_t instance,
                               const uint32_t seq, const uint16_t lifetime_ms, const int64_t now_ms) {
  std::lock_guard lock(mu_);
  Track& t = tracks_[KeyOf(stream_id, channel)];
  if (t.highest == 0 && t.from_first) {
    // Asked from the first (FromFirst): what came before this frame is missing, as any gap is; a sender heard late
    // (seqs far above 1) has its last kMaxGapsPerChannel asked for, and what came before them is its history, not a loss.
    t.from_first = false;
    t.instance = instance;
    if (seq > kMaxGapsPerChannel + 1) {
      t.highest = seq - static_cast<uint32_t>(kMaxGapsPerChannel) - 1;
    }
  } else if (t.highest == 0 || t.instance != instance) {
    // The sender's first frame here, or a restarted sender: its count starts at this one.
    t = Track{};
    t.instance = instance;
    t.highest = seq;
    return true;
  }
  if (seq > t.highest) {
    // A jump: each seq between is a gap (beyond kMaxGapsPerChannel, the oldest are given up at once).
    for (uint32_t s = t.highest + 1; s < seq; ++s) {
      t.gaps[s] = Gap{now_ms, 0, lifetime_ms};
    }
    while (t.gaps.size() > kMaxGapsPerChannel) {
      overflow_lost_.push_back(LiveDataLoss{stream_id, channel, t.gaps.begin()->first});
      t.gaps.erase(t.gaps.begin());
    }
    t.highest = seq;
    return true;
  }
  if (const auto gap = t.gaps.find(seq); gap != t.gaps.end()) {
    t.gaps.erase(gap); // the missing one came (late, or asked for)
    return true;
  }
  return false; // the newest again, one seen, given up, or too old
}

LiveDataReceiver::Step LiveDataReceiver::Tick(const int64_t now_ms) {
  std::lock_guard lock(mu_);
  Step step;
  step.lost = std::move(overflow_lost_);
  overflow_lost_.clear();
  for (auto& [key, t] : tracks_) {
    const auto stream_id = static_cast<uint32_t>(key >> 8);
    const auto channel = static_cast<uint8_t>(key & 0xFF);
    LiveDataAsk ask{stream_id, channel, {}};
    for (auto it = t.gaps.begin(); it != t.gaps.end();) {
      Gap& gap = it->second;
      if (now_ms - gap.noticed_ms >= gap.lifetime_ms) {
        step.lost.push_back(LiveDataLoss{stream_id, channel, it->first});
        it = t.gaps.erase(it);
        continue;
      }
      const bool first = gap.asked_ms == 0 && now_ms - gap.noticed_ms >= timing_.reorder_wait_ms;
      const bool again = gap.asked_ms != 0 && now_ms - gap.asked_ms >= timing_.reask_ms;
      if (first || again) {
        gap.asked_ms = now_ms;
        ask.seqs.push_back(it->first);
        if (ask.seqs.size() == kMaxSeqsPerAsk) {
          step.ask.push_back(ask);
          ask.seqs.clear();
        }
      }
      ++it;
    }
    if (!ask.seqs.empty()) {
      step.ask.push_back(std::move(ask));
    }
  }
  return step;
}

std::optional<int64_t> LiveDataReceiver::NextDueMs() const {
  std::lock_guard lock(mu_);
  std::optional<int64_t> due;
  const auto earlier = [&due](const int64_t at) {
    if (!due || at < *due) {
      due = at;
    }
  };
  if (!overflow_lost_.empty()) {
    return 0;
  }
  for (const auto& [key, t] : tracks_) {
    for (const auto& [seq, gap] : t.gaps) {
      earlier(gap.noticed_ms + gap.lifetime_ms);
      earlier(gap.asked_ms == 0 ? gap.noticed_ms + timing_.reorder_wait_ms : gap.asked_ms + timing_.reask_ms);
    }
  }
  return due;
}

void LiveDataReceiver::FromFirst(const uint32_t stream_id, const uint8_t channel) {
  std::lock_guard lock(mu_);
  Track& t = tracks_[KeyOf(stream_id, channel)];
  if (t.highest == 0) {
    t.from_first = true;
  }
}

void LiveDataReceiver::Forget(const uint32_t stream_id) {
  std::lock_guard lock(mu_);
  for (auto it = tracks_.begin(); it != tracks_.end();) {
    it = static_cast<uint32_t>(it->first >> 8) == stream_id ? tracks_.erase(it) : std::next(it);
  }
}

size_t LiveDataReceiver::Missing() const {
  std::lock_guard lock(mu_);
  size_t n = 0;
  for (const auto& [key, t] : tracks_) {
    n += t.gaps.size();
  }
  return n;
}

} // namespace pp::live

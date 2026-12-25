#include "media/HearingMeter.h"

#include <cmath>
#include <numbers>

namespace pp::media {

namespace {

/** A tone is heard when its bin holds more than this share of the window's energy (a pure tone: about 1; two equal
 *  tones: about half each). */
constexpr double kToneShare = 0.65;
/** Below this RMS (of full scale) nothing is heard: about -50 dBFS. */
constexpr double kMinLevel = 0.003;

double Coefficient(const int hz, const int rate) {
  return 2.0 * std::cos(2.0 * std::numbers::pi * static_cast<double>(hz) / static_cast<double>(rate));
}

} // namespace

void HearingMeter::Feed(const int16_t* pcm, const size_t samples, const int64_t now_ms) {
  if (last_fed_ms_ != 0 && now_ms - last_fed_ms_ >= kHoldMs) {
    // A gap: the window cut short by it says nothing, and a tone not seen for the hold is no longer heard.
    s1_.fill(0.0);
    s2_.fill(0.0);
    energy_ = 0.0;
    count_ = 0;
    if (reading_.tone_hz != 0) {
      reading_.tone_hz = 0;
      reading_.since_ms = last_seen_ms_ + kHoldMs;
    }
  }
  last_fed_ms_ = now_ms;
  for (size_t i = 0; i < samples; ++i) {
    const double x = static_cast<double>(pcm[i]) / 32768.0;
    energy_ += x * x;
    for (size_t k = 0; k < kHearingToneHz.size(); ++k) {
      const double s0 = x + (Coefficient(kHearingToneHz[k], kRate) * s1_[k]) - s2_[k];
      s2_[k] = s1_[k];
      s1_[k] = s0;
    }
    if (++count_ == kWindow) {
      EndWindow(now_ms);
    }
  }
  if (reading_.since_ms == 0) {
    reading_.since_ms = now_ms;
  }
}

HearingMeter::Reading HearingMeter::Read(const int64_t now_ms) const {
  Reading reading = reading_;
  if (reading.tone_hz != 0 && now_ms - last_fed_ms_ >= kHoldMs) {
    reading.tone_hz = 0;
    reading.since_ms = last_seen_ms_ + kHoldMs;
  }
  return reading;
}

void HearingMeter::EndWindow(const int64_t now_ms) {
  const double n = static_cast<double>(kWindow);
  reading_.level = static_cast<float>(std::sqrt(energy_ / n));
  int tone = 0;
  if (reading_.level >= kMinLevel) {
    double best = kToneShare;
    for (size_t k = 0; k < kHearingToneHz.size(); ++k) {
      // |X_k|^2 from the Goertzel state; a sine of amplitude A gives about (A n / 2)^2 against energy A^2 n / 2.
      const double power =
          (s1_[k] * s1_[k]) + (s2_[k] * s2_[k]) - (Coefficient(kHearingToneHz[k], kRate) * s1_[k] * s2_[k]);
      const double share = 2.0 * power / (n * energy_);
      if (share > best) {
        best = share;
        tone = kHearingToneHz[k];
      }
    }
  }
  s1_.fill(0.0);
  s2_.fill(0.0);
  energy_ = 0.0;
  count_ = 0;

  if (tone != 0) {
    last_seen_ms_ = now_ms;
    if (tone != reading_.tone_hz) {
      reading_.tone_hz = tone;
      reading_.since_ms = now_ms;
    }
  } else if (reading_.tone_hz != 0 && now_ms - last_seen_ms_ >= kHoldMs) {
    reading_.tone_hz = 0;
    reading_.since_ms = now_ms;
  }
}

} // namespace pp::media

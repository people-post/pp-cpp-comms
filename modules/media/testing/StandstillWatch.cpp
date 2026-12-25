#include "media/testing/StandstillWatch.h"

namespace pp::media::media_testing {

namespace {

constexpr auto kNap = std::chrono::milliseconds(20);
constexpr auto kStoodStill = std::chrono::milliseconds(200); // a third of what the meters hold a tone for

} // namespace

StandstillWatch& StandstillWatch::Get() {
  static StandstillWatch watch;
  return watch;
}

StandstillWatch::StandstillWatch() : thread_([this] { Run(); }) {}

StandstillWatch::~StandstillWatch() {
  stop_.store(true);
  thread_.join();
}

void StandstillWatch::Run() {
  while (!stop_.load()) {
    std::this_thread::sleep_for(kNap);
    std::lock_guard lock(mu_);
    const Clock::duration late = NowLate();
    last_nap_ = Clock::now();
    if (late > Clock::duration::zero()) {
      last_standstill_ = last_nap_;
      total_ += late;
    }
  }
}

StandstillWatch::Clock::duration StandstillWatch::NowLate() const {
  const Clock::duration nap = Clock::now() - last_nap_;
  return nap >= kStoodStill ? nap : Clock::duration::zero();
}

bool StandstillWatch::StoodStillSince(const Clock::time_point since) const {
  std::lock_guard lock(mu_);
  return NowLate() > Clock::duration::zero() || last_standstill_ >= since;
}

std::chrono::milliseconds StandstillWatch::Total() const {
  std::lock_guard lock(mu_);
  return std::chrono::duration_cast<std::chrono::milliseconds>(total_ + NowLate());
}

} // namespace pp::media::media_testing

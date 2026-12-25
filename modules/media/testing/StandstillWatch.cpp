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

StandstillWatch::StandstillWatch() : last_nap_(Clock::now()), thread_([this] { Run(); }) {}

StandstillWatch::~StandstillWatch() {
  stop_.store(true);
  thread_.join();
}

void StandstillWatch::Run() {
  while (!stop_.load()) {
    std::this_thread::sleep_for(kNap);
    const auto now = Clock::now();
    if (now - last_nap_.load() >= kStoodStill) {
      last_standstill_.store(now); // before last_nap_: a reader between the two sees one of them
    }
    last_nap_.store(now);
  }
}

bool StandstillWatch::StoodStillSince(const Clock::time_point since) const {
  // last_nap_ first: once it is fresh again, the standstill before it is on record.
  const bool still = Clock::now() - last_nap_.load() >= kStoodStill;
  return still || last_standstill_.load() >= since;
}

} // namespace pp::media::media_testing

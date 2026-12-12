#pragma once
// The invariants as gtest predicates (audio-resilience ar1): EXPECT_TRUE(CleanSlate(...)) and the like, each failing
// with what it read. Header-only: pp_media_testing itself does not depend on gtest; only tests include this.

#include "media/MediaDeviceArbiter.h"
#include "media/testing/AudioCallRig.h"
#include "media/testing/CrossCallLedger.h"
#include "media/testing/PhoneCallRig.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <string>
#include <thread>
#include <vector>

namespace pp::media::media_testing {

namespace expectations_detail {

inline std::string Join(const std::vector<std::string>& names) {
  std::string out;
  for (const std::string& name : names) {
    out += (out.empty() ? "" : ",") + name;
  }
  return out;
}

/** The arbiter's held devices and stuck threads ("" when none). */
inline std::string Hostages(const MediaDeviceArbiter& devices) {
  std::string out;
  for (const MediaDeviceKind kind : {MediaDeviceKind::Mic, MediaDeviceKind::Speaker, MediaDeviceKind::Camera}) {
    const MediaDeviceHealth health = devices.Health(kind);
    if (!health.holders.empty()) {
      out += std::string(out.empty() ? "" : " ") + MediaDeviceKindName(kind) + " held by " + Join(health.holders);
    }
    if (!health.stuck.empty()) {
      out += std::string(out.empty() ? "" : " ") + MediaDeviceKindName(kind) + " stuck: " + health.stuck;
    }
  }
  return out;
}

} // namespace expectations_detail

/** I1: `listener` hears `speaker`'s tone within `within`. */
inline ::testing::AssertionResult Hears(const AudioCallRig& rig, const size_t listener, const size_t speaker,
                                        const std::chrono::milliseconds within) {
  if (rig.WaitHears(listener, speaker, within)) {
    return ::testing::AssertionSuccess();
  }
  return ::testing::AssertionFailure() << "participant " << listener << " does not hear " << speaker << " within "
                                       << within.count() << " ms";
}

/** I1: the phone hears the far end (its speaker plays it) and the far end the phone, within `within`. */
inline ::testing::AssertionResult BothHear(const PhoneCallRig& rig, const std::chrono::milliseconds within) {
  if (rig.WaitBothHear(within)) {
    return ::testing::AssertionSuccess();
  }
  return ::testing::AssertionFailure() << "not both heard within " << within.count()
                                       << " ms: phone hears far=" << rig.PhoneHearsFar()
                                       << " (decodes=" << rig.PhoneDecodesFar()
                                       << ") far hears phone=" << rig.FarHearsPhone();
}

/** I3: the cross-call ledger equals a fresh process's within `within` (retirements done, chains stopped). */
inline ::testing::AssertionResult CleanSlate(const LedgerSources& sources,
                                             const std::chrono::milliseconds within = std::chrono::seconds(3)) {
  const CrossCallLedger ledger = WaitForFreshLedger(sources, within);
  if (ledger == CrossCallLedger{}) {
    return ::testing::AssertionSuccess();
  }
  return ::testing::AssertionFailure() << "not a clean slate after " << within.count() << " ms; differs in:\n"
                                       << LedgerDifferences(ledger);
}

/** I4: no device held and no device thread stuck within `within` (today's bound: 2 s). */
inline ::testing::AssertionResult NoHostageDevices(const MediaDeviceArbiter& devices,
                                                   const std::chrono::milliseconds within = std::chrono::seconds(2)) {
  const auto deadline = std::chrono::steady_clock::now() + within;
  for (;;) {
    const std::string hostages = expectations_detail::Hostages(devices);
    if (hostages.empty()) {
      return ::testing::AssertionSuccess();
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      return ::testing::AssertionFailure() << "after " << within.count() << " ms: " << hostages;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
}

} // namespace pp::media::media_testing

#pragma once

#include "live/LiveSessionPath.h"
#include "calls/types/CallLifecycleTypes.h"

#include <optional>
#include "calls/types/Names.h"

namespace pp::calls {

/**
 * Pure rules between the path planners and the call's media Status (V037 "State + Status"): what a
 * planner's progress shows as, and when a planner may arm. LiveCalls applies them.
 */

/** The media Status the session's path shows as for the relay (its take, its seat); nullopt: no change. */
inline std::optional<CallMediaStatus> MediaStatusForHopProgress(const LiveSessionPath& path) {
  // The relay's take, on Connecting(relay) or beside the pair that carries.
  const auto take_status = [&path]() -> std::optional<CallMediaStatus> {
    switch (path.take) {
      case LiveSessionPath::Take::Waiting:
        return CallMediaStatus::HopWaiting;
      case LiveSessionPath::Take::Attach:
        return CallMediaStatus::HopAttaching;
      case LiveSessionPath::Take::Move:
        return CallMediaStatus::Migrating;
      case LiveSessionPath::Take::None:
        return std::nullopt;
    }
    return std::nullopt;
  };
  if (!path.On(LivePathKind::RelaySeat)) {
    return path.Runs() ? take_status() : std::nullopt;
  }
  switch (path.state) {
    case LiveSessionPath::State::Connecting: {
      const auto status = take_status();
      return status ? status : std::optional<CallMediaStatus>(CallMediaStatus::HopAttaching);
    }
    case LiveSessionPath::State::Live:
      return CallMediaStatus::HopLive;
    case LiveSessionPath::State::Recovering:
      return CallMediaStatus::HopAttaching; // re-taking its seat (or cut off): the line reads "Reconnecting…"
    case LiveSessionPath::State::Idle:
    case LiveSessionPath::State::Stopped:
      return std::nullopt;
  }
  return std::nullopt;
}

/**
 * The media Status the session's path shows as on the 1:1 transport; nullopt: no change. Live is not reported here —
 * DirectConnected (a lifecycle event) moves the call to DirectLive. Recovering, for either reason, is Reconnecting
 * (LS009 change 3).
 */
inline std::optional<CallMediaStatus> MediaStatusForDirectProgress(const LiveSessionPath& path) {
  switch (path.state) {
    case LiveSessionPath::State::Connecting:
      return CallMediaStatus::DirectConnecting;
    case LiveSessionPath::State::Recovering:
      return CallMediaStatus::Reconnecting;
    case LiveSessionPath::State::Live:
    case LiveSessionPath::State::Idle:
    case LiveSessionPath::State::Stopped:
      return std::nullopt;
  }
  return std::nullopt;
}

/**
 * A SoftMigrate to the group path may arm from a 1:1 (or not yet decided) Status only — a 1:1 that is
 * reconnecting included: a third join must still take the call to the hop (lab group_call_three: it was
 * refused, and the joiner ejected, while the 1:1 reconnected).
 */
inline bool SoftMigrateMayArm(const CallMediaStatus status) {
  return status == CallMediaStatus::DirectLive || status == CallMediaStatus::DirectConnecting ||
         status == CallMediaStatus::Reconnecting || status == CallMediaStatus::Deciding ||
         status == CallMediaStatus::None;
}

/**
 * The 1:1 planner asks to arm while the Status does not allow the direct path yet: honoured only in
 * the phases where a call is being set up (accept / joined / media connecting).
 */
inline bool ShouldHonorDirectArmingRequest(const CallPhase phase) {
  return phase == CallPhase::Accepting || phase == CallPhase::JoinedLocal || phase == CallPhase::MediaConnecting;
}

} // namespace pp::calls

#pragma once

#include "common/runtime/OwnerOutbox.h"
#include "live/LiveIds.h"
#include "live/ParticipantLiveness.h"
#include "live/hub/LiveEvents.h"
#include "live/hub/LiveParticipant.h"

#include <cstdint>
#include <functional>
#include <optional>
#include "live/types/Names.h"

namespace pp::live {

/**
 * One step of a session's participants' clocks (V067, live-sessions LS009 machine 3), whichever path carries the
 * session: the path supplies when each publisher's last fresh frame came; the step and what it found are the same.
 */

/** When a fresh frame of `stream_id` last came (on the path's clock; 0: none). */
using LiveFrameTimeFn = std::function<int64_t(uint32_t stream_id)>;

/** What the session knows of its side and of each other participant now (`self`: this device; none: unknown). */
struct LiveLivenessInput {
  int64_t now_ms = 0;
  std::optional<LiveParticipantId> self;
  /** Only this participant is sampled (a 1:1 session's peer; then `self` is not needed). */
  std::optional<LiveParticipantId> only;
  /** The product can vouch for its people now (else the clocks pause and nobody is taken as left). */
  bool people_known = true;
  /** This device's side carries the session now (else every clock pauses). */
  bool our_media_live = false;
  LiveFrameTimeFn frame_ms;
  /** When a frame of a stream last came that no key held opened (none: a path with no keyed frames). */
  LiveFrameTimeFn unopened_ms;
  /** When a frame last came that no key held opened (0: none; a path with no keyed frames says none). */
  int64_t last_unopened_ms = 0;
};

ParticipantLivenessSample SampleParticipants(const LiveParticipants& people, const LiveLivenessInput& in);

/**
 * What `step` found, said up through `events` (the session's) and logged. `pair`: a 1:1 session's — only who is quiet
 * is said (no leave, no cut-off, no giving up: the link's own window ends a 1:1 session). True when live gave up on the
 * session.
 */
bool ReportLivenessStep(const ParticipantLivenessStep& step, const ParticipantLivenessSample& sample,
                        const LiveLivenessWindows& windows, const LiveSessionId& session,
                        const OwnerOutbox<LiveEvent>& events, bool pair = false);

} // namespace pp::live

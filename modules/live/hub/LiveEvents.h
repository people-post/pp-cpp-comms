#pragma once

#include "live/LiveErrorCode.h"
#include "live/hub/LiveDataPlane.h"
#include "live/LiveIds.h"
#include "live/LiveSignal.h"

#include <memory>

#include <variant>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

/** Why a participant is out of a session. */
enum class LiveLeftWhy {
  /** No longer among the participants the product counts (a leave, a roster, a removal): its stream goes. */
  Departed,
  /** Nothing heard from them for the gone window (V067): take it as a leave. */
  Gone,
};

/**
 * What a live session tells the product that holds it (live-sessions DESIGN § Ports, `live_event`): events up, in
 * neutral words; the product decides what each means for it and says it in its own words. Each type arrives with its
 * first reader (S5: the participants' liveness on a relay seat, read by calls' group path).
 */
/** A session's own work, which its product's runner hands back (`LiveSession::Run`): defined with the session. */
struct LiveSessionWork;

namespace live_event {
/** `who` is out of the session (`why`). */
struct Left {
  LiveParticipantId who;
  LiveLeftWhy why = LiveLeftWhy::Departed;
};
/** Who is quiet now (V067: their tiles read "Reconnecting…"), sorted; sent when it changed. */
struct Quiet {
  std::vector<LiveParticipantId> who;
};
/** V067 8: the session went quiet for this device (`on`), or is heard again (`!on`); nobody is taken as gone meanwhile. */
struct CutOff {
  bool on = false;
  /** Heard again with this device's side carrying the session (else its own recovery owns what the user reads). */
  bool carrying = false;
};
/** Cut off long enough that the others took this device as gone: the product asks to be let back in. */
struct TakenAsGone {};
/** Live gave up on the session for this device (`code`): the product leaves it, in its own words. */
struct GaveUp {
  LiveErrorCode code = LiveErrorCode::AwayTooLong;
};
/** The data track (traffic-classes TC009): a message came, from the participant whose stream it names. */
struct DataMessage {
  LiveDataMessage message;
};
/** A data message was given up: its lifetime passed while it was missing. */
struct DataLost {
  LiveDataLoss loss;
};
/** The data track has something to do (an ask, a loss, a last frame to send again): the product calls OnDataWake. */
struct DataWake {};
/**
 * A signal `from` sent in band (live-products LP002) that is the product's to act on (a seat's trouble, caps): the
 * session took it (signed by `from`, numbered above the last) and acts itself on what is its own.
 */
struct Signal {
  LiveParticipantId from;
  LiveSignal signal;
};
/** The session's own work is due (its in-band seat's timers, a signal that came): the product calls `Run(work)`. */
struct Work {
  std::shared_ptr<LiveSessionWork> work;
};
} // namespace live_event

using LiveEvent = std::variant<live_event::Left, live_event::Quiet, live_event::CutOff, live_event::TakenAsGone,
                               live_event::GaveUp, live_event::DataMessage, live_event::DataLost, live_event::DataWake,
                               live_event::Signal, live_event::Work>;

} // namespace pp::live

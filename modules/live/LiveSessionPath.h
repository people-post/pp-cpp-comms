#pragma once

#include "live/LivePathKind.h"

#include <cstdint>
#include "live/types/Names.h"

namespace pp::live {

/**
 * How a session's bytes flow (live-sessions LS009, machine 2): one per session, owned by `LiveSession`, its transport
 * as data. It replaces both planners' phases (S5e step 5): Arming folds into Connecting; TX-only and Reconnecting are
 * one Recovering with its reason (LS009 change 3); Stopping becomes Stopped; the relay's WaitingAttach, Attaching and
 * Migrating are a take (data), on Connecting(relay) or beside a live pair (the 2 → 3 move). A take supersedes a pair still
 * connecting, and once the relay is in play the pair does not start (LS009 change 7). The paths are its executors;
 * they run what a step decides and report back. The bytes go one way at a time, and once the relay carries they never
 * go back to the pair (V050). Whether a transport may act at all is its caller's to ask before it steps.
 */
struct LiveSessionPath {
  enum class State : uint8_t {
    /** Nothing runs (not started, released to another path, or failed). */
    Idle,
    /** A connect runs (the pair's sequence; an escalation onto another link). */
    Connecting,
    /** Media flows. */
    Live,
    /** Media stopped flowing while the session lasts: `why` says what was lost. */
    Recovering,
    /** The session's media was stopped (a stop, or its owner's teardown): only a new connect starts it again. */
    Stopped,
  };
  enum class Why : uint8_t {
    None,
    /** The link's heartbeats were lost (the transport's reconnect window runs). */
    LinkLost,
    /** We send and have heard nothing: the pair's TX-only grace (a relayed route is built once), or the relay's
       cut-off (V067 8: we hear nobody while the others hear each other). */
    NeverHeard,
    /** The relay seat was lost (its re-takes run). */
    SeatLost,
  };
  /** The relay seat being taken: on Connecting(relay), or beside the live pair (the 2 → 3 move, make-before-break). */
  enum class Take : uint8_t {
    None,
    /** The group's relay is not known yet: waiting for its owner's notice. */
    Waiting,
    /** Taking the seat on a known relay. */
    Attach,
    /** Moving the call onto the relay (from the pair, or to the group's next relay). */
    Move,
  };
  State state = State::Idle;
  Why why = Why::None;
  /** The transport the state is about. */
  LivePathKind transport = LivePathKind::None;
  Take take = Take::None;

  bool Is(const State s) const { return state == s; }
  bool Recovering(const Why w) const { return state == State::Recovering && why == w; }
  /** The state is about transport `kind`. */
  bool On(const LivePathKind kind) const { return transport == kind; }
  /** Connecting, Live or Recovering: something runs. */
  bool Runs() const { return state == State::Connecting || state == State::Live || state == State::Recovering; }
  /** The relay runs or is being taken: the pair does not start (LS009 change 7). */
  bool RelayInPlay() const { return take != Take::None || (transport == LivePathKind::RelaySeat && Runs()); }
  bool operator==(const LiveSessionPath&) const = default;
};

/** What happened to the session's path (a command, or a completion its executor reports). */
enum class LivePathEvent : uint8_t {
  /** Start a connect (either role; who dials is the product's). */
  Connect,
  /** The connect (or a reconnect) carries media. */
  Connected,
  /** The connect failed, or a connected link was lost for good (K014's drop): nothing runs. */
  Failed,
  /** Sending only for the TX-only grace: nothing heard. */
  NeverHeard,
  /** A never-heard path escalated onto another link (a circuit): it connects again. */
  Escalated,
  /** The live media moved to another link (make-before-break): it carries again if it recovered. */
  Migrated,
  /** The link's heartbeats were lost: the reconnect window. */
  LinkLost,
  /** The transport is let go (the call moves onto another path): nothing runs here. */
  Release,
  /** The session's media stopped. */
  Stop,

  // The relay's (reported `by` the relay seat):
  /** The group's relay is not known yet: wait for its owner's notice. */
  RelayWait,
  /** Take the seat on a known relay. */
  RelayAttach,
  /** Move the call onto the relay (from the pair, or to the group's next relay). */
  RelayMove,
  /** The seat is taken and carries. */
  Seated,
  /** The seat was lost (its re-takes run). */
  SeatLost,
  /** The take is given up (the attach wait ran out). */
  RelayGaveUp,
};

/** What the step reads beside the state. */
struct LivePathFacts {
  /** The executor the event is about: the pair's events, or the relay seat's. */
  LivePathKind by = LivePathKind::Pair;
  /** Media runs for this session on this transport now (the relay: seated, the engine running). */
  bool media_live = false;
  /** Whom to connect to is known. */
  bool peer_known = false;
};

enum class LivePathDecision : uint8_t {
  /** The state changes to `next`. */
  Transition,
  /** The event applies; the state stays. */
  Keep,
  /** The event does not apply now. */
  Ignore,
};

struct LivePathStep {
  LivePathDecision decision = LivePathDecision::Ignore;
  LiveSessionPath next;
  /** The take superseded the pair's connect in progress: its executor lets the pair go (LS009 change 7). */
  bool supersedes_pair = false;
};

/** The path's one step (pure, a table): `now` and `event` give the next state. */
LivePathStep DecidePathStep(const LiveSessionPath& now, LivePathEvent event, const LivePathFacts& facts);

const char* LivePathStateName(LiveSessionPath::State state);
const char* LivePathWhyName(LiveSessionPath::Why why);
const char* LivePathTakeName(LiveSessionPath::Take take);
const char* LivePathEventName(LivePathEvent event);

} // namespace pp::live

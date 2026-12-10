#pragma once

#include "live/LivePathKind.h"

#include <cstdint>
#include "live/types/Names.h"

namespace pp::live {

/**
 * How a session's bytes flow (live-sessions LS009, machine 2): one per session, owned by `LiveSession`, its transport
 * as data. It replaces the pair planner's phases (S5e step 5): Arming folds into Connecting; TX-only and Reconnecting
 * are one Recovering with its reason (LS009 change 3); Stopping becomes Stopped. The paths are its executors; they run
 * what a step decides and report back.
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
    /** We send and have heard nothing for the TX-only grace (a relayed route is built once). */
    NeverHeard,
  };
  State state = State::Idle;
  Why why = Why::None;
  /** The transport the state is about (the pair today; the relay joins it in S5e step 5b). */
  LivePathKind transport = LivePathKind::None;

  bool Is(const State s) const { return state == s; }
  bool Recovering(const Why w) const { return state == State::Recovering && why == w; }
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
};

/** What the step reads beside the state. */
struct LivePathFacts {
  /** The product lets this transport act (its Status arms it). */
  bool allowed = false;
  /** Media runs for this session on this transport now. */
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
};

/** The path's one step (pure, a table): `now` and `event` give the next state. */
LivePathStep DecidePathStep(const LiveSessionPath& now, LivePathEvent event, const LivePathFacts& facts);

const char* LivePathStateName(LiveSessionPath::State state);
const char* LivePathWhyName(LiveSessionPath::Why why);
const char* LivePathEventName(LivePathEvent event);

} // namespace pp::live

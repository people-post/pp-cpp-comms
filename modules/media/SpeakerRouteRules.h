#pragma once

#include "media/types/Names.h"

namespace pp::media {

/** What the OS route was last set to by the call's audio session: not yet, the earpiece, the loudspeaker. */
enum class RoutedSpeaker { Unknown, Off, On };

/** What the call's output step does with the route (Android AudioSession). */
enum class SpeakerRouteStep { Route, Unchanged, AfterTheMic };

/**
 * The audio owner's output step on Android (AR015): what it does with the speaker route. The first step of a live
 * session always routes (the call before may have left it anywhere; it runs before the call's mic opens). Afterwards
 * an unchanged route is never pushed again: re-pushing it races OEM route changes (Moto) and can kill an AAudio capture
 * mid-open. A change routes only while no mic is open: a route change under an open recording stream loses the mic for
 * the process. A person's tap runs inside the engine's route-change window, which closes the mic first; a choice
 * forgotten as the call ends (its mic still open) is left to the session's end, which routes back after that mic
 * closed, or to the next reopen; the reconciliation's route repair (around the devices) catches up otherwise.
 */
inline SpeakerRouteStep SpeakerRouteOnOutputStep(const bool routed_this_session, const RoutedSpeaker routed,
                                                 const bool wanted, const bool mic_open) {
  if (!routed_this_session) {
    return SpeakerRouteStep::Route;
  }
  if (routed == (wanted ? RoutedSpeaker::On : RoutedSpeaker::Off)) {
    return SpeakerRouteStep::Unchanged;
  }
  return mic_open ? SpeakerRouteStep::AfterTheMic : SpeakerRouteStep::Route;
}

} // namespace pp::media

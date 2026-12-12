#pragma once

#include "media/types/Names.h"

namespace pp::media {

/**
 * Android's audio focus for the live session (the call's focus request), read as AudioSession's interruption
 * (V060): what each focus change, or asking for the focus again, means for it. Pure: AudioSession_Android holds one
 * under its lock and runs the steps.
 *
 * - A loss during a live session (a phone call, another app's call, music or video; not a duck) begins it.
 * - The focus back ends it. The call's audio route is put back first — the audio mode, the communication device and
 *   the speaker choice, which the other call changed — so the handlers reopen the devices on it.
 * - A permanent loss (AUDIOFOCUS_LOSS: another app took the focus for good) gets no focus back from Android, and a
 *   transient one may get none either (A1). The app asks for it again when the user is back — the app in front
 *   again, a call control pressed — or when the reconciliation observes the take over (no phone call, no other
 *   audio), and a granted request ends the interruption as the focus back would. Until then the call stays on hold
 *   (V060).
 */
class AudioFocusInterruption {
public:
  /** AudioManager's focus changes (OnAudioFocusChangeListener). */
  enum class Change { Gain, Loss, LossTransient, LossTransientCanDuck, Unknown };
  enum class Step {
    None,
    /** AudioSession::NotifyInterruptionBegan. */
    Begin,
    /** Put the call's audio route back, then AudioSession::NotifyInterruptionEnded. */
    RestoreAndEnd,
  };

  /** AudioManager's AUDIOFOCUS_* value as a change. */
  static Change FromAndroid(int focus_change);

  Step OnChange(Change change, bool session_active, bool interrupted);
  /**
   * The focus was lost during the live session, for good or for a while: asking again is the repair, when the user is
   * back (the app in front, a call control) or the take is observed over (the reconciliation's read-back: no phone
   * call, no other audio). For a while too: the gain may never come (A1, G4).
   */
  bool WantsRetake(bool session_active) const;
  /**
   * The answer to asking again. Granted: the focus is back. Not granted: still lost (a delayed grant comes later as
   * a Gain).
   */
  Step OnRetake(bool granted, bool interrupted);
  /** The live session ended: nothing is lost any more. */
  void Reset() {
    lost_for_good_ = false;
    lost_transient_ = false;
  }
  /** The focus is lost for good (read-out: the cross-call state). */
  bool LostForGood() const { return lost_for_good_; }

private:
  bool lost_for_good_ = false;
  bool lost_transient_ = false;
};

} // namespace pp::media

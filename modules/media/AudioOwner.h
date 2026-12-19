#pragma once
// The audio owner (projects/audio-resilience AR015, DESIGN § The audio owner): one per process, on its own serial
// thread. Who wants audio posts a claim and gets a handle at once; the owner serves the claims on its thread and
// publishes what it has after each step and each OS notice, for any thread to read without the OS.
//
// ao3 (this step) is behaviour-neutral: the owner serves each claim through the session's existing paths
// (AudioSessionPlatform: ActivateForVoip and Deactivate for the call and the ringback, ActivateForRing / ReleaseRing,
// the voice clips'), in today's order, and the AudioSession functions that took the session synchronously wait for the
// owner's step as they waited for the OS before. The target (AudioOwnerTarget), its ordered steps, the system call and
// the device worker are ao4's.

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "media/AudioOwnerTarget.h"
#include "media/AudioSession.h"
#include "media/types/Names.h"

namespace pp::media {

class AudioOwner {
public:
  using ClaimKind = audio_owner::ClaimKind;
  using ClipUse = audio_owner::ClipUse;

  /** A claim as the owner holds it. */
  struct ClaimRecord {
    uint64_t id = 0;
    ClaimKind kind = ClaimKind::Call;
    /** A word for logs ("call:…", "ringback", "ring", "clip"). */
    std::string holder;
    /** Clip claims: played or recorded. */
    std::optional<ClipUse> clip;
  };

  /** What the owner published: read on any thread, never waiting on the OS or on the owner's step. */
  struct Published {
    /** Bumped at each publish. */
    uint64_t version = 0;
    /** The claims served, in the order they came. */
    std::vector<ClaimRecord> claims;
    /** The OS holds the session (AudioSession::IsInterrupted) at the last publish. */
    bool interrupted = false;
    /** Where the live session is heard (AudioSession::CurrentOutput's meaning). */
    AudioSession::AudioOutput output = AudioSession::AudioOutput::Unknown;
    /** The live session's speaker choice. */
    bool speaker_on = false;
    /** The device has an earpiece to toggle away from. */
    bool supports_speaker_toggle = false;
    /** The route as the session's log line words it (AudioSession::RouteStateForLog's). */
    std::string route_for_log;

    /** The holders of the live session (Call and Ringback claims), in order (AudioSession::VoipHolders). */
    std::vector<std::string> VoipHolders() const;
  };

  /**
   * A claim on the session. Posted when made and returned at once; dropping it (or Release) takes the claim back, also
   * posted. Moves.
   */
  class Claim {
  public:
    Claim() = default;
    Claim(Claim&& other) noexcept;
    Claim& operator=(Claim&& other) noexcept;
    Claim(const Claim&) = delete;
    Claim& operator=(const Claim&) = delete;
    ~Claim();

    /** Takes the claim back (posted; once). */
    void Release();
    /**
     * Until the owner has run everything posted for this claim (its serving, its release). ao3's waits: the
     * AudioSession functions that took the session synchronously keep doing so. Never from the owner's thread's steps.
     */
    void WaitApplied() const;
    /** The claim's id (0: none). */
    uint64_t Id() const { return id_; }
    explicit operator bool() const { return id_ != 0; }

  private:
    friend class AudioOwner;
    Claim(uint64_t id, uint64_t posted) : id_(id), posted_(posted) {}
    uint64_t id_ = 0;
    /** The owner's sequence number of the last step posted for it. */
    uint64_t posted_ = 0;
  };

  /** The process's owner; its thread starts at the first use. */
  static AudioOwner& Instance();

  /**
   * Posts a claim of `kind` for `holder` (a Clip's use in `clip`) and returns its handle at once. The owner serves it
   * on its thread: Call and Ringback hold the live session (each applies it again; the last let go releases it), Ring
   * and Clip take it for the ring or the clip.
   */
  Claim Post(ClaimKind kind, std::string holder, std::optional<ClipUse> clip = std::nullopt);
  /** Serves the claim again (its session applied anew: a reopen, an SDL device that rewrote it); posted. */
  void Reapply(Claim& claim);

  /** The last published state. Any thread; never waits on the OS or on a step. */
  std::shared_ptr<const Published> Read() const;
  /** The holders of the live session now (Read()'s). */
  std::vector<std::string> VoipHolders() const;

  /**
   * Something the published state reads may have changed: an OS notice (a route change, an interruption, CallKit's
   * activation), or a session call made outside the owner. The owner publishes again on its thread. Any thread; never
   * waits.
   */
  void NoteChanged();
  /** The speaker choice changed (AudioSession::SetSpeakerphoneOn): published now, as it is not the OS's. */
  void NoteSpeakerChoice();

  /**
   * The live session's holds without a handle of the owner's API (AudioSession::VoipHold, ReapplyVoip, the ring and
   * clip functions): each posts the step and waits for it, as those functions did with the OS. Any thread but the
   * owner's (there they run at once).
   */
  uint64_t TakeAndWait(ClaimKind kind, std::string holder, std::optional<ClipUse> clip = std::nullopt);
  void ReleaseAndWait(uint64_t id);
  /** Each live-session claim applies again (ReapplyVoip); waits. */
  void ReapplyVoipAndWait();
  /** AudioSession::ActivateForRing / ReleaseRing and the clips', as claims: each call reaches the session as before. */
  void RingAndWait(bool on);
  void ClipAndWait(std::optional<ClipUse> use);

  /** The session's platform changed (tests: SetAudioSessionPlatformForTest): everything queued runs, then a publish. */
  void PlatformChanged();
  /** Nothing queued or running on the owner's thread (tests: an emulated phone settles). */
  bool Idle() const;
  /** True on the owner's thread. */
  bool OnOwnerThread() const;

  AudioOwner(const AudioOwner&) = delete;
  AudioOwner& operator=(const AudioOwner&) = delete;

private:
  AudioOwner();
  ~AudioOwner() = default;

  struct Queue;

  /** Posts `fn` to the owner's thread; returns its sequence number. */
  uint64_t Enqueue(std::function<void()> fn);
  /** Until step `seq` has run. */
  void WaitFor(uint64_t seq) const;
  /** Runs `fn` on the owner's thread and waits (at once when already there). */
  void RunAndWait(std::function<void()> fn);

  /** On the owner's thread: serve, release or re-serve a claim through today's session paths. */
  void ServeLocked(const ClaimRecord& claim);
  void ReleaseLocked(uint64_t id);
  /** On the owner's thread: read what is published from the platform and publish it. */
  void Publish();
  /** Stores `next` with the speaker choice read now (under snapshot_mu_). */
  void StorePublished(Published next);

  std::unique_ptr<Queue> queue_;
  /** The owner's thread's state: touched only there. */
  std::vector<ClaimRecord> claims_;
  /** Claim ids: assigned on the posting thread. */
  std::atomic<uint64_t> next_claim_id_{0};
  /** The published state; its lock is held only to swap or copy the pointer. */
  mutable std::mutex snapshot_mu_;
  std::shared_ptr<const Published> snapshot_;
  /** A publish is queued and not run yet (NoteChanged posts at most one). */
  std::atomic<bool> publish_queued_{false};
  /** The ring's and the clip's claims of the AudioSession functions (owner's thread only). */
  uint64_t ring_claim_ = 0;
  uint64_t clip_claim_ = 0;
};

} // namespace pp::media

#pragma once

#include "live/types/MediaRelayStream.h"
#include "live/LiveHearing.h"
#include "live/LiveIds.h"
#include "live/LiveRole.h"

#include <cstddef>
#include <cstdint>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

/**
 * A participant's sender state as the product's wire says it (calls: its roster, V060): live carries it and never
 * derives it (DESIGN open question 8).
 */
struct LiveSenderState {
  bool muted = false;
  bool camera = false;
  /** The OS took their audio (a phone call, another app's call): back when it ends. */
  bool on_hold = false;
  /** Their camera is off because their app went to the background. */
  bool camera_paused = false;

  bool operator==(const LiveSenderState&) const = default;
};

/** One participant as the UI reads it (inside its product's snapshot; LS007 6: snapshots, never the objects). */
struct LiveParticipantView {
  LiveParticipantId id;
  LiveRole role = LiveRole::PublisherAndSubscriber;
  /** The stream they publish on (computed once; the UI never hashes it). */
  uint32_t stream_id = 0;
  LiveSenderState sender;
  /** Deprecated: `hearing != LiveHearing::Heard` (V067: nothing has come from them for the quiet window). */
  bool quiet = false;
  /**
   * What this device hears of them (MC004 4): heard, reconnecting (nothing for the quiet window), or can't hear
   * (nothing for the gone window; calls keeps them in a group call unless this device is the key's coordinator).
   */
  LiveHearing hearing = LiveHearing::Heard;
  /**
   * The wish's choice (LiveSession::SetVideoWish), not the decoder: false when the wish leaves them out (or they send no
   * video), so their video is neither received nor decoded. With no wish it is true for everyone: none is left out, and
   * the engine decodes the first to send (kDefaultRemoteVideoDecoders), so a later sender can be true here and still
   * have no decoder. Whether their video is decoded now is the media view's (IMediaView::HasRemoteVideoForStream).
   */
  bool video_taken = true;

  bool operator==(const LiveParticipantView&) const = default;
};

/**
 * Whose video a session takes (LiveSession::SetVideoWish): `order`, most wanted first (pinned, the active speaker, …),
 * and how many. The first `count` of them that send video (their camera on, not paused) are taken, at most the engine's
 * ceiling (IMediaSessionEngine::RemoteVideoCeiling).
 */
struct LiveVideoWish {
  std::vector<LiveParticipantId> order;
  std::size_t count = 0;

  bool operator==(const LiveVideoWish&) const = default;
};

/**
 * A session as the UI reads it (LS007 4, 6): the session and each participant in it, built whole on the owner and read
 * through the product's snapshot (calls: `CallUiState`), never the objects.
 */
struct LiveSessionView {
  LiveSessionId id;
  /** This device's own publisher stream (0: the product has not said who this device is). */
  uint32_t local_stream_id = 0;
  /** Each participant in the session, by id. */
  std::vector<LiveParticipantView> participants;

  /**
   * The stream `who` publishes on: their participant's, else live's rule for an id (someone the session has not been
   * told of yet, or this device) — the UI asks here and never hashes an identity itself.
   */
  uint32_t StreamIdOf(const LiveParticipantId& who) const {
    const LiveParticipantView* person = Find(who);
    return person ? person->stream_id : PublisherStreamIdForIdentity(who);
  }
  const LiveParticipantView* Find(const LiveParticipantId& who) const {
    for (const LiveParticipantView& participant : participants) {
      if (participant.id == who) {
        return &participant;
      }
    }
    return nullptr;
  }
  bool operator==(const LiveSessionView&) const = default;
};

} // namespace pp::live

#pragma once

#include "core/crypto/CryptoTypes.h"

#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <set>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

/**
 * The media keys of one hop attach (V003: the key rotates on every leave; V068: when the switch happens). A frame
 * names no epoch — it is bound into the AAD — so a frame opens under each key held in turn. Thread-safe: frames seal
 * and open on the mesh's threads; a new epoch is installed from the calls owner.
 *
 * Sealing: a key taken from a peer seals at once. The rotation's minter keeps sealing with the old epoch until each
 * remaining participant has been seen sealing with the new one (a frame of theirs opened under it: they hold it), or
 * kSealHoldMaxMs passed — so nobody waits on a key still on its way to them.
 * Opening: every epoch from the one sealed with on; an older one for kPreviousEpochGraceMs after it stopped sealing
 * (the others switch on their own receipt of the key).
 */
class LiveKeyRing {
public:
  struct Key {
    uint32_t epoch = 0;
    ByteVector key;
    /** Which key of this ring it is, in the order they were installed (from 1): two may carry one epoch. */
    uint64_t id = 0;
  };
  /** How long an epoch this ring no longer seals with still opens frames (the others switch when the key reaches them). */
  static constexpr int64_t kPreviousEpochGraceMs = 3000;
  /** The longest the minter of a rotation keeps sealing with the old epoch while the others take the new key in. */
  static constexpr int64_t kSealHoldMaxMs = 3000;

  /**
   * `key` becomes the newest, whatever `epoch` it carries: which key is the session's is the product's word. A key
   * this ring holds already changes nothing. `hold_for`: the streams of the others who must be seen sealing with it
   * before this ring does (this device minted it); empty: it seals at once.
   */
  void Install(uint32_t epoch, ByteVector key, int64_t now_ms, const std::vector<uint32_t>& hold_for = {});

  /** The key to seal with now (empty key: none yet). */
  Key Current(int64_t now_ms);

  /** Keys to open a frame with, in order: the newest first. */
  std::vector<Key> ForOpen(int64_t now_ms) const;

  /** A frame of `stream_id` opened under the key `key_id` (Key::id): its sender holds that key. */
  void NoteOpened(uint32_t stream_id, uint64_t key_id, int64_t now_ms);

private:
  static constexpr int64_t kOpen = std::numeric_limits<int64_t>::max();
  /** Epochs kept at once (the one sealed with, those newer, and the ones in their grace). */
  static constexpr size_t kKeysKept = 4;
  struct Held {
    Key key;
    /** Until when it opens frames: kOpen while it is sealed with or newer. */
    int64_t open_until_ms = kOpen;
  };
  struct Hold {
    uint64_t key_id = 0;
    int64_t until_ms = 0;
    std::set<uint32_t> waiting;
  };
  /** Requires `mutex_`. Seal with the key `key_id` from now; the older ones open for their grace. */
  void SealWith(uint64_t key_id, int64_t now_ms);
  /** Requires `mutex_`. Drop the keys past their grace. */
  void Prune(int64_t now_ms);
  /** Requires `mutex_`. The hold ends when everyone waited on holds the key, or at its bound. */
  void MaybeEndHold(int64_t now_ms);

  mutable std::mutex mutex_;
  /** As installed: the newest last. */
  std::vector<Held> keys_;
  uint64_t last_id_ = 0;
  uint64_t sealing_id_ = 0;
  std::optional<Hold> hold_;
};

} // namespace pp::live

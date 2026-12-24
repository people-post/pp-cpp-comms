#pragma once

#include "calls/CallTypes.h"
#include "core/crypto/CryptoTypes.h"
#include "crypto/Sha256.h"

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {

/** A key a member sent for the call. */
struct CallKeyOffer {
  std::string sender;
  uint32_t epoch = 0;
  std::string key_id;
  ByteVector key;
};

/** A key and the roster its sender sent with it (one epoch): what a device takes, or not, as one. */
struct CallKeyPair {
  CallKeyOffer offer;
  CallRosterDetail roster;
};

/**
 * Whose key is one call's (MC008), as one device sees it: the key held, who gave it, and what is still owed. A key
 * comes with its sender's roster, and the lowest identity joined has the word; the epoch's number alone decides
 * nothing. Values and rules only, no store and no clock of its own: the session workflow keeps one per call, tells it
 * what happened and carries out what it answers. It outlives this device's part in the call: a device that comes back in
 * still knows the keys it held. It keeps their digests, not the keys. Calls owner.
 */
class CallKeyAuthority {
public:
  /** A key and a roster wait this long for each other. */
  static constexpr int64_t kPairWaitMs = 15'000;
  /** A key's epoch is at most this far above the held one's. */
  static constexpr uint32_t kMaxEpochAhead = 1024;
  /** An invite's key is at most at this epoch: the ones after it have room. */
  static constexpr uint32_t kMaxInviteEpoch = 1u << 31;
  /** A rotation that is due and has not come in this long: the next in line takes the key's coordinator as gone. */
  static constexpr int64_t kTakeoverMs = 45'000;
  /** ... and in this long: a device that is not next leaves, and asks back in. */
  static constexpr int64_t kGiveUpMs = 90'000;

  enum class Verdict {
    /** The call's key now: Hold it. */
    Take,
    /** The held key again: who gave it may be a lower identity now. */
    Same,
    Refuse,
  };

  // --- The key held ----------------------------------------------------------------------------
  /**
   * `key` is the call's from now: minted here, an invite's, or a pair taken. `issuer` gave it; `without`: who was known
   * not to be joined when it was made (they never had it from a member).
   */
  void Hold(uint32_t epoch, const ByteVector& key, const std::string& issuer, std::set<std::string> without = {});
  bool Holds() const { return held_.key.has_value(); }
  uint32_t Epoch() const { return held_.epoch; }
  const std::string& Issuer() const { return held_.issuer; }
  /**
   * This device's part in the call ends, or begins again on an invite's key: nothing is held, waited for or due. The
   * keys it held stay known as held before, the last one too; only an invite brings one of them again (Hold).
   */
  void EndStay();

  // --- A key and its roster --------------------------------------------------------------------
  void KeepKey(CallKeyOffer offer, int64_t now_ms);
  void KeepRoster(const std::string& sender, const CallRosterDetail& roster, int64_t now_ms);
  /** `sender`'s key with its roster, once both are here. */
  std::optional<CallKeyPair> PairFrom(const std::string& sender, int64_t now_ms) const;
  void DropPair(const std::string& sender);
  /** Never held before, nor held now. */
  bool IsNew(const ByteVector& key) const;
  /**
   * Whether `offer` becomes the call's key, `joined` being everyone joined here (this device too), its sender's roster
   * applied. The lowest identity's does when it is newer, or at any epoch when the held one's issuer is no longer
   * joined or is a higher identity. Anyone else's only when they gave the held key and this one is newer.
   */
  Verdict Judge(const CallKeyOffer& offer, const std::vector<std::string>& joined) const;
  /** The held key came from `sender` too (Verdict::Same). */
  void NoteSame(const std::string& sender, const std::vector<std::string>& joined);

  // --- A rotation that is due -------------------------------------------------------------------
  /** `who` left or was taken out (empty: a device of someone who stays): the key has to move on without them. */
  void NoteDeparted(const std::string& who, int64_t now_ms);
  void NoteJoined(const std::string& who);
  /** This device slept: what is due counts from now (its key may be waiting in the inbox). */
  void RestartDue(int64_t now_ms);
  /** Since when a rotation is due; none: nothing is. */
  std::optional<int64_t> DueSince() const;

  // --- Rows another's roster marked gone --------------------------------------------------------
  void NoteMarkedGone(const std::string& who, const std::string& by) { marked_by_[who].insert(by); }
  /** `who`'s own leave, or a removal: no longer another's word. */
  void NoteOwnWord(const std::string& who) { marked_by_.erase(who); }
  /** `by` was taken out: those it had marked gone, who are to return. */
  std::vector<std::string> MarkedBy(const std::string& by);

private:
  using KeyDigest = pp::crypto::Sha256::Digest;
  static KeyDigest DigestOf(const ByteVector& key);

  struct Held {
    uint32_t epoch = 0;
    std::optional<KeyDigest> key;
    std::string issuer;
    std::set<std::string> without;
  };
  struct Waiting {
    std::optional<CallKeyOffer> offer;
    int64_t offer_at_ms = 0;
    std::optional<CallRosterDetail> roster;
    int64_t roster_at_ms = 0;
  };

  Held held_;
  /** The keys held before: never taken again. */
  std::set<KeyDigest> retired_;
  std::map<std::string, Waiting> waiting_;
  std::map<std::string, int64_t> due_;
  std::map<std::string, std::set<std::string>> marked_by_;
};

} // namespace pp::calls

#pragma once

#include "common/Error.h"
#include "common/Module.h"
#include "calls/types/ICallMediaKeyStore.h"
#include "calls/ICallSessionReader.h"
#include "calls/CallTypes.h"
#include "core/crypto/CryptoTypes.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include "calls/types/Names.h"

namespace pp::calls {

/** A call media key's size (ICallMediaKeyStore::GenerateEpochKey). */
inline constexpr size_t kCallMediaKeyBytes = 32;

/** Why the call's key goes to someone: what the key gate (CallMediaKeyExchange::SetKeyGate) weighs. */
enum class KeyHandout : uint8_t {
  /** A CallMediaKey (the answer to their accept, a rotation, a resend): by the row this device holds of them. */
  ToTheirRow,
  /** Our invite of them, from someone allowed to add them: an invite afresh, which takes a removed guest back. */
  InFreshInvite,
  /** Our invite answering their ask to join: as their row stands (who was removed stays out). */
  InJoinAnswer,
};

/**
 * A call's media epoch keys between the peers: mint (a new call, a rotation), put into an invite, send as CallMediaKey
 * (on accept, after a rotation), and take a peer's key in (invite or CallMediaKey) — stored. The invite always carries
 * its key (LS009 change 2). The key rides the control-lane message itself (each copy sealed for one device of the
 * peer's). The call session workflow decides when, and records the epoch on the call's row (the rows' one writer,
 * V055); this does the key work. Calls owner.
 */
class CallMediaKeyExchange : public Module {
public:
  /** What it needs from the control lane: a CallMediaKey send, with the call's removed set (MC007). */
  struct Transport {
    std::function<Roe<void>(const std::string& call_id, const std::string& peer_identity, uint32_t media_epoch,
                            const std::string& media_key_id, const ByteVector& key, const CallRemovals& removals)>
        send_media_key;
  };
  /** One epoch key of a call. */
  struct EpochKey {
    uint32_t epoch = 0;
    std::string key_id;
    ByteVector key;
  };
  /** A peer's key taken in: for the session workflow to move the call to (StepFor). */
  struct TakenKey {
    std::string call_id;
    uint32_t epoch = 0;
    std::string key_id;
  };
  /** What a key at an epoch does to a call on another: epochs only move forward. */
  enum class EpochStep {
    /** An older epoch (late or replayed): not the key now. */
    Ignore,
    /** The current epoch's key again (a resend): install it again — how a member that missed it catches up. */
    Reinstall,
    /** A newer epoch: the call moves to it. */
    Advance,
  };
  static EpochStep StepFor(uint32_t current_epoch, uint32_t key_epoch);

  CallMediaKeyExchange(const ICallSessionReader& sessions, ICallMediaKeyStore& keys, Transport transport);

  /** Whether `identity` may be handed `call_id`'s key, and why it would be. */
  using KeyGate = std::function<bool(const std::string& call_id, const std::string& identity, KeyHandout why)>;
  /**
   * The one gate every handing out of a call's key passes (Send, SendCurrent, ForInvite): none set, none goes. The
   * session workflow sets it (MayHoldCallKey).
   */
  void SetKeyGate(KeyGate gate);

  /** MC007: the call's removed set, which every CallMediaKey carries. */
  using RemovalsSource = std::function<CallRemovals(const std::string& call_id)>;
  /** Where Send takes the set from (the session workflow); none set: none carried. */
  void SetRemovalsSource(RemovalsSource source);

  /** A new key for `call_id` at `epoch`, stored. The caller records epoch / key id on the session. */
  Roe<EpochKey> Mint(const std::string& call_id, uint32_t epoch);
  /** The next epoch's key (the session's epoch + 1), stored; the caller records it on the session. */
  Roe<EpochKey> Rotate(const std::string& call_id);
  /** The call's current key (per its session), for this device's own use. */
  Roe<EpochKey> Current(const std::string& call_id) const;
  /** The call's current key for an invite to `invitee` (`why`: InFreshInvite or InJoinAnswer), once the gate lets it. */
  Roe<EpochKey> ForInvite(const std::string& call_id, const std::string& invitee, KeyHandout why) const;

  /** Send `key` to `peer_identity` as CallMediaKey, once the gate lets it. */
  Roe<void> Send(const std::string& call_id, const std::string& peer_identity, const EpochKey& key);
  /** Send the call's current key to `peer_identity`. */
  Roe<void> SendCurrent(const std::string& call_id, const std::string& peer_identity);

  /**
   * Take the key `sender_identity` sent us (`what`: where it came, for the log): the key itself, in the message.
   * Stored: key ready runs, and true. None, or one of the wrong size (logged): not taken.
   */
  bool TakeKey(const std::string& call_id, uint32_t epoch, const std::string& key_id, const std::string& media_key_b64,
               const std::string& sender_identity, const char* what);

  /** An inbound CallMediaKey: its key, once taken (nothing when it cannot be opened yet). */
  Roe<std::optional<TakenKey>> HandleInbound(const std::string& detail_json, const std::string& sender_identity);

private:
  /** The key a message carries; none when it carries none, or one of the wrong size (logged). */
  std::optional<ByteVector> OpenKey(const std::string& media_key_b64, const std::string& sender_identity,
                                    const char* what) const;

  /** The gate's answer, logged when no (`what`: where the key would have gone). */
  bool Gate(const std::string& call_id, const std::string& identity, KeyHandout why, const char* what) const;

  const ICallSessionReader& sessions_;
  ICallMediaKeyStore& keys_;
  Transport transport_;
  KeyGate gate_;
  RemovalsSource removals_;
};

} // namespace pp::calls

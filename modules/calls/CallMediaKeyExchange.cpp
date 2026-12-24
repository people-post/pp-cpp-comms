#include "calls/CallMediaKeyExchange.h"

#include "calls/CallControlCodec.h"
#include "core/crypto/CryptoUtil.h"

#include <utility>
#include "calls/types/Names.h"
#include "common/LogText.h"

namespace pp::calls {

CallMediaKeyExchange::CallMediaKeyExchange(const ICallSessionReader& sessions, ICallMediaKeyStore& keys,
                                           Transport transport)
    : sessions_(sessions), keys_(keys), transport_(std::move(transport)) {
  redirectLogger("CallMediaKeyExchange");
}

void CallMediaKeyExchange::SetKeyGate(KeyGate gate) {
  gate_ = std::move(gate);
}

void CallMediaKeyExchange::SetRemovalsSource(RemovalsSource source) {
  removals_ = std::move(source);
}

bool CallMediaKeyExchange::Gate(const std::string& call_id, const std::string& identity, const KeyHandout why,
                                const char* what) const {
  if (gate_ && gate_(call_id, identity, why)) {
    return true;
  }
  log().info << what << " refused: not someone who may hold the call's key call_id=" << pp::logging::LogId(call_id)
             << " peer=" << pp::logging::LogId(identity);
  return false;
}

Roe<CallMediaKeyExchange::EpochKey> CallMediaKeyExchange::Mint(const std::string& call_id, const uint32_t epoch) {
  auto key = keys_.GenerateEpochKey();
  if (!key) {
    return key.error();
  }
  auto key_id = keys_.PutEpochKey(call_id, epoch, *key);
  if (!key_id) {
    return key_id.error();
  }
  return EpochKey{epoch, std::move(*key_id), std::move(*key)};
}

Roe<CallMediaKeyExchange::EpochKey> CallMediaKeyExchange::Rotate(const std::string& call_id) {
  auto session = sessions_.LoadSession(call_id);
  if (!session || !session->has_value()) {
    return Error("Call session not found");
  }
  return Mint(call_id, (*session)->media_epoch + 1);
}

Roe<CallMediaKeyExchange::EpochKey> CallMediaKeyExchange::Current(const std::string& call_id) const {
  auto session = sessions_.LoadSession(call_id);
  if (!session || !session->has_value()) {
    return Error("Call session not found");
  }
  const uint32_t epoch = (*session)->media_epoch;
  auto key = keys_.LoadEpochKey(call_id, epoch);
  if (!key) {
    return key.error();
  }
  if (!key->has_value()) {
    return Error("Call media key missing locally epoch=" + std::to_string(epoch));
  }
  return EpochKey{epoch, (*session)->media_key_id, std::move(**key)};
}

Roe<CallMediaKeyExchange::EpochKey> CallMediaKeyExchange::ForInvite(const std::string& call_id,
                                                                    const std::string& invitee,
                                                                    const KeyHandout why) const {
  if (!Gate(call_id, invitee, why, "The call's key in an invite")) {
    return Error("They may not hold this call's key");
  }
  return Current(call_id);
}

Roe<void> CallMediaKeyExchange::Send(const std::string& call_id, const std::string& peer_identity,
                                     const EpochKey& key) {
  if (!Gate(call_id, peer_identity, KeyHandout::ToTheirRow, "CallMediaKey")) {
    return Error("They may not hold this call's key");
  }
  const CallRemovals removals = removals_ ? removals_(call_id) : CallRemovals{};
  if (auto sent = transport_.send_media_key(call_id, peer_identity, key.epoch, key.key_id, key.key, removals); !sent) {
    log().warning << "CallMediaKey send failed call_id=" << pp::logging::LogId(call_id)
                  << " peer=" << pp::logging::LogId(peer_identity) << " err=" << sent.error().message;
    return sent.error();
  }
  log().info << "CallMediaKey sent call_id=" << pp::logging::LogId(call_id)
             << " peer=" << pp::logging::LogId(peer_identity) << " epoch=" << key.epoch
             << " removals=" << removals.size();
  return {};
}

Roe<void> CallMediaKeyExchange::SendCurrent(const std::string& call_id, const std::string& peer_identity) {
  auto key = Current(call_id);
  if (!key) {
    log().warning << "CallMediaKey not sent call_id=" << pp::logging::LogId(call_id)
                  << " peer=" << pp::logging::LogId(peer_identity) << " err=" << key.error().message;
    return key.error();
  }
  return Send(call_id, peer_identity, *key);
}

std::optional<ByteVector> CallMediaKeyExchange::OpenKey(const std::string& media_key_b64,
                                                        const std::string& sender_identity, const char* what) const {
  if (media_key_b64.empty()) {
    return std::nullopt; // an invite whose key goes separately (CallMediaKey)
  }
  // The lane copy that carried it was sealed for this device.
  auto key = Base64Decode(media_key_b64);
  if (key && key->size() == kCallMediaKeyBytes) {
    return std::move(*key);
  }
  log().warning << what << " media key malformed from=" << pp::logging::LogId(sender_identity);
  return std::nullopt;
}

bool CallMediaKeyExchange::TakeKey(const std::string& call_id, const uint32_t epoch, const std::string& key_id,
                                   const std::string& media_key_b64, const std::string& sender_identity,
                                   const char* what) {
  auto key = OpenKey(media_key_b64, sender_identity, what);
  if (!key) {
    return false;
  }
  if (auto put = keys_.PutEpochKey(call_id, epoch, *key); !put) {
    log().warning << what << " media key store failed: " << put.error().message;
    return false;
  }
  log().info << what << " media key stored call_id=" << pp::logging::LogId(call_id) << " epoch=" << epoch
             << " key_id=" << key_id;
  return true;
}

std::optional<CallKeyOffer> CallMediaKeyExchange::ReadKey(const CallMediaKeyDetail& key,
                                                          const std::string& sender_identity) const {
  log().info << "Inbound CallMediaKey call_id=" << pp::logging::LogId(key.call_id) << " epoch=" << key.media_epoch
             << " from=" << pp::logging::LogId(sender_identity);
  auto bytes = OpenKey(key.media_key_b64, sender_identity, "CallMediaKey");
  if (!bytes) {
    return std::nullopt;
  }
  return CallKeyOffer{sender_identity, key.media_epoch, key.media_key_id, std::move(*bytes)};
}

bool CallMediaKeyExchange::Stored(const std::string& call_id, const CallKeyOffer& offer) const {
  auto key = keys_.LoadEpochKey(call_id, offer.epoch);
  return key && key->has_value() && **key == offer.key;
}

Roe<void> CallMediaKeyExchange::Store(const std::string& call_id, const CallKeyOffer& offer) {
  if (auto put = keys_.PutEpochKey(call_id, offer.epoch, offer.key); !put) {
    return put.error();
  }
  return {};
}

} // namespace pp::calls

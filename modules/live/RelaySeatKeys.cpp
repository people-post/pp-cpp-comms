#include "live/RelaySeatKeys.h"

#include "crypto/Hkdf.h"

#include <limits>
#include <optional>
#include <utility>
#include <vector>

namespace pp::live {
namespace {

constexpr std::string_view kSecretSalt = "pp-live relay seat secret v1";
constexpr std::string_view kNameSalt = "pp-mesh media-relay name v2";
constexpr std::string_view kKeySalt = "pp-mesh media-relay key v2";

std::span<const uint8_t> Bytes(const std::string_view text) {
  return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}

/** lp(peer), with room for a name after it; none for a PeerId that is empty or longer than a u16 says. */
std::optional<std::vector<uint8_t>> LengthPrefixed(const std::string_view peer) {
  if (peer.empty() || peer.size() > std::numeric_limits<uint16_t>::max()) {
    return std::nullopt;
  }
  std::vector<uint8_t> out;
  out.reserve(2 + peer.size() + kRelaySeatNameBytes);
  out.push_back(static_cast<uint8_t>(peer.size() >> 8));
  out.push_back(static_cast<uint8_t>(peer.size() & 0xff));
  out.insert(out.end(), peer.begin(), peer.end());
  return out;
}

} // namespace

Roe<RelayEpochSecret> RelayEpochSecretOf(const std::span<const uint8_t> media_key, const std::string_view label) {
  if (media_key.size() != kRelaySeatSecretBytes || label.empty()) {
    return Error("relay seat: a media key is not 32 bytes, or its label is empty");
  }
  auto secret = RelayEpochSecret::Filled(
      [&](const std::span<uint8_t> out) { return crypto::HkdfSha256(Bytes(kSecretSalt), media_key, Bytes(label), out); });
  if (!secret) {
    return Error("relay seat: the epoch secret was not derived");
  }
  return std::move(*secret);
}

Roe<RelaySeatName> RelaySeatNameAt(const std::string_view session_id, const std::string_view peer) {
  const auto info = LengthPrefixed(peer);
  if (session_id.empty() || !info) {
    return Error("relay seat: a session id or a relay's PeerId is empty or too long");
  }
  RelaySeatName name{};
  if (!crypto::HkdfSha256(Bytes(kNameSalt), Bytes(session_id), *info, name)) {
    return Error("relay seat: the name was not derived");
  }
  return name;
}

Roe<RelaySeatKey> RelaySeatKeyAt(const RelayEpochSecret& epoch_secret, const std::string_view peer,
                                 const RelaySeatName& name) {
  auto info = LengthPrefixed(peer);
  if (!epoch_secret.IsSet() || !info) {
    return Error("relay seat: no epoch secret, or a relay's PeerId is empty or too long");
  }
  info->insert(info->end(), name.begin(), name.end());
  auto key = RelaySeatKey::Filled([&](const std::span<uint8_t> out) {
    return crypto::HkdfSha256(Bytes(kKeySalt), epoch_secret.View(), *info, out);
  });
  if (!key) {
    return Error("relay seat: the seat key was not derived");
  }
  return std::move(*key);
}

} // namespace pp::live

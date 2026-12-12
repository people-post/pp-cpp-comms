#include "live/LiveSignalCodec.h"

#include "crypto/MlDsa.h"

#include <cstddef>
#include <string>
#include <type_traits>
#include <utility>

namespace pp::live {

static_assert(kLiveIdentityKeyBytes == pp::crypto::kMlDsa65PublicKeyBytes);

namespace {

void PutU8(std::vector<uint8_t>& out, const uint8_t v) {
  out.push_back(v);
}

void PutU16(std::vector<uint8_t>& out, const uint16_t v) {
  out.push_back(static_cast<uint8_t>(v & 0xFF));
  out.push_back(static_cast<uint8_t>(v >> 8));
}

void PutU32(std::vector<uint8_t>& out, const uint32_t v) {
  for (int shift = 0; shift < 32; shift += 8) {
    out.push_back(static_cast<uint8_t>((v >> shift) & 0xFF));
  }
}

/** A u8 length and the bytes; false when it does not fit one. */
bool PutStr8(std::vector<uint8_t>& out, const std::string& s) {
  if (s.size() > 0xFF) {
    return false;
  }
  PutU8(out, static_cast<uint8_t>(s.size()));
  out.insert(out.end(), s.begin(), s.end());
  return true;
}

class Reader {
public:
  explicit Reader(const std::span<const uint8_t> bytes) : bytes_(bytes) {}
  bool U8(uint8_t& v) {
    if (pos_ + 1 > bytes_.size()) {
      return false;
    }
    v = bytes_[pos_++];
    return true;
  }
  bool U16(uint16_t& v) {
    if (pos_ + 2 > bytes_.size()) {
      return false;
    }
    v = static_cast<uint16_t>(bytes_[pos_] | (bytes_[pos_ + 1] << 8));
    pos_ += 2;
    return true;
  }
  bool U32(uint32_t& v) {
    if (pos_ + 4 > bytes_.size()) {
      return false;
    }
    v = 0;
    for (int i = 0; i < 4; ++i) {
      v |= static_cast<uint32_t>(bytes_[pos_ + i]) << (8 * i);
    }
    pos_ += 4;
    return true;
  }
  bool Str8(std::string& s) {
    uint8_t n = 0;
    if (!U8(n) || pos_ + n > bytes_.size()) {
      return false;
    }
    s.assign(reinterpret_cast<const char*>(bytes_.data() + pos_), n);
    pos_ += n;
    return true;
  }
  /** A u16 length and the bytes. */
  bool Bytes16(ByteVector& b) {
    uint16_t n = 0;
    if (!U16(n) || pos_ + n > bytes_.size()) {
      return false;
    }
    b.assign(bytes_.begin() + static_cast<std::ptrdiff_t>(pos_),
             bytes_.begin() + static_cast<std::ptrdiff_t>(pos_ + n));
    pos_ += n;
    return true;
  }
  size_t Pos() const { return pos_; }
  size_t Left() const { return bytes_.size() - pos_; }

private:
  std::span<const uint8_t> bytes_;
  size_t pos_ = 0;
};

Roe<std::vector<uint8_t>> EncodeSignalBody(const LiveSignal& signal) {
  std::vector<uint8_t> body;
  bool ok = true;
  std::visit(
      [&](const auto& s) {
        using S = std::decay_t<decltype(s)>;
        if constexpr (std::is_same_v<S, LiveSeatNotice>) {
          ok = s.relay_addr.size() <= kLiveSignalAddrMax && PutStr8(body, s.relay_peer_id) &&
               PutStr8(body, s.relay_addr);
          PutU32(body, s.stream_id);
        } else if constexpr (std::is_same_v<S, LiveSeatTrouble>) {
          if (s.reachable.size() > kLiveSignalAddrsMax) {
            ok = false;
            return;
          }
          ok = PutStr8(body, s.relay_peer_id) && PutStr8(body, s.error.substr(0, kLiveSignalErrorMax));
          PutU8(body, static_cast<uint8_t>(s.reachable.size()));
          for (const std::string& addr : s.reachable) {
            ok = ok && addr.size() <= kLiveSignalAddrMax && PutStr8(body, addr);
          }
          ok = ok && PutStr8(body, s.report_id);
        } else if constexpr (std::is_same_v<S, LiveSeatRefused>) {
          ok = PutStr8(body, s.who);
          PutU8(body, static_cast<uint8_t>(s.reason));
          ok = ok && PutStr8(body, s.in_reply_to);
        } else if constexpr (std::is_same_v<S, LiveKeyframeWanted>) {
          PutU32(body, s.stream_id);
        } else if constexpr (std::is_same_v<S, LiveCaps>) {
          PutU8(body, s.hosts_relay ? 1 : 0);
          PutU8(body, static_cast<uint8_t>(s.mobility));
        } else {
          ok = false; // not in band
        }
      },
      signal);
  if (!ok) {
    return Error(std::string("live signal: ") + LiveSignalName(signal) + " does not travel in band as given");
  }
  return body;
}

Roe<std::vector<uint8_t>> EncodeBody(const LiveInBandBody& in) {
  Roe<std::vector<uint8_t>> body = std::vector<uint8_t>{};
  if (const auto* signal = std::get_if<LiveSignal>(&in)) {
    body = EncodeSignalBody(*signal);
  } else if (const auto* ask = std::get_if<LiveJoinAsk>(&in)) {
    if (ask->note.size() > kLiveJoinNoteMax) {
      return Error("live signal: a join ask's note over " + std::to_string(kLiveJoinNoteMax) + " bytes");
    }
    PutU16(*body, static_cast<uint16_t>(ask->note.size()));
    body->insert(body->end(), ask->note.begin(), ask->note.end());
  } else if (const auto* refused = std::get_if<LiveJoinRefused>(&in)) {
    (void)PutStr8(*body, refused->reason.substr(0, kLiveSignalErrorMax));
  }
  if (!body) {
    return body.error();
  }
  if (body->size() > kLiveSignalBodyMax) {
    return Error(std::string("live signal: ") + LiveInBandBodyName(in) + " is over the in-band body limit");
  }
  return body;
}

Roe<LiveInBandBody> DecodeBody(const LiveSignalKind kind, const std::span<const uint8_t> body) {
  Reader r(body);
  bool ok = false;
  LiveInBandBody signal;
  switch (kind) {
    case LiveSignalKind::SeatNotice: {
      LiveSeatNotice s;
      ok = r.Str8(s.relay_peer_id) && r.Str8(s.relay_addr) && r.U32(s.stream_id);
      signal = s;
      break;
    }
    case LiveSignalKind::SeatTrouble: {
      LiveSeatTrouble s;
      uint8_t n = 0;
      ok = r.Str8(s.relay_peer_id) && r.Str8(s.error) && r.U8(n) && n <= kLiveSignalAddrsMax;
      for (uint8_t i = 0; ok && i < n; ++i) {
        std::string addr;
        ok = r.Str8(addr);
        s.reachable.push_back(std::move(addr));
      }
      ok = ok && r.Str8(s.report_id);
      signal = s;
      break;
    }
    case LiveSignalKind::SeatRefused: {
      LiveSeatRefused s;
      uint8_t reason = 0;
      ok = r.Str8(s.who) && r.U8(reason) && reason == static_cast<uint8_t>(LiveSeatRefusal::NoSharedRelay) &&
           r.Str8(s.in_reply_to);
      s.reason = static_cast<LiveSeatRefusal>(reason);
      signal = s;
      break;
    }
    case LiveSignalKind::KeyframeWanted: {
      LiveKeyframeWanted s;
      ok = r.U32(s.stream_id);
      signal = s;
      break;
    }
    case LiveSignalKind::Caps: {
      LiveCaps s;
      uint8_t hosts = 0;
      uint8_t mobility = 0;
      ok = r.U8(hosts) && r.U8(mobility) && hosts <= 1 && mobility <= static_cast<uint8_t>(MobilityClass::Mobile);
      s.hosts_relay = hosts == 1;
      s.mobility = static_cast<MobilityClass>(mobility);
      signal = s;
      break;
    }
    case LiveSignalKind::JoinAsk: {
      LiveJoinAsk s;
      ok = r.Bytes16(s.note) && s.note.size() <= kLiveJoinNoteMax;
      signal = s;
      break;
    }
    case LiveSignalKind::JoinRefused: {
      LiveJoinRefused s;
      ok = r.Str8(s.reason) && s.reason.size() <= kLiveSignalErrorMax;
      signal = s;
      break;
    }
    case LiveSignalKind::IdentityKey:
      break; // unsigned, its own layout (DecodeLiveIdentityKey)
  }
  if (!ok || r.Left() != 0) {
    return Error("live signal: a malformed body");
  }
  return signal;
}

const char kSignedPrefix[] = "live-signal|";
// Signals and join messages in band are SeatNotice..JoinRefused; an identity key has its own layout.
constexpr auto kFirstSignedKind = static_cast<uint8_t>(LiveSignalKind::SeatNotice);
constexpr auto kLastSignedKind = static_cast<uint8_t>(LiveSignalKind::JoinRefused);

} // namespace

std::optional<LiveSignalKind> InBandKindOf(const LiveSignal& signal) {
  return std::visit(
      [](const auto& s) -> std::optional<LiveSignalKind> {
        using S = std::decay_t<decltype(s)>;
        if constexpr (std::is_same_v<S, LiveSeatNotice>) {
          return LiveSignalKind::SeatNotice;
        } else if constexpr (std::is_same_v<S, LiveSeatTrouble>) {
          return LiveSignalKind::SeatTrouble;
        } else if constexpr (std::is_same_v<S, LiveSeatRefused>) {
          return LiveSignalKind::SeatRefused;
        } else if constexpr (std::is_same_v<S, LiveKeyframeWanted>) {
          return LiveSignalKind::KeyframeWanted;
        } else if constexpr (std::is_same_v<S, LiveCaps>) {
          return LiveSignalKind::Caps;
        } else {
          return std::nullopt;
        }
      },
      signal);
}

std::optional<LiveSignalKind> InBandKindOf(const LiveInBandBody& body) {
  if (const auto* signal = std::get_if<LiveSignal>(&body)) {
    return InBandKindOf(*signal);
  }
  return std::holds_alternative<LiveJoinAsk>(body) ? LiveSignalKind::JoinAsk : LiveSignalKind::JoinRefused;
}

const char* LiveInBandBodyName(const LiveInBandBody& body) {
  if (const auto* signal = std::get_if<LiveSignal>(&body)) {
    return LiveSignalName(*signal);
  }
  return std::holds_alternative<LiveJoinAsk>(body) ? "join_ask" : "join_refused";
}

uint16_t LiveSignalLifetimeMs(const LiveSignalKind kind) {
  switch (kind) {
    case LiveSignalKind::SeatNotice:
    case LiveSignalKind::KeyframeWanted:
      return 3'000; // a moment's news: stale soon after
    case LiveSignalKind::SeatTrouble:
    case LiveSignalKind::SeatRefused:
    case LiveSignalKind::Caps:
    case LiveSignalKind::JoinAsk:
    case LiveSignalKind::JoinRefused:
    case LiveSignalKind::IdentityKey:
      return 15'000;
  }
  return 3'000;
}

Roe<std::vector<uint8_t>> EncodeLiveSignalUnsigned(const LiveInBandSignal& signal) {
  const std::optional<LiveSignalKind> kind = InBandKindOf(signal.body);
  if (!kind) {
    return Error(std::string("live signal: ") + LiveInBandBodyName(signal.body) + " does not travel in band");
  }
  auto body = EncodeBody(signal.body);
  if (!body) {
    return body.error();
  }
  std::vector<uint8_t> out;
  PutU8(out, static_cast<uint8_t>(*kind));
  PutU32(out, signal.number);
  if (!PutStr8(out, signal.to)) {
    return Error("live signal: an addressee id over 255 bytes");
  }
  PutU16(out, static_cast<uint16_t>(body->size()));
  out.insert(out.end(), body->begin(), body->end());
  return out;
}

std::vector<uint8_t> LiveSignalSignedBytes(const LiveSessionId& session, const std::span<const uint8_t> message) {
  std::vector<uint8_t> out(kSignedPrefix, kSignedPrefix + sizeof(kSignedPrefix) - 1);
  out.insert(out.end(), session.begin(), session.end());
  out.push_back('|');
  out.insert(out.end(), message.begin(), message.end());
  return out;
}

Roe<LiveSignalRead> DecodeLiveSignal(const std::span<const uint8_t> message) {
  if (message.size() <= kLiveSignalSignatureBytes) {
    return Error("live signal: too short");
  }
  const size_t unsigned_size = message.size() - kLiveSignalSignatureBytes;
  Reader r(message.first(unsigned_size));
  uint8_t kind = 0;
  LiveSignalRead read;
  uint16_t body_size = 0;
  if (!r.U8(kind) || kind < kFirstSignedKind || kind > kLastSignedKind || !r.U32(read.signal.number) ||
      !r.Str8(read.signal.to) || !r.U16(body_size) || body_size != r.Left()) {
    return Error("live signal: a malformed header");
  }
  auto signal = DecodeBody(static_cast<LiveSignalKind>(kind), message.subspan(r.Pos(), body_size));
  if (!signal) {
    return signal.error();
  }
  read.signal.body = std::move(*signal);
  read.unsigned_message = message.first(unsigned_size);
  read.signature = message.subspan(unsigned_size);
  return read;
}

Roe<std::vector<uint8_t>> SignLiveSignal(const LiveSessionId& session, const ByteVector& secret_key,
                                         std::vector<uint8_t> unsigned_message) {
  const std::vector<uint8_t> signed_bytes = LiveSignalSignedBytes(session, unsigned_message);
  auto signature = pp::crypto::MlDsa::Sign(secret_key, ByteVector(signed_bytes.begin(), signed_bytes.end()));
  if (!signature) {
    return signature.error();
  }
  if (signature->size() != kLiveSignalSignatureBytes) {
    return Error("live signal: an unexpected signature size");
  }
  unsigned_message.insert(unsigned_message.end(), signature->begin(), signature->end());
  return unsigned_message;
}

bool VerifyLiveSignal(const LiveSessionId& session, const ByteVector& public_key, const LiveSignalRead& read) {
  const std::vector<uint8_t> signed_bytes = LiveSignalSignedBytes(session, read.unsigned_message);
  auto ok = pp::crypto::MlDsa::Verify(public_key, ByteVector(signed_bytes.begin(), signed_bytes.end()),
                                      ByteVector(read.signature.begin(), read.signature.end()));
  return ok && *ok;
}

bool IsLiveIdentityKeyMessage(const std::span<const uint8_t> message) {
  return !message.empty() && message.front() == static_cast<uint8_t>(LiveSignalKind::IdentityKey);
}

Roe<std::vector<uint8_t>> EncodeLiveIdentityKey(const LiveIdentityKey& key) {
  if (key.public_key.size() != kLiveIdentityKeyBytes) {
    return Error("live identity key: not an ML-DSA-65 public key");
  }
  std::vector<uint8_t> out;
  PutU8(out, static_cast<uint8_t>(LiveSignalKind::IdentityKey));
  if (key.id.empty() || !PutStr8(out, key.id)) {
    return Error("live identity key: an id empty or over 255 bytes");
  }
  PutU16(out, static_cast<uint16_t>(key.public_key.size()));
  out.insert(out.end(), key.public_key.begin(), key.public_key.end());
  return out;
}

Roe<LiveIdentityKey> DecodeLiveIdentityKey(const std::span<const uint8_t> message) {
  Reader r(message);
  uint8_t kind = 0;
  LiveIdentityKey key;
  if (!r.U8(kind) || kind != static_cast<uint8_t>(LiveSignalKind::IdentityKey) || !r.Str8(key.id) || key.id.empty() ||
      !r.Bytes16(key.public_key) || key.public_key.size() != kLiveIdentityKeyBytes || r.Left() != 0) {
    return Error("live identity key: malformed");
  }
  return key;
}

} // namespace pp::live

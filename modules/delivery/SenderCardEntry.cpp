#include "delivery/SenderCardEntry.h"

#include <cstddef>
#include <limits>
#include <string>
#include <utility>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {
namespace {

constexpr size_t kValueBytes = 8;

} // namespace

Roe<pp::ExtArea> WithSenderCard(const pp::ExtArea& ext, const int64_t issued_at) {
  if (issued_at < 1) {
    return ext;
  }
  std::vector<uint8_t> value(kValueBytes);
  for (size_t i = 0; i < kValueBytes; ++i) {
    value[i] = static_cast<uint8_t>(static_cast<uint64_t>(issued_at) >> (8 * (kValueBytes - 1 - i)));
  }
  std::vector<pp::ExtArea::Entry> entries = ext.entries();
  std::erase_if(entries, [](const pp::ExtArea::Entry& entry) { return entry.type == kExtSenderCard; });
  entries.push_back({.type = kExtSenderCard, .value = std::move(value)});
  auto with = pp::ExtArea::FromEntries(std::move(entries));
  if (!with) {
    return Error("envelope extension entries: " + std::string(pp::ExtArea::ErrName(with.error().GetCode())));
  }
  return std::move(with.value());
}

std::optional<int64_t> SenderCardOf(const pp::ExtArea& ext) {
  const pp::ExtArea::Entry* entry = ext.Find(kExtSenderCard);
  if (!entry || entry->value.size() != kValueBytes) {
    return std::nullopt;
  }
  uint64_t issued_at = 0;
  for (const uint8_t byte : entry->value) {
    issued_at = issued_at << 8 | byte;
  }
  if (issued_at < 1 || issued_at > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    return std::nullopt;
  }
  return static_cast<int64_t>(issued_at);
}

std::optional<int64_t> CardNamedBy(const RelayEnvelope& envelope) {
  const std::optional<int64_t> entry = SenderCardOf(envelope.ext);
  return entry ? entry : envelope.body.e2e.sender_card_at;
}

} // namespace pp::delivery

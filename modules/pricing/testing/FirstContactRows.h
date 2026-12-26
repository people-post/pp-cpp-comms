#pragma once

#include "pricing/IInitiationBillingBook.h"

#include <cstdint>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <vector>
#include "pricing/types/Names.h"

namespace pp::pricing::testing {

/** What this device may hold of a peer it has or has not opened with, and what a first message to them then costs. */
struct FirstContactRow {
  /** What the book keeps of them; none: nothing yet. */
  std::optional<InitiationPeerBilling> kept;
  /** Their card's floor; none: no card of theirs. */
  std::optional<int64_t> card_floor;
  /** Expected: nothing is due, whatever they ask for. */
  bool open = false;
  /** Expected: what they ask for, as asked. At most 0: free. */
  int64_t asked = 0;

  std::string Text() const {
    std::ostringstream text;
    text << (kept ? "state=" + std::to_string(static_cast<int>(kept->state)) +
                        " floor=" + std::to_string(kept->floor_minor) + " offer=" + std::to_string(kept->offer_minor) +
                        " relay=" + (kept->relay_floor_minor ? std::to_string(*kept->relay_floor_minor) : "none")
                  : "nothing kept")
         << " card=" << (card_floor ? std::to_string(*card_floor) : "none");
    return text.str();
  }
};

/**
 * Every state of the pair, with every kind of price from each who may name one: a floor heard, a relay's word (which may
 * be any number) and the peer's card. The card's counts, else the relay's, else the one heard.
 */
inline std::vector<FirstContactRow> FirstContactRows() {
  constexpr int64_t kMost = std::numeric_limits<int64_t>::max();
  constexpr int64_t kLeast = std::numeric_limits<int64_t>::min();
  const std::vector<std::optional<int64_t>> said = {std::nullopt, kLeast, -5, 0, 1, 100, kMost};
  std::vector<FirstContactRow> rows;
  for (const std::optional<int64_t> card : said) {
    rows.push_back({.card_floor = card, .asked = card.value_or(0)});
    for (const InitiationBillingState state :
         {InitiationBillingState::Closed, InitiationBillingState::Offered, InitiationBillingState::Open}) {
      for (const std::optional<int64_t> relay : said) {
        for (const int64_t heard : {kLeast, int64_t{-5}, int64_t{0}, int64_t{7}, kMost}) {
          for (const int64_t offered : {int64_t{0}, int64_t{3}}) {
            rows.push_back(
                {.kept =
                     InitiationPeerBilling{
                         .state = state, .floor_minor = heard, .offer_minor = offered, .relay_floor_minor = relay},
                 .card_floor = card,
                 .open = state == InitiationBillingState::Open,
                 .asked = card ? *card : relay.value_or(heard)});
          }
        }
      }
    }
  }
  return rows;
}

} // namespace pp::pricing::testing

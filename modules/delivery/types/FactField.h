#pragma once

#include "common/Error.h"
#include "common/Value.h"

#include <cstdint>
#include <optional>
#include <string>

// A state Fact (docs/architecture/MESSAGE_CATEGORIES.md § Fact rules) names its subject and carries one field per
// author: the author's state and a version the author raises with each change. A receiver keeps, per field, the
// highest version it has seen, so copies that arrive late, twice or out of order leave the same state. Two authors
// (an invite's owner and its invitee) write two fields; neither overwrites the other's.

namespace pp::delivery {

/** One author's field of a state Fact. */
struct FactField {
  /** The author's state ("issued", "accepted", …): a word of the kind's own. */
  std::string state;
  /** Raised by the author with every change; never 0 on the wire. */
  int64_t version = 0;

  bool operator==(const FactField&) const = default;
};

/**
 * Whether `arrived` replaces `held`: nothing held, or a higher version. At the same version (two devices of one author
 * changed it at once) the greater state word wins, so every receiver settles on the same one whichever came first.
 */
bool IsNewer(const std::optional<FactField>& held, const FactField& arrived);

/** Keeps the newer of the two in `held`; whether it changed. */
bool KeepNewer(std::optional<FactField>& held, const FactField& arrived);

/** The field an author writes for its next change to `state`: one version above what it holds. */
FactField NextFactField(const std::optional<FactField>& held, std::string state);

/** {"state": …, "version": …}. */
common::Object FactFieldToJson(const FactField& field);
/** Refused: no state, or a version below 1. */
Roe<FactField> FactFieldFromJson(const common::Object& json);

} // namespace pp::delivery

#pragma once

#include "delivery/types/IPeerSessionStore.h"

#include "common/Error.h"

#include <cstdint>
#include <optional>
#include <string>
#include "delivery/types/Names.h"

namespace pp::delivery {

// What a peer session's rows mean (CR024): delivery's, over the store's Load / Save (types/IPeerSessionStore.h).

/** A fresh random master PSK. */
Roe<ByteVector> GenerateMasterPsk();
/** The master PSK of `envelope_epoch`: the current one, or a retired one; none when neither has it. */
Roe<std::optional<std::string>> ResolveMasterPskForEpoch(const IPeerSessionStore& store, const PeerSessionKey& key,
                                                         uint32_t envelope_epoch);
Roe<void> MarkPskVerified(IPeerSessionStore& store, const PeerSessionKey& key, int64_t verified_at_ms);
Roe<bool> IsPskVerified(const IPeerSessionStore& store, const PeerSessionKey& key);
Roe<PskBundleV1> ExportPskBundle(const IPeerSessionStore& store, const PeerSessionKey& key);
/** The session's key fingerprint as shown to the person, from its master PSK (none without one). */
std::optional<std::string> PskFingerprintOf(const PeerSessionRecord& record);
/** Adopts the bundle's key (unverified), merging its retired tail into the session's and keeping its KEM state. */
Roe<void> ImportPskBundle(IPeerSessionStore& store, const PeerSessionKey& key, const PskBundleV1& bundle);

} // namespace pp::delivery

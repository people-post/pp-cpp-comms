#include "delivery/types/IPeerSessionStore.h"

#include <utility>

#include "delivery/types/Names.h"

namespace pp::delivery {

std::vector<PeerSessionRecord> SessionsAChatResetKeeps(std::vector<PeerSessionRecord> sessions) {
  std::vector<PeerSessionRecord> kept;
  for (PeerSessionRecord& record : sessions) {
    if (record.key.channel == CryptoChannel::E2ePublic && record.master_psk_b64) {
      record.restart_pending = true;
      kept.push_back(std::move(record));
    }
  }
  return kept;
}

} // namespace pp::delivery

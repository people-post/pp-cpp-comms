#include "conversation/ProvedChanges.h"

#include "core/crypto/CryptoUtil.h"

#include <utility>

namespace pp::conversation {
namespace {

/** The check, as one name. The id is the hash of every byte signed; each part's length keeps the parts apart. */
std::string NameOf(const GroupChange& change, const std::string& id, const AccountCardDevice& device) {
  std::string name;
  for (const std::string* part :
       {&id, &change.signer_device, &device.peer_id, &device.signing_public_key_b64, &change.signature_b64}) {
    name += std::to_string(part->size()) + ":" + *part;
  }
  return BytesToHex(Blake2b256(ByteVector(name.begin(), name.end())));
}

} // namespace

bool ProvedChanges::Proves(const GroupChange& change, const std::string& id, const AccountCardDevice& device) {
  std::string name = NameOf(change, id, device);
  {
    std::lock_guard lock(mutex_);
    if (good_.contains(name)) {
      return true;
    }
    ++checked_;
  }
  if (!group_change::VerifyDeviceSignature(change, device)) {
    return false;
  }
  std::lock_guard lock(mutex_);
  if (good_.insert(name).second) {
    order_.push_back(std::move(name));
    if (order_.size() > kMost) {
      good_.erase(order_.front());
      order_.pop_front();
    }
  }
  return true;
}

size_t ProvedChanges::Checked() const {
  std::lock_guard lock(mutex_);
  return checked_;
}

} // namespace pp::conversation

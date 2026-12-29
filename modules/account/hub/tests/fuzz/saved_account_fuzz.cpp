// A saved account, from a file a person picks (LockerRecordFromFileJson) or a relay (LockerSnapshotFromRecord). What is
// read is written and read again as the same.

#include "account/hub/AccountLockerWorkflow.h"
#include "common/ValueJson.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>

using namespace pp::account;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const auto record = LockerRecordFromFileJson(std::string(reinterpret_cast<const char*>(data), size));
  if (!record) {
    return 0;
  }
  const auto snapshot = LockerSnapshotFromRecord(*record);
  if (!snapshot) {
    return 0;
  }
  const auto again = LockerSnapshotFromRecord(LockerRecordFromSnapshot(*snapshot));
  if (!again || DumpJson(LockerRecordToJson(LockerRecordFromSnapshot(*again))) !=
                    DumpJson(LockerRecordToJson(LockerRecordFromSnapshot(*snapshot)))) {
    std::abort();
  }
  return 0;
}

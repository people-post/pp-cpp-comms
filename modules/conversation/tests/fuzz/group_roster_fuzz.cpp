// A group's roster as its members keep it in step (group_roster_sync_codec): a signed change, the owner's statement, an
// ask for what is missing and its answer, and what other events carry beside them. Read as the receiver reads them,
// before any signature is checked. Each that is read is written and read again as the same, down to the bytes its
// signature is checked over and the entries it carries (group_entries).

#include "conversation/GroupChange.h"
#include "conversation/GroupEntries.h"
#include "conversation/GroupRosterStatement.h"
#include "conversation/GroupRosterSyncCodec.h"
#include "delivery/testing/FuzzChecks.h"

#include <cstddef>
#include <cstdint>
#include <string>

using namespace pp::conversation;
using pp::delivery::testing::CheckReadsBack;
namespace codec = pp::conversation::group_roster_sync_codec;

namespace {

bool SameChange(const GroupChange& read, const GroupChange& again) {
  return read == again && group_change::SignBytes(read) == group_change::SignBytes(again) &&
         group_entries::Of(read) == group_entries::Of(again);
}

/** A role or preset this app does not know is written as it came; one that is empty, as the one it is read as. */
bool SameStatement(const GroupRosterStatement& read, const GroupRosterStatement& again) {
  return group_roster_statement::SignBytes(read) == group_roster_statement::SignBytes(again) &&
         read.owner_public_key_b64 == again.owner_public_key_b64 &&
         read.owner_signature_b64 == again.owner_signature_b64 && read.owner_chain == again.owner_chain &&
         group_entries::Of(read) == group_entries::Of(again);
}

bool SameReply(const codec::RosterReply& read, const codec::RosterReply& again) {
  return read.group_id == again.group_id && read.request_id == again.request_id && read.removed == again.removed &&
         read.more == again.more && read.changes == again.changes &&
         read.statement.has_value() == again.statement.has_value() &&
         (!read.statement || SameStatement(*read.statement, *again.statement));
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const std::string detail(reinterpret_cast<const char*>(data), size);
  CheckReadsBack(
      detail, codec::DecodeChange, [](const GroupChange& change) { return codec::EncodeChange(change); }, SameChange);
  CheckReadsBack(detail, codec::DecodeStatement, codec::EncodeStatement, SameStatement);
  CheckReadsBack(detail, codec::DecodeRequest, codec::EncodeRequest);
  CheckReadsBack(detail, codec::DecodeReply, codec::EncodeReply, SameReply);
  CheckReadsBack(detail, codec::TransferIn,
                 [](const GroupOwnerTransfer& transfer) { return codec::WithTransfer("{}", transfer); });
  (void)codec::StatementIn(detail);
  (void)codec::NewcomerIn(detail);
  (void)codec::ChangesIn(detail, "group:vectors");
  return 0;
}

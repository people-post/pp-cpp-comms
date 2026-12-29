// What a device asks and tells another beside the chat: a card, a copy of a message, a file and where it was put, and
// what our own other device sent. Each that is read is written and read again as the same.

#include "delivery/testing/FuzzChecks.h"
#include "messaging/CardAsk.h"
#include "messaging/CopyAsk.h"
#include "messaging/FileAsk.h"
#include "messaging/SentCopy.h"

#include <cstddef>
#include <cstdint>

using namespace pp::messaging;
using pp::delivery::testing::CheckReadsBack;

namespace {

/** An offer is written with its result's fields alone. */
bool SameOffer(FileOffer read, const FileOffer& again) {
  const bool placed = read.result == FileOfferResult::Node || read.result == FileOfferResult::Url;
  read.expires_at = placed ? read.expires_at : 0;
  read.retry_after_s = read.result == FileOfferResult::Busy ? read.retry_after_s : 0;
  return read == again;
}

/** An annotation's text aside: it is for a reader that shows one as words (ChatPayloadCodec::EncodeAnnotation). */
bool SameCopy(const SentCopy& read, const SentCopy& again) {
  const ThreadMessage& a = read.message;
  const ThreadMessage& b = again.message;
  return read.target.peer_account == again.target.peer_account && read.target.group_id == again.target.group_id &&
         a.id == b.id && a.timestamp == b.timestamp && a.content_type == b.content_type &&
         a.payload_json == b.payload_json && a.target_message_id == b.target_message_id &&
         (a.content_type == ChatContentType::Annotation || a.text == b.text);
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const ThreadMessage message = pp::delivery::testing::SystemMessageOfInput(data, size);
  CheckReadsBack(message, card_ask::Parse, card_ask::BuildNotice);
  CheckReadsBack(message, copy_ask::Parse, copy_ask::BuildNotice);
  CheckReadsBack(message, file_ask::ParseAsk, file_ask::BuildAsk);
  CheckReadsBack(message, file_ask::ParseOffer, file_ask::BuildOffer, SameOffer);
  CheckReadsBack(
      message, sent_copy::Parse, [](const SentCopy& copy) { return sent_copy::BuildNotice(copy.message, copy.target); },
      SameCopy);
  return 0;
}

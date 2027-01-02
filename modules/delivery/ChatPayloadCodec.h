#pragma once

#include "delivery/types/ChatPayloadTypes.h"
#include "delivery/TextSpans.h"
#include "delivery/types/MessageRecordTypes.h"

#include "common/Error.h"

#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

/** Binary ChatPayload v1 codec — text, system, and post-v4 rich types. */
class ChatPayloadCodec {
public:
  static Roe<std::vector<uint8_t>> EncodeText(const std::string& text);
  /** Text with marked ranges (text_spans); plain text when there are none. */
  static Roe<std::vector<uint8_t>> EncodeText(const std::string& text, const std::vector<TextSpan>& spans);
  static Roe<std::vector<uint8_t>> EncodeAnnotation(const ChatAnnotationFields& fields);
  static Roe<std::vector<uint8_t>> EncodeContactCard(const ChatContactCardFields& fields, const std::string& text);
  static Roe<std::vector<uint8_t>> EncodeCryptoTx(const ChatCryptoTxFields& fields, const std::string& text);
  static Roe<std::vector<uint8_t>> EncodeAttachment(const ContentRef& fields, const std::string& text);

  static Roe<ThreadMessage> DecodeToMessageFields(const std::vector<uint8_t>& chat_payload);
  static Roe<std::vector<uint8_t>> EncodeToRow(const ThreadMessage& message);
  static Roe<void> ApplyRowToMessage(const std::vector<uint8_t>& chat_payload, ThreadMessage& message);

  static Roe<ChatAnnotationFields> DecodeAnnotationJson(const std::string& payload_json);
  static Roe<ChatContactCardFields> DecodeContactCardJson(const std::string& payload_json);
  static Roe<ChatCryptoTxFields> DecodeCryptoTxJson(const std::string& payload_json);
  static Roe<ContentRef> DecodeAttachmentJson(const std::string& payload_json);
  static std::string AttachmentFieldsToJson(const ContentRef& fields);
  static std::string ContactCardFieldsToJson(const ChatContactCardFields& fields);
  static std::string BuildPayloadJson(const ThreadMessage& message);
};

/**
 * The message `row` withdraws: a "delete for everyone" of its sender's own message. None for every other row. It reads
 * the row's payload only where the row is an annotation with a target_message_id, so a store that reads rows from disk
 * asks it of those alone.
 */
std::optional<std::string> WithdrawnBy(const ThreadMessage& row);
/** The message `row` edits: its sender's own. None for every other row. */
std::optional<std::string> EditedBy(const ThreadMessage& row);

} // namespace pp::delivery

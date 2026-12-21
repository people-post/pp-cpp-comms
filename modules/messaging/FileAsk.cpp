#include "messaging/FileAsk.h"

#include "common/Utilities.h"
#include "common/ValueJson.h"
#include "core/crypto/RelayId.h"
#include "core/crypto/blob/BlobId.h"

#include <algorithm>
#include <array>
#include <utility>

#include "messaging/types/Names.h"

namespace pp::messaging {
namespace file_ask {

namespace {

/** A notice names at most this many node relays (an asker's few; more is a broken one). */
constexpr size_t kMaxAskNodes = 8;
/** A content hash's hex form (32 bytes). */
constexpr size_t kContentHashHexChars = 64;

constexpr std::array<std::pair<FileOfferResult, const char*>, 5> kResults{{
    {FileOfferResult::Node, "node"},
    {FileOfferResult::Url, "url"},
    {FileOfferResult::Gone, "gone"},
    {FileOfferResult::Busy, "busy"},
    {FileOfferResult::CannotPlace, "cannot_place"},
}};

const char* ResultWord(const FileOfferResult result) {
  for (const auto& [value, word] : kResults) {
    if (value == result) {
      return word;
    }
  }
  return "cannot_place";
}

std::optional<FileOfferResult> ResultOf(const std::string& word) {
  for (const auto& [value, text] : kResults) {
    if (word == text) {
      return value;
    }
  }
  return std::nullopt;
}

bool IsHex(const std::string& text) {
  for (const char c : text) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
      return false;
    }
  }
  return true;
}

/** Exactly one of the two, each well formed. */
bool ValidFile(const AskedFile& file) {
  if (!file.blob_id.empty()) {
    return file.content_hash.empty() && BlobId::Parse(file.blob_id).has_value();
  }
  return file.content_hash.size() == kContentHashHexChars && IsHex(file.content_hash);
}

void SetFile(Object& detail, const AskedFile& file) {
  if (!file.blob_id.empty()) {
    detail.set("blob_id", file.blob_id);
  } else {
    detail.set("content_hash", file.content_hash);
  }
}

AskedFile FileOf(const Object& detail) {
  return AskedFile{.blob_id = detail.getString("blob_id").value_or(""),
                   .content_hash = detail.getString("content_hash").value_or("")};
}

ThreadMessage Notice(const char* control_type, const char* text, const Object& detail) {
  Object payload;
  payload.set("control_type", control_type);
  payload.set("detail", DumpJson(detail)); // a system payload keeps only its type and one detail string
  ThreadMessage notice;
  notice.id = util::GenerateUuid();
  notice.content_type = ChatContentType::System;
  notice.text = text;
  notice.payload_json = DumpJson(payload);
  notice.timestamp = util::NowUnixMs();
  return notice;
}

/** The detail of a notice of `control_type`; nullopt when the notice is another; an error when it is broken. */
Roe<std::optional<Object>> DetailOf(const ThreadMessage& notice, const char* control_type) {
  if (notice.content_type != ChatContentType::System) {
    return std::optional<Object>{};
  }
  auto payload = TryParseObject(notice.payload_json);
  if (!payload || payload->getString("control_type").value_or("") != control_type) {
    return std::optional<Object>{};
  }
  auto detail = TryParseObject(payload->getString("detail").value_or(""));
  if (!detail) {
    return Error(std::string(control_type) + ": malformed");
  }
  return std::optional<Object>(std::move(*detail));
}

bool ValidRelay(const std::string& relay_id) {
  return RelayId::Parse(relay_id).has_value();
}

template <typename T>
SystemControlFamily WeekFamily(const char* name, Roe<std::optional<T>> (*parse)(const ThreadMessage&),
                               std::function<void(T, std::string)> handle) {
  const auto owns = [parse](const ThreadMessage& message) {
    auto parsed = parse(message);
    return parsed && parsed->has_value();
  };
  SystemControlFamily family;
  family.name = name;
  family.owns = owns;
  family.on_lane = owns;
  DeclareKinds(family, {name}); // an Ask kept a week: the asked device may be off for days
  family.apply = [parse, handle = std::move(handle)](ThreadMessage& message,
                                                     const SystemControlContext& context) -> Roe<void> {
    auto parsed = parse(message);
    if (!parsed) {
      return parsed.error();
    }
    if (*parsed && handle && !context.sender_identity.empty()) {
      handle(std::move(**parsed), context.sender_identity);
    }
    return {};
  };
  return family;
}

} // namespace

Roe<ThreadMessage> BuildAsk(const FileAsk& ask) {
  if (ask.message_id.empty() || ask.to_device.empty() || ask.from_device.empty() || !ValidFile(ask.file) ||
      ask.can_nodes.size() > kMaxAskNodes) {
    return Error("file ask: a message, its file, the device that sent it and ours");
  }
  Object detail;
  detail.set("message_id", ask.message_id);
  if (!ask.group_id.empty()) {
    detail.set("group_id", ask.group_id);
  }
  SetFile(detail, ask.file);
  detail.set("to_device", ask.to_device);
  detail.set("from_device", ask.from_device);
  Object can;
  can.set("https", ask.can_https);
  std::vector<Value> nodes;
  for (const std::string& relay_id : ask.can_nodes) {
    nodes.emplace_back(relay_id);
  }
  can.set("nodes", makeArray(std::move(nodes)));
  detail.set("can", can);
  return Notice(kFileAskControlType, "File ask", detail);
}

Roe<std::optional<FileAsk>> ParseAsk(const ThreadMessage& notice) {
  auto detail = DetailOf(notice, kFileAskControlType);
  if (!detail || !*detail) {
    return detail ? Roe<std::optional<FileAsk>>(std::optional<FileAsk>{}) : detail.error();
  }
  const Object& fields = **detail;
  FileAsk ask;
  ask.message_id = fields.getString("message_id").value_or("");
  ask.group_id = fields.getString("group_id").value_or("");
  ask.file = FileOf(fields);
  ask.to_device = fields.getString("to_device").value_or("");
  ask.from_device = fields.getString("from_device").value_or("");
  if (const Object* can = fields.getObject("can")) {
    ask.can_https = can->getIf<bool>("https").value_or(false);
    if (const Array* nodes = can->getArray("nodes")) {
      for (const Value& item : nodes->elements) {
        auto relay_id = asString(item);
        if (!relay_id || !ValidRelay(*relay_id) || ask.can_nodes.size() == kMaxAskNodes) {
          return Error("file ask: malformed");
        }
        ask.can_nodes.push_back(*relay_id);
      }
    }
  }
  if (ask.message_id.empty() || ask.to_device.empty() || ask.from_device.empty() || !ValidFile(ask.file)) {
    return Error("file ask: malformed");
  }
  return std::optional<FileAsk>(std::move(ask));
}

Roe<ThreadMessage> BuildOffer(const FileOffer& offer) {
  if (offer.message_id.empty() || !ValidFile(offer.file)) {
    return Error("file offer: a message and its file");
  }
  if ((offer.result == FileOfferResult::Node && !ValidRelay(offer.relay_id)) ||
      (offer.result == FileOfferResult::Url && offer.url.empty())) {
    return Error("file offer: a place");
  }
  Object detail;
  detail.set("message_id", offer.message_id);
  SetFile(detail, offer.file);
  detail.set("result", ResultWord(offer.result));
  if (offer.result == FileOfferResult::Node) {
    detail.set("relay_id", offer.relay_id);
  }
  if (offer.result == FileOfferResult::Url) {
    detail.set("url", offer.url);
  }
  if ((offer.result == FileOfferResult::Node || offer.result == FileOfferResult::Url) && offer.expires_at > 0) {
    detail.set("expires_at", offer.expires_at);
  }
  if (offer.result == FileOfferResult::Busy && offer.retry_after_s > 0) {
    detail.set("retry_after_s", offer.retry_after_s);
  }
  return Notice(kFileOfferControlType, "File offer", detail);
}

Roe<std::optional<FileOffer>> ParseOffer(const ThreadMessage& notice) {
  auto detail = DetailOf(notice, kFileOfferControlType);
  if (!detail || !*detail) {
    return detail ? Roe<std::optional<FileOffer>>(std::optional<FileOffer>{}) : detail.error();
  }
  const Object& fields = **detail;
  FileOffer offer;
  offer.message_id = fields.getString("message_id").value_or("");
  offer.file = FileOf(fields);
  const auto result = ResultOf(fields.getString("result").value_or(""));
  if (offer.message_id.empty() || !ValidFile(offer.file) || !result) {
    return Error("file offer: malformed");
  }
  offer.result = *result;
  if (offer.result == FileOfferResult::Node) {
    offer.relay_id = fields.getString("relay_id").value_or("");
    if (!ValidRelay(offer.relay_id)) {
      return Error("file offer: malformed");
    }
  }
  if (offer.result == FileOfferResult::Url) {
    offer.url = fields.getString("url").value_or("");
    if (offer.url.empty()) {
      return Error("file offer: malformed");
    }
  }
  offer.expires_at = std::max<int64_t>(0, fields.getIf<int64_t>("expires_at").value_or(0));
  offer.retry_after_s = std::max<int64_t>(0, fields.getIf<int64_t>("retry_after_s").value_or(0));
  return std::optional<FileOffer>(std::move(offer));
}

SystemControlFamily MakeAskFamily(std::function<void(FileAsk ask, std::string asker_account)> on_ask) {
  return WeekFamily<FileAsk>(kFileAskFamily, &ParseAsk, std::move(on_ask));
}

SystemControlFamily MakeOfferFamily(std::function<void(FileOffer offer, std::string answerer_account)> on_offer) {
  return WeekFamily<FileOffer>(kFileOfferFamily, &ParseOffer, std::move(on_offer));
}

} // namespace file_ask
} // namespace pp::messaging

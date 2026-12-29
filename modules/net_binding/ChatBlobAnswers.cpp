#include "net_binding/ChatBlobAnswers.h"

#include "common/ValueJson.h"
#include "delivery/types/MessagingJson.h"

#include <string>
#include "net_binding/types/Names.h"

namespace pp::net_binding {

Roe<std::vector<uint8_t>> ReadChatBlobFetchAnswer(const std::vector<uint8_t>& body) {
  if (body.empty()) {
    return Error("Empty chat-blob fetch response");
  }
  if (body.front() == '{') {
    const std::string json_utf8(body.begin(), body.end());
    auto root = TryParseObject(json_utf8);
    if (root && root->contains("ok")) {
      if (root->getIf<bool>("ok").value_or(false)) {
        return Error("Unexpected chat-blob ack on fetch");
      }
      if (IsUpdateNeededRefusal(*root)) {
        return Error("chat-blob: the peer's app cannot read the request (update_needed)");
      }
      if (auto err = root->getString("error")) {
        return Error(*err);
      }
      return Error("Chat-blob fetch failed");
    }
  }
  return body;
}

Roe<void> ReadChatBlobPushAnswer(const std::vector<uint8_t>& body) {
  if (body.empty()) {
    return Error("Empty chat-blob push ack");
  }
  const std::string json_utf8(body.begin(), body.end());
  auto root = TryParseObject(json_utf8);
  if (!root || !root->contains("ok")) {
    return Error("Invalid chat-blob push ack");
  }
  if (!root->getIf<bool>("ok").value_or(false)) {
    if (IsUpdateNeededRefusal(*root)) {
      return Error("chat-blob: the peer's app cannot read the request (update_needed)");
    }
    if (auto err = root->getString("error")) {
      return Error(*err);
    }
    return Error("Chat-blob push rejected");
  }
  return {};
}

} // namespace pp::net_binding

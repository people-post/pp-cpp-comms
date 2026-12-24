#pragma once

// An InMemoryStoreRelay served over HTTPS as well (pp-specs contracts/relay/STORE.md § Over HTTPS), on a loopback
// server: the calls at /v1/store/…, a put per chunk, a get that gives each chunk's URL here. The relay's rules are the
// in-memory relay's: each request goes through its calls and its bytes protocol. Tests only; link pp_core_sockets.

#include "content/testing/InMemoryStoreRelay.h"
#include "core/crypto/CryptoUtil.h"
#include "core/net/RelayStoreTransfer.h"
#include "core/sockets/testing/ScriptedHttpServer.h"

#include "common/ValueJson.h"

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>
#include "content/types/Names.h"

namespace pp::content::testing {

class StoreHttpsFront {
public:
  explicit StoreHttpsFront(std::shared_ptr<InMemoryStoreRelay> relay) : relay_(std::move(relay)) {
    RelayStoreTransfer::SetPlainHttpChunkUrlsForTest(true); // the loopback server is plain http
    server_.SetHandler([this](const Request& request) { return Answer(request); });
  }
  ~StoreHttpsFront() { RelayStoreTransfer::SetPlainHttpChunkUrlsForTest(false); }
  StoreHttpsFront(const StoreHttpsFront&) = delete;
  StoreHttpsFront& operator=(const StoreHttpsFront&) = delete;

  /** The relay's base URL. */
  std::string Origin() const { return server_.Origin(); }
  /** The bodies of the gets asked, in order (an unsigned one names no account). */
  std::vector<Object> Gets() const {
    std::lock_guard lock(mu_);
    return gets_;
  }
  /** From now on every path answers 404 with no store code: a relay that does not serve the store this way. */
  void StopServing() {
    std::lock_guard lock(mu_);
    serving_ = false;
  }

private:
  using Request = ::pp::core::test::ScriptedHttpServer::Request;
  using Reply = ::pp::core::test::ScriptedHttpServer::Reply;

  static Reply Json(const long status, const Object& body) {
    return {
        .status = static_cast<int>(status), .headers = {{"Content-Type", "application/json"}}, .body = DumpJson(body)};
  }
  static Reply Refusal(const long status, const std::string& code, Object body = {}) {
    body.set("error", "refused");
    body.set("code", code);
    return Json(status, body);
  }
  static std::string Header(const Request& request, const std::string& name) {
    const std::string needle = "\r\n" + name + ": ";
    const auto at = request.head.find(needle);
    if (at == std::string::npos) {
      return {};
    }
    const auto from = at + needle.size();
    return request.head.substr(from, request.head.find("\r\n", from) - from);
  }

  /** One transfer's channel at the relay, opened with `op`: its open's answer, or the refusal to give back. */
  struct Opened {
    std::unique_ptr<IStoreChannel> channel;
    Object answer;
    std::optional<Reply> refused;
  };
  static std::vector<uint8_t> Bytes(const std::string& text) { return {text.begin(), text.end()}; }
  /** The next answer frame `{status, code?, body}`: its body, or the refusal as HTTPS gives it. */
  static std::pair<Object, std::optional<Reply>> Take(IStoreChannel& channel) {
    const auto message = channel.Receive(std::chrono::milliseconds(0));
    const auto frame = message ? TryParseObject(std::string(message->begin(), message->end())) : std::nullopt;
    if (!frame) {
      return {Object{}, Refusal(500, "no_answer")};
    }
    const Object* found = frame->getObject("body");
    const Object body = found != nullptr ? *found : Object{};
    const auto status = static_cast<long>(frame->getIf<int64_t>("status").value_or(500));
    if (status == 200) {
      return {body, std::nullopt};
    }
    return {body, Refusal(status, frame->getString("code").value_or(""), body)};
  }
  Opened OpenAt(const std::string& op, const Object& open) const {
    Opened out;
    auto opened = relay_->OpenChannel();
    if (!opened || !opened->channel) {
      out.refused = Refusal(503, "store_unavailable");
      return out;
    }
    out.channel = std::move(opened->channel);
    (void)out.channel->Send(Bytes(DumpJson(StoreOpenFrame(op, open))));
    std::tie(out.answer, out.refused) = Take(*out.channel);
    return out;
  }

  Reply Answer(const Request& request) {
    std::lock_guard lock(mu_);
    if (!serving_) {
      return {.status = 404, .headers = {}, .body = ""};
    }
    const std::string& path = request.target;
    if (request.method == "GET") {
      const auto given = given_.find(path);
      return given == given_.end() ? Reply{.status = 403, .headers = {}, .body = ""}
                                   : Reply{.status = 200, .headers = {}, .body = given->second};
    }
    static const std::map<std::string, std::string_view> kCalls = {{"/v1/store/hold", relay_op::kStoreHold},
                                                                   {"/v1/store/release", relay_op::kStoreRelease},
                                                                   {"/v1/store/list", relay_op::kStoreList}};
    if (const auto call = kCalls.find(path); call != kCalls.end()) {
      const auto answer = relay_->Call(call->second, TryParseObject(request.body).value_or(Object{}));
      return answer ? Reply{.status = static_cast<int>(answer->status), .headers = {}, .body = answer->body}
                    : Refusal(500, "unreachable");
    }
    if (path == "/v1/store/get") {
      return Get(TryParseObject(request.body).value_or(Object{}));
    }
    const std::string blobs = "/v1/store/blobs/";
    if (request.method == "PUT" && path.starts_with(blobs)) {
      return Put(request, path.substr(blobs.size()));
    }
    return {.status = 404, .headers = {}, .body = ""};
  }

  Reply Put(const Request& request, const std::string& rest) const {
    const auto json = Base64UrlDecode(Header(request, std::string(kStoreOpenHeader)));
    const auto open = json ? TryParseObject(std::string(json->begin(), json->end())) : std::nullopt;
    const auto at = rest.find("/chunks/");
    if (!open || at == std::string::npos || open->getString("blob_id") != rest.substr(0, at)) {
      return Refusal(400, "invalid_request");
    }
    Opened opened = OpenAt("put", *open);
    if (opened.refused) {
      return *opened.refused;
    }
    std::vector<Value> proof;
    const std::string text = Header(request, std::string(kStoreProofHeader));
    for (size_t from = 0; !text.empty() && from <= text.size();) {
      const auto dot = std::min(text.find('.', from), text.size());
      proof.emplace_back(text.substr(from, dot - from));
      from = dot + 1;
    }
    Object header;
    header.set("chunk", static_cast<int64_t>(std::stoull(rest.substr(at + 8))));
    header.set("proof", Object::array(std::move(proof)));
    (void)opened.channel->Send(Bytes(DumpJson(header)));
    (void)opened.channel->Send(Bytes(request.body));
    auto [body, refused] = Take(*opened.channel);
    return refused ? *refused : Json(200, body);
  }

  Reply Get(Object request) {
    gets_.push_back(request);
    std::vector<uint64_t> asked;
    if (const Array* chunks = request.getArray("chunks")) {
      for (const Value& k : chunks->elements) {
        const auto* number = std::get_if<int64_t>(&k);
        asked.push_back(number != nullptr ? static_cast<uint64_t>(*number) : UINT64_MAX);
      }
    }
    request.erase("chunks");
    Opened opened = OpenAt("get", request);
    if (opened.refused) {
      return *opened.refused;
    }
    std::vector<Value> listed;
    for (const uint64_t k : asked) {
      (void)opened.channel->Send(Bytes(DumpJson(StoreChunkAsk(k))));
      auto [entry, refused] = Take(*opened.channel);
      if (refused && refused->status != 409) {
        return *refused;
      }
      if (refused) {
        entry.set("code", std::string(kBlobDamagedCode));
      } else {
        const auto bytes = opened.channel->Receive(std::chrono::milliseconds(0));
        const std::string at = "/c/" + std::to_string(++urls_);
        given_[at] = bytes ? std::string(bytes->begin(), bytes->end()) : std::string();
        entry.set("url", server_.Origin() + at);
      }
      listed.emplace_back(std::make_shared<Object>(std::move(entry)));
    }
    Object answer = opened.answer;
    answer.set("url_ttl_s", int64_t{60});
    answer.set("chunks", Object::array(std::move(listed)));
    return Json(200, answer);
  }

  std::shared_ptr<InMemoryStoreRelay> relay_;
  mutable std::mutex mu_;
  bool serving_ = true;
  std::vector<Object> gets_;
  std::map<std::string, std::string> given_;
  uint64_t urls_ = 0;
  ::pp::core::test::ScriptedHttpServer server_; // last: it stops first
};

} // namespace pp::content::testing

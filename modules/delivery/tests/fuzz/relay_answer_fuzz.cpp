// A relay's answers to the mailbox calls, whichever binding carried them (RelayMailboxClient): a send's, a poll's, an
// ack's, a clear's and a page of history's. The input is the answer's status, a line break, its body (so a seed reads as
// the answer it is).

#include "common/Logger.h"
#include "core/net/testing/FakeRelaySigner.h"
#include "delivery/RelayMailboxClient.h"
#include "delivery/testing/TypedBlobFakes.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>

using namespace pp::delivery;

namespace {

constexpr const char kMe[] = "account:me";
constexpr const char kBob[] = "account:bob";

class PinnedAudience : public IRelayAudience {
public:
  pp::Roe<std::string> PeerId() override { return std::string("QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP"); }
  void Refused(const std::string&) override {}
};

/** Every call is answered with the input. */
class OneAnswer : public IRelayTransport {
public:
  explicit OneAnswer(RelayAnswer answer) : answer_(std::move(answer)) {}
  pp::Roe<RelayAnswer> Call(std::string_view, const Object&) override { return answer_; }

private:
  RelayAnswer answer_;
};

RelayEnvelope EnvelopeToBob() {
  RelayEnvelope envelope;
  envelope.envelope_version = kRelayEnvelopeVersion;
  envelope.message_id = "11111111-2222-3333-4444-555555555555";
  envelope.sender_contact_id = kMe;
  envelope.sender_device = "QmMyPhone";
  envelope.route.kind = kRelayRouteDirect;
  envelope.route.channel = ThreadChannel::E2ePublic;
  envelope.body.e2e.payload_b64 = test::FakePayloadB64();
  envelope.order_key = 7;
  envelope.stream_key = "v2:e2e_public:account:bob:account:me:from:QmMyPhone";
  envelope.recipient_account_id = kBob;
  envelope.signature = test::FakeSignatureB64();
  return envelope;
}

ChatHistoryRequest PageWithBob() {
  ChatHistoryRequest request;
  request.requester_identity_kind = "account";
  request.requester_identity_value = kMe;
  request.peer_identity_kind = "account";
  request.peer_identity_value = kBob;
  request.channel = ThreadChannel::E2ePublic;
  request.session_epoch = 1;
  request.limit = 50;
  request.order = "desc";
  return request;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  // Refusals are logged with what the relay said: read here, printed by no one.
  pp::logging::setLevel(pp::logging::Level::CRITICAL);
  const std::string input(reinterpret_cast<const char*>(data), size);
  const size_t end = input.find('\n');
  const RelayAnswer answer{.status = std::strtol(input.substr(0, end).c_str(), nullptr, 10),
                           .body = end == std::string::npos ? std::string() : input.substr(end + 1)};
  static const RelayEnvelope envelope = EnvelopeToBob();
  static const ChatHistoryRequest page = PageWithBob();

  RelayMailboxClient client(std::make_shared<OneAnswer>(answer));
  client.SetAuthSigner(test::FakeRelaySigner());
  client.SetAudience(std::make_shared<PinnedAudience>());
  const bool answered = answer.status >= 200 && answer.status < 300;
  const auto refused_unless_answered = [answered](const bool success) {
    if (success && !answered) {
      std::abort(); // a refusal read as done: mail taken for sent, or a copy for deleted
    }
  };
  if (static_cast<bool>(client.Send(envelope)) != answered) {
    std::abort();
  }
  refused_unless_answered(static_cast<bool>(client.PollInbox(kMe, "c0")));
  refused_unless_answered(static_cast<bool>(client.AckInbox(kMe, "c1")));
  refused_unless_answered(static_cast<bool>(client.ClearInbox(kMe, "2026-12-01T00:00:00Z")));
  refused_unless_answered(static_cast<bool>(client.FetchChatHistory(page)));
  return 0;
}

#include "delivery/AmpRelayTransport.h"

#include "core/error/AppError.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"

#include <future>
#include <memory>
#include <utility>
#include "common/ValueJson.h"
#include "mesh/shared/AmpUntilSettled.h"
#include "delivery/types/Names.h"

namespace pp::delivery {

namespace {

using Clock = std::chrono::steady_clock;

std::chrono::milliseconds Remaining(const Clock::time_point deadline) {
  const auto now = Clock::now();
  return now >= deadline ? std::chrono::milliseconds(1)
                         : std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
}

Error NoAnswer(const Err::Network code, const std::string& why) {
  return AppError::Network(code, "Relay over Amp: " + why);
}

} // namespace

Roe<RelayAnswer> ReadRelayAmpAnswer(const std::string& frame) {
  auto root = TryParseObject(frame);
  if (!root) {
    return Error("Relay over Amp: the answer is not a JSON object");
  }
  const auto status = root->getIf<int64_t>("status");
  if (!status || *status < 100 || *status > 599) {
    return Error("Relay over Amp: the answer has no status");
  }
  Object body;
  if (const Object* given = root->getObject("body")) {
    body = *given;
  }
  if (auto code = root->getString("code"); code && !body.contains("code")) {
    body.set("code", *code);
  }
  return RelayAnswer{.status = static_cast<long>(*status), .body = DumpJson(body)};
}

pp::amp::ChannelPolicy RelayCallPolicy() {
  return pp::amp::ControlJsonChannelPolicy(std::chrono::milliseconds(8000));
}

AmpRelayTransport::AmpRelayTransport(std::shared_ptr<PeerPort> port, std::string relay_peer_id,
                                     std::vector<std::string> hints)
    : port_(std::move(port)), relay_peer_id_(std::move(relay_peer_id)), hints_(RelayDialHints(relay_peer_id_, hints)) {}

void AmpRelayTransport::RegisterHintsOnce() {
  std::call_once(hints_registered_, [this] {
    if (std::optional<pp::amp::AmpGuest> guest = port_->Guest(); guest && !hints_.empty()) {
      (void)guest->RegisterEndpoints(relay_peer_id_, hints_);
    }
  });
}

Roe<RelayAnswer> AmpRelayTransport::Call(const std::string_view op, const Object& body) {
  if (relay_peer_id_.empty()) {
    return AppError::Config(Err::Config::MissingKey, "Relay over Amp: no PeerId");
  }
  if (detached_.load(std::memory_order_acquire) || !port_) {
    return NoAnswer(Err::Network::Unreachable, "the mesh is not up");
  }
  Object request;
  request.set("op", std::string(op));
  request.set("body", body);
  const std::string request_json = DumpJson(request);
  if (request_json.size() > kMaxRelayAmpMessageBytes) {
    return AppError::Network(Err::Network::HttpRejected, "Relay over Amp: the request is over 256 KiB");
  }
  RegisterHintsOnce();

  const auto deadline = Clock::now() + answer_timeout_;
  auto settled = std::make_shared<std::atomic<bool>>(false);
  auto promise = std::make_shared<std::promise<Roe<std::string>>>();
  auto future = promise->get_future();
  auto session_holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
  // Once, whichever comes first: the answer, a failure or the deadline; the channel closes with it.
  auto finish = std::make_shared<std::function<void(Roe<std::string>)>>(
      [settled, promise, session_holder](Roe<std::string> value) {
        if (settled->exchange(true, std::memory_order_acq_rel)) {
          return;
        }
        if (*session_holder) {
          (*session_holder)->Close();
        }
        promise->set_value(std::move(value));
      });

  // The callbacks may run after a timed-out Call returned: they hold the port (which outlives any call) and the
  // call's own state, never this transport.
  pp::amp::PortHandlers handlers;
  handlers.on_frame = [finish](Roe<std::vector<uint8_t>> frame) {
    if (!frame) {
      (*finish)(NoAnswer(Err::Network::Unreachable, "the channel closed before an answer"));
    } else {
      (*finish)(std::string(frame->begin(), frame->end()));
    }
    return false; // one answer per channel
  };
  port_->Open(relay_peer_id_, PeerReach::Full, Remaining(deadline), std::move(handlers),
              [port = port_, request_json, finish, settled, session_holder, deadline](mesh::MeshPortOpenRoe opened) {
                if (!opened) {
                  (*finish)(NoAnswer(Err::Network::Unreachable, "no channel: " + opened.error().message));
                  return;
                }
                *session_holder = opened.value().channel.session;
                if (!*session_holder ||
                    !(*session_holder)->Send(std::vector<uint8_t>(request_json.begin(), request_json.end()))) {
                  (*finish)(NoAnswer(Err::Network::Unreachable, "the request could not be sent"));
                  return;
                }
                mesh::AmpScheduleUntilSettled(
                    PostToIoOf(port->Guest()), settled, deadline,
                    [finish]() { (*finish)(NoAnswer(Err::Network::Timeout, "no answer in time")); },
                    PostAfterOf(port->Guest()));
              });

  // A worker thread waits; the mesh's driver runs the lane meanwhile.
  if (future.wait_until(deadline) != std::future_status::ready && !settled->exchange(true, std::memory_order_acq_rel)) {
    // Given up here, on the caller's thread: the channel is the io lane's, so it closes there (`finish` runs on the
    // lane and would close it in place).
    promise->set_value(NoAnswer(Err::Network::Timeout, "no answer in time"));
    if (auto post_io = PostToIoOf(port_->Guest())) {
      post_io([session_holder]() {
        if (*session_holder) {
          (*session_holder)->Close();
        }
      });
    }
  }
  auto frame = future.get();
  if (!frame) {
    return frame.error();
  }
  return ReadRelayAmpAnswer(*frame);
}

} // namespace pp::delivery

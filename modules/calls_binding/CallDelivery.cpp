#include "calls_binding/CallDelivery.h"

#include "calls_binding/CallMessages.h"

#include <optional>
#include <utility>
#include "calls_binding/types/Names.h"

namespace pp::calls_binding {

namespace {

class CallLines : public calls::ICallLines {
public:
  CallLines(conversation::IThreadTranscript& transcript, SendToThread send)
      : transcript_(transcript), send_(std::move(send)) {}

  Roe<std::optional<std::string>> Kept(const std::string& chat_id, const std::string& record_id) const override {
    auto row = transcript_.GetMessage(chat_id, record_id);
    if (!row) {
      return row.error();
    }
    if (!row->has_value()) {
      return std::optional<std::string>();
    }
    return std::optional<std::string>(CallDetailOf(**row).value_or(""));
  }

  bool Sends() const override { return static_cast<bool>(send_); }

  Roe<void> Send(const std::string& chat_id, const calls::CallControl& line, const bool wake) override {
    if (!send_) {
      return Error("no chat stream to send a call's line into");
    }
    const delivery::ThreadMessage message = CallMessageOf(line, chat_id);
    delivery::SendRelayOptions options;
    options.content_type = message.content_type;
    options.payload_json = message.payload_json;
    options.generation = "system";
    options.wake = wake;
    if (auto sent = send_(chat_id, message.text, options); !sent) {
      return sent.error();
    }
    return {};
  }

  Roe<void> Keep(const std::string& chat_id, const calls::CallControl& line, const std::string& record_id) override {
    delivery::ThreadMessage message = CallMessageOf(line, chat_id, record_id);
    message.sender_contact_id = delivery::kLocalSelfContactId;
    // Upsert, not get-then-write: the leave, the call's end and a restart cleanup may write at once.
    if (auto kept = record_id.empty() ? transcript_.AppendMessage(message) : transcript_.UpsertMessage(message);
        !kept) {
      return kept.error();
    }
    return {};
  }

private:
  conversation::IThreadTranscript& transcript_;
  const SendToThread send_;
};

} // namespace

void BindCallControlSends(calls::CallDeliveryPorts& ports, CallControlSends sends) {
  if (sends.to_peer) {
    ports.send_control = [send = std::move(sends.to_peer)](const std::string& peer_identity,
                                                           const calls::CallControl& control, const bool urgent) {
      return send(peer_identity, CallMessageOf(control), urgent);
    };
  }
  if (sends.to_many) {
    ports.send_control_to_many = [send = std::move(sends.to_many)](std::vector<calls::CallControlSend> controls,
                                                                   calls::CallControlsSent done) {
      std::vector<delivery::ControlSend> messages;
      messages.reserve(controls.size());
      for (const calls::CallControlSend& control : controls) {
        messages.push_back(delivery::ControlSend{.peer_identity = control.peer_identity,
                                                 .control = CallMessageOf(control.control),
                                                 .urgent = control.urgent});
      }
      delivery::ControlSendsDone answered;
      if (done) {
        answered = [done = std::move(done)](std::vector<delivery::ControlSendResult> results) {
          std::vector<calls::CallControlSent> sent;
          sent.reserve(results.size());
          for (delivery::ControlSendResult& result : results) {
            sent.push_back(calls::CallControlSent{.peer_identity = std::move(result.peer_identity),
                                                  .queued = std::move(result.queued)});
          }
          done(std::move(sent));
        };
      }
      send(std::move(messages), std::move(answered));
    };
  }
  if (sends.to_own_devices) {
    ports.notify_own_devices = [send = std::move(sends.to_own_devices)](const calls::CallControl& control) {
      return send(CallMessageOf(control));
    };
  }
}

std::shared_ptr<calls::ICallLines> MakeCallLines(conversation::IThreadTranscript& transcript, SendToThread send) {
  return std::make_shared<CallLines>(transcript, std::move(send));
}

} // namespace pp::calls_binding

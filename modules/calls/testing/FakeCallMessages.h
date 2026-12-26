#pragma once

#include "calls/CallControlCodec.h"
#include "calls/CallDeliveryPorts.h"
#include "calls/ICallLines.h"

#include "common/Utilities.h"

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {

/** One of a call's control that came from `from`, sent now; no relay said when. */
inline InboundCallControl ControlFrom(const CallControlType type, std::string detail_json, std::string from) {
  InboundCallControl received;
  received.control.type = type;
  received.control.detail_json = std::move(detail_json);
  received.control.from = std::move(from);
  received.id = util::GenerateUuid();
  received.sent_at_ms = util::NowUnixMs();
  return received;
}
/** `received` as if `from` had sent it. */
inline InboundCallControl SentBy(InboundCallControl received, std::string from) {
  received.control.from = std::move(from);
  return received;
}
/** `received` with the relay's times: when it took it, and its clock now. */
inline InboundCallControl Relayed(InboundCallControl received, const int64_t created_at_ms,
                                  const int64_t server_time_ms) {
  received.relay_created_at_ms = created_at_ms;
  received.relay_server_time_ms = server_time_ms;
  return received;
}

/** The calls' lines in a test's chats: those sent, and those kept on this device alone. Any thread. */
class FakeCallLines final : public ICallLines {
public:
  struct SentLine {
    std::string chat_id;
    CallControl line;
    bool wake = false;
  };

  bool Sends() const override {
    std::lock_guard lock(mutex_);
    return !nowhere_to_send_;
  }
  Roe<std::optional<std::string>> Kept(const std::string& chat_id, const std::string& record_id) const override {
    std::lock_guard lock(mutex_);
    if (fail_reads_) {
      return Error("not read (test)");
    }
    for (const KeptLine& kept : kept_) {
      if (kept.chat_id == chat_id && kept.record_id == record_id) {
        return std::optional<std::string>(kept.line.detail_json);
      }
    }
    return std::optional<std::string>();
  }
  Roe<void> Send(const std::string& chat_id, const CallControl& line, const bool wake) override {
    std::lock_guard lock(mutex_);
    ++send_tries_;
    if (refuse_sends_) {
      return Error("not sent (test)");
    }
    sent_.push_back({chat_id, line, wake});
    return {};
  }
  Roe<void> Keep(const std::string& chat_id, const CallControl& line, const std::string& record_id) override {
    std::lock_guard lock(mutex_);
    for (KeptLine& kept : kept_) {
      if (!record_id.empty() && kept.chat_id == chat_id && kept.record_id == record_id) {
        kept.line = line;
        return {};
      }
    }
    kept_.push_back({chat_id, record_id, line});
    return {};
  }

  /** A host with no chat stream. */
  void NowhereToSend() {
    std::lock_guard lock(mutex_);
    nowhere_to_send_ = true;
  }
  void RefuseSends(const bool refuse) {
    std::lock_guard lock(mutex_);
    refuse_sends_ = refuse;
  }
  void FailReads(const bool fail) {
    std::lock_guard lock(mutex_);
    fail_reads_ = fail;
  }
  /** How often a line was given to send, gone or not. */
  int SendTries() const {
    std::lock_guard lock(mutex_);
    return send_tries_;
  }
  std::vector<SentLine> Sent() const {
    std::lock_guard lock(mutex_);
    return sent_;
  }
  /** What the lines kept in `chat_id` say, in the order they were first kept. */
  std::vector<CallSummaryDetail> KeptIn(const std::string& chat_id) const {
    std::lock_guard lock(mutex_);
    std::vector<CallSummaryDetail> out;
    for (const KeptLine& kept : kept_) {
      if (auto summary = CallControlCodec::DecodeSummary(kept.line.detail_json); summary && kept.chat_id == chat_id) {
        out.push_back(*summary);
      }
    }
    return out;
  }

private:
  struct KeptLine {
    std::string chat_id;
    std::string record_id;
    CallControl line;
  };
  mutable std::mutex mutex_;
  bool nowhere_to_send_ = false;
  bool refuse_sends_ = false;
  bool fail_reads_ = false;
  int send_tries_ = 0;
  std::vector<SentLine> sent_;
  std::vector<KeptLine> kept_;
};

/** What a call stack bound for the control that comes: a test hands it some. It outlives the stack. */
class FakeCallInbound {
public:
  CallInboundPort Port() {
    return {.bind =
                [this](CallInbound inbound) {
                  std::lock_guard lock(mutex_);
                  bound_ = std::move(inbound);
                },
            .unbind =
                [this]() {
                  std::lock_guard lock(mutex_);
                  bound_.reset();
                  ++unbinds_;
                }};
  }
  bool Bound() const { return Now().has_value(); }
  int Unbinds() const {
    std::lock_guard lock(mutex_);
    return unbinds_;
  }
  /** What is bound now, as a receive thread holds it; none when nothing is. */
  std::optional<CallInbound> Taken() const { return Now(); }
  /** Bound, and a call goes on. */
  bool Live() const {
    const auto bound = Now();
    return bound && bound->has_active_local_call && bound->has_active_local_call();
  }
  /** Hands `received` to the stack; an error when nothing is bound. */
  Roe<void> Deliver(InboundCallControl received) const {
    const auto bound = Now();
    if (!bound || !bound->receive) {
      return Error("no call stack is bound for the control that comes");
    }
    bound->receive(std::move(received));
    return {};
  }

private:
  std::optional<CallInbound> Now() const {
    std::lock_guard lock(mutex_);
    return bound_;
  }
  mutable std::mutex mutex_;
  std::optional<CallInbound> bound_;
  int unbinds_ = 0;
};

} // namespace pp::calls

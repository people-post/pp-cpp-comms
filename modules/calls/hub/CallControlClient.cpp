#include "calls/hub/CallControlClient.h"
#include "calls/CallSessionLogic.h"
#include "calls/CallSummaryRow.h"

#include "common/LogText.h"
#include "core/directory/DirectoryCodecs.h"
#include "core/crypto/CryptoUtil.h"

#include <utility>
#include "calls/types/Names.h"

namespace pp::calls {

CallControlClient::CallControlClient(ICallLines& lines, const ILocalAccount& account,
                                     const ICallSessionReader& sessions, const CallDeliveryPorts& delivery)
    : lines_(lines), account_(account), sessions_(sessions), delivery_(delivery) {
  redirectLogger("CallControlClient");
}

Roe<std::string> CallControlClient::LocalAccountIdentity() const {
  auto account = account_.GetAccountId();
  if (!account || account->empty()) {
    return Error("Local account identity unavailable");
  }
  return *account;
}

Roe<void> CallControlClient::SendDirect(const std::string& peer_identity, const CallControlType type,
                                        const std::string& detail_json, const std::string& display,
                                        const bool urgent_allowed) {
  if (!delivery_.send_control) {
    return Error("Call delivery not bound");
  }
  auto local = LocalAccountIdentity();
  if (!local) {
    return local.error();
  }
  // A call invite rings: the relay wakes the peer as for an incoming call.
  const bool urgent = urgent_allowed && type == CallControlType::CallInvite;
  return delivery_.send_control(
      peer_identity, CallControl{.type = type, .detail_json = detail_json, .words = display, .from = *local}, urgent);
}

Roe<void> CallControlClient::SendSummary(const std::string& thread_id, const CallSummaryDetail& summary_in,
                                         const bool local_only, const SummaryWrite write) {
  CallSummaryDetail summary = summary_in;
  // A group call's record is one fixed-id row this device rewrites (left, rejoined, call ended).
  std::string record_id;
  if (summary.group && local_only) {
    record_id = GroupCallSummaryMessageId(summary.call_id);
    std::optional<CallSummaryDetail> existing;
    auto kept = lines_.Kept(thread_id, record_id);
    if (!kept) {
      return kept.error(); // could not read it: do not write over a record that may be there
    }
    if (kept->has_value()) {
      auto decoded = CallControlCodec::DecodeSummary(**kept);
      if (!decoded) {
        return decoded.error();
      }
      existing = *decoded;
    }
    auto merged = MergeGroupSummary(existing, summary, write);
    if (!merged) {
      return {};
    }
    summary = *merged;
  }
  auto detail = CallControlCodec::EncodeSummary(summary);
  if (!detail) {
    return detail.error();
  }
  CallControl line;
  line.type = CallControlType::CallSummary;
  line.detail_json = *detail;
  // The transcript draws the summary; the words stand in where nothing does (previews).
  line.words = summary.media_mode == CallMediaMode::Video ? "Video call" : "Voice call";
  auto local = LocalAccountIdentity();
  if (local) {
    line.from = *local;
  }
  if (!local_only && lines_.Sends()) {
    // A missed call wakes the callee, by the rule its chat counts it.
    if (auto sent = lines_.Send(thread_id, line, CallSummaryIsNewsToCallee(summary)); sent) {
      return {};
    } else {
      log().info << "call summary kept local thread=" << thread_id << " (" << sent.error().message << ")";
    }
  }
  if (!local) {
    return local.error();
  }
  return lines_.Keep(thread_id, line, record_id);
}

void CallControlClient::SendToEach(const std::vector<std::string>& peers, const CallControlType type,
                                   const std::string& detail_json, const std::string& display) {
  if (peers.empty()) {
    return;
  }
  if (!delivery_.send_control_to_many) {
    log().warning << "send to each: call delivery not bound type=" << CallControlTypeToWire(type);
    return;
  }
  auto local = LocalAccountIdentity();
  if (!local) {
    log().warning << "send to each: " << local.error().message;
    return;
  }
  const CallControl control{.type = type, .detail_json = detail_json, .words = display, .from = *local};
  std::vector<CallControlSend> sends;
  sends.reserve(peers.size());
  for (const std::string& peer : peers) {
    sends.push_back(
        CallControlSend{.peer_identity = peer, .control = control, .urgent = type == CallControlType::CallInvite});
  }
  // Reported on a worker, maybe after this client is gone: it logs and touches nothing of ours.
  delivery_.send_control_to_many(std::move(sends), [type](std::vector<CallControlSent> results) {
    auto logger = logging::getLogger("CallControlClient");
    size_t queued = 0;
    for (const CallControlSent& result : results) {
      if (result.queued) {
        ++queued;
      } else {
        logger.warning << "send to " << pp::logging::LogId(result.peer_identity)
                       << " failed type=" << CallControlTypeToWire(type) << " err=" << result.queued.error().message;
      }
    }
    logger.info << "sent to each queued=" << queued << "/" << results.size() << " type=" << CallControlTypeToWire(type);
  });
}

Roe<void> CallControlClient::FanOutToJoined(const std::string& call_id, const CallControlType type,
                                            const std::string& detail_json, const std::string& display,
                                            const std::string& skip_identity) {
  auto participants = sessions_.ListParticipants(call_id);
  if (!participants) {
    return participants.error();
  }
  // Best-effort: one peer failure must not block CallSfuAttach / roster to the rest.
  SendToEach(SelectCallFanoutIdentities(*participants, skip_identity, true, false), type, detail_json, display);
  return {};
}

Roe<void> CallControlClient::FanOutToJoinedAndRinging(const std::string& call_id, const CallControlType type,
                                                      const std::string& detail_json, const std::string& display,
                                                      const std::string& skip_identity) {
  auto participants = sessions_.ListParticipants(call_id);
  if (!participants) {
    return participants.error();
  }
  SendToEach(SelectCallFanoutIdentities(*participants, skip_identity, true, true), type, detail_json, display);
  return {};
}

Roe<void> CallControlClient::SendMediaKey(const std::string& call_id, const std::string& peer_identity,
                                          const uint32_t media_epoch, const std::string& media_key_id,
                                          const ByteVector& key_bytes, const CallRemovals& removals) {
  CallMediaKeyDetail key_detail;
  key_detail.call_id = call_id;
  key_detail.media_epoch = media_epoch;
  key_detail.media_key_id = media_key_id;
  // The key itself: the lane copy each of the peer's devices reads is sealed in that device's session.
  key_detail.media_key_b64 = Base64Encode(key_bytes);
  key_detail.removals = removals; // MC007: nobody takes the key without the removals it was minted for
  auto key_json = CallControlCodec::EncodeMediaKey(key_detail);
  if (!key_json) {
    return key_json.error();
  }
  return SendDirect(peer_identity, CallControlType::CallMediaKey, *key_json, "Call media key");
}

} // namespace pp::calls

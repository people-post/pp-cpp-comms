#include "live/LiveControlCodec.h"

#include "common/ValueJson.h"

#include "live/types/Names.h"

namespace pp::live {
namespace {

LiveControlType TypeFromWire(const std::string& type) {
  if (type == "hello") {
    return LiveControlType::Hello;
  }
  if (type == "hello_ack") {
    return LiveControlType::HelloAck;
  }
  if (type == "bye") {
    return LiveControlType::Bye;
  }
  if (type == "repair") {
    return LiveControlType::Repair;
  }
  if (type == "note") {
    return LiveControlType::Note;
  }
  return LiveControlType::Unknown;
}

} // namespace

std::optional<LiveControl> DecodeLiveControl(const std::string& json) {
  auto root = TryParseObject(json);
  if (!root) {
    return std::nullopt;
  }
  LiveControl control;
  control.type = TypeFromWire(root->getString("type").value_or(""));
  control.session_id = root->getString("call_id").value_or("");
  const uint32_t epoch_default = control.type == LiveControlType::Hello ? 1 : 0;
  control.media_epoch = static_cast<uint32_t>(root->getNonNegInt("media_epoch").value_or(epoch_default));
  control.sender_offerer = root->getString("role").value_or("") == "offerer";
  control.ok = root->getIf<bool>("ok").value_or(false);
  control.error = root->getString("error").value_or("");
  if (control.type == LiveControlType::Repair) {
    control.data_channel = static_cast<uint8_t>(root->getNonNegInt("channel").value_or(0) & 0x0F);
    if (const Array* seqs = root->getArray("seqs")) {
      for (const Value& row : seqs->elements) {
        if (control.seqs.size() >= kLiveRepairMaxSeqs) {
          break;
        }
        if (const auto* seq = std::get_if<int64_t>(&row); seq && *seq > 0 && *seq <= int64_t{UINT32_MAX}) {
          control.seqs.push_back(static_cast<uint32_t>(*seq));
        }
      }
    }
  }
  if (control.type == LiveControlType::Note) {
    control.sealed = root->getString("sealed").value_or("");
  }
  return control;
}

std::string EncodeLiveHello(const std::string& session_id, const uint32_t media_epoch, const bool offerer) {
  Object hello;
  hello.set("v", int64_t{1});
  hello.set("type", "hello");
  hello.set("call_id", session_id);
  hello.setJsonUInt("media_epoch", media_epoch);
  hello.set("role", offerer ? "offerer" : "answerer");
  return DumpJson(hello);
}

std::string EncodeLiveHelloAck(const bool ok, const char* error) {
  Object ack;
  ack.set("v", int64_t{1});
  ack.set("type", "hello_ack");
  ack.set("ok", ok);
  if (!ok && error) {
    ack.set("error", error);
  }
  return DumpJson(ack);
}

std::string EncodeLiveRepair(const uint8_t data_channel, const std::vector<uint32_t>& seqs) {
  Object repair;
  repair.set("v", int64_t{1});
  repair.set("type", "repair");
  repair.set("channel", int64_t{data_channel & 0x0F});
  std::vector<Value> out;
  for (size_t i = 0; i < seqs.size() && i < kLiveRepairMaxSeqs; ++i) {
    out.emplace_back(int64_t{seqs[i]});
  }
  repair.set("seqs", makeArray(std::move(out)));
  return DumpJson(repair);
}

std::string EncodeLiveNote(const std::string& sealed_b64) {
  Object note;
  note.set("v", int64_t{1});
  note.set("type", "note");
  note.set("sealed", sealed_b64);
  return DumpJson(note);
}

const std::string& EncodeLiveBye() {
  static const std::string bye = R"({"v":1,"type":"bye"})";
  return bye;
}

} // namespace pp::live

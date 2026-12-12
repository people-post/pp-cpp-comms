#include "CommsLabLive.h"

#include "common/runtime/OwnerOutbox.h"
#include "live/LiveSignalCodec.h"
#include "live/transport/MonotonicNowClock.h"
#include "mesh/media_plane/MeshMediaRelay.h"

#include "crypto/MlDsa.h"

#include <chrono>
#include <iostream>
#include <span>
#include <utility>

namespace pp::calls {

namespace {

using pp::common::Object;
using pp::common::Value;

/** The lab's data channel: the product's own, beside live's signal channel. */
constexpr uint8_t kLabChannel = 2;
constexpr uint16_t kLabDataLifetimeMs = 5'000;

Object Answer(const std::string& event, const Roe<void>& r) {
  Object o;
  o.set("event", event);
  o.set("ok", static_cast<bool>(r));
  if (!r) {
    o.set("error", r.error().message);
  }
  return o;
}

std::vector<uint8_t> FromHex(const std::string& hex) {
  std::vector<uint8_t> out;
  for (size_t i = 0; i + 1 < hex.size(); i += 2) {
    out.push_back(static_cast<uint8_t>(std::stoi(hex.substr(i, 2), nullptr, 16)));
  }
  return out;
}

std::string PeerIdOf(const std::string& multiaddr) {
  const auto at = multiaddr.rfind("/p2p/");
  return at == std::string::npos ? std::string{} : multiaddr.substr(at + 5);
}

uint32_t WallSeconds() {
  return static_cast<uint32_t>(
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

std::span<const uint8_t> Bytes(const std::string& text) {
  return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}

} // namespace

LabLive::LabLive(mesh::MeshMediaRelay& relay, std::string self, std::vector<uint8_t> signing_key,
                 std::vector<uint8_t> public_key, EmitFn emit)
    : relay_(relay),
      self_(std::move(self)),
      signing_key_(std::move(signing_key)),
      public_key_(std::move(public_key)),
      emit_(std::move(emit)) {
  executor_.RunAndWait([this]() {
    host_.UseDevice(nullptr);
    host_.Device().SetRelay(relay_.RelayAttachPorts());
  });
}

LabLive::~LabLive() {
  Stop();
}

bool LabLive::Takes(const std::string& cmd) {
  return cmd == "live" || cmd == "member" || cmd == "send" || cmd == "signal" || cmd == "forge" || cmd == "replay" ||
         cmd == "state" || cmd == "admit" || cmd == "refuse";
}

void LabLive::Handle(const std::string& name, const Object& cmd) {
  executor_.RunAndWait([&]() {
    if (name == "live") {
      Live(cmd);
    } else if (!session_) {
      emit_(Answer(name, Error("no session yet: live first")));
    } else if (name == "member") {
      Member(cmd);
    } else if (name == "send") {
      Send(cmd);
    } else if (name == "signal") {
      Signal(cmd);
    } else if (name == "forge") {
      Forge();
    } else if (name == "replay") {
      Replay();
    } else if (name == "state") {
      State();
    } else if (name == "admit") {
      Admit(cmd);
    } else if (name == "refuse") {
      RefuseJoiner(cmd);
    }
  });
}

void LabLive::Stop() {
  executor_.RunAndWait([this]() {
    session_.reset();
    if (host_.HasDevice()) {
      host_.ReleaseDevice();
    }
  });
}

// {"cmd":"live","session":S,"relay":M,"members":[{"id":A,"identity_key":hex},…],"note":N}: the session on the relay the
// link names, the members the link names admitted with the keys they sign with (none: this device asks to join, with
// the note); answered once the seat is taken.
void LabLive::Live(const Object& cmd) {
  if (session_) {
    emit_(Answer("live", Error("a session already")));
    return;
  }
  session_id_ = cmd.getString("session").value_or("");
  const std::string relay = cmd.getString("relay").value_or("");
  if (session_id_.empty() || relay.empty()) {
    emit_(Answer("live", Error("live needs session and relay")));
    return;
  }
  session_ = std::make_unique<live::LiveSession>(session_id_, host_.SessionEngine(), policy_);
  session_->SetOutbox(MakeOwnerOutbox<live::LiveEvent>(tasks_, [this](live::LiveEvent& event) { OnEvent(event); }));
  session_->SetDataClock(&live::MonotonicNowClock::Process());
  session_->EnableDataChannel(kLabChannel);
  if (const pp::common::Array* members = cmd.getArray("members")) {
    for (const Value& member : members->elements) {
      if (const Object* m = pp::common::asObject(member)) {
        const std::string id = m->getString("id").value_or("");
        session_->Admit(id);
        if (auto keyed = session_->SetIdentityKey(id, FromHex(m->getString("identity_key").value_or(""))); !keyed) {
          emit_(Answer("live", keyed));
          return;
        }
      }
    }
  }
  live::LiveInBandSpec spec;
  spec.self = self_;
  spec.signing_key = signing_key_;
  spec.public_key = public_key_;
  const std::string note = cmd.getString("note").value_or("");
  spec.join_note.assign(note.begin(), note.end());
  spec.relay = live::LiveSeatNotice{PeerIdOf(relay), relay, 0};
  spec.key = std::vector<uint8_t>(32, 0x44); // the link's session key: the lab's devices share it
  spec.seat_ports = [device = &host_.Device()]() { return device->Relay()->ports; };
  spec.send = host_.Device().Relay()->send;
  spec.clock = &live::MonotonicNowClock::Process();
  session_->StartInBand(std::move(spec), [this](Roe<void> seated) {
    seated_ = static_cast<bool>(seated);
    emit_(Answer("live", seated));
  });
}

// {"cmd":"member","id":A,"identity_key":hex}: one more member the link names.
void LabLive::Member(const Object& cmd) {
  const std::string id = cmd.getString("id").value_or("");
  session_->Admit(id);
  emit_(Answer("member", session_->SetIdentityKey(id, FromHex(cmd.getString("identity_key").value_or("")))));
}

// {"cmd":"admit","id":A}: admit one who asked (joining in band).
void LabLive::Admit(const Object& cmd) {
  emit_(Answer("admit", session_->AdmitJoiner(cmd.getString("id").value_or(""))));
}

// {"cmd":"refuse","id":A,"reason":R}: refuse one who asked; it is told, signed.
void LabLive::RefuseJoiner(const Object& cmd) {
  emit_(Answer("refuse", session_->RefuseJoiner(cmd.getString("id").value_or(""),
                                                cmd.getString("reason").value_or("the lab refuses"))));
}

// {"cmd":"send","text":T}: the product's data, on its own channel.
void LabLive::Send(const Object& cmd) {
  const std::string text = cmd.getString("text").value_or("");
  emit_(Answer("send", session_->SendData(kLabChannel, kLabDataLifetimeMs, Bytes(text))));
}

// {"cmd":"signal","kind":"caps"|"trouble","to":[A,…]}: a signal in band, as live sends it (to: empty for everyone).
void LabLive::Signal(const Object& cmd) {
  std::vector<live::LiveParticipantId> to;
  if (const pp::common::Array* items = cmd.getArray("to")) {
    for (const Value& item : items->elements) {
      if (auto id = pp::common::asString(item)) {
        to.push_back(*id);
      }
    }
  }
  live::LiveSignal signal = live::LiveCaps{false, live::MobilityClass::Stationary};
  if (cmd.getString("kind").value_or("caps") == "trouble") {
    signal = live::LiveSeatTrouble{session_->InBand()->Spec().relay.relay_peer_id, "the lab's trouble", {}, "lab-1"};
  }
  session_->InBand()->Send(session_id_, to, std::move(signal));
  emit_(Answer("signal", Roe<void>{}));
}

// {"cmd":"forge"}: a signal on this device's stream signed with a key not its own (as one holding the session's key
// could send): the others refuse it.
void LabLive::Forge() {
  auto other = pp::crypto::MlDsa::GenerateKeyPair();
  if (!other) {
    emit_(Answer("forge", other.error()));
    return;
  }
  auto message = CapsMessage(WallSeconds() + 1'200, other->secret_key);
  emit_(Answer("forge", message ? session_->SendSignalMessage(3'000, *message) : Roe<void>(message.error())));
}

// {"cmd":"replay"}: one signed signal sent twice, byte for byte: the others take the first and refuse the second.
// Numbered ten minutes ahead, so a Caps signal this device sends after it is refused: a scenario replays last.
void LabLive::Replay() {
  auto message = CapsMessage(WallSeconds() + 600, signing_key_);
  if (!message) {
    emit_(Answer("replay", message.error()));
    return;
  }
  Roe<void> sent = session_->SendSignalMessage(3'000, *message);
  if (sent) {
    sent = session_->SendSignalMessage(3'000, *message);
  }
  emit_(Answer("replay", sent));
}

// {"cmd":"state"}: the seat, the signals taken and refused, and what came.
void LabLive::State() {
  Object o = Answer("state", Roe<void>{});
  o.set("session", session_id_);
  o.set("seated", seated_);
  o.set("taken", static_cast<int64_t>(session_->InBand() ? session_->InBand()->Taken() : 0));
  o.set("refused", static_cast<int64_t>(session_->InBand() ? session_->InBand()->Refused() : 0));
  auto rows = [](const std::vector<Got>& got, const char* field) {
    std::vector<Value> out;
    for (const Got& g : got) {
      Object row;
      row.set("from", g.from);
      row.set(field, g.what);
      out.push_back(pp::common::ObjectValue(std::move(row)));
    }
    return pp::common::ArrayValue(std::move(out));
  };
  o.set("signals", rows(signals_, "kind"));
  o.set("data", rows(data_, "text"));
  o.set("asked", rows(asked_, "note"));
  o.set("refused_by", rows(refused_by_, "reason"));
  o.set("joiners", static_cast<int64_t>(session_->InBand() ? session_->InBand()->Joiners() : 0));
  emit_(o);
}

void LabLive::OnEvent(live::LiveEvent& event) {
  if (!session_) {
    return;
  }
  if (auto* work = std::get_if<live::live_event::Work>(&event)) {
    session_->Run(*work->work);
  } else if (std::holds_alternative<live::live_event::DataWake>(event)) {
    session_->OnDataWake();
  } else if (auto* signal = std::get_if<live::live_event::Signal>(&event)) {
    signals_.push_back(Got{signal->from, live::LiveSignalName(signal->signal)});
  } else if (auto* asked = std::get_if<live::live_event::JoinAsked>(&event)) {
    asked_.push_back(Got{asked->who, std::string(asked->note.begin(), asked->note.end())});
  } else if (auto* refused = std::get_if<live::live_event::JoinRefused>(&event)) {
    refused_by_.push_back(Got{refused->by, refused->reason});
  } else if (auto* data = std::get_if<live::live_event::DataMessage>(&event)) {
    const live::LiveParticipant* from = session_->Participants().FindByStream(data->message.stream_id);
    data_.push_back(Got{from ? from->Id() : std::to_string(data->message.stream_id),
                        std::string(data->message.message.begin(), data->message.message.end())});
  }
}

Roe<std::vector<uint8_t>> LabLive::CapsMessage(const uint32_t number, const std::vector<uint8_t>& secret_key) const {
  auto unsigned_message = live::EncodeLiveSignalUnsigned(
      live::LiveInBandSignal{number, "", live::LiveCaps{true, live::MobilityClass::Mobile}});
  if (!unsigned_message) {
    return unsigned_message.error();
  }
  return live::SignLiveSignal(session_id_, secret_key, std::move(*unsigned_message));
}

} // namespace pp::calls

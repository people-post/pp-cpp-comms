#pragma once

// The lab's product without calls (pp-comms-lab-node --live; live-products LP001, LP002): a data-only LiveHost on the
// device's media relay client, and one session that takes the seat its "link" names and signals inside the session,
// signed with the device's key. Its commands are the lab's (README § the live mode); their answers go out as lines.

#include "common/Value.h"
#include "common/runtime/OwnerTasks.h"
#include "common/runtime/RuntimeOwnerExecutor.h"
#include "live/hub/LiveHost.h"
#include "live/hub/LiveSession.h"
#include "live/testing/FakeLivePolicy.h"
#include "live/types/MediaSessionsOwner.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace pp::mesh {
class MeshMediaRelay;
} // namespace pp::mesh

namespace pp::calls {

class LabLive {
public:
  using EmitFn = std::function<void(const pp::common::Object&)>;

  /** `self`: this device's id in the session (its account); `signing_key` and `public_key`: its device's ML-DSA keys. */
  LabLive(mesh::MeshMediaRelay& relay, std::string self, std::vector<uint8_t> signing_key,
          std::vector<uint8_t> public_key, EmitFn emit);
  ~LabLive();
  LabLive(const LabLive&) = delete;
  LabLive& operator=(const LabLive&) = delete;

  /** Whether `cmd` is the live mode's. */
  static bool Takes(const std::string& cmd);
  /** One command (Takes): its answer is emitted, `live`'s once the seat is taken. */
  void Handle(const std::string& name, const pp::common::Object& cmd);
  /** Before the mesh stops: the session leaves its seat and goes. */
  void Stop();

private:
  void Live(const pp::common::Object& cmd);
  void Member(const pp::common::Object& cmd);
  void Send(const pp::common::Object& cmd);
  void Signal(const pp::common::Object& cmd);
  void Admit(const pp::common::Object& cmd);
  void RefuseJoiner(const pp::common::Object& cmd);
  void Forge();
  void Replay();
  void State();
  /** What the session found, on the owner. */
  void OnEvent(live::LiveEvent& event);
  /** A Caps signal numbered `number`, signed with `secret_key`, as it travels. */
  Roe<std::vector<uint8_t>> CapsMessage(uint32_t number, const std::vector<uint8_t>& secret_key) const;

  mesh::MeshMediaRelay& relay_;
  std::string self_;
  std::vector<uint8_t> signing_key_;
  std::vector<uint8_t> public_key_;
  EmitFn emit_;
  RuntimeOwnerExecutor executor_{live::kMediaSessionsOwner};
  OwnerTasks tasks_{executor_};
  live::LiveHost host_{live::LiveHost::Deps{}};
  /** The policy's defaults (a product with no calls has no call policy; the seat is the link's). */
  live::live_testing::FakeLivePolicy policy_;
  std::unique_ptr<live::LiveSession> session_;
  std::string session_id_;
  bool seated_ = false;
  struct Got {
    std::string from;
    std::string what;
  };
  std::vector<Got> signals_;
  std::vector<Got> data_;
  /** Who asked to be admitted (`what`: the note), and who refused this device (`what`: the reason). */
  std::vector<Got> asked_;
  std::vector<Got> refused_by_;
};

} // namespace pp::calls

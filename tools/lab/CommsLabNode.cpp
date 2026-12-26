// pp-comms-lab-node: one device for comms' lab (tools/lab/README.md). The call stack a product runs (CallStack and
// CallUiBackend on a MeshHost: the mesh's connectivity, the media relay client, the call-media transport, the media
// engine) over in-memory stores, with no audio or video devices: the engine sends silence every 40 ms, as for a mic
// that gives nothing (V067), so frames flow and are counted. Call control goes through a file inbox on the lab's shared
// folder (a stand-in for a product's delivery: CL002); media and its control channel go over the mesh. Started with
// --serve it is a serving node instead (circuit and media relay), which callers take as a seed and as their group
// calls' relay. Started with --live it is a product without calls instead (CommsLabLive.h): a data-only live host and
// one session that signals inside the session (live-products LP002); with --serve too, its mesh serves (a host whose
// link names its own relay as the seat).
//
//   pp-comms-lab-node [--port N] [--serve] [--live] [--seed <multiaddr>]... [--inbox <dir>]
//                     [--tone N [--phone ios|android [--rules <variants>]]]
//
// With --tone N a calling node has devices instead (CommsLabAudio.h): its mic sends the hearing check's tone N, and
// `state` says whose tone it hears; with --phone an emulated phone moves them and the OS's events are commands.
//
// One JSON object per line in and out (the lab's contract, CL004: commands and fields are added, never renamed):
// In:  {"cmd":"contact","account":A,"peer":P,"multiaddr":M}   (a person this device knows: their device and address)
//      {"cmd":"group","group_id":G,"members":[A,...],"epoch":E?} (a group's chat, with its members, this one included;
//                                                              E: this device's copy of the list, newer the higher)
//      {"cmd":"call","to":[A,...],"group_id":G?}               (place a call: one person, or a group's members)
//      {"cmd":"accept"}  {"cmd":"decline"}                     (the top ring)
//      {"cmd":"leave"}                                         (the active call)
//      {"cmd":"watch"}                                         (start counting media afresh: frames, the longest gap)
//      {"cmd":"network"}                                       (the device's network moved, as a monitor says)
//      {"cmd":"state"}  {"cmd":"snapshot"}  {"cmd":"quit"}
// --tone/--phone: {"cmd":"audio_state"}                     (the cross-call ledger, B2; and the phone's model)
//      {"cmd":"other_app_audio","args":["start"|"stop", "mixable"?, "no_end"?]}  {"cmd":"os_call","args":["start"|"end"]}
//      {"cmd":"assistant","args":["start"|"end"]}  {"cmd":"route","args":["bt_on"|"bt_off"|"wired_on"|"wired_off"|
//      "speaker"|"earpiece"]}  {"cmd":"media_reset"}  {"cmd":"inactive"|"background"|"foreground"}
//      {"cmd":"revoke_mic"}  {"cmd":"rewrite_session","args":["playback"|"speaker"|"deactivated"|"earpiece"]}
//      (suspend / resume are SIGSTOP / SIGCONT of the process, from outside: README)
// --live: {"cmd":"live","session":S,"relay":M,"members":[{"id":A,"identity_key":H},...],"note":N}  (answered once seated)
//      {"cmd":"member","id":A,"identity_key":H}  {"cmd":"send","text":T}  {"cmd":"signal","kind":K,"to":[A,...]}
//      {"cmd":"admit","id":A}  {"cmd":"refuse","id":A,"reason":R}  {"cmd":"forge"}  {"cmd":"replay"}  {"cmd":"state"}
// Out: {"event":"ready","ok":true,"peer_id":...,"account":...,"listen":[...]} (--live: and "identity_key"), then one
// answer per command, named by its "event", with "ok".

#include "CommsLabAudio.h"
#include "CommsLabLive.h"
#include "calls/CallGuests.h"
#include "calls/hub/CallStack.h"
#include "calls/hub/CallUiBackend.h"
#include "calls/hub/CallDevice.h"
#include "calls/LiveCall.h"
#include "calls/testing/InMemoryCallStores.h"
#include "calls/types/CallLifecycleTypes.h"
#include "calls/types/Names.h"
#include "calls_binding/CallChats.h"
#include "calls_binding/CallControlFamily.h"
#include "calls_binding/CallDelivery.h"
#include "common/Utilities.h"
#include "common/Value.h"
#include "common/ValueJson.h"
#include "common/metrics/MetricsRegistry.h"
#include "common/runtime/AppRuntime.h"
#include "conversation/testing/FakeLiveSessionConversation.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "conversation/types/GroupCopyState.h"
#include "conversation/types/ThreadRecordTypes.h"
#include "core/crypto/CryptoConstants.h"
#include "core/people/ContactTypes.h"
#include "core/people/ContactsStore.h"
#include "core/people/IdentityStore.h"
#include "core/directory/DirectoryCodecs.h"
#include "core/runtime/AppRuntimeMeshExecutors.h"
#include "core/product/MeshConfig.h"
#include "core/types/NetworkChange.h"
#include "core/types/ProtocolIds.h"
#include "delivery/types/SystemControl.h"
#include "live/LiveHearing.h"
#include "live/LiveSessionPath.h"
#include "live/hub/LiveMeshNetwork.h"
#include "live/types/MediaSessionsOwner.h"
#include "media/MediaEngine.h"
#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/host/MeshHost.h"
#include "mesh/connectivity/MeshMediaRelay.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace pp::calls {
namespace {

using namespace std::chrono_literals;
using namespace ::pp::delivery;
using namespace ::pp::conversation;
using pp::common::Object;
using pp::common::Value;

// --- The lines out ----------------------------------------------------------------------------------------------------

std::mutex out_mu;

void Emit(const Object& line) {
  std::lock_guard lock(out_mu);
  std::cout << pp::common::DumpJson(line) << std::endl;
}

Object Event(const std::string& name) {
  Object o;
  o.set("event", name);
  return o;
}

void Fail(const std::string& event, const std::string& message) {
  Object o = Event(event);
  o.set("ok", false);
  o.set("error", message);
  Emit(o);
}

Value Strings(const std::vector<std::string>& items) {
  std::vector<Value> out;
  out.reserve(items.size());
  for (const std::string& item : items) {
    out.emplace_back(item);
  }
  return pp::common::ArrayValue(std::move(out));
}

std::vector<std::string> StringsOf(const Object& cmd, const std::string& key) {
  std::vector<std::string> out;
  if (const pp::common::Array* items = cmd.getArray(key)) {
    for (const Value& item : items->elements) {
      if (auto text = pp::common::asString(item)) {
        out.push_back(*text);
      }
    }
  }
  return out;
}

/** The hearing check's reading of one stream (MediaStreamHealth::heard_*): the tone (0: none), the level, since when. */
Object Heard(const MediaEngineHealth& health, const uint32_t stream_id) {
  Object o;
  o.set("tone", static_cast<int64_t>(0));
  for (const MediaStreamHealth& s : health.streams) {
    if (s.stream_id == stream_id) {
      o.set("tone", static_cast<int64_t>(s.heard_tone_hz));
      o.set("level", static_cast<double>(s.heard_level));
      o.set("since_ms", s.heard_since_ms);
    }
  }
  return o;
}

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

/** "/.../p2p/<PeerId>" → PeerId. */
std::string PeerIdOf(const std::string& multiaddr) {
  const auto at = multiaddr.rfind("/p2p/");
  return at == std::string::npos ? std::string{} : multiaddr.substr(at + 5);
}

std::string Hex(const ByteVector& bytes) {
  std::ostringstream out;
  for (const uint8_t b : bytes) {
    out << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(b);
  }
  return out.str();
}

ByteVector LabDek() {
  ByteVector dek(kDataEncryptionKeySize);
  for (size_t i = 0; i < dek.size(); ++i) {
    dek[i] = static_cast<uint8_t>(0x5a ^ static_cast<uint8_t>(i));
  }
  return dek;
}

struct Options {
  uint16_t port = 0;
  bool serve = false;
  bool live = false;
  std::vector<std::string> seeds;
  std::filesystem::path inbox;
  /** --tone, --phone, --rules (CommsLabAudio.h). */
  LabAudioOptions audio;
};

bool ParseArgs(int argc, char** argv, Options& out) {
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--port" && i + 1 < argc) {
      out.port = static_cast<uint16_t>(std::atoi(argv[++i]));
    } else if (arg == "--serve") {
      out.serve = true;
    } else if (arg == "--live") {
      out.live = true;
    } else if (arg == "--seed" && i + 1 < argc) {
      out.seeds.emplace_back(argv[++i]);
    } else if (arg == "--inbox" && i + 1 < argc) {
      out.inbox = argv[++i];
    } else if (arg == "--tone" && i + 1 < argc) {
      out.audio.tone = std::atoi(argv[++i]);
    } else if (arg == "--phone" && i + 1 < argc) {
      out.audio.phone = argv[++i];
    } else if (arg == "--rules" && i + 1 < argc) {
      out.audio.rules = argv[++i];
    } else {
      std::cerr << "usage: pp-comms-lab-node [--port N] [--serve] [--live] [--seed <multiaddr>]... [--inbox <dir>]"
                   " [--tone N [--phone ios|android [--rules <variants>]]]\n";
      return false;
    }
  }
  if (std::string error; !CheckLabAudioOptions(out.audio, &error)) {
    std::cerr << error << "\n";
    return false;
  }
  if (!out.serve && !out.live && out.inbox.empty()) {
    std::cerr << "a calling node needs --inbox (call control's stand-in delivery)\n";
    return false;
  }
  return true;
}

// --- Commands in: a reader thread hands each line to the main loop --------------------------------------------------

class Lines {
public:
  void Start() {
    std::thread([this]() {
      std::string line;
      while (std::getline(std::cin, line)) {
        Push(std::move(line));
      }
      Push(R"({"cmd":"quit"})"); // stdin closed: the driver went
    }).detach();
  }
  std::optional<std::string> Next() {
    std::lock_guard lock(mu_);
    if (lines_.empty()) {
      return std::nullopt;
    }
    std::string line = std::move(lines_.front());
    lines_.pop_front();
    return line;
  }

private:
  void Push(std::string line) {
    std::lock_guard lock(mu_);
    lines_.push_back(std::move(line));
  }
  std::mutex mu_;
  std::deque<std::string> lines_;
};

// --- What the engine receives, counted from a watch on ---------------------------------------------------------------

/** Received frames since `watch`, per publisher stream, and the longest wait between two (any stream, and each). */
class MediaWatch {
public:
  void Reset(const MediaEngineHealth& now, const int64_t now_ms) {
    started_ms_ = now_ms;
    base_rx_ = now.rx_audio_frames;
    base_tx_ = now.tx_audio_frames;
    last_rx_ = now.rx_audio_frames;
    last_rx_change_ms_ = 0;
    max_gap_ms_ = 0;
    streams_.clear();
    for (const MediaStreamHealth& s : now.streams) {
      streams_[s.stream_id] = Stream{s.rx_frames, s.rx_frames, 0, 0};
    }
  }
  void Sample(const MediaEngineHealth& now, const int64_t now_ms) {
    if (started_ms_ == 0) {
      return;
    }
    if (now.rx_audio_frames != last_rx_) {
      if (last_rx_change_ms_ > 0) {
        max_gap_ms_ = std::max(max_gap_ms_, now_ms - last_rx_change_ms_);
      }
      last_rx_change_ms_ = now_ms;
      last_rx_ = now.rx_audio_frames;
    }
    for (const MediaStreamHealth& s : now.streams) {
      auto [it, added] = streams_.try_emplace(s.stream_id, Stream{0, 0, 0, 0});
      Stream& stream = it->second;
      if (s.rx_frames != stream.last) {
        if (stream.last_change_ms > 0) {
          stream.max_gap_ms = std::max(stream.max_gap_ms, now_ms - stream.last_change_ms);
        }
        stream.last_change_ms = now_ms;
        stream.last = s.rx_frames;
      }
    }
  }
  /** The watch as one object; `now` adds the wait running now (no frame since) to the longest. */
  Object Describe(const MediaEngineHealth& now, const int64_t now_ms) const {
    Object o;
    o.set("seconds", static_cast<double>(started_ms_ > 0 ? now_ms - started_ms_ : 0) / 1000.0);
    o.set("rx", static_cast<int64_t>(now.rx_audio_frames - std::min(base_rx_, now.rx_audio_frames)));
    o.set("tx", static_cast<int64_t>(now.tx_audio_frames - std::min(base_tx_, now.tx_audio_frames)));
    const int64_t running = last_rx_change_ms_ > 0 ? now_ms - last_rx_change_ms_ : 0;
    o.set("max_gap_ms", std::max(max_gap_ms_, running));
    o.set("since_last_ms", last_rx_change_ms_ > 0 ? running : static_cast<int64_t>(-1));
    std::vector<Value> streams;
    for (const auto& [id, stream] : streams_) {
      Object s;
      s.set("stream", static_cast<int64_t>(id));
      s.set("rx", static_cast<int64_t>(stream.last - std::min(stream.base, stream.last)));
      const int64_t stream_running = stream.last_change_ms > 0 ? now_ms - stream.last_change_ms : 0;
      s.set("max_gap_ms", std::max(stream.max_gap_ms, stream_running));
      streams.push_back(pp::common::ObjectValue(std::move(s)));
    }
    o.set("streams", pp::common::ArrayValue(std::move(streams)));
    return o;
  }

private:
  struct Stream {
    uint64_t base = 0;
    uint64_t last = 0;
    int64_t last_change_ms = 0;
    int64_t max_gap_ms = 0;
  };
  int64_t started_ms_ = 0;
  uint64_t base_rx_ = 0;
  uint64_t base_tx_ = 0;
  uint64_t last_rx_ = 0;
  int64_t last_rx_change_ms_ = 0;
  int64_t max_gap_ms_ = 0;
  std::map<uint32_t, Stream> streams_;
};

// --- The node ---------------------------------------------------------------------------------------------------------

class LabNode {
public:
  explicit LabNode(Options options) : options_(std::move(options)) {}

  bool Start() {
    data_dir_ = std::filesystem::temp_directory_path() / ("pp_comms_lab_" + util::GenerateUuid());
    std::filesystem::create_directories(data_dir_);
    identity_ = std::make_unique<IdentityStore>(data_dir_.string(), "lab");
    if (auto keyed = identity_->SetDek(LabDek()); !keyed) {
      Fail("ready", "identity key: " + keyed.error().message);
      return false;
    }
    auto loaded = identity_->LoadOrCreate();
    if (!loaded) {
      Fail("ready", "identity: " + loaded.error().message);
      return false;
    }
    account_ = loaded->account_id;
    if (!StartMesh()) {
      return false;
    }
    if (options_.live ? !StartLive() : !options_.serve && !StartCalls()) {
      return false;
    }
    Object ready = Event("ready");
    ready.set("ok", true);
    ready.set("peer_id", host_->LocalPeerId());
    ready.set("account", options_.serve && !options_.live ? std::string{} : account_);
    if (options_.live) {
      ready.set("identity_key", Hex(*identity_->GetDeviceMlDsaPublicKey()));
    }
    ready.set("listen", Strings(host_->AdvertisedListenMultiaddrs()));
    Emit(ready);
    return true;
  }

  /** The main loop: the UI's tasks, the inbox, the media watch, and the commands, until quit. */
  void Run() {
    lines_.Start();
    while (true) {
      AppRuntime::RunUITasks();
      PollInbox();
      SampleMedia();
      while (auto line = lines_.Next()) {
        if (!Handle(*line)) {
          return;
        }
      }
      std::this_thread::sleep_for(5ms);
    }
  }

  /** The order a product stops in (abort call media, quiesce, the mesh, the runtime). */
  void Stop() {
    Step("leave");
    if (ui_ && stack_ && stack_->HasActiveLocalCall()) {
      const std::string active = ui_->ActiveCallId();
      if (!active.empty()) {
        ui_->Apply(CallLifecycleEvent::LeaveClicked, active);
        Pump(500ms);
      }
    }
    Step("abort-call-media");
    if (stack_) {
      stack_->AbortCallMediaForShutdown();
    }
    Step("live");
    live_.reset(); // its session leaves the seat before the relay client goes
    Step("quiesce");
    (void)AppRuntime::QuiesceForTeardown(2000ms);
    Step("stop-mesh");
    if (options_.live && host_) {
      connectivity_->InvalidateAsyncOps();
      host_->AbortInflightCircuitRequests();
      media_relay_->ResetRelayClient();
      host_->Stop();
      connectivity_->ResetAfterMeshStop();
    } else if (stack_ && host_) {
      mesh::MeshHost* host = host_.get();
      connectivity_->InvalidateAsyncOps();
      stack_->PrepareForMeshStop([host]() { host->AbortInflightCircuitRequests(); });
      media_relay_->ResetRelayClient();
      host_->Stop();
      stack_->FinishMeshStop();
      connectivity_->ResetAfterMeshStop();
    } else if (host_) {
      host_->Stop();
    }
    Step("call-stack");
    if (stack_) {
      stack_->Shutdown();
    }
    network_.reset(); // the stack let it go; before the mesh's objects are cleared
    Step("runtime");
    if (media_relay_) {
      media_relay_->Clear();
    }
    if (connectivity_) {
      connectivity_->Clear();
    }
    AppRuntime::Shutdown();
    ui_.reset();
    stack_.reset();
    host_.reset();
    media_relay_.reset();
    connectivity_.reset();
    identity_.reset();
    contacts_.reset();
    store_.reset();
    std::error_code ec;
    std::filesystem::remove_all(data_dir_, ec);
    AppRuntime::ShutdownUI();
  }

private:
  /** The teardown step now running, in the log: a stop that hangs says where. */
  static void Step(const char* step) { std::cerr << "lab-node stop: " << step << " at_ms=" << NowMs() << std::endl; }

  bool StartMesh() {
    auto secret = identity_->GetDeviceMlDsaPrivateKey();
    auto pub = identity_->GetDeviceMlDsaPublicKey();
    if (!secret || !pub) {
      Fail("ready", "device keys");
      return false;
    }
    mesh::MeshHostConfig config;
    config.mesh_enabled = true;
    config.amp_udp_port = options_.port;
    config.host.device_ml_dsa_private_key = std::move(*secret);
    config.host.device_ml_dsa_public_key = std::move(*pub);
    config.bootstrap_peers = options_.seeds;
    if (options_.serve) {
      config.services.circuit_relay = true;
      config.services.media_relay = true;
      config.role = mesh::MeshRole::ServingNode;
    }
    host_ = std::make_unique<mesh::MeshHost>(AppRuntimeMeshExecutors(), MetricsRegistry::Global());
    protocols_ = host_->AdvertiseProtocols(ProductMeshProtocols());
    if (auto started = host_->Start(config); !started) {
      Fail("ready", "mesh start: " + started.error().message);
      return false;
    }
    return true;
  }

  /** The mesh's connectivity and media relay client, wired, the seeds dialable (the calls' and the live mode's). */
  void StartRelayClient() {
    mesh_config_.bootstrap_peers = options_.seeds;
    // The lab's devices disclose their addresses to anyone (traversal is what it checks), as a product configured so.
    mesh_config_.direct_connections = mesh::DirectAudience::Everyone;
    connectivity_ = std::make_unique<mesh::MeshConnectivity>();
    media_relay_ = std::make_unique<mesh::MeshMediaRelay>(*connectivity_);
    connectivity_->SetDeps(mesh::MeshConnectivityDeps{[this]() { return host_.get(); }, [](const std::string&) {},
                                                      [this](const std::string& key, const std::string& multiaddr) {
                                                        (void)host_->RegisterEndpoint(key, multiaddr);
                                                      }});
    connectivity_->SetHopPolicy(SeedPolicy());
  }

  void RegisterSeeds() {
    if (auto* dial = connectivity_->Dial()) {
      for (const auto& seed : options_.seeds) {
        (void)dial->RegisterEndpoint(PeerIdOf(seed), seed);
      }
    }
  }

  /** The live mode: the relay client wired, and the product on it, signing with the device's key. */
  bool StartLive() {
    auto secret = identity_->GetDeviceMlDsaPrivateKey();
    auto public_key = identity_->GetDeviceMlDsaPublicKey();
    if (!secret || !public_key) {
      Fail("ready", "device key");
      return false;
    }
    StartRelayClient();
    connectivity_->Wire();
    media_relay_->Wire();
    RegisterSeeds();
    live_ = std::make_unique<LabLive>(*media_relay_, account_, std::move(*secret), std::move(*public_key), Emit);
    return true;
  }

  bool StartCalls() {
    std::filesystem::create_directories(InboxOf(account_));
    store_ = std::make_unique<InMemoryConversationStore>();
    (void)store_->ListThreads();
    contacts_ = std::make_unique<ContactsStore>(data_dir_.string());

    StartRelayClient();
    auto mesh_config = std::make_shared<const MeshConfig>(mesh_config_);

    // Before the stack: its engine takes the process's default devices when it is made.
    audio_ = std::make_unique<LabAudio>(options_.audio, [](const Object& line) { Emit(line); });
    if (std::string error; !audio_->Install(&error)) {
      Fail("ready", "audio: " + error);
      return false;
    }
    stack_ = std::make_unique<CallStack>();
    if (auto stores = stack_->InitializeStores(InMemoryCallStores()); !stores) {
      Fail("ready", "call stores: " + stores.error().message);
      return false;
    }
    ui_ = std::make_unique<CallUiBackend>(*stack_);

    auto conversation = std::make_shared<FakeLiveSessionConversation>();
    conversation->group_thread = [this](const std::string& group_id) -> std::optional<std::string> {
      const auto it = groups_.find(group_id);
      return it == groups_.end() ? std::nullopt : std::optional<std::string>("group:" + group_id);
    };
    conversation->group_members = [this](const std::string& group_id) -> std::optional<std::set<std::string>> {
      const auto it = groups_.find(group_id);
      return it == groups_.end() ? std::nullopt : std::optional<std::set<std::string>>(it->second);
    };
    // The group's copy (MC002 3): a list with an epoch has a copy state, and a peer's is newer when its epoch is higher
    // (the lab's stand-in for the conversation's statement and changes). Nothing catches up here: a copy behind stays
    // behind, so what a device does while behind lasts the whole call.
    conversation->copy_state = [this](const std::string& group_id) -> std::optional<GroupCopyState> {
      const auto it = group_epochs_.find(group_id);
      return it == group_epochs_.end() ? std::nullopt : std::optional<GroupCopyState>(CopyAt(it->second));
    };
    conversation->compare = [this](const std::string& group_id, const GroupCopyState& theirs,
                                   const std::string& /*peer*/) {
      const auto it = group_epochs_.find(group_id);
      if (it == group_epochs_.end()) {
        return GroupCopyOrder::Unknown;
      }
      const GroupCopyState mine = CopyAt(it->second);
      if (theirs == mine) {
        return GroupCopyOrder::Same;
      }
      return theirs.statement_epoch > mine.statement_epoch ? GroupCopyOrder::Behind : GroupCopyOrder::Ahead;
    };
    conversation->standing = [this](const std::string& group_id,
                                    const std::string& who) -> std::optional<SessionGroupStanding> {
      const auto it = groups_.find(group_id);
      if (it == groups_.end()) {
        return std::nullopt;
      }
      if (!it->second.contains(who)) {
        return SessionGroupStanding{};
      }
      return SessionGroupStanding{.member = true, .may_bring_guest = true};
    };

    CallStackDeps deps;
    deps.chats = calls_binding::MakeCallChats(*store_);
    // A call's summary line, sent: nobody reads it here.
    deps.lines = calls_binding::MakeCallLines(
        *store_,
        [](const std::string& /*thread_id*/, const std::string& /*text*/,
           const SendRelayOptions& /*options*/) -> Roe<ThreadMessage> { return ThreadMessage{}; });
    deps.contacts = contacts_.get();
    deps.account = identity_.get();
    deps.conversation = calls_binding::MakeCallConversation(std::move(conversation));
    deps.inbound = calls_binding::MakeCallInboundPort(controls_);
    deps.prefetch_peer_reachability = [](const std::string&) {};
    deps.sync_mobile_ephemeral_listen = []() {};
    deps.delivery.sync_inbox_from_wake = [](bool) {};
    calls_binding::BindCallControlSends(
        deps.delivery, {.to_peer = [this](const std::string& peer, const ThreadMessage& control,
                                          bool /*urgent*/) -> Roe<void> { return WriteControl(peer, control); }});
    deps.delivery.send_control_to_many = ControlSendsOneByOne(deps.delivery.send_control);
    live::LiveMeshNetwork::Deps mesh_deps;
    mesh_deps.connectivity = connectivity_.get();
    mesh_deps.media_relay = media_relay_.get();
    mesh_deps.host = [this]() -> mesh::MeshHost* { return host_.get(); };
    mesh_deps.set_on_relay_chosen = live::LiveMeshNetwork::RelayChosenSlotOf(*connectivity_);
    mesh_deps.mesh_config = [mesh_config]() { return mesh_config; };
    mesh_deps.list_directory_nodes = [this]() { return SeedNodes(); };
    mesh_deps.list_dht_nodes = []() { return std::vector<mesh::MeshDirectoryNode>{}; };
    mesh_deps.seed_dial_ok = []() { return true; };
    auto network = live::LiveMeshNetwork::Make(std::move(mesh_deps));
    if (!network) {
      Fail("ready", "live's binding: " + network.error().message);
      return false;
    }
    network_ = std::move(*network);
    deps.network = network_.get();
    stack_->BuildSessions(deps);
    if (!ui_->Available()) {
      Fail("ready", "the call stack did not build");
      return false;
    }
    if (MediaEngine* engine = stack_->Engine()) {
      if (audio_->On()) {
        audio_->Attach(*engine); // the fault backend's devices, the tone on the mic, the hearing check on
      } else {
        engine->SetSkipDeviceOpenForTest(true); // no devices: the engine sends silence, as for a mic that gives none
      }
    }
    stack_->DetachMeshMedia();
    connectivity_->Wire();
    media_relay_->Wire();
    stack_->OnMeshServicesStarted();
    RegisterSeeds();
    return true;
  }

  /** The seeds as every role a reach asks of one (park, seed, introducer), as a product's org seeds. */
  mesh::MeshHopPolicy SeedPolicy() const {
    mesh::MeshHopPolicy policy;
    for (const auto& seed : options_.seeds) {
      mesh::MeshHopCandidate hop;
      hop.peer_id = PeerIdOf(seed);
      hop.multiaddr = seed;
      hop.affinity = mesh::MeshHopAffinity::OrgSeed;
      hop.advertises_circuit_relay = true;
      hop.roles = mesh::kReachRoleRendezvous | mesh::kReachRoleSeed | mesh::kReachRoleIntroducer;
      policy.candidates.push_back(std::move(hop));
    }
    return policy;
  }

  /** The seeds as a directory lists serving nodes: each relays circuits and media. */
  std::vector<mesh::MeshDirectoryNode> SeedNodes() const {
    std::vector<mesh::MeshDirectoryNode> nodes;
    for (const auto& seed : options_.seeds) {
      mesh::MeshDirectoryNode node;
      node.peer_id = PeerIdOf(seed);
      node.multiaddrs = {seed};
      node.circuit_relay = true;
      node.media_relay = true;
      nodes.push_back(std::move(node));
    }
    return nodes;
  }

  // --- Call control's stand-in delivery: a file per message in the peer's inbox folder ------------------------------

  /**
   * An account id as a file name's part: letters, digits and '-' kept, anything else '_'. The inboxes are kept with the
   * lab's logs, and an uploaded artifact refuses a ':' (the account ids' "account:" prefix) and the like.
   */
  static std::string FileSafe(std::string name) {
    std::replace_if(
        name.begin(), name.end(), [](char c) { return !std::isalnum(static_cast<unsigned char>(c)) && c != '-'; }, '_');
    return name;
  }

  std::filesystem::path InboxOf(const std::string& account) const {
    return options_.inbox / ("inbox-" + FileSafe(account));
  }

  Roe<void> WriteControl(const std::string& peer, const ThreadMessage& control) {
    if (peer.empty()) {
      return Error("call control without a peer");
    }
    Object message;
    message.set("id", control.id);
    message.set("thread_id", control.thread_id);
    message.set("text", control.text);
    message.set("content_type", static_cast<int64_t>(control.content_type));
    message.set("payload_json", control.payload_json);
    message.set("timestamp", static_cast<int64_t>(control.timestamp));
    Object file;
    file.set("sender", account_);
    file.set("message", message);
    const std::filesystem::path inbox = InboxOf(peer);
    std::error_code ec;
    std::filesystem::create_directories(inbox, ec);
    std::ostringstream name;
    name << std::setw(16) << std::setfill('0') << util::NowUnixMs() << "-" << std::setw(8) << ++sent_ << "-"
         << FileSafe(account_.substr(0, std::min<size_t>(account_.size(), 12)));
    const std::filesystem::path tmp = inbox / (name.str() + ".tmp");
    {
      std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
      out << pp::common::DumpJson(file);
      if (!out) {
        return Error("control write failed: " + tmp.string());
      }
    }
    std::filesystem::rename(tmp, inbox / (name.str() + ".json"), ec); // atomic: a reader never sees half a file
    if (ec) {
      return Error("control rename failed: " + ec.message());
    }
    return {};
  }

  void PollInbox() {
    if (options_.serve || options_.live) {
      return;
    }
    const int64_t now = NowMs();
    if (now < next_inbox_poll_ms_) {
      return;
    }
    next_inbox_poll_ms_ = now + 50;
    std::error_code ec;
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(InboxOf(account_), ec)) {
      if (entry.path().extension() == ".json") {
        files.push_back(entry.path());
      }
    }
    std::sort(files.begin(), files.end());
    for (const auto& path : files) {
      std::ifstream in(path, std::ios::binary);
      std::stringstream buf;
      buf << in.rdbuf();
      in.close();
      std::filesystem::remove(path, ec);
      auto file = pp::common::TryParseObject(buf.str());
      const Object* message = file ? file->getObject("message") : nullptr;
      if (!message) {
        continue;
      }
      ThreadMessage msg;
      msg.id = message->getString("id").value_or(util::GenerateUuid());
      msg.thread_id = message->getString("thread_id").value_or("");
      msg.text = message->getString("text").value_or("");
      msg.payload_json = message->getString("payload_json").value_or("");
      msg.content_type = static_cast<ChatContentType>(message->getNonNegInt("content_type").value_or(0));
      msg.timestamp = static_cast<int64_t>(message->getNonNegInt("timestamp").value_or(0));
      if (msg.timestamp <= 0) {
        msg.timestamp = util::NowUnixMs();
      }
      const std::string sender = file->getString("sender").value_or("");
      msg.sender_contact_id = sender;
      // A product's delivery hands what arrives to its control family off the UI thread.
      AppRuntime::PostWorkerBackground([this, msg = std::move(msg), sender]() mutable {
        const auto family = controls_.Find(msg);
        if (!family || !family->apply) {
          return;
        }
        if (auto applied = family->apply(msg, SystemControlContext{sender, std::nullopt, std::nullopt}); !applied) {
          std::cerr << "inbound control: " << applied.error().message << std::endl;
        }
      });
    }
  }

  // --- Commands ---------------------------------------------------------------------------------------------------

  /** One command line; false on quit. */
  bool Handle(const std::string& line) {
    std::cerr << "lab-node cmd: " << line << std::endl;
    auto parsed = pp::common::TryParseObject(line);
    if (!parsed) {
      Fail("error", "not a JSON object: " + line);
      return true;
    }
    const Object& cmd = *parsed;
    const std::string name = cmd.getString("cmd").value_or("");
    if (name == "quit") {
      return false;
    }
    if (name == "snapshot") {
      Snapshot();
    } else if (live_) {
      if (LabLive::Takes(name)) {
        live_->Handle(name, cmd);
      } else {
        Fail(name, "the live mode takes no calls");
      }
    } else if (options_.serve) {
      Fail(name, "a serving node takes no calls");
    } else if (name == "contact") {
      Contact(cmd);
    } else if (name == "group") {
      Group(cmd);
    } else if (name == "call") {
      Call(cmd);
    } else if (name == "accept" || name == "decline") {
      Answer(name, name == "accept");
    } else if (name == "leave") {
      Leave();
    } else if (name == "watch") {
      Watch();
    } else if (name == "network") {
      NetworkMoved();
    } else if (name == "state") {
      State();
    } else if (LabAudio::Takes(name)) {
      audio_->Handle(name, cmd, stack_->Engine());
    } else {
      Fail("error", "unknown command: " + name);
    }
    return true;
  }

  void Contact(const Object& cmd) {
    const std::string account = cmd.getString("account").value_or("");
    const std::string peer = cmd.getString("peer").value_or("");
    const std::string multiaddr = cmd.getString("multiaddr").value_or("");
    if (account.empty() || peer.empty()) {
      Fail("contact", "a contact needs account and peer");
      return;
    }
    pp::core::Contact contact;
    contact.id = util::GenerateUuid();
    contact.display_name = account;
    contact.ids.push_back({core::ContactIdKind::Account, account, true});
    contact.ids.push_back({core::ContactIdKind::PeerId, peer, true});
    if (!multiaddr.empty()) {
      contact.multiaddrs.push_back(multiaddr);
    }
    PromoteFlatFieldsToNested(contact);
    SyncContactMirrors(contact);
    if (auto up = contacts_->Upsert(contact); !up) {
      Fail("contact", up.error().message);
      return;
    }
    stack_->RunOnOwner([account, peer](CallDevice& calls) { calls.NoteMeshPeerIdForRelay(account, peer); });
    if (!multiaddr.empty()) {
      if (auto* dial = connectivity_->Dial()) {
        (void)dial->RegisterEndpoint(peer, multiaddr);
      }
    }
    // The 1:1 thread a call to them starts from.
    Thread thread;
    thread.id = "dm:" + account;
    thread.kind = ThreadKind::Direct;
    thread.channel = ThreadChannel::E2ePublic;
    thread.title = account;
    thread.updated_at = util::NowUnixMs();
    thread.peer_identity_kind = ContactIdKindToString(core::ContactIdKind::Account);
    thread.peer_identity_value = account;
    thread.participant_contact_ids = {account_, account};
    (void)store_->UpsertThread(thread);
    Object o = Event("contact");
    o.set("ok", true);
    Emit(o);
  }

  void Group(const Object& cmd) {
    const std::string group_id = cmd.getString("group_id").value_or("");
    std::vector<std::string> members = StringsOf(cmd, "members");
    if (group_id.empty() || members.empty()) {
      Fail("group", "a group needs group_id and members");
      return;
    }
    std::set<std::string> roster(members.begin(), members.end());
    roster.insert(account_);
    groups_[group_id] = roster;
    if (const auto epoch = cmd.getIf<int64_t>("epoch"); epoch && *epoch > 0) {
      group_epochs_[group_id] = static_cast<uint64_t>(*epoch);
    } else if (const auto epoch_d = cmd.getIf<double>("epoch"); epoch_d && *epoch_d > 0) {
      group_epochs_[group_id] = static_cast<uint64_t>(*epoch_d);
    } else {
      group_epochs_.erase(group_id);
    }
    Thread thread;
    thread.id = "group:" + group_id;
    thread.kind = ThreadKind::Group;
    thread.channel = ThreadChannel::E2ePublic;
    thread.title = group_id;
    thread.group_id = group_id;
    thread.updated_at = util::NowUnixMs();
    thread.participant_contact_ids.assign(roster.begin(), roster.end());
    (void)store_->UpsertThread(thread);
    Object o = Event("group");
    o.set("ok", true);
    Emit(o);
  }

  void Call(const Object& cmd) {
    const std::vector<std::string> to = StringsOf(cmd, "to");
    const std::string group_id = cmd.getString("group_id").value_or("");
    if (to.empty()) {
      Fail("call", "a call needs someone to call");
      return;
    }
    const std::string thread = group_id.empty() ? "dm:" + to.front() : "group:" + group_id;
    std::optional<Roe<CallSession>> started;
    ui_->StartCall(thread, false, to, [&started](Roe<CallSession> result) { started = std::move(result); });
    const int64_t until = NowMs() + 10'000;
    while (!started && NowMs() < until) {
      Pump(5ms);
    }
    if (!started) {
      Fail("call", "the call did not start");
      return;
    }
    if (!*started) {
      Fail("call", started->error().message);
      return;
    }
    seen_calls_.insert((*started)->call_id);
    Object o = Event("call");
    o.set("ok", true);
    o.set("call_id", (*started)->call_id);
    Emit(o);
  }

  void Answer(const std::string& what, const bool accept) {
    auto pending = ui_->TopPendingInvite();
    if (!pending || !pending->has_value()) {
      Fail(what, "nothing rings");
      return;
    }
    const std::string call_id = (*pending)->call_id;
    seen_calls_.insert(call_id);
    ui_->Apply(CallLifecycleEvent::InviteSeen, call_id);
    ui_->Apply(accept ? CallLifecycleEvent::AcceptClicked : CallLifecycleEvent::DeclineClicked, call_id);
    Object o = Event(what);
    o.set("ok", true);
    o.set("call_id", call_id);
    Emit(o);
  }

  void Leave() {
    const std::string active = ui_->ActiveCallId();
    if (active.empty()) {
      Fail("leave", "no active call");
      return;
    }
    ui_->Apply(CallLifecycleEvent::LeaveClicked, active);
    Object o = Event("leave");
    o.set("ok", true);
    o.set("call_id", active);
    Emit(o);
  }

  void Watch() {
    if (MediaEngine* engine = stack_->Engine()) {
      watch_.Reset(engine->HealthSnapshot(), NowMs());
    }
    Object o = Event("watch");
    o.set("ok", true);
    Emit(o);
  }

  /** The device's network moved (a new attachment): what a product's network monitor tells the mesh and the calls. */
  void NetworkMoved() {
    mesh::LocalNetworkChange local;
    local.was_online = true;
    local.online = true;
    local.attachment_changed = true;
    host_->OnLocalNetworkChanged(local);
    NetworkChange change;
    change.generation = ++network_generation_;
    change.previous.online = true;
    change.previous.fingerprint = "lab:" + std::to_string(network_generation_ - 1);
    change.current.online = true;
    change.current.fingerprint = "lab:" + std::to_string(network_generation_); // another attachment
    network_->OnLocalNetworkChanged(change.current, &local);
    Object o = Event("network");
    o.set("ok", true);
    Emit(o);
  }

  void SampleMedia() {
    if (!stack_) {
      return;
    }
    const int64_t now = NowMs();
    if (now < next_sample_ms_) {
      return;
    }
    next_sample_ms_ = now + 10;
    if (MediaEngine* engine = stack_->Engine()) {
      watch_.Sample(engine->HealthSnapshot(), now);
    }
  }

  /** What the call shows: the screen's state, each call's state and end, the people, the frames. */
  void State() {
    const std::shared_ptr<const CallUiState> state = ui_->State();
    Object o = Event("state");
    o.set("ok", true);
    o.set("phase", CallPhaseName(state->phase));
    o.set("active_call_id", state->active_call_id);
    o.set("media_status", CallMediaStatusName(state->media_status));
    o.set("media_take", LivePathTakeName(state->media_take));
    o.set("media_path", CallMediaPathName(state->media_path));
    o.set("path_kind", state->media_path_kind);
    o.set("recovery", CallRecoveryName(state->recovery));
    o.set("last_error_key", state->last_error_key);
    o.set("alone_until_ms", state->alone_until_ms); // V053: the last one in a group call waits for the others
    if (auto pending = ui_->TopPendingInvite(); pending && pending->has_value()) {
      o.set("ringing", (*pending)->call_id);
      seen_calls_.insert((*pending)->call_id);
    } else {
      o.set("ringing", std::string{});
    }
    std::optional<MediaEngineHealth> health;
    if (MediaEngine* engine = stack_->Engine()) {
      health = engine->HealthSnapshot();
    }
    std::vector<Value> people;
    for (const LiveParticipantView& person : state->session.participants) {
      Object p;
      p.set("id", person.id);
      p.set("stream", static_cast<int64_t>(person.stream_id));
      p.set("quiet", person.hearing != LiveHearing::Heard);
      p.set("hearing", std::string(LiveHearingName(person.hearing)));
      if (audio_->On() && health) {
        p.set("heard", Heard(*health, person.stream_id)); // the hearing check: their tone in what this device plays
      }
      people.push_back(pp::common::ObjectValue(std::move(p)));
    }
    o.set("participants", pp::common::ArrayValue(std::move(people)));
    o.set("roster", pp::common::ArrayValue(Roster(state->active_call_id)));
    if (!state->active_call_id.empty()) {
      seen_calls_.insert(state->active_call_id); // a call this device joined without placing or answering it (a merge)
    }
    o.set("calls", pp::common::ArrayValue(CallStates()));
    if (health) {
      Object media;
      media.set("running", health->engine_running);
      media.set("tx", static_cast<int64_t>(health->tx_audio_frames));
      media.set("rx", static_cast<int64_t>(health->rx_audio_frames));
      std::vector<Value> streams;
      for (const MediaStreamHealth& s : health->streams) {
        Object stream;
        stream.set("stream", static_cast<int64_t>(s.stream_id));
        stream.set("rx", static_cast<int64_t>(s.rx_frames));
        if (audio_->On()) {
          stream.set("heard", Heard(*health, s.stream_id));
        }
        streams.push_back(pp::common::ObjectValue(std::move(stream)));
      }
      media.set("streams", pp::common::ArrayValue(std::move(streams)));
      media.set("watch", watch_.Describe(*health, NowMs()));
      if (audio_->On()) {
        // What the speaker played (the user's ear), and what the engine says of the audio (I2's read-out).
        media.set("played", audio_->Played());
        Object says;
        says.set("os_has_session", health->os_has_session);
        says.set("capture_available", health->capture_available);
        says.set("capture_lost", health->capture_lost);
        says.set("mic_missing_ms", health->mic_missing_ms);
        says.set("mic_silent_ms", health->mic_silent_ms);
        says.set("reconcile_device", health->reconcile_device);
        media.set("says", says);
      }
      o.set("media", media);
    }
    Emit(o);
  }

  /**
   * The active call's rows but this device's own: each one's state and, in a group's call, what the screen labels them
   * by this device's copy of the group's list (MC002 7: member, guest, unverified).
   */
  std::vector<Value> Roster(const std::string& call_id) {
    std::vector<Value> out;
    if (call_id.empty()) {
      return out;
    }
    std::optional<std::string> group_id;
    if (auto active = ui_->ActiveLocalCall(); active && active->has_value() && (*active)->call_id == call_id) {
      group_id = (*active)->origin_group_id;
    }
    const bool group_call = group_id && !group_id->empty();
    auto rows = ui_->ListParticipants(call_id);
    if (!rows) {
      return out;
    }
    for (const CallParticipant& row : *rows) {
      if (row.identity == account_) {
        continue;
      }
      const CallMembership membership = CallMembershipOf(
          group_call, row.brought_by,
          group_call ? ui_->GroupStanding(*group_id, row.identity) : std::optional<CallGroupStanding>{});
      Object o;
      o.set("id", row.identity);
      o.set("state", ParticipantStateName(row.state));
      o.set("membership", MembershipName(membership));
      out.push_back(pp::common::ObjectValue(std::move(o)));
    }
    return out;
  }

  static const char* ParticipantStateName(CallParticipantState state) {
    switch (state) {
      case CallParticipantState::Invited:
        return "Invited";
      case CallParticipantState::Ringing:
        return "Ringing";
      case CallParticipantState::Joined:
        return "Joined";
      case CallParticipantState::Left:
        return "Left";
      case CallParticipantState::Declined:
        return "Declined";
      case CallParticipantState::Missed:
        return "Missed";
      case CallParticipantState::Removed:
        return "Removed";
    }
    return "Unknown";
  }

  static const char* MembershipName(CallMembership membership) {
    switch (membership) {
      case CallMembership::Member:
        return "member";
      case CallMembership::Guest:
        return "guest";
      case CallMembership::Unverified:
        return "unverified";
    }
    return "unknown";
  }

  /** A copy of a group's list at `epoch` (the hash a fixed hex digit: two devices at one epoch hold the same). */
  static GroupCopyState CopyAt(uint64_t epoch) {
    return GroupCopyState{.statement_epoch = epoch, .changes_hash = std::string(64, "0123456789abcdef"[epoch % 16])};
  }

  /** Each call this node placed or saw ring: its state and, once ended, why. */
  std::vector<Value> CallStates() {
    struct Row {
      std::string id;
      std::string state;
      std::string end_reason;
    };
    std::vector<Row> rows;
    const std::vector<std::string> ids(seen_calls_.begin(), seen_calls_.end());
    stack_->RunOnOwner([&rows, &ids](CallDevice& calls) {
      for (const std::string& id : ids) {
        if (const LiveCall* call = calls.Live().Find(id)) {
          rows.push_back(Row{id, LiveCallStateName(call->State()),
                             call->State() == LiveCallState::Ended ? LiveCallEndReasonName(call->EndReason()) : ""});
        } else {
          rows.push_back(Row{id, "Gone", ""});
        }
      }
    });
    std::vector<Value> out;
    for (const Row& row : rows) {
      Object o;
      o.set("call_id", row.id);
      o.set("state", row.state);
      o.set("end_reason", row.end_reason);
      out.push_back(pp::common::ObjectValue(std::move(o)));
    }
    return out;
  }

  void Snapshot() {
    const mesh::MeshOperatorSnapshot snap = host_->OperatorSnapshot();
    Object o = Event("snapshot");
    o.set("ok", true);
    o.set("running", snap.running);
    o.set("links", static_cast<int64_t>(snap.links));
    o.set("circuit_relay", snap.serving.circuit_relay);
    o.set("media_relay", snap.serving.media_relay);
    if (snap.media_relay) {
      o.set("relay_sessions", static_cast<int64_t>(snap.media_relay->active_sessions));
      o.set("relay_participants", static_cast<int64_t>(snap.media_relay->active_participants));
    }
    Emit(o);
  }

  void Pump(const std::chrono::milliseconds for_ms) {
    const int64_t until = NowMs() + for_ms.count();
    do {
      AppRuntime::RunUITasks();
      PollInbox();
      SampleMedia();
      std::this_thread::sleep_for(5ms);
    } while (NowMs() < until);
  }

  Options options_;
  std::filesystem::path data_dir_;
  std::string account_;
  Lines lines_;
  /** The stack binds its call-control family here and unbinds it on teardown: declared before the stack. */
  SystemControlRegistry controls_;
  std::unique_ptr<IdentityStore> identity_;
  std::unique_ptr<InMemoryConversationStore> store_;
  std::unique_ptr<ContactsStore> contacts_;
  MeshConfig mesh_config_;
  std::unique_ptr<mesh::MeshHost> host_;
  /** The product's protocols, advertised on the mesh's links while this lasts (MB003). */
  mesh::MeshRegistration protocols_;
  // Outlive the stack (connectivity first: the relay client is built on it).
  std::unique_ptr<mesh::MeshConnectivity> connectivity_;
  std::unique_ptr<mesh::MeshMediaRelay> media_relay_;
  /** Live on this node's mesh, lent to the calls' stack (null in a `--live` node: no calls). */
  std::unique_ptr<live::LiveMeshNetwork> network_;
  /** The devices and the emulated phone (--tone, --phone): outlive the stack's engine. */
  std::unique_ptr<LabAudio> audio_;
  std::unique_ptr<CallStack> stack_;
  std::unique_ptr<CallUiBackend> ui_;
  /** The live mode's product (--live; instead of the call stack). */
  std::unique_ptr<LabLive> live_;
  /** Groups this device is in: their members (itself included). Read on the calls owner, written before a call. */
  std::map<std::string, std::set<std::string>> groups_;
  /** The epoch of this device's copy of each group's list that has one (`group`'s `epoch`); read and written as groups_. */
  std::map<std::string, uint64_t> group_epochs_;
  std::set<std::string> seen_calls_;
  MediaWatch watch_;
  uint64_t sent_ = 0;
  uint64_t network_generation_ = 0;
  int64_t next_inbox_poll_ms_ = 0;
  int64_t next_sample_ms_ = 0;
};

} // namespace
} // namespace pp::calls

int main(int argc, char** argv) {
  pp::calls::Options options;
  if (!pp::calls::ParseArgs(argc, argv, options)) {
    return 2;
  }
  using namespace std::chrono_literals;
  pp::AppRuntime::Initialize(pp::live::MediaSessionsRuntimeConfig());
  pp::AppRuntime::InitializeUI();
  pp::calls::LabNode node(std::move(options));
  if (!node.Start()) {
    std::_Exit(1);
  }
  node.Run();
  // A teardown that hangs must not hold the lab: past its budget the process goes (its log says how far it got).
  std::atomic<bool> stopped{false};
  std::thread watchdog([&stopped]() {
    for (int i = 0; i < 150 && !stopped.load(); ++i) {
      std::this_thread::sleep_for(100ms);
    }
    if (!stopped.load()) {
      std::cerr << "teardown over its budget: exiting" << std::endl;
      std::_Exit(3);
    }
  });
  node.Stop();
  stopped.store(true);
  watchdog.join();
  // Past the orderly stop, the process goes at once: static destructors after a call wait on threads nothing joins
  // (seen on a serving node: 20 s), which the lab must not wait out.
  std::cout.flush();
  std::cerr << "lab-node stop: done" << std::endl;
  std::_Exit(0);
}

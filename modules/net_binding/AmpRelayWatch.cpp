#include "net_binding/AmpRelayWatch.h"

#include "net_binding/AmpLane.h"
#include "net_binding/AmpRelayTransport.h"

#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"

#include <algorithm>
#include <mutex>
#include <utility>
#include "common/Logger.h"
#include "common/ValueJson.h"
#include "common/LogText.h"
#include "net_binding/types/Names.h"

namespace pp::net_binding {

namespace {

using Clock = std::chrono::steady_clock;

int64_t SteadyNowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

/** How long a watch's channel may take to open (a call's answer wait, AMP.md § Limits). */
constexpr auto kOpenTimeout = std::chrono::milliseconds(8000);

} // namespace

pp::amp::ChannelPolicy RelayWatchPolicy() {
  pp::amp::ChannelPolicy policy = pp::amp::ControlJsonChannelPolicy();
  policy.read_once = false;
  policy.read_timeout = std::chrono::milliseconds{0};
  policy.keepalive = pp::amp::KeepaliveTier::Warm;
  policy.traffic = AmpTrafficClassOf(IRelayWatch::kLane);
  return policy;
}

struct AmpRelayWatch::State : std::enable_shared_from_this<State> {
  explicit State(Options given)
      : options(std::move(given)), hints(RelayDialHints(options.relay_peer_id, options.hints)) {}

  Options options;
  std::vector<std::string> hints;

  mutable std::mutex mu;
  bool running = false;                             // guarded by mu
  uint64_t generation = 0;                          // guarded by mu: the opening callbacks belong to
  bool watching = false;                            // guarded by mu
  std::shared_ptr<pp::amp::ChannelSession> session; // guarded by mu
  int64_t last_frame_ms = 0;                        // guarded by mu
  int64_t backoff_ms = 0;                           // guarded by mu: 0 after a frame heard
  bool hints_registered = false;                    // guarded by mu

  int64_t Now() const { return options.now_ms ? options.now_ms() : SteadyNowMs(); }

  void OnWorker(std::function<void()> task) const {
    if (options.post_worker) {
      options.post_worker(std::move(task));
    } else {
      task();
    }
  }

  void After(const int64_t ms, std::function<void()> task) const {
    const IoAfter after = options.post_after ? options.post_after : PostAfterOf(options.port->Guest());
    if (after) {
      after(std::chrono::milliseconds(std::max<int64_t>(ms, 1)), std::move(task));
    }
  }

  bool Current(const uint64_t gen) const {
    const std::lock_guard lock(mu);
    return running && gen == generation;
  }

  void Start() {
    uint64_t gen = 0;
    {
      const std::lock_guard lock(mu);
      if (running) {
        return;
      }
      running = true;
      backoff_ms = 0;
      gen = ++generation;
    }
    Open(gen);
  }

  void Stop() {
    std::shared_ptr<pp::amp::ChannelSession> closing;
    {
      const std::lock_guard lock(mu);
      running = false;
      ++generation;
      watching = false;
      closing = std::move(session);
    }
    if (closing) {
      closing->Close();
    }
  }

  /** Opening `gen`: sign a body on the worker, then dial, open, send; nothing waits. */
  void Open(const uint64_t gen) {
    auto self = shared_from_this();
    OnWorker([self, gen] { self->OpenOnWorker(gen); });
  }

  void OpenOnWorker(const uint64_t gen) {
    if (!Current(gen)) {
      return;
    }
    auto body = options.signed_body ? options.signed_body() : Roe<Object>(Error("no watch body"));
    if (!body) {
      logging::getLogger("AmpRelayWatch").warning << "watch not signed: " << body.error().message;
      Fail(gen, false);
      return;
    }
    Object request;
    request.set("op", "watch");
    request.set("body", *body);
    const std::string json = DumpJson(request);

    const std::shared_ptr<PeerPort> port = options.port;
    const std::string peer = options.relay_peer_id;
    bool register_hints = false;
    {
      const std::lock_guard lock(mu);
      register_hints = !hints_registered && !hints.empty();
      hints_registered = true;
    }
    if (register_hints) {
      if (std::optional<pp::amp::AmpGuest> guest = port->Guest()) {
        (void)guest->RegisterEndpoints(peer, hints);
      }
    }
    std::weak_ptr<State> weak = weak_from_this();
    pp::amp::PortHandlers handlers;
    handlers.on_frame = [weak, gen](Roe<std::vector<uint8_t>> frame) {
      auto s = weak.lock();
      if (!s) {
        return false;
      }
      if (!frame) {
        s->Fail(gen, false); // closed: open again
        return false;
      }
      return s->Heard(gen, std::string(frame->begin(), frame->end()));
    };
    // The relay's close, a reset or the link dropping (our own Close comes after `gen` ended: ignored).
    handlers.on_closed = [weak, gen](const pp::amp::ChannelEnd& end) {
      if (auto s = weak.lock(); s && s->Current(gen)) {
        logging::getLogger("AmpRelayWatch").info << "watch on " << pp::logging::LogId(s->options.relay_peer_id)
                                                 << " closed: " << end.text;
        s->Fail(gen, false);
      }
    };
    port->Open(peer, PeerReach::Service, kOpenTimeout, std::move(handlers),
               [weak, gen, json](mesh::MeshPortOpenRoe opened) {
                 auto s = weak.lock();
                 if (!s) {
                   if (opened && opened.value().channel.session) {
                     opened.value().channel.session->Close();
                   }
                   return;
                 }
                 s->Opened(gen, std::move(opened), json);
               });
  }

  /** The channel of `gen` opened (or not): send the watch on it, and hold it. */
  void Opened(const uint64_t gen, mesh::MeshPortOpenRoe opened, const std::string& json) {
    std::shared_ptr<pp::amp::ChannelSession> bound = opened ? opened.value().channel.session : nullptr;
    if (!Current(gen)) {
      if (bound) {
        bound->Close();
      }
      return;
    }
    if (!bound || !bound->Send(std::vector<uint8_t>(json.begin(), json.end()))) {
      if (bound) {
        bound->Close();
      }
      Fail(gen, false);
      return;
    }
    {
      const std::lock_guard lock(mu);
      if (!running || gen != generation) {
        bound->Close();
        return;
      }
      session = std::move(bound);
      watching = true;
      last_frame_ms = Now();
    }
    if (options.on_mail) {
      OnWorker(options.on_mail); // mail may have come while no watch was held
    }
    CheckSilenceAfter(gen, options.silence_ms);
  }

  /** A frame of `gen`'s watch: whether to keep reading. */
  bool Heard(const uint64_t gen, const std::string& frame) {
    if (!Current(gen)) {
      return false;
    }
    const auto root = TryParseObject(frame);
    if (root && root->contains("status")) {
      // Refused: answered like any call, then closed.
      auto answer = ReadRelayAmpAnswer(frame);
      const bool client_error = answer && answer->status >= 400 && answer->status < 500;
      logging::getLogger("AmpRelayWatch").warning << "watch refused by " << pp::logging::LogId(options.relay_peer_id)
                                                  << ": " << (answer ? answer->body : frame);
      if (answer && options.on_refused) {
        OnWorker([on_refused = options.on_refused, answer = *answer] { on_refused(answer); });
      }
      Fail(gen, client_error);
      return false;
    }
    {
      const std::lock_guard lock(mu);
      last_frame_ms = Now();
      backoff_ms = 0;
    }
    if (root && root->getString("op").value_or("") == "mail" && options.on_mail) {
      OnWorker(options.on_mail);
    }
    return true;
  }

  void CheckSilenceAfter(const uint64_t gen, const int64_t ms) {
    std::weak_ptr<State> weak = weak_from_this();
    After(ms, [weak, gen] {
      if (auto s = weak.lock()) {
        s->CheckSilence(gen);
      }
    });
  }

  void CheckSilence(const uint64_t gen) {
    int64_t quiet = 0;
    {
      const std::lock_guard lock(mu);
      if (!running || gen != generation) {
        return;
      }
      quiet = Now() - last_frame_ms;
    }
    if (quiet >= options.silence_ms) {
      logging::getLogger("AmpRelayWatch").info << "watch on " << pp::logging::LogId(options.relay_peer_id)
                                               << " silent: opening again";
      Fail(gen, false);
    } else {
      CheckSilenceAfter(gen, options.silence_ms - quiet);
    }
  }

  /** `gen` ended: close it and open again after the back-off (the longest after a 4xx refusal). */
  void Fail(const uint64_t gen, const bool longest) {
    std::shared_ptr<pp::amp::ChannelSession> closing;
    int64_t delay = 0;
    uint64_t next = 0;
    {
      const std::lock_guard lock(mu);
      if (!running || gen != generation) {
        return;
      }
      next = ++generation;
      watching = false;
      closing = std::move(session);
      backoff_ms = longest           ? options.max_retry_ms
                   : backoff_ms == 0 ? options.first_retry_ms
                                     : std::min(backoff_ms * 2, options.max_retry_ms);
      delay = backoff_ms;
    }
    if (closing) {
      closing->Close();
    }
    std::weak_ptr<State> weak = weak_from_this();
    After(delay, [weak, next] {
      if (auto s = weak.lock()) {
        s->Open(next);
      }
    });
  }
};

AmpRelayWatch::AmpRelayWatch(Options options) : state_(std::make_shared<State>(std::move(options))) {}

AmpRelayWatch::AmpRelayWatch(std::shared_ptr<PeerPort> port, RelayWatchOptions options)
    : AmpRelayWatch(Options{std::move(options), std::move(port)}) {}

AmpRelayWatch::~AmpRelayWatch() {
  Stop();
}

void AmpRelayWatch::Start() {
  if (state_->options.port == nullptr || state_->options.relay_peer_id.empty()) {
    logging::getLogger("AmpRelayWatch").warning << "watch not started: no port or PeerId";
    return;
  }
  state_->Start();
}

void AmpRelayWatch::Stop() {
  state_->Stop();
}

bool AmpRelayWatch::Watching() const {
  const std::lock_guard lock(state_->mu);
  return state_->watching;
}

} // namespace pp::net_binding

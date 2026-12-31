#pragma once

#include "peer_rpc/PeerPort.h"

#include "amp/L3/ChannelPolicy.h"
#include "amp/link/ProtocolPort.h"
#include "amp/link/InboundReply.h"

#include "common/CodedFailure.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "peer_rpc/types/Names.h"

namespace pp::peer_rpc {

/**
 * One request, one answer, to a peer on a PeerPort: what comms' request transports (chat, account cards, chat history,
 * chat blobs, relay calls) and an app capability's own (a broadcast, say) share beyond their port. A request opens a
 * channel to a PeerId, sends its frames and takes the first frame the peer sends back; the server reads a request's
 * frames, answers on the worker and the channel closes after its reply. Each protocol keeps its own wire: its policies,
 * its frames, its timeout.
 */

/** Why a request has no answer. */
enum class PeerRpcErr {
  /** No channel: no port or PeerId, or the open failed (PeerRpcFailure::open holds the port's own failure). */
  NotOpened,
  /** A request frame did not go out. */
  NotSent,
  /** The channel ended, or its read failed, before an answer. */
  NoAnswer,
  /** No answer by the request's deadline. */
  TimedOut,
};

struct PeerRpcFailure : pp::CodedFailure<PeerRpcErr> {
  /** The port's failure when the open failed (a transport maps its code: no address, busy, refused …). */
  std::optional<pp::amp::PortOpenFailure> open;

  static PeerRpcFailure Of(PeerRpcErr e, std::string detail, std::optional<pp::amp::PortOpenFailure> open = {});
};

using PeerRpcRoe = pp::ResultOrError<std::vector<uint8_t>, PeerRpcFailure>;

/** A PeerReach its caller said: there is none by default, so a request that says none does not compile. */
class StatedPeerReach {
public:
  StatedPeerReach(PeerReach reach) : reach_(reach) {} // NOLINT(google-explicit-constructor): it is a PeerReach
  operator PeerReach() const { return reach_; }       // NOLINT(google-explicit-constructor)

private:
  PeerReach reach_;
};

struct PeerRpcRequest {
  /** Opens go by PeerId only (PeerTargets resolves a key first). */
  std::string peer_id;
  /** Whether the peer may be dialed, and so learn our address, or is asked over a link that is up only. */
  StatedPeerReach reach;
  /** Sent in order once the channel opens (most requests are one frame; a blob push is its request, then its bytes). */
  std::vector<std::vector<uint8_t>> frames;
  /** The whole request: the open (its reach included) and the answer. */
  std::chrono::milliseconds timeout{0};
};

/**
 * Ask `request.peer_id` on `port`: `done` once, with the first frame the peer answers or why there is none — on the io
 * lane, or at once on the caller for a request that never left (no port, no PeerId). The channel closes with the
 * answer; a channel that ends first answers NoAnswer at once (not at the deadline).
 */
void AskPeer(const std::shared_ptr<PeerPort>& port, PeerRpcRequest request, std::function<void(PeerRpcRoe)> done);

/**
 * AskPeer, waiting for its answer: for a worker, never the io lane (the lane answers). At the deadline the request is
 * settled TimedOut here and its channel closed on the lane, whatever the lane is doing.
 */
PeerRpcRoe AskPeerAndWait(const std::shared_ptr<PeerPort>& port, PeerRpcRequest request);

/** The reply side of a served request: Send (any number), then the channel closes once the last copy goes. */
using PeerRpcReply = amp::InboundReply;

/**
 * Serves one request/answer protocol on a port. Each peer's channel is bound with `inbound_policy` (kept open for the
 * worker's reply: amp::InboundReplyPolicy), its request's frames read on the io lane, then handed to `handler` on the
 * worker (none: inline on the lane) with the link's authenticated PeerId and the reply. The reply reaches the lane
 * through the port: nothing once the port is detached (the mesh stopping), so a late reply never reaches a runtime that
 * is gone. Serving stops at Stop, at Attach of another port, and with the port's wiring (a rewire detaches a mesh port:
 * Attach the new wiring's).
 */
class PeerRpcServer {
public:
  using WorkerPost = std::function<void(std::function<void()>)>;
  /** On the worker: a request's frames, who asked (the link's PeerId), and the reply (dropping it closes the channel). */
  using Handler = std::function<void(std::vector<std::vector<uint8_t>> frames, const std::string& remote_peer_id,
                                     std::shared_ptr<PeerRpcReply> reply)>;
  /**
   * On the io lane, from a request's first frame: how many frames the request has (0: malformed, the channel closes).
   * Unset: one.
   */
  using FrameCount = std::function<size_t(const std::vector<uint8_t>& first)>;

  struct Options {
    pp::amp::ChannelPolicy inbound_policy;
    Handler handler;
    WorkerPost post_worker;
    FrameCount frame_count;
  };

  explicit PeerRpcServer(Options options);
  ~PeerRpcServer(); // Stop
  PeerRpcServer(const PeerRpcServer&) = delete;
  PeerRpcServer& operator=(const PeerRpcServer&) = delete;

  /**
   * Serve on `port` from now on (the previous one stops serving). False when it does not serve: a null port, or the
   * port's Serve refused (another server of the protocol on this node).
   */
  bool Attach(std::shared_ptr<PeerPort> port);
  /** Stop serving; requests already handed to the worker reach the handler no more. Idempotent. */
  void Stop();

private:
  struct State;
  std::shared_ptr<State> state_;
  mutable std::mutex mu_;
  std::shared_ptr<PeerPort> port_; // mu_
};

} // namespace pp::peer_rpc

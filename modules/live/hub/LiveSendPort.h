#pragma once

#include "mesh/l4/media_relay/client/IMediaRelayClient.h"
#include "mesh/l4/shared/MediaFrame.h"

#include <functional>
#include <memory>
#include <mutex>
#include "live/types/Names.h"

namespace pp::live {

/**
 * A leg's way to its transport from the data threads (live-sessions DESIGN § Threads rule 4): what the engine's
 * capture thread hands a sealed frame to, never the transport behind a reference. The owner opens one per transport
 * (a media relay client, a pair bundle) and closes it before that transport goes, in L015's order (detach dependents →
 * rewire → rebind): `Close` waits out a frame being handed over, and from then on `Send` takes nothing. Shared: a view
 * holds it, and a send in flight holds it. Any thread; a frame holds the lock only while the transport takes it (it
 * posts and returns).
 */
class LiveSendPort {
public:
  using SendFn = std::function<bool(const mesh::MediaDataFrame&)>;
  /** The data track (TC009): ask the transport for a sender's data frames again. */
  using AskFn = std::function<bool(uint32_t stream_id, uint16_t channel_id, const std::vector<uint32_t>& seqs)>;
  /** What others ask of this sender's data channels, by channel and seqs. */
  using RepairHandler = std::function<void(uint16_t channel_id, std::vector<uint32_t> seqs)>;
  /** Install (or, with null, remove) the transport's RepairHandler. */
  using WatchFn = std::function<void(RepairHandler)>;

  explicit LiveSendPort(SendFn send, AskFn ask = {}, WatchFn watch = {})
      : send_(std::move(send)), ask_(std::move(ask)), watch_(std::move(watch)) {}
  LiveSendPort(const LiveSendPort&) = delete;
  LiveSendPort& operator=(const LiveSendPort&) = delete;

  /** A port onto `relay` (its client session's frames); the owner closes it before the client goes. */
  static std::shared_ptr<LiveSendPort> ToRelay(mesh::IMediaRelayClient& relay);

  /** False: closed, or the transport did not take the frame. */
  bool Send(const mesh::MediaDataFrame& frame);
  /** Ask for a sender's data frames again; false: closed, or the transport asks no repairs. */
  bool Ask(uint32_t stream_id, uint16_t channel_id, const std::vector<uint32_t>& seqs);
  /** The transport tells `handler` what the others ask of this sender (none when it serves no repairs). */
  void WatchRepairs(RepairHandler handler);
  bool IsOpen() const;
  /** No frame reaches the transport once this returns (one on its way is waited out); its repairs are unwatched. */
  void Close();

private:
  mutable std::mutex mu_;
  /** Empty once closed. */
  SendFn send_;
  AskFn ask_;
  WatchFn watch_;
};

} // namespace pp::live

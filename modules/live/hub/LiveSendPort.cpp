#include "live/hub/LiveSendPort.h"

#include <utility>
#include "live/types/Names.h"

namespace pp::live {

std::shared_ptr<LiveSendPort> LiveSendPort::ToRelay(mesh::IMediaRelayClient& relay) {
  return std::make_shared<LiveSendPort>(
      [relay = &relay](const mesh::MediaDataFrame& frame) { return static_cast<bool>(relay->SendFrame(frame)); },
      [relay = &relay](const uint32_t stream_id, const uint16_t channel_id, const std::vector<uint32_t>& seqs) {
        return static_cast<bool>(relay->RequestRepair(stream_id, channel_id, seqs));
      },
      [relay = &relay](RepairHandler handler) { relay->SetRepairHandler(std::move(handler)); });
}

bool LiveSendPort::Send(const mesh::MediaDataFrame& frame) {
  std::lock_guard lock(mu_);
  return send_ && send_(frame);
}

bool LiveSendPort::Ask(const uint32_t stream_id, const uint16_t channel_id, const std::vector<uint32_t>& seqs) {
  std::lock_guard lock(mu_);
  return send_ && ask_ && ask_(stream_id, channel_id, seqs);
}

void LiveSendPort::WatchRepairs(RepairHandler handler) {
  std::lock_guard lock(mu_);
  if (send_ && watch_) {
    watch_(std::move(handler));
  }
}

bool LiveSendPort::IsOpen() const {
  std::lock_guard lock(mu_);
  return static_cast<bool>(send_);
}

void LiveSendPort::Close() {
  SendFn closed;
  WatchFn watch;
  {
    std::lock_guard lock(mu_);
    closed = std::move(send_);
    send_ = nullptr;
    ask_ = nullptr;
    watch = std::move(watch_);
    watch_ = nullptr;
  }
  if (watch) {
    watch(nullptr); // the transport tells this sender nothing more
  }
}

} // namespace pp::live

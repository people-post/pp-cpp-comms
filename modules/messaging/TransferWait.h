#pragma once

namespace pp::messaging {

/**
 * Whether automatic downloads wait now, in records' words: they do while a call or a live session is on (pp-specs
 * traffic-classes TC010). The network binding answers it from the transport's budget for the catch-up lane.
 */
class TransferWait {
public:
  virtual ~TransferWait() = default;
  virtual bool AutomaticDownloadsWait() const = 0;
};

} // namespace pp::messaging

#include "live/testing/SealedFrames.h"

#include "mesh/l4/shared/MediaFrame.h"
#include "mesh/media_plane/MediaRelayAttach.h"
#include "mesh/types/MediaChannel.h"

#include <cstdlib>
#include <utility>
#include "live/types/Names.h"

namespace pp::live::live_testing {

mesh::MediaDataFrame SilentAudioFrame(const ByteVector& key, const std::string& context, const uint32_t epoch,
                                      const uint32_t stream, const uint32_t seq) {
  mesh::MediaDataFrame frame;
  frame.stream_id = stream;
  frame.channel_id = mesh::kMediaChannelAudio;
  frame.seq = seq;
  frame.instance = 0x77;
  frame.capture_ts = seq * 40;
  if (!mesh::SealMediaFrame(key, context, epoch, frame, {0xF8})) {
    std::abort(); // a test's key is a whole one
  }
  return frame;
}

Roe<std::vector<uint8_t>> OpenFrame(const ByteVector& key, const std::string& context, const uint32_t epoch,
                                    const mesh::MediaDataFrame& frame) {
  return mesh::OpenMediaFrame(key, context, epoch, frame);
}

void SendSealed(SimRelayClient& client, const ByteVector& key, const std::string& context, const uint32_t epoch,
                const uint32_t stream, const SimPacket& packet) {
  mesh::MediaDataFrame frame;
  frame.stream_id = stream;
  frame.channel_id = packet.channel;
  frame.seq = packet.seq;
  frame.instance = packet.instance;
  frame.capture_ts = packet.capture_ts;
  if (mesh::SealMediaFrame(key, context, epoch, frame, packet.payload)) {
    (void)client.SendFrame(frame);
  }
}

void SeatMemberOn(SimRelayClient& client, SimDial& dial, const std::string& hop_peer_id,
                  const std::string& hop_multiaddr, const std::string& session, std::vector<uint32_t> streams,
                  std::function<void(bool)> done) {
  mesh::MediaRelayAttachPorts ports;
  ports.relay = &client;
  ports.dial = &dial;
  mesh::MediaRelayAttachRequest request;
  request.hop_peer_id = hop_peer_id;
  request.hop_multiaddr = hop_multiaddr;
  request.session_id = session;
  request.auth = session;
  request.quote.session_id = session;
  mesh::AttachToMediaRelayAsync(ports, request, {},
                                [&client, streams = std::move(streams),
                                 done = std::move(done)](mesh::MediaRelayRoe<mesh::MediaRelayAttached> attached) {
                                  bool ok = static_cast<bool>(attached);
                                  if (ok) {
                                    client.StartClientFrameReader();
                                    for (const uint32_t stream : streams) {
                                      ok = static_cast<bool>(client.Subscribe(stream, mesh::kMediaChannelAudio)) && ok;
                                    }
                                  }
                                  done(ok);
                                });
}

} // namespace pp::live::live_testing

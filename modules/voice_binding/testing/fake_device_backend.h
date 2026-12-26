#pragma once

#include "media/MediaDeviceArbiter.h"

#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include "voice_binding/types/Names.h"

namespace pp::voice_binding::voice_test {

/** Backend for the arbiter with no hardware: a mic that gives silence and a speaker that swallows. */
class FakeBackend final : public IMediaDeviceBackend {
public:
  class Mic final : public IAudioEndpoint {
  public:
    int Read(void* dst, int bytes) override {
      std::memset(dst, 0, static_cast<size_t>(bytes));
      return bytes;
    }
    bool Write(const void*, int) override { return false; }
    int Queued() const override { return 0; }
    void Clear() override {}
  };
  class Speaker final : public IAudioEndpoint {
  public:
    int Read(void*, int) override { return 0; }
    bool Write(const void*, int) override { return true; }
    int Queued() const override { return 0; }
    void Clear() override {}
  };
  std::unique_ptr<IAudioEndpoint> OpenAudio(MediaDeviceKind kind, const AudioDeviceFormat&,
                                            const std::function<bool()>&, std::string*) override {
    if (kind == MediaDeviceKind::Mic) {
      return std::make_unique<Mic>();
    }
    return std::make_unique<Speaker>();
  }
};

} // namespace pp::voice_binding::voice_test

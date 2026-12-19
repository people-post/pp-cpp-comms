#pragma once
// The lab node's audio (audio-resilience B1, B5): with --tone N its devices are a fault backend (media_testing) whose
// mic sends the hearing check's tone N (kHearingToneHz) and whose speaker's tone is read back, and the engine's hearing
// check is on, so `state` says who this device hears and the far side says who hears it. With --phone ios|android an
// emulated phone moves those devices, and the node takes the OS's events as commands (B5's table, the emulator's rules
// R1–R18; --rules picks the iOS variants in AudioSequence's words). One per process (AudioSession is process-wide).
//
// Without --tone the node keeps no devices and sends silence (V067), as before.

#include "common/Value.h"

#include <functional>
#include <memory>
#include <string>

namespace pp::media {
class MediaEngine;
} // namespace pp::media

namespace pp::calls {

struct LabAudioOptions {
  /** --tone N: the mic sends kHearingToneHz[N]; -1 (default): no devices. */
  int tone = -1;
  /** --phone ios|android: an emulated phone moves the devices (needs --tone). */
  std::string phone;
  /** --rules: the emulated iPhone's rule variants ("end:never,return:nothing"; AudioSequence's FormatIosRules). */
  std::string rules;
};

/** Checks the options; false with the reason in `error`. */
bool CheckLabAudioOptions(const LabAudioOptions& options, std::string* error);

class LabAudio {
public:
  using EmitFn = std::function<void(const pp::common::Object&)>;

  LabAudio(LabAudioOptions options, EmitFn emit);
  ~LabAudio();
  LabAudio(const LabAudio&) = delete;
  LabAudio& operator=(const LabAudio&) = delete;

  /** Devices on: --tone was given. */
  bool On() const { return options_.tone >= 0; }

  /** Before the call stack builds its engine: the process default arbiter's backend is the fault backend, and the
   *  emulated phone starts. False with `error` (the default arbiter already existed). */
  bool Install(std::string* error);
  /** Once the stack has its engine: the hearing check on. */
  void Attach(pp::media::MediaEngine& engine);

  /** The commands this takes (B5's table). */
  static bool Takes(const std::string& name);
  /** One command; emits its answer (an event named as the command). `engine` may be null (no call stack). */
  void Handle(const std::string& name, const pp::common::Object& cmd, pp::media::MediaEngine* engine);

  /** What this device's speaker played: the tone heard (0: none) and its level. */
  pp::common::Object Played() const;

private:
  struct Phone;

  void Ok(const std::string& name, pp::common::Object o = {}) const;
  void Fail(const std::string& name, const std::string& error) const;
  void Ledger(pp::media::MediaEngine* engine) const;

  LabAudioOptions options_;
  EmitFn emit_;
  std::unique_ptr<Phone> phone_;
};

} // namespace pp::calls

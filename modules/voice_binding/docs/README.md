# voice_binding — capability docs

Messaging's voice messages on media's devices: the one module that knows both (pp-specs
[programs/dependency-graph](https://github.com/people-post/pp-specs/tree/main/programs/dependency-graph) DG011). Messaging asks for
a microphone and a speaker in its own words; this module answers with media's.

**It holds no rule of a voice message**: when a recording ends, what a clip may be and what is sent are messaging's. Of
messaging it includes `voice/` alone (`check_module_edges.py` holds it to that).

**What it holds:**

| Of messaging | Answered with |
|---|---|
| `IVoiceCaptureSource`: the recorder's microphone | a microphone lease of `MediaDeviceArbiter`, exclusive with calls (`CreateArbiterVoiceCaptureSource`) |
| `IVoicePlaybackSink`: the player's speaker | a speaker lease, refused while a call, a ringtone or a recording has the device (`CreateArbiterVoicePlaybackSink`) |
| `AndroidVoicePlatform`: what sound files need of Android | media's JNI environment and activity (`BindAndroidVoice`, once at the app's start) |

And for the app: who else has the microphone or speaker now (`VoiceDeviceBlockedBy`), and the phone's audio session for a voice
message (`VoiceAudioSession`, over media's `AudioSession`).

**How it is used:** the app links `pp_voice_binding` beside `pp_messaging_voice` and gives the recorder and the player what this
module makes. Nothing in comms depends on it.

**Paths** (`modules/voice_binding/`, included as `"voice_binding/…"`), namespace `pp::voice_binding`.

**Tests:** the recorder and the player through a real arbiter over a fake backend (`testing/fake_device_backend.h`): a call and a
voice message exclude each other, each way.

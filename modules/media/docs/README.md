# media — capability docs

The devices, hardware codecs and media engine (`MediaEngine`) every realtime feature runs on: calls, broadcast, voice messages, the QR scanner. No control thread waits on them.

Its common layer (`common/media_engine`, headless) holds what the engine reports (`MediaEngineHealth`), what it is told to send at (`MediaTargets`), the packet it sends and receives (`MediaPacket`, `MediaPacketSendFn`) and the engine as a live session drives it (`IMediaSessionEngine`: which session runs, the packets in and out, the session's own capture, its reports; live-sessions S3). Its lib adapts the engine to that port (`MediaEngineAdapter`), so live's engine builds without the GUI-only engine; the screen's side stays `IMediaView`.

**Paths** (`modules/media/`, included as `"media/…"`, namespace `pp::media`; cpp-source-layout CS006): [`types/`](../types/) — what the engine reports and is told, its packet and session port, the media view and codec ports; [`media/`](../) — the devices, codecs and engine. Its targets are in [`CMakeLists.txt`](../CMakeLists.txt); its tests carry the CTest label `capability:media`.

**Its host:** media reaches the OS itself, never the app's code; what only the app's platform side can do (Android: the activity's audio mode, speakerphone route, earpiece check, call audio focus and device vitals) it asks through [`MediaHost`](../MediaHost.h), and the app reports back through `AudioSession::NotifyHostCallAudioFocus` / `NotifyHostResumed` (the app: its Android media host).

**SDL** (pp-specs cpp-source-layout CS022): media's devices run on SDL3 from pp-cpp-sdl, which this repo pins
(`cmake/PpCommsSdl.cmake`; a build that added pp-cpp-sdl already keeps it). Only media's device backend and its
platform files include SDL: `SdlMediaDeviceBackend`, `SdlAudioBootstrap`, `SdlAudioReset_*`, `SdlWavFile`,
`PlatformLog`, `AndroidPlatform_Android` and the per-platform audio session, permission and camera-orientation files.
`pp_media` links SDL privately, so the modules above cannot include it: they reach the platform through media —
`PlatformLog` (the platform's own log: the console, logcat), `LoadWavAsMonoS16` (calls' ring sound) and
`AndroidJniEnv` / `AndroidActivity` (messaging's voice files' Java glue). A camera is named by the backend's id as a
`uint32_t` (`ResolveCameraCaptureTransform`). SDL's camera and audio are media's concern in pp-cpp-sdl: their patches
there are reviewed here.

**Below it:** the base.

## Remote video capacity

Each session admits up to eight remote video decoders on native macOS, Windows and Linux, or four on iOS and Android. An iOS app running on Mac keeps the iOS limit. Existing streams continue at capacity; a stream beyond the limit is not decoded. When a participant leaves, `ReleaseRemoteStream` frees its slot and the next packet from a waiting stream can claim it. Each decoder keeps its own codec timeout guards; the limit does not promise a particular device's hardware decoding capacity or frame rate.

## Docs about it

- Projects: [media-client-layers](../../../projects/media-client-layers/)

This folder holds the capability's own docs: documentation lives with what it describes.

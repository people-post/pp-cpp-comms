# media — capability docs

The devices, hardware codecs and media engine (`MediaEngine`) every realtime feature runs on: calls, broadcast, voice messages, the QR scanner. No control thread waits on them.

Its common layer (`common/media_engine`, headless) holds what the engine reports (`MediaEngineHealth`), what it is told to send at (`MediaTargets`), the packet it sends and receives (`MediaPacket`, `MediaPacketSendFn`) and the engine as a live session drives it (`IMediaSessionEngine`: which session runs, the packets in and out, the session's own capture, its reports; live-sessions S3). Its lib adapts the engine to that port (`MediaEngineAdapter`), so live's engine builds without the GUI-only engine; the screen's side stays `IMediaView`.

**Paths** (`modules/media/`, included as `"media/…"`, namespace `pp::media`; cpp-source-layout CS006): [`types/`](../types/) — what the engine reports and is told, its packet and session port, the media view and codec ports; [`media/`](../) — the devices, codecs and engine. Its targets are in [`CMakeLists.txt`](../CMakeLists.txt); its tests carry the CTest label `capability:media`.

**Its host:** media reaches the OS itself, never the app's code; what only the app's platform side can do (Android: the activity's audio mode, speakerphone route, earpiece check, call audio focus and device vitals) it asks through [`MediaHost`](../MediaHost.h), and the app reports back through `AudioSession::NotifyHostCallAudioFocus` / `NotifyHostResumed` (the app: its Android media host).

**Below it:** the base.

## Docs about it

- Projects: [media-client-layers](../../../docs/projects/media-client-layers/)

This folder holds the capability's own docs: documentation lives with what it describes.

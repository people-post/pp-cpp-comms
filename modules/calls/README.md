# calls

The calls module (`modules/calls`, includes `calls/…`, namespace `pp::calls`).

1:1 and group audio / video calls: the call vocabulary and its store ports (`calls/`), the call's sounds
(`calls/audio/`) and the session orchestration and composition root (`calls/hub/`: `CallStack`, `CallUiBackend`),
on pp-cpp-media's engine and devices and the live session it shares with broadcast (`modules/live`: the leg's health and
wire names, the media sessions' owner, the media legs on the mesh, `live/transport/`, the pure session logic —
the seat, the path policy, the planners' decisions, the hop's key ring — and the session's handle on the engine,
`live/hub/`'s `LiveEngineHandle`; calls use live's names since live-sessions S5b). The calls'
media reach the engine through media's session port (`IMediaSessionEngine`); `CallStack` builds the engine and its
adapter (`MediaEngineAdapter`). Delivery carries its signaling; it never uses messaging. The first capability made
repo-ready: it builds and tests with only what is below it, and reaches its host only through the ports below.

Docs: [docs/README.md](docs/README.md) (architecture, transport, projects).

## What it builds on

The capability order: **base, people, net, content, delivery, pricing, conversation, live**, and the pinned
libraries (pp-cpp-common, -crypto, -amp, -mesh, -media: the engine and the devices; googletest from
pp-cpp-third-party; [`cmake/PpPins.cmake`](../../cmake/PpPins.cmake)). Not messaging,
social, broadcast, node, nor anything of the app's (`src/`): no include root, no link. The gate
(`scripts/check/check_module_edges.py`) checks the includes and links, the compiler the include roots, and the
standalone build the link closure.

| Target | What | Links (besides the base) |
|--------|------|--------------------------|
| `pp_calls` | the call vocabulary, control codec, store ports, the call's pure hop / migration logic (attach, join, plan, SoftMigrate) | live's types and lib (`pp_live_types`, `pp_live`), delivery's records, the conversation's thread ports, core's payment, sodium |
| `pp_calls_testing` | calls' stores in memory (tests only) | `pp_calls` |
| `pp_calls_audio` | the ringtone and ringback | media (`pp_media`) |
| `pp_calls_hub` | sessions, the device, the call stack, the UI backend | media, delivery, people, `pp_mesh`, live's media legs (`pp_live_transport`) and feature level (`pp_live_hub`) |

## Build and test it on its own

The root [`CMakeLists.txt`](../../CMakeLists.txt) configures chosen modules and everything below them, without an app
([docs/BUILD.md](../../docs/BUILD.md)):

```bash
cmake -S . -B build-calls -DCMAKE_BUILD_TYPE=Debug -DPP_CAPABILITIES=calls
cmake --build build-calls --target pp_capability_calls_tests -j   # calls' tests and what they link
ctest --test-dir build-calls -L '^capability:calls$' -j
```

`cmake --build build-calls` builds the folders below too, with their tests (`ctest --test-dir build-calls` runs them
all). A target that links a `pp_*` name this configure does not define — something above calls — fails configure. The
pins, `-DPP_SIBLINGS_DIR=..` and the other build options are in
[docs/BUILD.md § Pins and sibling builds](../../docs/BUILD.md#pins-and-sibling-builds). CI builds it on every platform
([docs/BUILD.md § CI](../../docs/BUILD.md#ci)).

## The host contract

What an app gives calls, all as values and ports; calls asks no platform and no app code of its own. The app's
composition is its calls participant (with its mesh owner and its profile session); the probes and
`hub/tests` fill the same ports with fakes.

**Storage and identity**
- `CallStack::InitializeStores(CallStores)`: the call session and media-key stores (`ICallSessionStore`,
  `ICallMediaKeyStore`). The app's are SQLite, in its storage; in memory:
  `testing/`.
- `CallStackDeps`: the chats a call starts from (`ICallChats`), a call's line in its chat (`ICallLines`), contacts
  (`IContactBook`), this account (`ILocalAccount`), what a call costs (`ICallBilling`), where the
  control that comes is bound (`CallInboundPort`), and the conversation a call belongs to
  (`ICallConversation`): the chat an invite lands in, a group's members, standing and copy. All but contacts and the account are ports of calls' own (an
  app: `calls_binding` over the profile's stores; tests: the fakes in `testing/`).

**Delivery and the mesh** (`CallStackDeps`)
- `CallDeliveryPorts`: send call control (one peer, many, our own other devices), grant call peers our relay, sync the inbox on a wake, note a missed group call.
- The mesh: `network`, live's binding to it (`LiveMeshNetwork`, made and closed by the mesh's owner, which gives it the
  mesh's objects and what the app knows of its nodes); none: calls reach nobody. The app calls the binding, not the
  stack, when the device's network changes.
- Reach prefetch and the mobile listen (the app's own mesh glue).

**Runtime**
- The owner thread calls runs on: `kMediaSessionsOwner` (live's `live/types/MediaSessionsOwner.h`), which the host registers
  in its `AppRuntimeConfig` (the app: where it registers its owner threads).
- Text by key through the base's `Localized` port (the host's catalogs answer); call history rows are codes
  (`CallSummaryRow::Outcome`) the host words.

**The UI** (`CallUiBackend`, `CallFunctionalPorts`)
- Intents in (start, accept, decline, mute, video, hold), snapshots and callbacks out (`SetOnRingChanged`,
  `SetOnChromeRefresh`, `SetOnInviteBlocked`); the host draws them. `CallFunctionalPorts`: what the host's call
  controller looks up (threads, contacts, icons, diagnostics on, group invites in a call).
- The ring: `CallRingtone::SetRingSoundPath` (the host resolves its asset), `CallRingtone::OutputPorts` (the phone's
  ringer mode, the vibration).

**The platform — through media** ([`media/AudioSession.h`](https://github.com/people-post/pp-cpp-media/blob/main/src/media/AudioSession.h),
[`media/MediaHost.h`](https://github.com/people-post/pp-cpp-media/blob/main/src/media/MediaHost.h))
- **Audio route:** the host's speaker button drives media's session (`SupportsSpeakerToggle`, `IsSpeakerphoneOn`,
  and the Call claim's output choice: `AudioOwner::SetOutputChoice`, or `SetOutputChoiceAndWait` inside
  `MediaEngine::RequestAudioRouteChange`'s apply, where Android routes with the mic closed; `SetSpeakerphoneOn` and
  `ForgetSpeakerChoice`, deprecated, are the waiting form); calls' ringback holds the session through it (a Ringback
  claim on the audio owner). On CallKit's delegate queue the host posts (`AudioOwner::Post`, `SetOutputChoice`,
  `NoteSystemCall`) and never calls a waiting function: the owner's step there waits for CallKit's activation.
- **The call system UI** (CallKit on iOS, the call notification / ConnectionService on Android) is the host's
  (the app: its platform layer's call system UI and a presenter's bridge to it): it reports a call there and
  answers from there into `CallUiBackend`, and tells media's session who owns the audio session (`SetSystemManaged`,
  `NotifySystemActivation`). Calls never names it.
- **The Android hooks:** media asks the host through `MediaHost` (the call's audio mode, the speakerphone route, whether
  there is an earpiece, retaking the call's audio focus, the device's power and heat), and the host reports into
  `AudioSession::NotifyHostCallAudioFocus` / `NotifyHostResumed`. The app fills them in its Android media host
  (its activity's methods and native callbacks), installed from `main` before any call; desktop and iOS ask nothing.
- Diagnostics: `AudioSession::SetDiagnosticsEnabled` (the host's choice, at startup).

## Tests

About 800 tests, label `capability:calls`: units in each folder's `tests/`; the call stack composed over loopback Amp
stacks with calls' in-memory stores and its fakes for what it asks of the records, and the bed of N devices on one group
call (`hub/tests`, `testing/call_group_bed.h`). What needs the records themselves is with the joins, in
`calls_binding/tests`. Tests that check the app's wording of call
lines stay with the app.

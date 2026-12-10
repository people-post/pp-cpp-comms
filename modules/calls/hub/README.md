# `calls/hub/` — call session module

**Intent:** call **session** orchestration (ring / accept / topology / media bridge).

Built as `pp_calls_hub`. Calls and conversations do not include each other: the app's calls participant owns the
`CallStack` and runs it as a `SessionParticipant` of the app's profile session, at the points the hub reports to it. Delivery goes
through `CallDeliveryPorts`, the conversation a call belongs to through the conversation's `ILiveSessionConversation`
(`CallStackDeps::conversation`); inbound control, its display and the live-call hints through the `call`
system-control family (`CallControlFamily.*`) bound in the hub's `SystemControlRegistry`.

**Calls on live's session** (live-sessions S5c, LS007): each call's `CallMedia` holds one `LiveSession`, gives it the
device's media claim and its outbox (its events come back to the call's group path), and is told by the session
workflow — the rows' one writer — who is in the call after each participant row it writes (`SetParticipants`: the
session admits and removes participants and takes each one's sender state from their row). Calls' paths open the
session's paths on what only calls can lend (the hop's and the pair's seal contexts, the relay, the transport and
reach, calls' signals) and command them through it (`TakeSeat`, `ConnectPair`); the screen reads the shown call's
`LiveSessionView` from `CallUiState`. Calls never hash an identity into a stream id (the session's `StreamIdOf`).

# calls_binding — capability docs

Calls' own ports bound to the records: the one module that knows both (pp-specs
[programs/dependency-graph](https://github.com/people-post/pp-specs/tree/main/programs/dependency-graph) DG011). Calls name what
they need of the records in their own words, one port after another; this module answers with the records' objects.

**It holds no rule.** Not of a call: it uses calls' vocabulary and ports, never `calls/hub/` (`check_module_edges.py` holds it to
that). Not of money: those are pricing's. It turns one side's words into the other's; a value added to one side and not turned
into the other's fails its build.

**What it holds:**

| Of calls | Answered with |
|---|---|
| `ICallBilling`: what a call to or from someone costs | pricing's `InitiationOffers` over the profile's book (`MakeCallBilling`) |
| `ICallChats`: the chat a call starts from | the thread catalog (`MakeCallChats`) |
| `ICallConversation`: where a call lands, a group's members, standing and copy | conversation's `ILiveSessionConversation` (`MakeCallConversation`) |
| `CallControl`: one message of a call's control | a system message, `{"control_type":…,"detail":…}` (`CallMessages.h`; its bytes are the wire's) |
| `CallDeliveryPorts`: control to a peer, to many, to our own other devices | delivery's control lane (`BindCallControlSends`) |
| `ICallLines`: a call's line in its chat | a send into the chat's stream, or a row of the transcript (`MakeCallLines`) |
| `CallInboundPort`: the control that comes, and whether a call goes on | delivery's `call` system-control family (`MakeCallInboundPort`) |
| `CallCharge`, `CallInvitePolicy`, `CallChatKind`, `CallGroupCopyOrder` | pricing's and conversation's own words (`CallWords.h`) |

**What it refuses on the way in** is what is no message of a call: a type this release does not know is not the family's, and a
message without a detail goes no further. Whether a detail makes sense, and who may send it, is calls' to say.

Calls include and link nothing of the records, their tests neither (`check_module_edges.py`); what needs both halves to be
tested is here: the call stack over the records, and calls' bed of N devices on one group call
(`calls/testing/call_group_bed.h`) with a group of the records' handed in (`tests/records_group.h`).

**How it is used:** the app links `pp_calls_binding` beside `pp_calls_hub` and gives the call stack what this module makes.
Nothing in comms depends on it.

**Paths** (`modules/calls_binding/`, included as `"calls_binding/…"`), namespace `pp::calls_binding`.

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
| `CallCharge`, `CallInvitePolicy`, `CallChatKind`, `CallGroupCopyOrder` | pricing's and conversation's own words (`CallWords.h`) |

What calls still include of the records themselves is `scripts/check/calls_records_includes.txt`, which only shrinks.

**How it is used:** the app links `pp_calls_binding` beside `pp_calls_hub` and gives the call stack what this module makes.
Nothing in comms depends on it.

**Paths** (`modules/calls_binding/`, included as `"calls_binding/…"`), namespace `pp::calls_binding`.
